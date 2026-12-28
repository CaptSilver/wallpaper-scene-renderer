// Parity tests between GS (1 vertex/segment) and non-GS (4-vertex quad/segment)
// rope and sprite-trail particle packers in WPParticleRawGener.

#include <doctest.h>

#include <array>
#include <cstddef>
#include <memory>
#include <vector>

#include <Eigen/Core>

#include "Particle/ParticleSystem.h"
#include "Particle/WPParticleRawGener.h"
#include "Scene/SceneIndexArray.h"
#include "Scene/SceneMesh.h"
#include "Scene/SceneVertexArray.h"
#include "SpecTexs.hpp"

using namespace wallpaper;

namespace
{

std::unique_ptr<SceneMesh> makeSegmentedMesh(std::size_t maxSegments, bool thickFormat, bool gs,
                                             std::string_view renderOption) {
    auto                                                mesh = std::make_unique<SceneMesh>(true);
    std::vector<SceneVertexArray::SceneVertexAttribute> attrs {
        { WE_IN_POSITIONVEC4.data(), VertexType::FLOAT4 },
        { WE_IN_TEXCOORDVEC4.data(), VertexType::FLOAT4 },
        { WE_IN_TEXCOORDVEC4C1.data(), VertexType::FLOAT4 },
    };
    if (gs) {
        const bool includeEnd = (renderOption == WE_PRENDER_ROPE) || thickFormat;
        if (includeEnd) {
            attrs.push_back({ WE_IN_TEXCOORDVEC4C2.data(), VertexType::FLOAT4 });
            attrs.push_back({ WE_IN_TEXCOORDVEC4C3.data(), VertexType::FLOAT4 });
        } else {
            attrs.push_back({ WE_IN_TEXCOORDVEC3C2.data(), VertexType::FLOAT4 });
        }
        attrs.push_back({ WE_IN_COLOR.data(), VertexType::FLOAT4 });
        mesh->AddVertexArray(SceneVertexArray(attrs, maxSegments));
    } else {
        if (thickFormat) {
            attrs.push_back({ WE_IN_TEXCOORDVEC4C2.data(), VertexType::FLOAT4 });
            attrs.push_back({ WE_IN_TEXCOORDVEC4C3.data(), VertexType::FLOAT4 });
            attrs.push_back({ WE_IN_TEXCOORDC4.data(), VertexType::FLOAT4 });
        } else {
            attrs.push_back({ WE_IN_TEXCOORDVEC3C2.data(), VertexType::FLOAT4 });
            attrs.push_back({ WE_IN_TEXCOORDC3.data(), VertexType::FLOAT4 });
        }
        attrs.push_back({ WE_IN_COLOR.data(), VertexType::FLOAT4 });
        mesh->AddVertexArray(SceneVertexArray(attrs, maxSegments * 4));
        mesh->AddIndexArray(SceneIndexArray(maxSegments));
    }
    auto& sv = mesh->GetVertexArray(0);
    sv.SetOption(renderOption, true);
    sv.SetOption(WE_CB_THICK_FORMAT, thickFormat);
    sv.SetOption(WE_CB_GEOMETRY_SHADER, gs);
    return mesh;
}

const float* vertexAt(const SceneVertexArray& sv, std::size_t vertIdx) {
    return sv.Data() + vertIdx * sv.OneSize();
}

void checkVec4Near(const float* a, const float* b) {
    for (int k = 0; k < 4; ++k) CHECK(a[k] == doctest::Approx(b[k]));
}

void checkVec3Near(const float* a, const float* b) {
    for (int k = 0; k < 3; ++k) CHECK(a[k] == doctest::Approx(b[k]));
}

std::size_t quadCount(const SceneMesh& mesh) {
    // 6 uint16 indices per quad = 3 uint32 data units per quad.
    return (mesh.GetIndexArray(0).RenderDataCount() * 2) / 6;
}

std::unique_ptr<ParticleInstance> makeParentWithAlpha(float alpha) {
    auto parent = std::make_unique<ParticleInstance>();
    parent->SetNoLiveParticle(false);
    Particle p;
    p.lifetime = 1.0f;
    p.alpha    = alpha;
    parent->ParticlesVec().push_back(p);
    return parent;
}

} // namespace

