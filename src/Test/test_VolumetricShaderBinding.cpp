#include <doctest.h>

// The volumetric chain does not hard-code which g_Texture slot holds what: the
// front shader's own declarations decide.  These cases parse a scene with
// hand-written front shaders in the two shapes Wallpaper Engine has shipped
// (back depth read through the back-buffer sampler type and macro in slot 1,
// and the same layout read through a plain sampler) with the limit-depth image
// in slot 3 fetched by texel with an explicit resolution, plus one synthetic
// slot-0 shader with no limit depth, and check the chain binds each by its
// declarations.  A last case parses against the installed shader set and skips
// when it is absent.

#include "SceneParseFixtures.hpp"

#include "Audio/SoundManager.h"
#include "Fs/PhysicalFs.h"
#include "RenderGraph/RenderGraph.hpp"
#include "Scene/Scene.h"
#include "SpecTexs.hpp"
#include "VulkanRender/CustomShaderPass.hpp"
#include "Scene/SceneMesh.h"
#include "Scene/SceneNode.h"
#include "VulkanRender/VolumetricChain.hpp"
#include "WPShaderValueUpdater.hpp"
#include "WPSceneParser.hpp"
#include "WPUserProperties.hpp"

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <utility>
#include <string>
#include <vector>

using namespace wallpaper;
using wek::test::ensureGlslangInit;
using wek::test::makeAssetsVfsWith;

namespace
{

const char* kSceneJson = R"JSON(
{
  "general": { "clearcolor": "0 0 0",
               "orthogonalprojection": { "width": 640, "height": 480 } },
  "objects": [
    { "id": 10, "name": "fog", "origin": "0 0 0", "scale": "1 1 1", "angles": "0 0 0",
      "light": "lpoint", "color": "1 1 1", "radius": 100.0, "intensity": 1.0,
      "castvolumetrics": true, "density": 5.0, "visible": true }
  ]
}
)JSON";

const char* kVolVert = R"GLSL(
attribute vec3 a_Position;
varying vec4 v_ScreenPos;
void main() {
    gl_Position = vec4(a_Position, 1.0);
    v_ScreenPos = gl_Position;
}
)GLSL";

// Older shipped shape: back depth through the back-buffer sampler type and
// macro at slot 1, limit depth fetched by texel at slot 3.
const char* kBackBufferShapeFrag = R"GLSL(
uniform sampler2DBackBuffer g_Texture1; // {"hidden":true,"default":"_rt_volumetricsBack"}
uniform sampler2D g_Texture3; // {"hidden":true,"default":"_rt_volumetricsSingle"}
uniform vec4 g_Texture3Resolution;
varying vec4 v_ScreenPos;
void main() {
    vec2 uv    = v_ScreenPos.xy * 0.5 + 0.5;
    float back = texSample2DBackBuffer(g_Texture1, uv, vec2(1.0)).r;
    float lim  = texLoad2D(g_Texture3, uv, g_Texture3Resolution.xy).r;
    gl_FragColor = vec4(min(back, lim));
}
)GLSL";

// The full-resolution scene depth the stock particle shaders sample for soft
// blending, in the same slot position and fetch style as the limit depth.
const char* kFullDepthShapeFrag = R"GLSL(
uniform sampler2D g_Texture1; // {"hidden":true,"default":"_rt_volumetricsBack"}
uniform sampler2D g_Texture3; // {"hidden":true,"default":"_rt_FullDepthBuffer"}
uniform vec4 g_Texture3Resolution;
varying vec4 v_ScreenPos;
void main() {
    vec2 uv    = v_ScreenPos.xy * 0.5 + 0.5;
    float back = texSample2D(g_Texture1, uv).r;
    float lim  = texLoad2D(g_Texture3, uv, g_Texture3Resolution.xy).r;
    gl_FragColor = vec4(min(back, lim));
}
)GLSL";

// Synthetic fallback, not a shipped shape: back depth at slot 0 and no limit
// depth, so the chain must still bind the back depth and add the scene depth.
const char* kSlotZeroNoLimitFrag = R"GLSL(
uniform sampler2D g_Texture0; // {"hidden":true,"default":"_rt_volumetricsBack"}
varying vec4 v_ScreenPos;
void main() {
    vec2 uv = v_ScreenPos.xy * 0.5 + 0.5;
    gl_FragColor = vec4(texSample2DBackBuffer(g_Texture0, uv, vec2(1.0)).r);
}
)GLSL";

