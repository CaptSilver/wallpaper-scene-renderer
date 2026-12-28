#include <doctest.h>

#include "WPShaderValueUpdater.hpp"
#include "Scene/Scene.h"
#include "Scene/SceneCamera.h"
#include "Scene/SceneLight.hpp"
#include "Scene/SceneMaterial.h"
#include "Scene/SceneMesh.h"
#include "Scene/SceneNode.h"
#include "Scene/SceneRenderTarget.h"
#include "Scene/SceneShader.h"
#include "SpecTexs.hpp"
#include "Audio/AudioAnalyzer.h"
#include "Utils/Eigen.h"

#include <array>
#include <cmath>
#include <cstring>
#include <ctime>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

using namespace wallpaper;

namespace
{
// Replay the WPShaderValueUpdater interface contract: each updateOp() call
// arrives with a uniform name + ShaderValue.  We snapshot enough of the
// value into POD form so assertions can run after the writer returns
// without keeping any reference alive into the writer's stack-temporary
// std::array temporaries.
struct UniformWrite {
    std::string        name;
    std::vector<float> values;
};

struct UniformCapture {
    std::vector<UniformWrite> writes;

    UpdateUniformOp op() {
        return [this](std::string_view name, const ShaderValue& v) {
            UniformWrite w;
            w.name = std::string(name);
            w.values.assign(v.data(), v.data() + v.size());
            writes.push_back(std::move(w));
        };
    }

    const UniformWrite* find(std::string_view name) const {
        for (const auto& w : writes) {
            if (w.name == name) return &w;
        }
        return nullptr;
    }
};

// Build an ExistsUniformOp from a fixed allow-list of uniform names.  Used
// in InitUniforms so the WPUniformInfo flags reflect exactly the uniforms
// the test cares about.
ExistsUniformOp makeExistsOp(std::initializer_list<std::string_view> names) {
    std::unordered_set<std::string> set;
    for (auto n : names) set.emplace(n);
    return [set = std::move(set)](std::string_view n) {
        return set.find(std::string(n)) != set.end();
    };
}

// Minimal node-with-mesh-and-material fixture.  WPShaderValueUpdater bails
// out of UpdateUniforms() early when Mesh() or Material() is null, so a
// usable test node MUST have both.  The mesh/material's shader contents are
// irrelevant to uniform dispatch — only the ExistsUniformOp from
// InitUniforms drives which branches the writer runs.
struct NodeFixture {
    std::shared_ptr<SceneNode> node;
    std::shared_ptr<SceneMesh> mesh;