TEST_SUITE("WPParticleRawGener GS/non-GS parity") {
    TEST_CASE("rope: non-GS matches GS on 4x-median respawn-outlier skip") {
        auto inst = std::make_unique<ParticleInstance>();
        inst->SetNoLiveParticle(false);
        const std::array<float, 5> xs { 0.0f, 1.0f, 2.0f, 100.0f, 101.0f };
        for (float x : xs) {
            Particle p;
            p.position = Eigen::Vector3f(x, 0.0f, 0.0f);
            p.lifetime = 1.0f;
            p.alpha    = 0.8f;
            p.size     = 16.0f;
            inst->ParticlesVec().push_back(p);
        }
        std::vector<std::unique_ptr<ParticleInstance>> instances;
        instances.push_back(std::move(inst));

        WPParticleRawGener   gen;
        ParticleRawGenSpecOp noop = [](const Particle&, const ParticleRawGenSpec&) {
        };

        auto meshGs    = makeSegmentedMesh(8, true, true, WE_PRENDER_ROPE);
        auto meshThick = makeSegmentedMesh(8, true, false, WE_PRENDER_ROPE);
        auto meshThin  = makeSegmentedMesh(8, false, false, WE_PRENDER_ROPE);

        gen.GenGLData(instances, *meshGs, noop);
        gen.GenGLData(instances, *meshThick, noop);
        gen.GenGLData(instances, *meshThin, noop);

        CHECK(meshGs->GetVertexArray(0).RenderVertexCount() == 3);
        CHECK(quadCount(*meshThick) == 3);
        CHECK(quadCount(*meshThin) == 3);
    }

    TEST_CASE("rope: non-GS matches GS on pre-discharge alpha < 0.05 gate") {
        auto inst = std::make_unique<ParticleInstance>();
        inst->SetNoLiveParticle(false);
        // Segment 0: max(0.01, 0.04) < 0.05 -> skipped; segments 1 & 2 kept.
        const std::array<float, 4> alphas { 0.01f, 0.04f, 0.50f, 0.02f };
        for (std::size_t i = 0; i < alphas.size(); ++i) {
            Particle p;
            p.position = Eigen::Vector3f(static_cast<float>(i) * 2.0f, 0.0f, 0.0f);
            p.lifetime = 1.0f;
            p.alpha    = alphas[i];
            p.size     = 12.0f;
            inst->ParticlesVec().push_back(p);
        }
        std::vector<std::unique_ptr<ParticleInstance>> instances;
        instances.push_back(std::move(inst));

        WPParticleRawGener   gen;
        ParticleRawGenSpecOp noop = [](const Particle&, const ParticleRawGenSpec&) {
        };

        auto meshGs    = makeSegmentedMesh(8, true, true, WE_PRENDER_ROPE);
        auto meshThick = makeSegmentedMesh(8, true, false, WE_PRENDER_ROPE);
        auto meshThin  = makeSegmentedMesh(8, false, false, WE_PRENDER_ROPE);

        gen.GenGLData(instances, *meshGs, noop);
        gen.GenGLData(instances, *meshThick, noop);
        gen.GenGLData(instances, *meshThin, noop);

        CHECK(meshGs->GetVertexArray(0).RenderVertexCount() == 2);
        CHECK(quadCount(*meshThick) == 2);
        CHECK(quadCount(*meshThin) == 2);
    }

    TEST_CASE("rope: non-GS matches GS on /4 widths, control points, endpoints, and ancestor-faded "
              "color") {
        auto parent = makeParentWithAlpha(0.5f);
        auto inst   = std::make_unique<ParticleInstance>();
        inst->SetNoLiveParticle(false);
        inst->GetBoundedData().pos          = Eigen::Vector3f(10.0f, -5.0f, 2.0f);
        inst->GetBoundedData().parent       = parent.get();
        inst->GetBoundedData().particle_idx = 0;

        for (int i = 0; i < 3; ++i) {
            Particle p;
            p.position = Eigen::Vector3f(static_cast<float>(i) * 4.0f, static_cast<float>(i), 0.0f);
            p.rotation = Eigen::Vector3f(0.1f * static_cast<float>(i + 1),
                                         0.2f * static_cast<float>(i + 1),
                                         0.3f * static_cast<float>(i + 1));
            p.size     = 12.0f * static_cast<float>(i + 1); // 12, 24, 36 -> /4 = 3, 6, 9
            p.color    = Eigen::Vector3f(0.2f * static_cast<float>(i + 1), 0.4f, 0.8f);
            p.alpha    = 0.4f + 0.2f * static_cast<float>(i);
            p.lifetime = 1.0f;
            inst->ParticlesVec().push_back(p);
        }
        std::vector<std::unique_ptr<ParticleInstance>> instances;
        instances.push_back(std::move(inst));

        WPParticleRawGener   gen;
        ParticleRawGenSpecOp noop = [](const Particle&, const ParticleRawGenSpec&) {
        };

        auto meshGs    = makeSegmentedMesh(8, true, true, WE_PRENDER_ROPE);
        auto meshThick = makeSegmentedMesh(8, true, false, WE_PRENDER_ROPE);
        auto meshThin  = makeSegmentedMesh(8, false, false, WE_PRENDER_ROPE);

        gen.GenGLData(instances, *meshGs, noop);
        gen.GenGLData(instances, *meshThick, noop);
        gen.GenGLData(instances, *meshThin, noop);

        const auto& svGs    = meshGs->GetVertexArray(0);
        const auto& svThick = meshThick->GetVertexArray(0);
        const auto& svThin  = meshThin->GetVertexArray(0);
        REQUIRE(svGs.RenderVertexCount() == 2);
        REQUIRE(quadCount(*meshThick) == 2);
        REQUIRE(quadCount(*meshThin) == 2);

        // Verify explicit /4 width convention on both GS and non-GS.
        CHECK(vertexAt(svGs, 0)[3] == doctest::Approx(3.0f));
        CHECK(vertexAt(svGs, 0)[15] == doctest::Approx(6.0f));
        CHECK(vertexAt(svGs, 1)[3] == doctest::Approx(6.0f));
        CHECK(vertexAt(svGs, 1)[15] == doctest::Approx(9.0f));

        for (std::size_t seg = 0; seg < 2; ++seg) {
            const float* gs = vertexAt(svGs, seg);
            for (std::size_t v = 0; v < 4; ++v) {
                const float* qThick = vertexAt(svThick, seg * 4 + v);
                // Thick non-GS: PosVec4(0), TexVec4(4), C1(8), C2(12), C3(16), C4(20), Color(24)
                checkVec4Near(qThick + 0, gs + 0);   // sp_pos + size_start (/4)
                checkVec4Near(qThick + 4, gs + 4);   // ep_pos + trail_length
                checkVec4Near(qThick + 8, gs + 8);   // scp + trail_position
                checkVec4Near(qThick + 12, gs + 12); // ecp + size_end (/4)
                checkVec4Near(qThick + 16, gs + 16); // color_end
                checkVec4Near(qThick + 24, gs + 20); // color_start

                const float* qThin = vertexAt(svThin, seg * 4 + v);
                // Thin non-GS: PosVec4(0), TexVec4(4), C1(8), Vec3C2(12), C3(16), Color(20)
                checkVec4Near(qThin + 0, gs + 0);   // sp_pos + size_start (/4)
                checkVec4Near(qThin + 4, gs + 4);   // ep_pos + trail_length
                checkVec4Near(qThin + 8, gs + 8);   // scp + trail_position
                checkVec3Near(qThin + 12, gs + 12); // ecp
                checkVec4Near(qThin + 20, gs + 20); // color_start
            }
        }
    }

    TEST_CASE("spritetrail: non-GS matches GS on linear alpha fade along the trail") {
        auto parent = makeParentWithAlpha(0.5f);
        auto inst   = std::make_unique<ParticleInstance>();
        inst->SetNoLiveParticle(false);
        inst->GetBoundedData().pos          = Eigen::Vector3f(3.0f, 4.0f, -1.0f);
        inst->GetBoundedData().parent       = parent.get();
        inst->GetBoundedData().particle_idx = 0;

        Particle p;
        p.position = Eigen::Vector3f(0.0f, 0.0f, 0.0f);
        p.rotation = Eigen::Vector3f(0.0f, 0.0f, 0.4f);
        p.lifetime = 1.0f;
        p.alpha    = 0.8f;
        p.size     = 20.0f;
        inst->ParticlesVec().push_back(p);

        ParticleTrailHistory hist;
        hist.Init(4);
        // Push oldest first so At(0) is newest and At(3) is oldest.
        for (int i = 0; i < 4; ++i) {
            ParticleTrailPoint pt;
            pt.position  = Eigen::Vector3f(static_cast<float>(i) * 5.0f, 1.0f, 0.0f);
            pt.size      = 10.0f + 4.0f * static_cast<float>(i);
            pt.color     = Eigen::Vector3f(0.2f * static_cast<float>(i + 1), 0.5f, 0.9f);
            pt.alpha     = 0.12f; // intentionally dim; live_alpha (0.8) must govern, not tp.alpha
            pt.timestamp = static_cast<float>(i) * 0.1f;
            hist.Push(pt);
        }
        inst->TrailHistories().push_back(std::move(hist));

        std::vector<std::unique_ptr<ParticleInstance>> instances;
        instances.push_back(std::move(inst));

        WPParticleRawGener   gen;
        ParticleRawGenSpecOp noop = [](const Particle&, const ParticleRawGenSpec&) {
        };

        auto meshGsThick   = makeSegmentedMesh(8, true, true, WE_PRENDER_SPRITETRAIL);
        auto meshQuadThick = makeSegmentedMesh(8, true, false, WE_PRENDER_SPRITETRAIL);
        auto meshGsThin    = makeSegmentedMesh(8, false, true, WE_PRENDER_SPRITETRAIL);
        auto meshQuadThin  = makeSegmentedMesh(8, false, false, WE_PRENDER_SPRITETRAIL);

        gen.GenGLData(instances, *meshGsThick, noop);
        gen.GenGLData(instances, *meshQuadThick, noop);
        gen.GenGLData(instances, *meshGsThin, noop);
        gen.GenGLData(instances, *meshQuadThin, noop);

        const auto& svGsThick   = meshGsThick->GetVertexArray(0);
        const auto& svQuadThick = meshQuadThick->GetVertexArray(0);
        const auto& svGsThin    = meshGsThin->GetVertexArray(0);
        const auto& svQuadThin  = meshQuadThin->GetVertexArray(0);

        REQUIRE(svGsThick.RenderVertexCount() == 3);
        REQUIRE(quadCount(*meshQuadThick) == 3);
        REQUIRE(svGsThin.RenderVertexCount() == 3);
        REQUIRE(quadCount(*meshQuadThin) == 3);

        // live_alpha * anc_alpha = 0.8 * 0.5 = 0.4; fades along 3 segments:
        // seg 0: (1.0, 2/3), seg 1: (2/3, 1/3), seg 2: (1/3, 0.0).
        const float expectedStartA[3] = { 0.4f * 1.0f, 0.4f * (2.0f / 3.0f), 0.4f * (1.0f / 3.0f) };
        const float expectedEndA[3]   = { 0.4f * (2.0f / 3.0f), 0.4f * (1.0f / 3.0f), 0.0f };

        for (std::size_t seg = 0; seg < 3; ++seg) {
            const float* gsT = vertexAt(svGsThick, seg);
            const float* gsN = vertexAt(svGsThin, seg);
            CHECK(gsT[23] == doctest::Approx(expectedStartA[seg]));
            CHECK(gsT[19] == doctest::Approx(expectedEndA[seg]));
            CHECK(gsN[19] == doctest::Approx(expectedStartA[seg]));

            for (std::size_t v = 0; v < 4; ++v) {
                const float* qT = vertexAt(svQuadThick, seg * 4 + v);
                checkVec4Near(qT + 0, gsT + 0);   // sp_pos + size_start (/2)
                checkVec4Near(qT + 4, gsT + 4);   // ep_pos + trail_length
                checkVec4Near(qT + 8, gsT + 8);   // scp + trail_position
                checkVec4Near(qT + 12, gsT + 12); // ecp + size_end (/2)
                checkVec4Near(qT + 16, gsT + 16); // color_end (with fade_old)
                checkVec4Near(qT + 24, gsT + 20); // color_start (with fade_new)

                const float* qN = vertexAt(svQuadThin, seg * 4 + v);
                checkVec4Near(qN + 0, gsN + 0);
                checkVec4Near(qN + 4, gsN + 4);
                checkVec4Near(qN + 8, gsN + 8);
                checkVec3Near(qN + 12, gsN + 12);
                checkVec4Near(qN + 20, gsN + 16); // color_start (with fade_new)
            }
        }
    }
}