// Back depth through a plain sampler at slot 1, limit depth fetched by texel
// at slot 3 with its resolution uniform.
const char* kLimitDepthShapeFrag = R"GLSL(
uniform sampler2D g_Texture1; // {"hidden":true,"default":"_rt_volumetricsBack"}
uniform sampler2D g_Texture3; // {"hidden":true,"default":"_rt_volumetricsSingle"}
uniform vec4 g_Texture3Resolution;
varying vec4 v_ScreenPos;
void main() {
    vec2 uv    = v_ScreenPos.xy * 0.5 + 0.5;
    float back = texSample2D(g_Texture1, uv).r;
    float lim  = texLoad2D(g_Texture3, uv, g_Texture3Resolution.xy).r;
    gl_FragColor = vec4(min(back, lim));
}
)GLSL";

std::shared_ptr<Scene> parseWith(fs::VFS& vfs) {
    audio::SoundManager sm;
    WPUserProperties    props {};
    WPSceneParser       parser;
    return parser.Parse("scene_volumetric_binding", kSceneJson, vfs, sm, props);
}

std::unique_ptr<fs::VFS> vfsWithFront(const char* front_frag) {
    return makeAssetsVfsWith({
        { "/shaders/volumetricsback.vert", kVolVert },
        { "/shaders/volumetricsback.frag", wek::test::kTrivialFrag },
        { "/shaders/volumetricsfront.vert", kVolVert },
        { "/shaders/volumetricsfront.frag", front_frag },
        { "/shaders/blur_k3.vert", wek::test::kTrivialVert },
        { "/shaders/blur_k3.frag", wek::test::kTrivialFrag },
        { "/shaders/passthrough.vert", wek::test::kTrivialVert },
        { "/shaders/passthrough.frag", wek::test::kTrivialFrag },
    });
}

SceneMaterial& frontMaterial(Scene& scene) {
    return *scene.volumetricsConfig.per_light.front().front_node->Mesh()->Material();
}

SceneMaterial& fullscreenMaterial(Scene& scene) {
    return *scene.volumetricsConfig.per_light.front().fullscreen_node->Mesh()->Material();
}

const vulkan::CustomShaderPass::Desc* emitFront(rg::RenderGraph& rgraph, Scene& scene,
                                                bool fullscreen) {
    vulkan::ExtraInfoVolumetrics extra { .scene = &scene, .rgraph = &rgraph };
    if (fullscreen) {
        vulkan::emitVolumetricFullscreenPass(rgraph, scene, 0, extra);
    } else {
        vulkan::emitVolumetricFrontPass(rgraph, scene, 0, extra);
    }
    const char* want = fullscreen ? "volumetrics_fullscreen_0" : "volumetrics_front_0";
    for (auto id : rgraph.topologicalOrder()) {
        auto* pn = rgraph.getPassNode(id);
        if (pn && pn->name() == want) {
            auto* csp = dynamic_cast<vulkan::CustomShaderPass*>(rgraph.getPass(id));
            return csp ? &csp->desc() : nullptr;
        }
    }
    return nullptr;
}

// Size of the main framebuffer, which the depth attachment shares.
std::pair<float, float> mainTargetSize(const Scene& scene) {
    const auto& rt = scene.renderTargets.at(std::string(SpecTex_Default));
    return { (float)rt.width, (float)rt.height };
}

bool hasResolution(const SceneMaterial& m, size_t slot, std::pair<float, float> size) {
    const auto [w, h] = size;
    auto it = m.customShader.constValues.find("g_Texture" + std::to_string(slot) + "Resolution");
    if (it == m.customShader.constValues.end()) return false;
    const auto& v = it->second;
    return v.size() >= 2 && v[0] == w && v[1] == h;
}

} // namespace