    static NodeFixture make(const Eigen::Vector3f& translate = Eigen::Vector3f::Zero()) {
        NodeFixture f;
        f.node = std::make_shared<SceneNode>(
            translate, Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        f.mesh = std::make_shared<SceneMesh>();
        SceneMaterial mat;
        mat.name = "test_mat";
        f.mesh->AddMaterial(std::move(mat));
        f.node->AddMesh(f.mesh);
        return f;
    }
};

// Install a no-op ortho camera so the matrix-recompute branch in
// UpdateUniforms() can run.  Camera is owned by `scene.cameras` so the
// raw pointer assigned to `activeCamera` stays alive.
SceneCamera* installActiveCamera(Scene& scene, double w = 1920.0, double h = 1080.0) {
    auto cam = std::make_shared<SceneCamera>((i32)w, (i32)h, 0.01f, 1000.0f);
    cam->SetDirectLookAt(
        Eigen::Vector3d(0, 0, 1), Eigen::Vector3d(0, 0, 0), Eigen::Vector3d(0, 1, 0));
    scene.cameras["__test__"] = cam;
    scene.activeCamera        = cam.get();
    return cam.get();
}
// Build a time_t representing HH:MM:SS in the current local timezone so
// localtime_r() recovers the exact same hour/minute/second regardless of
// machine TZ.  Mid-June avoids DST transition ambiguities.
std::time_t makeLocalTime(int hour, int min, int sec) {
    std::tm tm {};
    tm.tm_year  = 2026 - 1900;
    tm.tm_mon   = 5;
    tm.tm_mday  = 15;
    tm.tm_hour  = hour;
    tm.tm_min   = min;
    tm.tm_sec   = sec;
    tm.tm_isdst = -1;
    return std::mktime(&tm);
}
} // namespace

// =============================================================================
//   g_Time / g_DayTime / g_PointerPosition / g_TexelSize{Half} / g_Screen
//   — scalar + vec2/3 dispatch from updater-owned state into the writer.
// =============================================================================
TEST_SUITE("WPShaderValueUpdater::Uniforms::time_and_screen") {
    TEST_CASE("g_Time uploads Scene::elapsingTime as scalar float") {
        Scene scene;
        installActiveCamera(scene);
        scene.elapsingTime = 7.5;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_TIME }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_TIME);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 1);
        CHECK(w->values[0] == doctest::Approx(7.5f));
    }

    TEST_CASE("g_Time stays sub-frame precise and bounded after many hours of runtime") {
        // The scene clock is an unbounded double; g_Time is its float32 narrowing.
        // Left unwrapped, after hours the float32 ULP exceeds a 60fps frame, so two
        // consecutive frames collapse to the same g_Time and time-driven UV shaders
        // (waterwaves/scroll) quantize -> visible banding. The clock must be wrapped
        // to a bounded period before the cast so g_Time resolution never degrades.
        constexpr float kWrapPeriod = 3600.0f; // must match kSceneTimeWrapPeriodSec

        Scene scene;
        installActiveCamera(scene);
        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_TIME }));

        auto uploadGTime = [&](double elapsing) {
            scene.elapsingTime = elapsing;
            UniformCapture cap;
            sprite_map_t   sprites;
            updater.UpdateUniforms(f.node.get(), sprites, cap.op());
            const auto* w = cap.find(G_TIME);
            REQUIRE(w != nullptr);
            REQUIRE(w->values.size() == 1);
            return w->values[0];
        };

        const double dt = 1.0 / 60.0;
        // 1h, ~13.9h, ~25h, ~58h, ~1389h — far enough out that the raw float32
        // cast loses sub-frame resolution.
        for (double base : { 3661.0, 50000.0, 90061.0, 211111.0, 5.0e6 }) {
            const float a = uploadGTime(base);
            const float b = uploadGTime(base + dt);
            // Consecutive 60fps frames remain distinguishable (raw cast fails here).
            CHECK(a != b);
            // Upload stays within the wrap period -> float32 ULP bounded forever.
            CHECK(a >= 0.0f);
            CHECK(a < kWrapPeriod);
        }

        // Periodicity: the shader sees the same phase one period later, so wrapping
        // introduces no drift in what a time-driven shader observes.
        CHECK(uploadGTime(kWrapPeriod + 1.25) == doctest::Approx(uploadGTime(1.25)));
        CHECK(uploadGTime(2.0 * kWrapPeriod + 1.25) == doctest::Approx(uploadGTime(1.25)));
    }

    TEST_CASE("g_TextureReductionScale is uploaded as 1") {
        // blend.vert divides g_BlendOffset by this (TRANSFORMUV) and skew.vert
        // multiplies the texture size by it (vertex mode).  Left unwritten it
        // reads 0: the transformed blend UV becomes NaN and samples one
        // arbitrary texel instead of the blend texture (Ender Gengar
        // 3249016730's eyes came out flat clear-color grey).  Textures are
        // never loaded reduced, so the factor is always 1.
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ "g_TextureReductionScale" }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find("g_TextureReductionScale");
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 1);
        CHECK(w->values[0] == doctest::Approx(1.0f));
    }

    TEST_CASE("g_TextureReductionScale is not written when the shader lacks it") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_TIME }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        CHECK(cap.find("g_TextureReductionScale") == nullptr);
    }

    TEST_CASE("g_DayTime uploads local time-of-day fraction from FrameBegin") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        std::time_t          fake_now = makeLocalTime(12, 0, 0);
        WPShaderValueUpdater updater(&scene);
        updater.SetWallClock([&]() {
            return fake_now;
        });
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_DAYTIME }));

        auto sampleDayTime = [&]() {
            updater.FrameBegin();
            UniformCapture cap;
            sprite_map_t   sprites;
            updater.UpdateUniforms(f.node.get(), sprites, cap.op());
            const auto* w = cap.find(G_DAYTIME);
            REQUIRE(w != nullptr);
            REQUIRE(w->values.size() == 1);
            return w->values[0];
        };

        CHECK(sampleDayTime() == doctest::Approx(0.5f));

        fake_now = makeLocalTime(0, 0, 0);
        CHECK(sampleDayTime() == doctest::Approx(0.0f));

        fake_now = makeLocalTime(6, 0, 0);
        CHECK(sampleDayTime() == doctest::Approx(0.25f));

        fake_now = makeLocalTime(18, 30, 45);
        CHECK(sampleDayTime() == doctest::Approx((18 * 3600 + 30 * 60 + 45) / 86400.0f));

        fake_now = makeLocalTime(23, 59, 59);
        CHECK(sampleDayTime() == doctest::Approx(86399.0f / 86400.0f));

        // Unrepresentable timestamp (localtime_r returns nullptr) falls back to 0.
        CHECK(localDayTimeFraction(std::numeric_limits<std::time_t>::max()) ==
              doctest::Approx(0.0));
    }

    TEST_CASE("g_DayTime reads system local clock in [0, 1) when no clock is injected") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_DAYTIME }));

        const std::time_t before =
            std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
        updater.FrameBegin();

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_DAYTIME);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 1);
        CHECK(w->values[0] >= 0.0f);
        CHECK(w->values[0] < 1.0f);

        std::tm local_tm {};
        REQUIRE(localtime_r(&before, &local_tm) != nullptr);
        const float expected =
            static_cast<float>((local_tm.tm_hour * 60 + local_tm.tm_min) * 60 + local_tm.tm_sec) /
            86400.0f;
        // Handle wrap across midnight cleanly while still proving FrameBegin
        // tracks the real local clock rather than staying pinned at 0.
        float diff = std::fabs(w->values[0] - expected);
        if (diff > 0.5f) diff = 1.0f - diff;
        CHECK(diff < (5.0f / 86400.0f));
    }

    TEST_CASE("g_EffectTextureProjectionMatrix uniforms are not rewritten per frame") {
        // Effect passes receive constant Identity matrices from the parser;
        // WPShaderValueUpdater does not emit per-frame uploads for them.
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_ETVP, G_ETVPI }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        CHECK(cap.find(G_ETVP) == nullptr);
        CHECK(cap.find(G_ETVPI) == nullptr);
    }

    TEST_CASE("g_PointerPosition forwards interpolated mouse position") {
        // FrameBegin() interpolates m_mousePos toward m_mousePosInput by
        // (frameTime / parallax.delay).  With frameTime == delay the
        // interpolation completes in one frame so the captured value
        // matches the input cleanly.
        Scene scene;
        installActiveCamera(scene);
        scene.frameTime = 0.5;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_POINTERPOSITION }));
        updater.MouseInput(0.25, 0.75); // populate m_mousePosInput
        updater.FrameBegin();           // lerp m_mousePos toward input

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_POINTERPOSITION);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 2);
        // Default parallax.delay==0.5; frameTime==delay so lerp t==1.0 and the
        // value lands exactly at the input.
        CHECK(w->values[0] == doctest::Approx(0.25f));
        CHECK(w->values[1] == doctest::Approx(0.75f));
    }

    TEST_CASE("g_TexelSize follows the screen size SetScreenSize was given") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        // SetScreenSize is the only call that ever feeds g_TexelSize — it is
        // also what feeds g_Screen, from the same render-extent source
        // (VulkanRender::Impl::setRenderTargetSize), so every pass sees one
        // texel of the actual output regardless of any render target of its
        // own.
        updater.SetScreenSize(3840, 2160);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_TEXELSIZE, G_TEXELSIZEHALF }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_TEXELSIZE);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 2);
        CHECK(w->values[0] == doctest::Approx(1.0f / 3840.0f));
        CHECK(w->values[1] == doctest::Approx(1.0f / 2160.0f));

        const auto* h = cap.find(G_TEXELSIZEHALF);
        REQUIRE(h != nullptr);
        REQUIRE(h->values.size() == 2);
        CHECK(h->values[0] == doctest::Approx(0.5f / 3840.0f));
        CHECK(h->values[1] == doctest::Approx(0.5f / 2160.0f));
    }

    TEST_CASE("g_TexelSize at 1920x1080 matches the built-in 1920x1080 default") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.SetScreenSize(1920, 1080);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_TEXELSIZE, G_TEXELSIZEHALF }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_TEXELSIZE);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 2);
        CHECK(w->values[0] == doctest::Approx(1.0f / 1920.0f));
        CHECK(w->values[1] == doctest::Approx(1.0f / 1080.0f));

        const auto* h = cap.find(G_TEXELSIZEHALF);
        REQUIRE(h != nullptr);
        REQUIRE(h->values.size() == 2);
        CHECK(h->values[0] == doctest::Approx(0.5f / 1920.0f));
        CHECK(h->values[1] == doctest::Approx(0.5f / 1080.0f));
    }

    TEST_CASE("a degenerate render extent leaves g_TexelSize and g_Screen alone") {
        // A 0-wide or 0-high extent would divide by zero and upload +inf (or
        // 0/0 = NaN for g_Screen's aspect) to every shader that reads them.
        // Nothing downstream filters that: VulkanRender only logs a too-small
        // swapchain and carries on, and the uniform upload path writes whatever
        // it is handed.  Rejecting the whole write keeps the last good extent.
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);

        float expect_w = 1920.0f, expect_h = 1080.0f;
        SUBCASE("after a valid extent, the valid one survives") {
            updater.SetScreenSize(3840, 2160);
            expect_w = 3840.0f;
            expect_h = 2160.0f;
        }
        SUBCASE("on a fresh updater, the built-in default survives") {}

        updater.SetScreenSize(0, 0);
        updater.InitUniforms(f.node.get(),
                             makeExistsOp({ G_TEXELSIZE, G_TEXELSIZEHALF, G_SCREEN }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_TEXELSIZE);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 2);
        CHECK(std::isfinite(w->values[0]));
        CHECK(std::isfinite(w->values[1]));
        CHECK(w->values[0] == doctest::Approx(1.0f / expect_w));
        CHECK(w->values[1] == doctest::Approx(1.0f / expect_h));

        const auto* h = cap.find(G_TEXELSIZEHALF);
        REQUIRE(h != nullptr);
        REQUIRE(h->values.size() == 2);
        CHECK(std::isfinite(h->values[0]));
        CHECK(std::isfinite(h->values[1]));
        CHECK(h->values[0] == doctest::Approx(0.5f / expect_w));
        CHECK(h->values[1] == doctest::Approx(0.5f / expect_h));

        const auto* sc = cap.find(G_SCREEN);
        REQUIRE(sc != nullptr);
        REQUIRE(sc->values.size() == 3);
        CHECK(std::isfinite(sc->values[2]));
        CHECK(sc->values[0] == doctest::Approx(expect_w));
        CHECK(sc->values[1] == doctest::Approx(expect_h));
        CHECK(sc->values[2] == doctest::Approx(expect_w / expect_h));
    }

    TEST_CASE("g_Screen packs (w, h, w/h aspect)") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.SetScreenSize(1920, 1080);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_SCREEN }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_SCREEN);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 3);
        CHECK(w->values[0] == doctest::Approx(1920.0f));
        CHECK(w->values[1] == doctest::Approx(1080.0f));
        CHECK(w->values[2] == doctest::Approx(1920.0f / 1080.0f));
    }
}

