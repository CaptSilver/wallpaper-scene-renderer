#include <doctest.h>

#include "VulkanRender/SceneToRenderGraph.hpp"
#include "VulkanRender/CopyPass.hpp"
#include "VulkanRender/CustomShaderPass.hpp"
#include "RenderGraph/RenderGraph.hpp"
#include "Scene/Scene.h"
#include "Scene/SceneCamera.h"
#include "Scene/SceneImageEffectLayer.h"
#include "Scene/SceneMaterial.h"
#include "Scene/SceneMesh.h"
#include "Scene/SceneNode.h"
#include "SpecTexs.hpp"
#include "Utils/Logging.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace wallpaper;

namespace
{

struct CapturedLog {
    int         level;
    std::string message;
};

struct LogCapture {
    LogCapture() {
        entries().clear();
        wallpaper_log_test::setSink(&append);
    }
    ~LogCapture() { wallpaper_log_test::setSink(nullptr); }

    LogCapture(const LogCapture&)            = delete;
    LogCapture& operator=(const LogCapture&) = delete;

    static std::vector<CapturedLog>& entries() {
        static std::vector<CapturedLog> v;
        return v;
    }
    static void append(int level, const char* msg) { entries().push_back({ level, msg }); }

    static int countErrorsContaining(std::string_view needle) {
        int n = 0;
        for (const auto& e : entries()) {
            if (e.level == LOGLEVEL_ERROR && e.message.find(needle) != std::string::npos) n++;
        }
        return n;
    }
};

std::shared_ptr<SceneNode> makePassNode(std::string name, std::vector<std::string> textures) {
    auto          node = std::make_shared<SceneNode>();
    auto          mesh = std::make_shared<SceneMesh>();
    SceneMaterial mat;
    mat.name     = std::move(name);
    mat.textures = std::move(textures);
    mesh->AddMaterial(std::move(mat));
    node->AddMesh(mesh);
    return node;
}

// Minimal scene carrying one image layer with a single SceneImageEffect so
// sceneToRenderGraph() drives LoadEffectChain directly without shader compile.
struct EffectSceneFixture {
    Scene                             scene;
    std::shared_ptr<SceneImageEffect> effect;

    EffectSceneFixture() {
        auto effectCam          = std::make_shared<SceneCamera>(2, 2, -1.0f, 1.0f);
        scene.cameras["effect"] = effectCam;

        auto baseNode  = makePassNode("base_layer", {});
        baseNode->ID() = 42;
        baseNode->SetCamera("layer_cam");

        auto layer =
            std::make_shared<SceneImageEffectLayer>(baseNode.get(), "_rt_ppong_a", "_rt_ppong_b");
        effect       = std::make_shared<SceneImageEffect>();
        effect->name = "test_effect";
        layer->AddEffect(effect);

        auto layerCam = std::make_shared<SceneCamera>(2, 2, -1.0f, 1.0f);
        layerCam->AttatchImgEffect(layer);
        scene.cameras["layer_cam"] = layerCam;

        scene.sceneGraph->AppendChild(baseNode);
    }

    void addNode(std::string name, std::string output, std::vector<std::string> inputs) {
        effect->nodes.push_back(SceneImageEffectNode {
            .output    = std::move(output),
            .sceneNode = makePassNode(std::move(name), std::move(inputs)),
        });
    }