TEST_SUITE("VolumetricShaderBinding") {
    TEST_CASE("back-buffer shape: slots 1 and 3 follow the shader, no scene depth appended") {
        ensureGlslangInit();
        auto vfs   = vfsWithFront(kBackBufferShapeFrag);
        auto scene = parseWith(*vfs);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->volumetricsConfig.enabled);

        const std::vector<std::string> expected {
            "", std::string(WE_VOLUMETRICS_BACK), "", std::string(WE_VOLUMETRICS_SINGLE)
        };
        CHECK(frontMaterial(*scene).textures == expected);
        CHECK(hasResolution(frontMaterial(*scene), 3, mainTargetSize(*scene)));

        for (bool fullscreen : { false, true }) {
            INFO("fullscreen=" << fullscreen);
            rg::RenderGraph rgraph;
            auto*           desc = emitFront(rgraph, *scene, fullscreen);
            REQUIRE(desc != nullptr);
            CHECK(desc->textures == expected);
            CHECK(desc->needsSceneDepth == false);
        }
    }

    TEST_CASE("a _rt_FullDepthBuffer default is a depth alias with the main target's size") {
        ensureGlslangInit();
        auto vfs   = vfsWithFront(kFullDepthShapeFrag);
        auto scene = parseWith(*vfs);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->volumetricsConfig.enabled);

        const auto& mat = frontMaterial(*scene);
        REQUIRE(mat.textures.size() == 4u);
        CHECK(mat.textures[3] == std::string(WE_FULL_DEPTH_BUFFER));
        CHECK(hasResolution(mat, 3, mainTargetSize(*scene)));
    }

    TEST_CASE("slot-0 shader without a limit depth: back depth stays in slot 0, scene depth is "
              "appended") {
        ensureGlslangInit();
        auto vfs   = vfsWithFront(kSlotZeroNoLimitFrag);
        auto scene = parseWith(*vfs);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->volumetricsConfig.enabled);

        CHECK(frontMaterial(*scene).textures ==
              std::vector<std::string> { std::string(WE_VOLUMETRICS_BACK) });

        rg::RenderGraph rgraph;
        auto*           desc = emitFront(rgraph, *scene, false);
        REQUIRE(desc != nullptr);
        CHECK(desc->textures == std::vector<std::string> { std::string(WE_VOLUMETRICS_BACK) });
        CHECK(desc->needsSceneDepth == true);
    }

    TEST_CASE("limit depth resolution is the size the pass reports for the bound image") {
        ensureGlslangInit();
        auto vfs   = vfsWithFront(kLimitDepthShapeFrag);
        auto scene = parseWith(*vfs);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->volumetricsConfig.enabled);

        auto* updater = dynamic_cast<WPShaderValueUpdater*>(scene->shaderValueUpdater.get());
        REQUIRE(updater != nullptr);
        SceneNode* node = scene->volumetricsConfig.per_light.front().front_node.get();
        updater->InitUniforms(node, [](std::string_view n) {
            return n == WE_GLTEX_RESOLUTION_NAMES[3];
        });

        auto upload = [&] {
            std::vector<float> got;
            sprite_map_t       sprites;
            updater->UpdateUniforms(node, sprites, [&](std::string_view n, const ShaderValue& v) {
                if (n == WE_GLTEX_RESOLUTION_NAMES[3]) got.assign(v.data(), v.data() + v.size());
            });
            return got;
        };

        // Bound depth image after a resize.
        updater->SetTexResolution(node, 3, 2560, 1440);
        auto got = upload();
        REQUIRE(got.size() == 4);
        CHECK(got[0] == doctest::Approx(2560.0f));
        CHECK(got[1] == doctest::Approx(1440.0f));

        // Slot left on the 1x1 dummy (MSAA, reflection, no sampleable D32).
        updater->SetTexResolution(node, 3, 1, 1);
        got = upload();
        REQUIRE(got.size() == 4);
        CHECK(got[0] == doctest::Approx(1.0f));
        CHECK(got[1] == doctest::Approx(1.0f));
    }

    TEST_CASE("volumetricFrontTextures falls back to the back depth alone") {
        const std::vector<std::string> fallback { std::string(WE_VOLUMETRICS_BACK) };

        CHECK(vulkan::volumetricFrontTextures(nullptr) == fallback);

        SceneNode bare;
        CHECK(vulkan::volumetricFrontTextures(&bare) == fallback);

        SceneNode     node;
        auto          mesh = std::make_shared<SceneMesh>();
        SceneMaterial mat;
        mat.textures = { "", "", "" };
        mesh->AddMaterial(std::move(mat));
        node.AddMesh(mesh);
        CHECK(vulkan::volumetricFrontTextures(&node) == fallback);
    }

    TEST_CASE("volumetricFrontTextures returns the material list when a slot is filled") {
        SceneNode     node;
        auto          mesh = std::make_shared<SceneMesh>();
        SceneMaterial mat;
        mat.textures = { "", "a", "", "b" };
        mesh->AddMaterial(std::move(mat));
        node.AddMesh(mesh);
        CHECK(vulkan::volumetricFrontTextures(&node) ==
              std::vector<std::string> { "", "a", "", "b" });
    }

    TEST_CASE("limit-depth shape: slots 1 and 3 follow the shader, slot 3 gets a resolution") {
        ensureGlslangInit();
        auto vfs   = vfsWithFront(kLimitDepthShapeFrag);
        auto scene = parseWith(*vfs);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->volumetricsConfig.enabled);

        const std::vector<std::string> expected {
            "", std::string(WE_VOLUMETRICS_BACK), "", std::string(WE_VOLUMETRICS_SINGLE)
        };
        CHECK(frontMaterial(*scene).textures == expected);
        CHECK(fullscreenMaterial(*scene).textures == expected);

        // The shader fetches by texel: texLoad2D multiplies uv by this size,
        // so an unset (zero) resolution samples texel (0,0) everywhere.
        CHECK(hasResolution(frontMaterial(*scene), 3, mainTargetSize(*scene)));
        CHECK(hasResolution(fullscreenMaterial(*scene), 3, mainTargetSize(*scene)));

        for (bool fullscreen : { false, true }) {
            INFO("fullscreen=" << fullscreen);
            rg::RenderGraph rgraph;
            auto*           desc = emitFront(rgraph, *scene, fullscreen);
            REQUIRE(desc != nullptr);
            CHECK(desc->textures == expected);
            // The shader already names the depth alias, so the pass must not
            // append a second binding the shader never declared.
            CHECK(desc->needsSceneDepth == false);
        }
    }
}

