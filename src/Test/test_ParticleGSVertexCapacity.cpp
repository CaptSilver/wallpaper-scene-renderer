// Regression tests for GS particle vertex capacity bounds and particle child
// maxcount validation.
//
// All three GS particle packers (sprite, rope, spritetrail) write 1 vertex per
// primitive via SceneVertexArray::SetVertexs and publish the count through
// SetRenderVertexCount.  When a vertex array fills up, SetVertexs refuses the
// write; the packers must stop counting so RenderVertexCount never exceeds
// vertex capacity.  At parse time, ParticleChild::FromJson and ParseParticleObj
// must reject maxcount < 1 so a child entry cannot produce a zero-capacity or
// wrapped-capacity mesh.

#include <doctest.h>

#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "Audio/SoundManager.h"
#include "Fs/VFS.h"
#include "Particle/ParticleSystem.h"
#include "Particle/WPParticleRawGener.h"
#include "Scene/Scene.h"
#include "Scene/SceneMesh.h"
#include "Scene/SceneVertexArray.h"
#include "SceneParseFixtures.hpp"
#include "SpecTexs.hpp"
#include "Utils/Logging.h"
#include "WPSceneParser.hpp"
#include "WPShaderParser.hpp"
#include "WPUserProperties.hpp"
#include "wpscene/WPParticleObject.h"

using namespace wallpaper;
using namespace wek::test;