    void addCommand(SceneImageEffect::CmdType cmd, std::string src, std::string dst, i32 afterpos) {
        effect->commands.push_back(SceneImageEffect::Command {
            .cmd      = cmd,
            .dst      = std::move(dst),
            .src      = std::move(src),
            .afterpos = afterpos,
        });
    }
};

std::vector<const vulkan::CopyPass*> collectCopyPasses(const rg::RenderGraph& rgraph) {
    std::vector<const vulkan::CopyPass*> out;
    for (auto id : rgraph.topologicalOrder()) {
        auto* pn = rgraph.getPassNode(id);
        if (pn == nullptr || pn->type() != rg::PassNode::Type::Copy) continue;
        auto* cp = dynamic_cast<const vulkan::CopyPass*>(rgraph.getPass(id));
        REQUIRE(cp != nullptr);
        out.push_back(cp);
    }
    return out;
}

// Executes one full frame over the render graph's topological order against an
// in-memory buffer table: CopyPasses copy buffers[src] -> buffers[dst], and
// CustomShaderPasses evaluate their registered producer from current inputs.
using ShaderAction = std::function<std::string(const std::unordered_map<std::string, std::string>&,
                                               const vulkan::CustomShaderPass::Desc&)>;

void simulateFrame(const rg::RenderGraph&                               rgraph,
                   std::unordered_map<std::string, std::string>&        buffers,
                   const std::unordered_map<std::string, ShaderAction>& actions) {
    for (auto id : rgraph.topologicalOrder()) {
        auto* pn = rgraph.getPassNode(id);
        REQUIRE(pn != nullptr);
        if (pn->type() == rg::PassNode::Type::Copy) {
            auto* cp = dynamic_cast<const vulkan::CopyPass*>(rgraph.getPass(id));
            REQUIRE(cp != nullptr);
            buffers[cp->desc().dst] = buffers[cp->desc().src];
        } else if (pn->type() == rg::PassNode::Type::CustomShader) {
            auto* csp = dynamic_cast<const vulkan::CustomShaderPass*>(rgraph.getPass(id));
            REQUIRE(csp != nullptr);
            auto it = actions.find(std::string(pn->name()));
            if (it != actions.end()) {
                buffers[csp->desc().output] = it->second(buffers, csp->desc());
            }
        }
    }
}

} // namespace