namespace
{
// Path of the installed Wallpaper Engine assets, empty when absent.
std::string installedAssets() {
    const char* home = std::getenv("HOME");
    if (! home) return {};
    std::string p =
        std::string(home) + "/.local/share/Steam/steamapps/common/wallpaper_engine/assets";
    return std::filesystem::exists(p + "/shaders/volumetricsfront.frag") ? p : std::string {};
}
} // namespace

TEST_SUITE("VolumetricShaderBinding_Installed") {
    TEST_CASE("every sampler the installed front shader declares is bound by the chain") {
        const std::string assets = installedAssets();
        if (assets.empty()) {
            MESSAGE("WE install not present; skipping");
            return;
        }
        ensureGlslangInit();
        fs::VFS vfs;
        REQUIRE(vfs.Mount("/assets", fs::CreatePhysicalFs(assets)));
        auto scene = parseWith(vfs);
        REQUIRE(scene != nullptr);
        REQUIRE_MESSAGE(scene->volumetricsConfig.enabled,
                        "volumetric materials failed to compile against the installed shaders");

        for (bool fullscreen : { false, true }) {
            INFO("fullscreen=" << fullscreen);
            SceneMaterial&  mat = fullscreen ? fullscreenMaterial(*scene) : frontMaterial(*scene);
            rg::RenderGraph rgraph;
            auto*           desc = emitFront(rgraph, *scene, fullscreen);
            REQUIRE(desc != nullptr);

            bool bindsBack = false;
            for (size_t i = 0; i < mat.textures.size(); i++) {
                const std::string& declared = mat.textures[i];
                if (declared.empty()) continue; // slot the shader does not declare
                INFO("slot " << i << " = " << declared);
                REQUIRE(i < desc->textures.size());
                CHECK(desc->textures[i] == declared);
                bindsBack = bindsBack || declared == WE_VOLUMETRICS_BACK;
                if (declared == WE_VOLUMETRICS_SINGLE) {
                    // A fetched-by-texel depth needs its size, or it reads texel 0.
                    CHECK(hasResolution(mat, i, mainTargetSize(*scene)));
                }
            }
            CHECK(bindsBack);
        }
    }
}