// =============================================================================
//   g_ParallaxPosition — depth-parallax mouse uniform with Y-flip + center
//   offset scaled by parallax.mouseinfluence (regression-prone math).
// =============================================================================
TEST_SUITE("WPShaderValueUpdater::Uniforms::parallax_position") {
    TEST_CASE("mouse at screen center maps to (0.5, 0.5) regardless of influence") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        WPCameraParallax     p;
        p.enable         = true;
        p.amount         = 0.05f;
        p.mouseinfluence = 0.6f;
        updater.SetCameraParallax(p);

        updater.InitUniforms(f.node.get(), makeExistsOp({ G_PARALLAXPOSITION }));

        // Default m_mousePos == { 0.5f, 0.5f } when no MouseInput has run.
        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_PARALLAXPOSITION);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 2);
        CHECK(w->values[0] == doctest::Approx(0.5f));
        CHECK(w->values[1] == doctest::Approx(0.5f));
    }

    TEST_CASE("y is flipped via (0.5 - mouseY), offset by mouseinfluence") {
        // m_mousePos.x = 0.7 -> centered = (0.7 - 0.5) = 0.2
        // m_mousePos.y = 0.2 -> centered = (0.5 - 0.2) = 0.3 (Y-flip)
        // para = 0.5 + centered * mouseinfluence(=1)
        //      = (0.5 + 0.2, 0.5 + 0.3) = (0.7, 0.8)
        Scene scene;
        installActiveCamera(scene);
        scene.frameTime = 1.0; // force one-shot lerp completion

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        WPCameraParallax     p;
        p.enable         = true;
        p.mouseinfluence = 1.0f;
        p.delay          = 0.5f;
        updater.SetCameraParallax(p);

        updater.InitUniforms(f.node.get(), makeExistsOp({ G_PARALLAXPOSITION }));
        updater.MouseInput(0.7, 0.2);
        updater.FrameBegin();

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_PARALLAXPOSITION);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 2);
        CHECK(w->values[0] == doctest::Approx(0.7f));
        CHECK(w->values[1] == doctest::Approx(0.8f));
    }

    TEST_CASE("a zero parallax delay snaps the mouse to the input, never NaN") {
        // Wallpaper Engine ships scenes with cameraparallaxdelay: 0.  The
        // delayed-mouse lerp divides the frame time by that delay, so an
        // unguarded 0/0 poisons m_mousePos with NaN for the rest of the
        // scene's life — lerp is a + t*(b-a), so once a is NaN no later t
        // rescues it, and SceneWallpaper feeds that NaN straight into every
        // mouse-linked particle control point.  Zero delay means "follow the
        // cursor instantly".
        Scene scene;
        installActiveCamera(scene);
        scene.frameTime = 0.016;

        WPShaderValueUpdater updater(&scene);
        WPCameraParallax     p;
        p.delay = 0.0f;
        updater.SetCameraParallax(p);

        updater.MouseInput(0.7, 0.2);
        updater.FrameBegin();

        auto pos = updater.GetMousePosition();
        REQUIRE(std::isfinite(pos[0]));
        REQUIRE(std::isfinite(pos[1]));
        CHECK(pos[0] == doctest::Approx(0.7f));
        CHECK(pos[1] == doctest::Approx(0.2f));

        // A second frame must stay finite too — a NaN would have latched.
        updater.MouseInput(0.3, 0.9);
        updater.FrameBegin();
        pos = updater.GetMousePosition();
        CHECK(pos[0] == doctest::Approx(0.3f));
        CHECK(pos[1] == doctest::Approx(0.9f));
    }
}