TEST_SUITE("SceneToRenderGraph_EffectCommands") {
    TEST_CASE("replays stacked commands at the same afterpos and flushes trailing commands") {
        EffectSceneFixture f;
        f.addNode("pass0", "_rt_A", {});
        f.addNode("pass1", "_rt_C", { "_rt_B" });
        f.addNode("pass2", std::string(WE_EFFECT_PPONG_PREFIX_B), { "_rt_D", "_rt_E" });

        // Two stacked copies at afterpos == 1 plus one trailing copy at afterpos == 3.
        f.addCommand(SceneImageEffect::CmdType::Copy, "_rt_A", "_rt_B", 1);
        f.addCommand(SceneImageEffect::CmdType::Copy, "_rt_C", "_rt_D", 1);
        f.addCommand(SceneImageEffect::CmdType::Copy, "_rt_E", "_rt_F", 3);

        auto rgraph = wallpaper::sceneToRenderGraph(f.scene);
        CHECK_FALSE(rgraph->HasCycle());

        auto copies = collectCopyPasses(*rgraph);
        REQUIRE(copies.size() == 3u);

        auto hasCopy = [&](std::string_view src, std::string_view dst) {
            return std::any_of(copies.begin(), copies.end(), [&](const vulkan::CopyPass* cp) {
                return cp->desc().src == src && cp->desc().dst == dst;
            });
        };
        CHECK(hasCopy("_rt_A", "_rt_B"));
        CHECK(hasCopy("_rt_C", "_rt_D"));
        CHECK(hasCopy("_rt_E", "_rt_F"));
    }

    TEST_CASE("trailing swap commands exchange buffers so next frame reads fresh output") {
        // Mirrors fluidsimulation/effect.json: advection writes Vel2/Dye2 from
        // Vel1/Dye1, combine reads Vel2/Dye2, and two trailing swaps exchange
        // Vel1<->Vel2 and Dye1<->Dye2 for the next frame.
        EffectSceneFixture f;
        f.addNode("advect_vel", "_rt_SmokeVelocity2", { "_rt_SmokeVelocity1" });
        f.addNode("advect_dye", "_rt_SmokeDye2", { "_rt_SmokeVelocity2", "_rt_SmokeDye1" });
        f.addNode("combine",
                  std::string(WE_EFFECT_PPONG_PREFIX_B),
                  { "_rt_SmokeDye2", "_rt_SmokeVelocity2" });

        f.addCommand(
            SceneImageEffect::CmdType::Swap, "_rt_SmokeVelocity1", "_rt_SmokeVelocity2", 3);
        f.addCommand(SceneImageEffect::CmdType::Swap, "_rt_SmokeDye1", "_rt_SmokeDye2", 3);

        auto rgraph = wallpaper::sceneToRenderGraph(f.scene);
        CHECK_FALSE(rgraph->HasCycle());

        // Every intermediate copy target must be a valid SpecTex so
        // CopyPass::prepare can allocate/clone its RT slot.
        auto copies = collectCopyPasses(*rgraph);
        REQUIRE(copies.size() == 6u);
        for (const auto* cp : copies) {
            CHECK(IsSpecTex(cp->desc().src));
            CHECK(IsSpecTex(cp->desc().dst));
        }

        std::unordered_map<std::string, ShaderAction> actions {
            { "advect_vel",
              [](const auto& buf, const auto& d) {
                  return "vel(" + buf.at(d.textures[0]) + ")";
              } },
            { "advect_dye",
              [](const auto& buf, const auto& d) {
                  return "dye(" + buf.at(d.textures[0]) + "," + buf.at(d.textures[1]) + ")";
              } },
            { "combine",
              [](const auto& buf, const auto& d) {
                  return "out(" + buf.at(d.textures[0]) + "," + buf.at(d.textures[1]) + ")";
              } },
        };

        std::unordered_map<std::string, std::string> buf {
            { "_rt_SmokeVelocity1", "v0" },
            { "_rt_SmokeVelocity2", "stale_v" },
            { "_rt_SmokeDye1", "d0" },
            { "_rt_SmokeDye2", "stale_d" },
        };

        // Frame 1: combine sees fresh Vel2/Dye2, then swaps exchange both pairs.
        simulateFrame(*rgraph, buf, actions);
        CHECK(buf[std::string(SpecTex_Default)] == "out(dye(vel(v0),d0),vel(v0))");
        CHECK(buf["_rt_SmokeVelocity1"] == "vel(v0)");
        CHECK(buf["_rt_SmokeVelocity2"] == "v0");
        CHECK(buf["_rt_SmokeDye1"] == "dye(vel(v0),d0)");
        CHECK(buf["_rt_SmokeDye2"] == "d0");

        // Frame 2: advection reads Frame 1's output from Vel1/Dye1 and evolves it.
        simulateFrame(*rgraph, buf, actions);
        CHECK(buf[std::string(SpecTex_Default)] ==
              "out(dye(vel(vel(v0)),dye(vel(v0),d0)),vel(vel(v0)))");
        CHECK(buf["_rt_SmokeVelocity1"] == "vel(vel(v0))");
        CHECK(buf["_rt_SmokeVelocity2"] == "vel(v0)");
        CHECK(buf["_rt_SmokeDye1"] == "dye(vel(vel(v0)),dye(vel(v0),d0))");
        CHECK(buf["_rt_SmokeDye2"] == "dye(vel(v0),d0)");
    }

    TEST_CASE("mid-chain swap exchanges both buffers before the following pass reads them") {
        EffectSceneFixture f;
        f.addNode("write_x", "_rt_X", {});
        f.addNode("read_both", std::string(WE_EFFECT_PPONG_PREFIX_B), { "_rt_X", "_rt_Y" });
        f.addCommand(SceneImageEffect::CmdType::Swap, "_rt_X", "_rt_Y", 1);

        auto rgraph = wallpaper::sceneToRenderGraph(f.scene);
        CHECK_FALSE(rgraph->HasCycle());

        std::unordered_map<std::string, ShaderAction> actions {
            { "write_x",
              [](const auto&, const auto&) {
                  return std::string("fresh_x");
              } },
            { "read_both",
              [](const auto& buf, const auto& d) {
                  return buf.at(d.textures[0]) + "|" + buf.at(d.textures[1]);
              } },
        };
        std::unordered_map<std::string, std::string> buf {
            { "_rt_X", "init_x" },
            { "_rt_Y", "init_y" },
        };

        simulateFrame(*rgraph, buf, actions);
        CHECK(buf[std::string(SpecTex_Default)] == "init_y|fresh_x");
    }

    TEST_CASE("leading copy at afterpos 0 runs before pass 0 overwrites its source") {
        EffectSceneFixture f;
        f.addNode("overwrite_prev", "_rt_Prev", {});
        f.addNode("use_saved", std::string(WE_EFFECT_PPONG_PREFIX_B), { "_rt_Saved", "_rt_Prev" });
        f.addCommand(SceneImageEffect::CmdType::Copy, "_rt_Prev", "_rt_Saved", 0);

        auto rgraph = wallpaper::sceneToRenderGraph(f.scene);
        CHECK_FALSE(rgraph->HasCycle());

        std::unordered_map<std::string, ShaderAction> actions {
            { "overwrite_prev",
              [](const auto&, const auto&) {
                  return std::string("new_prev");
              } },
            { "use_saved",
              [](const auto& buf, const auto& d) {
                  return buf.at(d.textures[0]) + "|" + buf.at(d.textures[1]);
              } },
        };
        std::unordered_map<std::string, std::string> buf {
            { "_rt_Prev", "old_prev" },
            { "_rt_Saved", "stale_saved" },
        };

        simulateFrame(*rgraph, buf, actions);
        CHECK(buf[std::string(SpecTex_Default)] == "old_prev|new_prev");
    }

    TEST_CASE("out-of-range afterpos logs an error without dropping valid commands") {
        EffectSceneFixture f;
        f.addNode("pass0", "_rt_A", {});
        f.addNode("pass1", std::string(WE_EFFECT_PPONG_PREFIX_B), { "_rt_B" });

        f.addCommand(SceneImageEffect::CmdType::Copy, "_rt_Bad0", "_rt_Bad1", -1);
        f.addCommand(SceneImageEffect::CmdType::Copy, "_rt_A", "_rt_B", 1);
        f.addCommand(SceneImageEffect::CmdType::Copy, "_rt_Bad2", "_rt_Bad3", 99);

        LogCapture logs;
        auto       rgraph = wallpaper::sceneToRenderGraph(f.scene);
        CHECK_FALSE(rgraph->HasCycle());

        auto copies = collectCopyPasses(*rgraph);
        REQUIRE(copies.size() == 1u);
        CHECK(copies[0]->desc().src == "_rt_A");
        CHECK(copies[0]->desc().dst == "_rt_B");
        CHECK(LogCapture::countErrorsContaining("afterpos=-1") == 1);
        CHECK(LogCapture::countErrorsContaining("afterpos=99") == 1);
    }

    TEST_CASE("self-copy and self-swap are no-ops and introduce no graph cycle") {
        EffectSceneFixture f;
        f.addNode("pass0", "_rt_A", {});
        f.addNode("pass1", std::string(WE_EFFECT_PPONG_PREFIX_B), { "_rt_A" });

        f.addCommand(SceneImageEffect::CmdType::Copy, "_rt_A", "_rt_A", 1);
        f.addCommand(SceneImageEffect::CmdType::Swap, "_rt_A", "_rt_A", 2);

        auto rgraph = wallpaper::sceneToRenderGraph(f.scene);
        CHECK_FALSE(rgraph->HasCycle());
        CHECK(collectCopyPasses(*rgraph).empty());
    }
}