namespace
{

std::vector<std::string> g_capturedErrors;

void captureErrorSink(int level, const char* msg) {
    if (level == LOGLEVEL_ERROR) g_capturedErrors.emplace_back(msg);
}

struct ErrorSinkGuard {
    ErrorSinkGuard() {
        g_capturedErrors.clear();
        wallpaper_log_test::setSink(&captureErrorSink);
    }
    ~ErrorSinkGuard() { wallpaper_log_test::setSink(nullptr); }
};

std::unique_ptr<SceneMesh> makeSpriteGSMesh(std::size_t capacityVerts, bool thickFormat = false) {
    auto                                                mesh = std::make_unique<SceneMesh>(true);
    std::vector<SceneVertexArray::SceneVertexAttribute> attrs {
        { WE_IN_POSITION.data(), VertexType::FLOAT3 },
        { WE_IN_TEXCOORDVEC4.data(), VertexType::FLOAT4 },
        { WE_IN_COLOR.data(), VertexType::FLOAT4 },
    };
    if (thickFormat) attrs.push_back({ WE_IN_TEXCOORDVEC4C1.data(), VertexType::FLOAT4 });
    mesh->AddVertexArray(SceneVertexArray(attrs, capacityVerts));
    mesh->GetVertexArray(0).SetOption(WE_CB_THICK_FORMAT, thickFormat);
    mesh->GetVertexArray(0).SetOption(WE_CB_GEOMETRY_SHADER, true);
    return mesh;
}

std::unique_ptr<SceneMesh> makeRopeGSMesh(std::size_t capacityVerts) {
    auto                                                mesh = std::make_unique<SceneMesh>(true);
    std::vector<SceneVertexArray::SceneVertexAttribute> attrs {
        { WE_IN_POSITIONVEC4.data(), VertexType::FLOAT4 },
        { WE_IN_TEXCOORDVEC4.data(), VertexType::FLOAT4 },
        { WE_IN_TEXCOORDVEC4C1.data(), VertexType::FLOAT4 },
        { WE_IN_TEXCOORDVEC4C2.data(), VertexType::FLOAT4 },
        { WE_IN_TEXCOORDVEC4C3.data(), VertexType::FLOAT4 },
        { WE_IN_COLOR.data(), VertexType::FLOAT4 },
    };
    mesh->AddVertexArray(SceneVertexArray(attrs, capacityVerts));
    mesh->GetVertexArray(0).SetOption(WE_PRENDER_ROPE, true);
    mesh->GetVertexArray(0).SetOption(WE_CB_THICK_FORMAT, false);
    mesh->GetVertexArray(0).SetOption(WE_CB_GEOMETRY_SHADER, true);
    return mesh;
}

std::unique_ptr<SceneMesh> makeSpriteTrailGSMesh(std::size_t capacityVerts,
                                                 bool        thickFormat = false) {
    auto                                                mesh = std::make_unique<SceneMesh>(true);
    std::vector<SceneVertexArray::SceneVertexAttribute> attrs {
        { WE_IN_POSITIONVEC4.data(), VertexType::FLOAT4 },
        { WE_IN_TEXCOORDVEC4.data(), VertexType::FLOAT4 },
        { WE_IN_TEXCOORDVEC4C1.data(), VertexType::FLOAT4 },
    };
    if (thickFormat) {
        attrs.push_back({ WE_IN_TEXCOORDVEC4C2.data(), VertexType::FLOAT4 });
        attrs.push_back({ WE_IN_TEXCOORDVEC4C3.data(), VertexType::FLOAT4 });
    } else {
        attrs.push_back({ WE_IN_TEXCOORDVEC3C2.data(), VertexType::FLOAT4 });
    }
    attrs.push_back({ WE_IN_COLOR.data(), VertexType::FLOAT4 });
    mesh->AddVertexArray(SceneVertexArray(attrs, capacityVerts));
    mesh->GetVertexArray(0).SetOption(WE_PRENDER_SPRITETRAIL, true);
    mesh->GetVertexArray(0).SetOption(WE_CB_THICK_FORMAT, thickFormat);
    mesh->GetVertexArray(0).SetOption(WE_CB_GEOMETRY_SHADER, true);
    return mesh;
}

std::vector<std::unique_ptr<ParticleInstance>> makeLiveParticles(std::size_t count) {
    auto inst = std::make_unique<ParticleInstance>();
    inst->SetNoLiveParticle(false);
    auto& vec = inst->ParticlesVec();
    for (std::size_t i = 0; i < count; ++i) {
        Particle p;
        p.position = Eigen::Vector3f(static_cast<float>(i) * 10.0f, 0.0f, 0.0f);
        p.lifetime = 1.0f;
        p.alpha    = 1.0f;
        p.size     = 20.0f;
        vec.push_back(p);
    }
    std::vector<std::unique_ptr<ParticleInstance>> list;
    list.push_back(std::move(inst));
    return list;
}

std::vector<std::unique_ptr<ParticleInstance>> makeTrailParticles(std::size_t trailPoints) {
    auto inst = std::make_unique<ParticleInstance>();
    inst->SetNoLiveParticle(false);
    Particle p;
    p.position = Eigen::Vector3f(0.0f, 0.0f, 0.0f);
    p.lifetime = 1.0f;
    p.alpha    = 1.0f;
    p.size     = 20.0f;
    inst->ParticlesVec().push_back(p);

    ParticleTrailHistory hist;
    hist.Init(static_cast<u32>(trailPoints));
    for (std::size_t i = 0; i < trailPoints; ++i) {
        ParticleTrailPoint pt;
        pt.position  = Eigen::Vector3f(static_cast<float>(i) * 5.0f, 0.0f, 0.0f);
        pt.size      = 20.0f;
        pt.alpha     = 1.0f;
        pt.timestamp = static_cast<float>(i) * 0.1f;
        hist.Push(pt);
    }
    inst->TrailHistories().push_back(std::move(hist));

    std::vector<std::unique_ptr<ParticleInstance>> list;
    list.push_back(std::move(inst));
    return list;
}

std::unique_ptr<fs::VFS>
makeParticleVfs(const std::vector<std::pair<std::string, std::string>>& files) {
    auto vfs   = std::make_unique<fs::VFS>();
    auto memfs = std::make_unique<MemFs>();
    for (const auto& [path, body] : files) memfs->add(path, body);
    REQUIRE(vfs->Mount("/assets", std::move(memfs)));
    return vfs;
}

constexpr const char* kMinimalChildParticle = R"({
    "emitter": [{}],
    "renderer": [{"name": "sprite"}],
    "maxcount": 10,
    "material": "materials/_plain.json"
})";

} // namespace