// =============================================================================
//   g_LightAmbientColor / g_LightSkylightColor — scene-level color forwarders.
// =============================================================================
TEST_SUITE("WPShaderValueUpdater::Uniforms::ambient_and_skylight") {
    TEST_CASE("g_LightAmbientColor forwards Scene::ambientColor as float3") {
        Scene scene;
        installActiveCamera(scene);
        scene.ambientColor = { 0.10f, 0.20f, 0.30f };

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LIGHTAMBIENTCOLOR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_LIGHTAMBIENTCOLOR);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 3);
        CHECK(w->values[0] == doctest::Approx(0.10f));
        CHECK(w->values[1] == doctest::Approx(0.20f));
        CHECK(w->values[2] == doctest::Approx(0.30f));
    }

    TEST_CASE("g_LightSkylightColor forwards Scene::skylightColor as float3") {
        Scene scene;
        installActiveCamera(scene);
        scene.skylightColor = { 0.75f, 0.50f, 0.25f };

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LIGHTSKYLIGHTCOLOR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* w = cap.find(G_LIGHTSKYLIGHTCOLOR);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 3);
        CHECK(w->values[0] == doctest::Approx(0.75f));
        CHECK(w->values[1] == doctest::Approx(0.50f));
        CHECK(w->values[2] == doctest::Approx(0.25f));
    }

    TEST_CASE("g_LightAmbientColor is NOT uploaded when uniform is absent") {
        // Negative case: even when ambientColor is set, the writer must skip
        // the upload if InitUniforms saw no has_LIGHTAMBIENTCOLOR.  Ensures
        // the per-node uniform existence flag actually gates the write.
        Scene scene;
        installActiveCamera(scene);
        scene.ambientColor = { 0.5f, 0.5f, 0.5f };

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ /* nothing */ }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        CHECK(cap.find(G_LIGHTAMBIENTCOLOR) == nullptr);
    }
}

// =============================================================================
//   g_LightsPosition / g_LightsColorRadius / g_LightsColorPremultiplied
//   — the 4-light fixed-size uniform table.  Includes the reflected camera
//   Y-mirror branch.
// =============================================================================
TEST_SUITE("WPShaderValueUpdater::Uniforms::point_lights") {
    TEST_CASE("packs (world.xyz, exponent) into g_LightsPosition") {
        Scene scene;
        installActiveCamera(scene);

        // One point light at world (10, 20, 30) with exponent 0.5.
        auto light = std::make_unique<SceneLight>(Eigen::Vector3f(1, 1, 1), 100.0f, 2.0f, 0.5f);
        auto light_node = std::make_shared<SceneNode>(
            Eigen::Vector3f(10, 20, 30), Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        light->setNode(light_node);
        scene.sceneGraph->AppendChild(light_node);
        scene.lights.push_back(std::move(light));

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LP, G_LCR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* lp = cap.find(G_LP);
        REQUIRE(lp != nullptr);
        REQUIRE(lp->values.size() == 16); // 4 lights * vec4
        CHECK(lp->values[0] == doctest::Approx(10.0f));
        CHECK(lp->values[1] == doctest::Approx(20.0f));
        CHECK(lp->values[2] == doctest::Approx(30.0f));
        CHECK(lp->values[3] == doctest::Approx(0.5f)); // exponent in .w
        // Lights 1..3 are zero-filled.
        for (size_t i = 4; i < 16; ++i) {
            CHECK(lp->values[i] == doctest::Approx(0.0f));
        }
    }

    TEST_CASE("packs (color*intensity, radius) into g_LightsColorRadius") {
        Scene scene;
        installActiveCamera(scene);

        auto light      = std::make_unique<SceneLight>(Eigen::Vector3f(1.0f, 0.5f, 0.25f),
                                                       /*radius*/ 250.0f,
                                                       /*intensity*/ 4.0f);
        auto light_node = std::make_shared<SceneNode>(
            Eigen::Vector3f::Zero(), Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        light->setNode(light_node);
        scene.sceneGraph->AppendChild(light_node);
        scene.lights.push_back(std::move(light));

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LP, G_LCR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* lcr = cap.find(G_LCR);
        REQUIRE(lcr != nullptr);
        REQUIRE(lcr->values.size() == 16);
        // colorIntensity() = color * intensity
        CHECK(lcr->values[0] == doctest::Approx(1.0f * 4.0f));
        CHECK(lcr->values[1] == doctest::Approx(0.5f * 4.0f));
        CHECK(lcr->values[2] == doctest::Approx(0.25f * 4.0f));
        CHECK(lcr->values[3] == doctest::Approx(250.0f)); // radius in .w
    }

    TEST_CASE("g_LightsColorPremultiplied uses color * intensity * radius^2") {
        Scene scene;
        installActiveCamera(scene);

        auto light      = std::make_unique<SceneLight>(Eigen::Vector3f(0.1f, 0.2f, 0.4f),
                                                       /*radius*/ 10.0f,
                                                       /*intensity*/ 3.0f);
        auto light_node = std::make_shared<SceneNode>(
            Eigen::Vector3f::Zero(), Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        light->setNode(light_node);
        scene.sceneGraph->AppendChild(light_node);
        scene.lights.push_back(std::move(light));

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LP, G_LCR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        // Premultiplied colour is uploaded under the LP/LCR gate as well
        // (no separate has_LCP bit — the writer always emits it when LP/LCR
        // are present).
        const auto* lcp = cap.find(G_LCP);
        REQUIRE(lcp != nullptr);
        REQUIRE(lcp->values.size() == 12);    // 3 lights * vec4 in first three slots
        const float k = 3.0f * 10.0f * 10.0f; // intensity * radius^2
        CHECK(lcp->values[0] == doctest::Approx(0.1f * k));
        CHECK(lcp->values[1] == doctest::Approx(0.2f * k));
        CHECK(lcp->values[2] == doctest::Approx(0.4f * k));
    }

    TEST_CASE("reflected_perspective camera mirrors light Y across floor plane") {
        Scene scene;
        // Install global camera AND reflected camera — the writer reads
        // cameras.at("reflected_perspective") when the node binds it.
        installActiveCamera(scene);
        auto refl = std::make_shared<SceneCamera>(1920, 1080, 0.01f, 1000.0f);
        refl->SetDirectLookAt(
            Eigen::Vector3d(0, 0, 1), Eigen::Vector3d(0, 0, 0), Eigen::Vector3d(0, 1, 0));
        scene.cameras["reflected_perspective"] = refl;

        // One point light at y = +50 (above floor).
        auto light      = std::make_unique<SceneLight>(Eigen::Vector3f(1, 1, 1), 100.0f, 1.0f);
        auto light_node = std::make_shared<SceneNode>(
            Eigen::Vector3f(0, 50, 0), Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        light->setNode(light_node);
        scene.sceneGraph->AppendChild(light_node);
        scene.lights.push_back(std::move(light));

        auto f = NodeFixture::make();
        f.node->SetCamera("reflected_perspective");
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LP, G_LCR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* lp = cap.find(G_LP);
        REQUIRE(lp != nullptr);
        // Light y should be flipped to -50 for reflected lighting.
        CHECK(lp->values[0] == doctest::Approx(0.0f));
        CHECK(lp->values[1] == doctest::Approx(-50.0f));
        CHECK(lp->values[2] == doctest::Approx(0.0f));
    }

    TEST_CASE("caps light uploads at 4 even with more in scene") {
        Scene scene;
        installActiveCamera(scene);

        // Push 6 lights — writer should only consume the first 4.
        for (int i = 0; i < 6; ++i) {
            auto l = std::make_unique<SceneLight>(Eigen::Vector3f(1, 1, 1), 10.0f, 1.0f);
            auto n = std::make_shared<SceneNode>(Eigen::Vector3f((float)i, 0, 0),
                                                 Eigen::Vector3f(1, 1, 1),
                                                 Eigen::Vector3f(0, 0, 0));
            l->setNode(n);
            scene.sceneGraph->AppendChild(n);
            scene.lights.push_back(std::move(l));
        }

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LP, G_LCR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* lp = cap.find(G_LP);
        REQUIRE(lp != nullptr);
        REQUIRE(lp->values.size() == 16);
        // Only lights 0..3 wrote x = 0,1,2,3.
        CHECK(lp->values[0] == doctest::Approx(0.0f));
        CHECK(lp->values[4] == doctest::Approx(1.0f));
        CHECK(lp->values[8] == doctest::Approx(2.0f));
        CHECK(lp->values[12] == doctest::Approx(3.0f));
        // (lights 4/5 not present in the 16 floats; just confirming no
        // overflow occurred.)
    }

    TEST_CASE("skips a light whose node is not visible") {
        Scene scene;
        installActiveCamera(scene);

        auto light = std::make_unique<SceneLight>(Eigen::Vector3f(1, 1, 1), 100.0f, 2.0f, 0.5f);
        auto light_node = std::make_shared<SceneNode>(
            Eigen::Vector3f(10, 20, 30), Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        light_node->SetVisible(false);
        light->setNode(light_node);
        scene.sceneGraph->AppendChild(light_node);
        scene.lights.push_back(std::move(light));

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LP, G_LCR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* lp = cap.find(G_LP);
        REQUIRE(lp != nullptr);
        REQUIRE(lp->values.size() == 16);
        for (size_t i = 0; i < 16; ++i) CHECK(lp->values[i] == doctest::Approx(0.0f));
    }

    TEST_CASE("skipping a hidden light does not shift the next visible light's slot") {
        Scene scene;
        installActiveCamera(scene);

        auto hidden_light = std::make_unique<SceneLight>(Eigen::Vector3f(1, 1, 1), 100.0f, 1.0f);
        auto hidden_node  = std::make_shared<SceneNode>(
            Eigen::Vector3f(999, 999, 999), Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        hidden_node->SetVisible(false);
        hidden_light->setNode(hidden_node);
        scene.sceneGraph->AppendChild(hidden_node);
        scene.lights.push_back(std::move(hidden_light));

        auto visible_light = std::make_unique<SceneLight>(Eigen::Vector3f(1, 1, 1), 100.0f, 1.0f);
        auto visible_node  = std::make_shared<SceneNode>(
            Eigen::Vector3f(5, 6, 7), Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        visible_light->setNode(visible_node);
        scene.sceneGraph->AppendChild(visible_node);
        scene.lights.push_back(std::move(visible_light));

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LP, G_LCR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* lp = cap.find(G_LP);
        REQUIRE(lp != nullptr);
        CHECK(lp->values[0] == doctest::Approx(5.0f));
        CHECK(lp->values[1] == doctest::Approx(6.0f));
        CHECK(lp->values[2] == doctest::Approx(7.0f));
        CHECK(lp->values[4] == doctest::Approx(0.0f)); // slot 1 stays unused, not the visible light
    }

    TEST_CASE("a light hidden via an already-hidden parent group is skipped too") {
        Scene scene;
        installActiveCamera(scene);

        auto group = std::make_shared<SceneNode>(
            Eigen::Vector3f(0, 0, 0), Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        group->SetVisible(false); // hidden via the PARENT, not the light's own flag.
        scene.sceneGraph->AppendChild(group);

        auto light      = std::make_unique<SceneLight>(Eigen::Vector3f(1, 1, 1), 100.0f, 1.0f);
        auto light_node = std::make_shared<SceneNode>(
            Eigen::Vector3f(42, 42, 42), Eigen::Vector3f(1, 1, 1), Eigen::Vector3f(0, 0, 0));
        light->setNode(light_node);
        group->AppendChild(light_node); // wires m_visibility_parent = group.
        scene.lights.push_back(std::move(light));

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_LP, G_LCR }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* lp = cap.find(G_LP);
        REQUIRE(lp != nullptr);
        for (size_t i = 0; i < 4; ++i) CHECK(lp->values[i] == doctest::Approx(0.0f));
    }
}

// =============================================================================
//   g_TextureNResolution / g_TextureNMipMapInfo — render-target size lookup
//   driven by WPShaderValueData::renderTargets entries (index + name pair).
// =============================================================================
TEST_SUITE("WPShaderValueUpdater::Uniforms::rt_size_lookup") {
    TEST_CASE("g_TextureNResolution upload pulls width/height from named RT") {
        Scene scene;
        installActiveCamera(scene);

        SceneRenderTarget rt;
        rt.width                         = 800;
        rt.height                        = 450;
        rt.mipmap_level                  = 3;
        scene.renderTargets["custom_rt"] = rt;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);

        // Production ordering: SetNodeData (parse time) precedes
        // InitUniforms (prepare time) so the prepare-time RT-name
        // resolution sees the populated nodeData.
        WPShaderValueData data;
        data.renderTargets.emplace_back(2u, std::string("custom_rt"));
        updater.SetNodeData(f.node.get(), data);

        updater.InitUniforms(
            f.node.get(),
            makeExistsOp({ WE_GLTEX_RESOLUTION_NAMES[2], WE_GLTEX_MIPMAPINFO_NAMES[2] }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* res = cap.find(WE_GLTEX_RESOLUTION_NAMES[2]);
        REQUIRE(res != nullptr);
        // Layout: (width, height, width, height) — w/h packed twice so the
        // shader can sample either pair (used as both pixel-size and inverse).
        REQUIRE(res->values.size() == 4);
        CHECK(res->values[0] == doctest::Approx(800.0f));
        CHECK(res->values[1] == doctest::Approx(450.0f));
        CHECK(res->values[2] == doctest::Approx(800.0f));
        CHECK(res->values[3] == doctest::Approx(450.0f));

        const auto* mip = cap.find(WE_GLTEX_MIPMAPINFO_NAMES[2]);
        REQUIRE(mip != nullptr);
        REQUIRE(mip->values.size() == 1);
        CHECK(mip->values[0] == doctest::Approx(3.0f));
    }

    TEST_CASE("resolves _rt_link_<id> reference through GenOffscreenRT()") {
        // The link-tex convention "_rt_link_N" resolves to "_rt_offscreen_N"
        // for the dimension lookup (the layer's offscreen RT carries the
        // size, the link is a per-pass texture alias).
        Scene scene;
        installActiveCamera(scene);

        SceneRenderTarget rt;
        rt.width                                = 320;
        rt.height                               = 240;
        scene.renderTargets[GenOffscreenRT(42)] = rt;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);

        WPShaderValueData data;
        data.renderTargets.emplace_back(0u, GenLinkTex(42));
        updater.SetNodeData(f.node.get(), data);

        updater.InitUniforms(f.node.get(), makeExistsOp({ WE_GLTEX_RESOLUTION_NAMES[0] }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* res = cap.find(WE_GLTEX_RESOLUTION_NAMES[0]);
        REQUIRE(res != nullptr);
        REQUIRE(res->values.size() == 4);
        CHECK(res->values[0] == doctest::Approx(320.0f));
        CHECK(res->values[1] == doctest::Approx(240.0f));
    }

    TEST_CASE("missing RT name skips upload silently") {
        // Author-error robustness: the writer logs once and continues; it
        // must not push a write for the absent RT.
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ WE_GLTEX_RESOLUTION_NAMES[1] }));

        WPShaderValueData data;
        data.renderTargets.emplace_back(1u, std::string("missing_rt"));
        updater.SetNodeData(f.node.get(), data);

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        CHECK(cap.find(WE_GLTEX_RESOLUTION_NAMES[1]) == nullptr);
    }
}

// =============================================================================
//   Audio spectrum — the volumetric test covers the gate predicate; here we
//   pin the per-frame upload behaviour: with no analyzer, zero-fill all six
//   bands that the WPUniformInfo says exist.
// =============================================================================
TEST_SUITE("WPShaderValueUpdater::Uniforms::audio_zerofill") {
    TEST_CASE("absent analyzer zero-fills all 6 spectrum uniforms") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(),
                             makeExistsOp({ G_AUDIOSPECTRUM16LEFT,
                                            G_AUDIOSPECTRUM16RIGHT,
                                            G_AUDIOSPECTRUM32LEFT,
                                            G_AUDIOSPECTRUM32RIGHT,
                                            G_AUDIOSPECTRUM64LEFT,
                                            G_AUDIOSPECTRUM64RIGHT }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        // The writer's zero-fill path uses a single 64-float zeros buffer
        // for every band.  Verify all six are present and start with zero;
        // size depends on ShaderValue clamping into ShaderValueInter (16),
        // so we don't pin a strict length — we only check the contract that
        // every captured float is zero.
        for (auto name : { G_AUDIOSPECTRUM16LEFT,
                           G_AUDIOSPECTRUM16RIGHT,
                           G_AUDIOSPECTRUM32LEFT,
                           G_AUDIOSPECTRUM32RIGHT,
                           G_AUDIOSPECTRUM64LEFT,
                           G_AUDIOSPECTRUM64RIGHT }) {
            const auto* w = cap.find(name);
            REQUIRE_MESSAGE(w != nullptr, "missing band: ", std::string(name));
            CHECK_FALSE(w->values.empty());
            for (float v : w->values) CHECK(v == doctest::Approx(0.0f));
        }
    }
}

// =============================================================================
//   Model / VP / MVP matrix uniforms — confirm the writer dispatches the
//   gating set and that the cache short-circuits the second frame.
// =============================================================================
TEST_SUITE("WPShaderValueUpdater::Uniforms::matrix_block") {
    TEST_CASE("g_ModelViewProjectionMatrix uploads 16 floats on first frame") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make(Eigen::Vector3f(5, 0, 0));
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_M, G_MVP, G_VP }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        const auto* m   = cap.find(G_M);
        const auto* mvp = cap.find(G_MVP);
        const auto* vp  = cap.find(G_VP);
        REQUIRE(m != nullptr);
        REQUIRE(mvp != nullptr);
        REQUIRE(vp != nullptr);
        // ShaderValue::fromMatrix(Matrix4d) packs 16 floats column-major.
        CHECK(m->values.size() == 16);
        CHECK(mvp->values.size() == 16);
        CHECK(vp->values.size() == 16);
        // Model matrix encodes the translate(5,0,0) — for a row-major dump
        // ShaderValue would land 5.0 at index 12; eigen MatrixXd is
        // column-major, so the translate column is (m[12], m[13], m[14]).
        CHECK(m->values[12] == doctest::Approx(5.0f));
    }

    TEST_CASE("static node + static camera reuses cached matrices on frame 2") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make(Eigen::Vector3f(3, 7, 0));
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_M, G_MVP, G_VP }));

        UniformCapture cap1;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap1.op());
        REQUIRE(cap1.find(G_M) != nullptr);
        auto m1 = cap1.find(G_M)->values;

        // Second frame: nothing moved, gate must serve from cache.  The
        // upload still happens (re-pushed cached value), so the second
        // capture matches the first byte-for-byte.
        UniformCapture cap2;
        updater.UpdateUniforms(f.node.get(), sprites, cap2.op());
        REQUIRE(cap2.find(G_M) != nullptr);
        const auto& m2 = cap2.find(G_M)->values;
        REQUIRE(m1.size() == m2.size());
        for (size_t i = 0; i < m1.size(); ++i) {
            CHECK(m1[i] == doctest::Approx(m2[i]));
        }
    }

    TEST_CASE("moving the node bumps TransEpoch, recomputed translate appears") {
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make(Eigen::Vector3f(1, 0, 0));
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_M }));

        UniformCapture cap1;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap1.op());
        REQUIRE(cap1.find(G_M) != nullptr);
        CHECK(cap1.find(G_M)->values[12] == doctest::Approx(1.0f));

        // Move the node — MarkTransDirty bumps the epoch, gate recomputes.
        f.node->SetTranslate(Eigen::Vector3f(9, 0, 0));

        UniformCapture cap2;
        updater.UpdateUniforms(f.node.get(), sprites, cap2.op());
        REQUIRE(cap2.find(G_M) != nullptr);
        CHECK(cap2.find(G_M)->values[12] == doctest::Approx(9.0f));
    }

    TEST_CASE("switching the active camera serves the new camera's VP even at equal VpEpoch") {
        Scene        scene;
        SceneCamera* camA = installActiveCamera(scene, 1920.0, 1080.0);

        auto camB = std::make_shared<SceneCamera>(800, 600, 0.01f, 1000.0f);
        camB->SetDirectLookAt(
            Eigen::Vector3d(0, 0, 1), Eigen::Vector3d(0, 0, 0), Eigen::Vector3d(0, 1, 0));
        scene.cameras["second"] = camB;
        // The cache must not rely on epochs being distinct across cameras.
        REQUIRE(camA->VpEpoch() == camB->VpEpoch());

        auto f = NodeFixture::make(Eigen::Vector3f(3, 7, 0));
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_VP }));

        sprite_map_t   sprites;
        UniformCapture capA;
        updater.UpdateUniforms(f.node.get(), sprites, capA.op());
        REQUIRE(capA.find(G_VP) != nullptr);

        scene.activeCamera = camB.get();
        UniformCapture capB;
        updater.UpdateUniforms(f.node.get(), sprites, capB.op());
        REQUIRE(capB.find(G_VP) != nullptr);

        const auto expectedB = ShaderValue::fromMatrix(camB->GetViewProjectionMatrix());
        REQUIRE(capB.find(G_VP)->values.size() == (size_t)expectedB.size());
        for (size_t i = 0; i < capB.find(G_VP)->values.size(); ++i) {
            CHECK_MESSAGE(capB.find(G_VP)->values[i] == doctest::Approx(expectedB.data()[i]),
                          "element " << i);
        }
    }
}