TEST_SUITE("Particle GS vertex capacity") {
    TEST_CASE("sprite GS GenGLData stops at capacity and never over-reports RenderVertexCount") {
        WPParticleRawGener   gen;
        ParticleRawGenSpecOp noop = [](const Particle&, const ParticleRawGenSpec&) {
        };
        auto instances = makeLiveParticles(5);

        SUBCASE("zero capacity publishes 0 vertices") {
            auto mesh = makeSpriteGSMesh(0);
            gen.GenGLData(instances, *mesh, noop);
            const auto& sv = mesh->GetVertexArray(0);
            CHECK(sv.RenderVertexCount() == 0);
            CHECK(sv.RenderVertexCount() * sv.OneSize() <= sv.CapacitySize());
        }

        SUBCASE("capacity smaller than live count clamps to capacity") {
            auto mesh = makeSpriteGSMesh(3);
            gen.GenGLData(instances, *mesh, noop);
            const auto& sv = mesh->GetVertexArray(0);
            CHECK(sv.RenderVertexCount() == 3);
            CHECK(sv.VertexCount() == 3);
            CHECK(sv.RenderVertexCount() * sv.OneSize() <= sv.CapacitySize());
        }
    }

    TEST_CASE("rope GS GenGLData stops at capacity and never over-reports RenderVertexCount") {
        WPParticleRawGener   gen;
        ParticleRawGenSpecOp noop = [](const Particle&, const ParticleRawGenSpec&) {
        };
        auto instances = makeLiveParticles(5); // 4 segments

        SUBCASE("zero capacity publishes 0 vertices") {
            auto mesh = makeRopeGSMesh(0);
            gen.GenGLData(instances, *mesh, noop);
            const auto& sv = mesh->GetVertexArray(0);
            CHECK(sv.RenderVertexCount() == 0);
            CHECK(sv.RenderVertexCount() * sv.OneSize() <= sv.CapacitySize());
        }

        SUBCASE("capacity smaller than segment count clamps to capacity") {
            auto mesh = makeRopeGSMesh(2);
            gen.GenGLData(instances, *mesh, noop);
            const auto& sv = mesh->GetVertexArray(0);
            CHECK(sv.RenderVertexCount() == 2);
            CHECK(sv.VertexCount() == 2);
            CHECK(sv.RenderVertexCount() * sv.OneSize() <= sv.CapacitySize());
        }
    }

    TEST_CASE(
        "spritetrail GS GenGLData stops at capacity and never over-reports RenderVertexCount") {
        WPParticleRawGener   gen;
        ParticleRawGenSpecOp noop = [](const Particle&, const ParticleRawGenSpec&) {
        };
        auto instances = makeTrailParticles(5); // 4 segments

        SUBCASE("zero capacity publishes 0 vertices") {
            auto mesh = makeSpriteTrailGSMesh(0);
            gen.GenGLData(instances, *mesh, noop);
            const auto& sv = mesh->GetVertexArray(0);
            CHECK(sv.RenderVertexCount() == 0);
            CHECK(sv.RenderVertexCount() * sv.OneSize() <= sv.CapacitySize());
        }

        SUBCASE("capacity smaller than segment count clamps to capacity") {
            auto mesh = makeSpriteTrailGSMesh(2);
            gen.GenGLData(instances, *mesh, noop);
            const auto& sv = mesh->GetVertexArray(0);
            CHECK(sv.RenderVertexCount() == 2);
            CHECK(sv.VertexCount() == 2);
            CHECK(sv.RenderVertexCount() * sv.OneSize() <= sv.CapacitySize());
        }
    }

    TEST_CASE("GS vertex capacity overflow reports an error in the log") {
        ErrorSinkGuard       guard;
        WPParticleRawGener   gen;
        ParticleRawGenSpecOp noop = [](const Particle&, const ParticleRawGenSpec&) {
        };
        auto instances = makeLiveParticles(5);

        for (int i = 0; i < 700 && g_capturedErrors.empty(); ++i) {
            auto mesh = makeSpriteGSMesh(2);
            gen.GenGLData(instances, *mesh, noop);
        }
        REQUIRE_FALSE(g_capturedErrors.empty());
        CHECK(g_capturedErrors[0].find("GenParticleDataGS") != std::string::npos);
    }
}