// =============================================================================
//   InitUniforms — confirm the flag/aggregate side-effect that drives the
//   audio FFT gate.  Volumetric test covers audioConsumerPredicate(); this
//   one pins the InitUniforms write into m_hasAudioUniform via the public
//   hasAudioConsumer() readback.
// =============================================================================
TEST_SUITE("WPShaderValueUpdater::Uniforms::init_audio_flag") {
    TEST_CASE("InitUniforms latches m_hasAudioUniform when a spectrum exists") {
        Scene scene;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        CHECK_FALSE(updater.hasAudioConsumer()); // baseline: no consumers

        updater.InitUniforms(f.node.get(), makeExistsOp({ G_AUDIOSPECTRUM32LEFT }));
        CHECK(updater.hasAudioConsumer()); // latched by InitUniforms
    }

    TEST_CASE("InitUniforms without any spectrum keeps the gate false") {
        Scene scene;
        auto  f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_TIME, G_M }));
        CHECK_FALSE(updater.hasAudioConsumer());
    }
    TEST_CASE("FrameBegin never runs the FFT — the audio bus owns Process()") {
        // AudioAnalyzer::Process() is single-consumer by contract: the bus's
        // own 60 Hz thread is the only caller.  A second call from the render
        // thread races the bus on readPos, the kissfft scratch and every band
        // array, and garbles whole FFT windows.  Even with the gate latched
        // and PCM waiting, FrameBegin must leave the FFT alone.
        Scene scene;
        installActiveCamera(scene);

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_AUDIOSPECTRUM32LEFT }));
        REQUIRE(updater.hasAudioConsumer());

        // One full FFT window (512 stereo frames) is queued and ready.
        auto               analyzer = std::make_shared<audio::AudioAnalyzer>();
        std::vector<float> pcm(1024, 0.25f);
        analyzer->FeedPcm(pcm.data(), 512, 2);
        updater.SetAudioAnalyzer(analyzer);

        updater.FrameBegin();
        CHECK(analyzer->WindowsProcessedForTest() == 0);
    }
}

// =============================================================================
//   Per-texture-slot has_resolution / has_mipmap flag population
//   — pins the parallel-index contract between info.texs[i] and the
//   WE_GLTEX_RESOLUTION_NAMES[i] / WE_GLTEX_MIPMAPINFO_NAMES[i] arrays.
//   Flags are not directly observable through the writer; they gate
//   the per-frame uniform upload in UpdateUniforms.  Each case wires up a
//   real SceneRenderTarget at the slot under test and asserts on the
//   downstream upload — drive InitUniforms with a name allow-list, then
//   confirm the writer dispatched (or skipped) the corresponding uniform.
// =============================================================================
TEST_SUITE("WPShaderValueUpdater::Uniforms::texture_resolution_mipmap_flags") {
    TEST_CASE("slot 0: g_Texture0Resolution present -> has_resolution[0] true") {
        Scene scene;
        installActiveCamera(scene);

        SceneRenderTarget rt;
        rt.width                           = 640;
        rt.height                          = 480;
        rt.mipmap_level                    = 1;
        scene.renderTargets["_rt_default"] = rt;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);

        WPShaderValueData data;
        data.renderTargets.emplace_back(0u, std::string("_rt_default"));
        updater.SetNodeData(f.node.get(), data);

        updater.InitUniforms(f.node.get(), makeExistsOp({ WE_GLTEX_RESOLUTION_NAMES[0] }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        // has_resolution[0] true => Apply emits g_Texture0Resolution upload.
        CHECK(cap.find(WE_GLTEX_RESOLUTION_NAMES[0]) != nullptr);
    }

    TEST_CASE("slot 0: g_Texture0Resolution absent -> flag false, no upload") {
        Scene scene;
        installActiveCamera(scene);

        SceneRenderTarget rt;
        rt.width                           = 640;
        rt.height                          = 480;
        rt.mipmap_level                    = 1;
        scene.renderTargets["_rt_default"] = rt;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);

        WPShaderValueData data;
        data.renderTargets.emplace_back(0u, std::string("_rt_default"));
        updater.SetNodeData(f.node.get(), data);

        // existsOp returns false for everything -> has_resolution[0] stays false.
        updater.InitUniforms(f.node.get(), makeExistsOp({}));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        CHECK(cap.find(WE_GLTEX_RESOLUTION_NAMES[0]) == nullptr);
    }

    TEST_CASE("slot 5: g_Texture5MipMapInfo present -> has_mipmap[5] true") {
        // Mid-array slot — proves the loop reaches non-zero indices,
        // not just slot 0.  A rewrite that walks only the first element
        // would skip this dispatch.
        Scene scene;
        installActiveCamera(scene);

        SceneRenderTarget rt;
        rt.width                           = 1024;
        rt.height                          = 512;
        rt.mipmap_level                    = 4;
        scene.renderTargets["_rt_default"] = rt;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);

        WPShaderValueData data;
        data.renderTargets.emplace_back(5u, std::string("_rt_default"));
        updater.SetNodeData(f.node.get(), data);

        updater.InitUniforms(f.node.get(), makeExistsOp({ WE_GLTEX_MIPMAPINFO_NAMES[5] }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        CHECK(cap.find(WE_GLTEX_MIPMAPINFO_NAMES[5]) != nullptr);
    }

    TEST_CASE("multiple slots in one InitUniforms call -- parallel-index contract") {
        // Names for slots 0, 3, 7.  Every flagged slot must drive its
        // corresponding upload; un-flagged slots must not.  Regression
        // target: a swapped-index rewrite would attach Resolution to
        // MipMapInfo flags and vice versa.
        Scene scene;
        installActiveCamera(scene);

        SceneRenderTarget rt;
        rt.width                           = 256;
        rt.height                          = 256;
        rt.mipmap_level                    = 2;
        scene.renderTargets["_rt_default"] = rt;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);

        WPShaderValueData data;
        data.renderTargets.emplace_back(0u, std::string("_rt_default"));
        data.renderTargets.emplace_back(3u, std::string("_rt_default"));
        data.renderTargets.emplace_back(7u, std::string("_rt_default"));
        updater.SetNodeData(f.node.get(), data);

        updater.InitUniforms(f.node.get(),
                             makeExistsOp({ WE_GLTEX_RESOLUTION_NAMES[0],
                                            WE_GLTEX_MIPMAPINFO_NAMES[3],
                                            WE_GLTEX_RESOLUTION_NAMES[7],
                                            WE_GLTEX_MIPMAPINFO_NAMES[7] }));

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        CHECK(cap.find(WE_GLTEX_RESOLUTION_NAMES[0]) != nullptr);
        CHECK(cap.find(WE_GLTEX_MIPMAPINFO_NAMES[3]) != nullptr);
        CHECK(cap.find(WE_GLTEX_RESOLUTION_NAMES[7]) != nullptr);
        CHECK(cap.find(WE_GLTEX_MIPMAPINFO_NAMES[7]) != nullptr);
        // Cross-slot negatives -- flags off -> no upload.  A swapped-index
        // bug would surface here.
        CHECK(cap.find(WE_GLTEX_RESOLUTION_NAMES[3]) == nullptr);
        CHECK(cap.find(WE_GLTEX_MIPMAPINFO_NAMES[0]) == nullptr);
    }

    TEST_CASE("all 12 slots flagged -- loop reaches every index, no off-by-one") {
        // Drives the full info.texs.size() iteration count.  A rewrite
        // that uses `<` vs `<=` (or `info.texs.size()-1`) trips here on
        // either slot 0 or slot 11.
        Scene scene;
        installActiveCamera(scene);

        SceneRenderTarget rt;
        rt.width                           = 128;
        rt.height                          = 128;
        rt.mipmap_level                    = 1;
        scene.renderTargets["_rt_default"] = rt;

        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);

        WPShaderValueData             data;
        std::vector<std::string_view> allNames;
        for (usize i = 0; i < 12; ++i) {
            data.renderTargets.emplace_back(i, std::string("_rt_default"));
            allNames.push_back(WE_GLTEX_RESOLUTION_NAMES[i]);
        }
        updater.SetNodeData(f.node.get(), data);

        std::unordered_set<std::string> nameSet;
        for (auto n : allNames) nameSet.emplace(n);
        ExistsUniformOp exists = [set = std::move(nameSet)](std::string_view n) {
            return set.find(std::string(n)) != set.end();
        };
        updater.InitUniforms(f.node.get(), exists);

        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());

        // First slot reachable, last slot reachable -- if either is null,
        // the loop didn't span the full range.
        CHECK(cap.find(WE_GLTEX_RESOLUTION_NAMES[0]) != nullptr);
        CHECK(cap.find(WE_GLTEX_RESOLUTION_NAMES[11]) != nullptr);
    }
}