TEST_SUITE("Particle child maxcount validation") {
    TEST_CASE("ParticleChild::FromJson rejects maxcount 0 and negative values") {
        auto vfs = makeParticleVfs({
            { "/particle/child.json", kMinimalChildParticle },
            { "/materials/_plain.json", kPlainMaterialJson },
        });

        SUBCASE("maxcount 0 is rejected and logged") {
            ErrorSinkGuard         guard;
            wpscene::ParticleChild child;
            auto                   j = nlohmann::json::parse(
                R"({"name": "particle/child.json", "type": "static", "maxcount": 0})");
            CHECK_FALSE(child.FromJson(j, *vfs));
            CHECK_FALSE(g_capturedErrors.empty());
        }

        SUBCASE("negative maxcount is rejected and logged") {
            ErrorSinkGuard         guard;
            wpscene::ParticleChild child;
            auto                   j = nlohmann::json::parse(
                R"({"name": "particle/child.json", "type": "static", "maxcount": -1})");
            CHECK_FALSE(child.FromJson(j, *vfs));
            CHECK_FALSE(g_capturedErrors.empty());
        }

        SUBCASE("maxcount 1 succeeds") {
            wpscene::ParticleChild child;
            auto                   j = nlohmann::json::parse(
                R"({"name": "particle/child.json", "type": "static", "maxcount": 1})");
            REQUIRE(child.FromJson(j, *vfs));
            CHECK(child.maxcount == 1);
        }
    }

    TEST_CASE("Particle::FromJson drops children with maxcount <= 0 while keeping valid siblings") {
        auto vfs = makeParticleVfs({
            { "/particle/child.json", kMinimalChildParticle },
            { "/materials/_plain.json", kPlainMaterialJson },
        });

        auto j = nlohmann::json::parse(R"({
            "emitter": [{}],
            "renderer": [{"name": "sprite"}],
            "maxcount": 10,
            "material": "materials/_plain.json",
            "children": [
                {"name": "particle/child.json", "type": "static", "maxcount": 0},
                {"name": "particle/child.json", "type": "static", "maxcount": -5},
                {"name": "particle/child.json", "type": "static", "maxcount": 4}
            ]
        })");

        wpscene::Particle p;
        REQUIRE(p.FromJson(j, *vfs));
        REQUIRE(p.children.size() == 1);
        CHECK(p.children[0].maxcount == 4);
    }

    TEST_CASE("WPSceneParser skips particle children with maxcount <= 0") {
        ensureGlslangInit();

        auto vfs = makeParticleVfs({
            { "/shaders/_t.vert", kTrivialVert },
            { "/shaders/_t.frag", kTrivialFrag },
            { "/materials/_plain.json", kPlainMaterialJson },
            { "/particle/child.json", kMinimalChildParticle },
            { "/particle/parent.json", R"({
                "emitter": [{}],
                "renderer": [{"name": "sprite"}],
                "maxcount": 8,
                "material": "materials/_plain.json",
                "children": [
                    {"name": "particle/child.json", "type": "static", "maxcount": 0},
                    {"name": "particle/child.json", "type": "static", "maxcount": -1}
                ]
            })" },
        });

        const char* sceneJson = R"JSON(
{
  "camera": { "center": "0 0 0", "eye": "0 0 1", "up": "0 1 0" },
  "general": {
    "clearcolor": "0 0 0",
    "orthogonalprojection": { "width": 1280, "height": 720 },
    "zoom": 1.0
  },
  "objects": [
    {
      "id": 10,
      "name": "p_parent",
      "particle": "particle/parent.json",
      "origin": "0 0 0",
      "scale": "1 1 1",
      "angles": "0 0 0",
      "visible": true
    }
  ]
}
)JSON";

        audio::SoundManager sm;
        WPUserProperties    props {};
        WPSceneParser       parser;
        auto scene = parser.Parse("child_maxcount_guard", sceneJson, *vfs, sm, props);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->paritileSys != nullptr);
        REQUIRE(scene->paritileSys->subsystems.size() == 1);
        CHECK(scene->paritileSys->subsystems[0]->Children().empty());
    }
}