// =============================================================================
//   g_DepthLinearizeParams / g_DepthLinearizeParamsPerspective — turn a
//   sampled scene depth into view distance (soft-blended particles).
// =============================================================================
namespace
{
// Same expression the stock depth header evaluates.
float linearize(const std::array<float, 4>& p, float d) {
    return (d * p[2] + p[3]) / (d * p[0] + p[1]);
}
} // namespace

TEST_SUITE("WPShaderValueUpdater::Uniforms::depth_linearize") {
    TEST_CASE("perspective params invert the projection's depth mapping") {
        const double n = 0.5, f = 200.0;
        const auto   p = DepthLinearizeParams(true, n, f);
        // Depth the camera's own projection produces for a point z in front.
        const auto proj = Eigen::Perspective(Eigen::Radians(60.0), 1.5, n, f);
        for (double z : { 0.5, 1.0, 7.0, 50.0, 199.0 }) {
            Eigen::Vector4d c = proj * Eigen::Vector4d(0, 0, -z, 1);
            const float     d = (float)(c.z() / c.w());
            INFO("z=" << z << " d=" << d);
            CHECK(linearize(p, d) == doctest::Approx((float)z).epsilon(1e-3));
        }
    }
    TEST_CASE("orthographic params invert the projection's depth mapping") {
        const double n = 0.01, f = 1000.0;
        const auto   p    = DepthLinearizeParams(false, n, f);
        const auto   proj = Eigen::Ortho(-960, 960, -540, 540, n, f);
        for (double z : { 0.01, 1.0, 400.0, 999.0 }) {
            Eigen::Vector4d c = proj * Eigen::Vector4d(0, 0, -z, 1);
            const float     d = (float)(c.z() / c.w());
            INFO("z=" << z << " d=" << d);
            CHECK(linearize(p, d) == doctest::Approx((float)z).epsilon(1e-3));
        }
    }
    TEST_CASE("both uniforms upload finite non-zero values from the active camera") {
        Scene scene;
        installActiveCamera(scene);
        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(
            f.node.get(),
            makeExistsOp({ G_DEPTHLINEARIZEPARAMS, G_DEPTHLINEARIZEPARAMSPERSPECTIVE }));
        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());
        for (auto name : { G_DEPTHLINEARIZEPARAMS, G_DEPTHLINEARIZEPARAMSPERSPECTIVE }) {
            const auto* w = cap.find(name);
            REQUIRE(w != nullptr);
            REQUIRE(w->values.size() == 4);
            bool any = false;
            for (float v : w->values) {
                CHECK(std::isfinite(v));
                any = any || v != 0.0f;
            }
            CHECK(any);
        }
    }
}

TEST_SUITE("g_ParticleNearFadePlane") {
    TEST_CASE("uploads (0, 0, 0, 1) when shader declares g_ParticleNearFadePlane") {
        Scene scene;
        installActiveCamera(scene);
        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({ G_PARTICLE_NEAR_FADE_PLANE }));
        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());
        const auto* w = cap.find(G_PARTICLE_NEAR_FADE_PLANE);
        REQUIRE(w != nullptr);
        REQUIRE(w->values.size() == 4);
        CHECK(w->values[0] == doctest::Approx(0.0f));
        CHECK(w->values[1] == doctest::Approx(0.0f));
        CHECK(w->values[2] == doctest::Approx(0.0f));
        CHECK(w->values[3] == doctest::Approx(1.0f));
    }

    TEST_CASE("skips upload when shader does not declare g_ParticleNearFadePlane") {
        Scene scene;
        installActiveCamera(scene);
        auto f = NodeFixture::make();
        scene.sceneGraph->AppendChild(f.node);

        WPShaderValueUpdater updater(&scene);
        updater.InitUniforms(f.node.get(), makeExistsOp({}));
        UniformCapture cap;
        sprite_map_t   sprites;
        updater.UpdateUniforms(f.node.get(), sprites, cap.op());
        CHECK(cap.find(G_PARTICLE_NEAR_FADE_PLANE) == nullptr);
    }
}
