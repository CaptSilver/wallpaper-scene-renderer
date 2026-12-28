#include <doctest.h>

#include "SceneParseFixtures.hpp"
#include "WPSceneParser.hpp"
#include "WPShaderValueUpdater.hpp"
#include "WPUserProperties.hpp"
#include "Scene/Scene.h"
#include "Scene/SceneCamera.h"
#include "Scene/SceneNode.h"
#include "Audio/SoundManager.h"
#include "SpecTexs.hpp"

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace wallpaper;
using namespace wek::test;

namespace
{

// Fragment shader declaring g_Texture0 so LoadMaterial keeps slot 0 active
// in material.textures (undeclared slots are cleared after preprocessing).
constexpr const char* kSampleTex0Frag = R"GLSL(
uniform sampler2D g_Texture0;
void main() {
    gl_FragColor = vec4(1.0);
}
)GLSL";

constexpr const char* kReflectiveMaterialJson = R"({
    "passes": [{
        "shader": "_refl",
        "blending": "translucent",
        "textures": ["_rt_Reflection"]
    }]
})";

constexpr const char* kReflectiveEffectJson = R"({
    "name": "reflect_fx",
    "passes": [{
        "material": "materials/_refl.json"
    }]
})";

constexpr const char* kCameraPathJson = R"({
    "paths": [{
        "duration": 10.0,
        "transforms": [
            { "eye": "0 5 10", "center": "0 0 0", "up": "0 1 0", "timestamp": 0 },
            { "eye": "10 5 10", "center": "2 0 0", "up": "0 1 0", "timestamp": 10 }
        ]
    }]
})";

// Minimal flag-9 (pos + uv) single-triangle .mdl pointing at matPath.
std::string makeSingleSubmeshMdl(std::string_view matPath) {
    std::string data;
    auto        u8 = [&data](uint8_t v) {
        data.push_back(static_cast<char>(v));
    };
    auto u16 = [&](uint16_t v) {
        u8(v & 0xffu);
        u8((v >> 8) & 0xffu);
    };
    auto u32 = [&](uint32_t v) {
        for (int i = 0; i < 4; ++i) u8(static_cast<uint8_t>((v >> (i * 8)) & 0xffu));
    };
    auto f32 = [&](float v) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        u32(bits);
    };
    auto str = [&](std::string_view s) {
        for (char c : s) data.push_back(c);
        u8(0);
    };

    str("MDLV0013");
    u32(9u); // pos(3) + texcoord(2)
    u32(1u);
    u32(1u); // submesh count
    str(matPath);
    u32(0u);
    u32(3u * 5u * 4u);
    for (int i = 0; i < 3; ++i) {
        f32(static_cast<float>(i));
        for (int k = 0; k < 4; ++k) f32(0.0f);
    }
    u32(6u);
    u16(0);
    u16(1);
    u16(2);
    return data;
}

std::unique_ptr<fs::VFS> makeReflectionVfs() {
    return makeAssetsVfsWith({
        { "/shaders/_refl.vert", kTrivialVert },
        { "/shaders/_refl.frag", kSampleTex0Frag },
        { "/shaders/blur_k3.vert", kTrivialVert },
        { "/shaders/blur_k3.frag", kSampleTex0Frag },
        { "/materials/_refl.json", kReflectiveMaterialJson },
        { "/effects/reflect_fx.json", kReflectiveEffectJson },
        { "/models/floor.mdl", makeSingleSubmeshMdl("materials/_refl.json") },
        { "/models/plain.mdl", makeSingleSubmeshMdl("materials/_plain.json") },
        { "/scripts/camera_00.json", kCameraPathJson },
    });
}

} // namespace

TEST_SUITE("ReflectedCamera_ParseGate") {
    TEST_CASE("perspective scene reading _rt_Reflection without camera.paths creates "
              "reflected_perspective and reflection blur") {
        ensureGlslangInit();
        auto        vfs        = makeReflectionVfs();
        const char* kSceneJson = R"JSON(
{
  "camera": {
    "eye": "0 5 10",
    "center": "0 0 0",
    "up": "0 1 0"
  },
  "general": {
    "clearcolor": "0 0 0",
    "fov": 45.0,
    "nearz": 0.1,
    "farz": 1000.0,
    "orthogonalprojection": null
  },
  "objects": [
    {
      "id": 10,
      "name": "grid_floor",
      "model": "models/floor.mdl",
      "origin": "0 0 0",
      "scale": "1 1 1",
      "angles": "0 0 0",
      "visible": true
    }
  ]
}
)JSON";

        audio::SoundManager sm;
        WPUserProperties    props;
        WPSceneParser       parser;
        auto                scene = parser.Parse("refl_no_paths", kSceneJson, *vfs, sm, props);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->activeCamera != nullptr);
        REQUIRE(scene->activeCamera->IsPerspective());

        REQUIRE(scene->cameras.count("reflected_perspective") == 1u);
        const auto& refl = *scene->cameras.at("reflected_perspective");
        CHECK(refl.IsPerspective());
        CHECK(refl.IsReflectY0());
        CHECK(refl.Fov() == doctest::Approx(45.0));
        CHECK(scene->reflectionBlurConfig.nodes.size() == 2u);
    }

    TEST_CASE("perspective scene with camera layer fov overrides general.fov on "
              "reflected_perspective") {
        ensureGlslangInit();
        auto        vfs        = makeReflectionVfs();
        const char* kSceneJson = R"JSON(
{
  "camera": {
    "eye": "0 5 10",
    "center": "0 0 0",
    "up": "0 1 0",
    "paths": ["scripts/camera_00.json"]
  },
  "general": {
    "clearcolor": "0 0 0",
    "fov": 34.0,
    "nearz": 0.1,
    "farz": 1000.0,
    "orthogonalprojection": null
  },
  "objects": [
    {
      "id": 1,
      "name": "camera",
      "camera": "default",
      "origin": "0 4 8",
      "angles": "0 0 0",
      "fov": 50.0
    },
    {
      "id": 10,
      "name": "grid_floor",
      "model": "models/floor.mdl",
      "origin": "0 0 0",
      "scale": "1 1 1",
      "angles": "0 0 0",
      "visible": true
    }
  ]
}
)JSON";

        audio::SoundManager sm;
        WPUserProperties    props;
        WPSceneParser       parser;
        auto                scene = parser.Parse("refl_cam_layer_fov", kSceneJson, *vfs, sm, props);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->activeCamera != nullptr);
        CHECK(scene->activeCamera->Fov() == doctest::Approx(50.0));

        REQUIRE(scene->cameras.count("reflected_perspective") == 1u);
        const auto& refl = *scene->cameras.at("reflected_perspective");
        CHECK(refl.Fov() == doctest::Approx(50.0));
        CHECK(refl.IsReflectY0());
    }

    TEST_CASE("perspective scene without _rt_Reflection reader does not create "
              "reflected_perspective even when camera paths are present") {
        ensureGlslangInit();
        auto        vfs        = makeReflectionVfs();
        const char* kSceneJson = R"JSON(
{
  "camera": {
    "eye": "0 5 10",
    "center": "0 0 0",
    "up": "0 1 0",
    "paths": ["scripts/camera_00.json"]
  },
  "general": {
    "clearcolor": "0 0 0",
    "fov": 45.0,
    "nearz": 0.1,
    "farz": 1000.0,
    "orthogonalprojection": null
  },
  "objects": [
    {
      "id": 10,
      "name": "plain_mesh",
      "model": "models/plain.mdl",
      "origin": "0 0 0",
      "scale": "1 1 1",
      "angles": "0 0 0",
      "visible": true
    }
  ]
}
)JSON";

        audio::SoundManager sm;
        WPUserProperties    props;
        WPSceneParser       parser;
        auto                scene = parser.Parse("refl_not_needed", kSceneJson, *vfs, sm, props);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->activeCamera != nullptr);
        CHECK(scene->activeCamera->HasPaths());
        CHECK(scene->cameras.count("reflected_perspective") == 0u);
        CHECK(scene->reflectionBlurConfig.nodes.empty());
    }

    TEST_CASE("perspective scene with effect pass reading _rt_Reflection creates "
              "reflected_perspective without camera.paths") {
        ensureGlslangInit();
        auto        vfs        = makeReflectionVfs();
        const char* kSceneJson = R"JSON(
{
  "camera": {
    "eye": "0 5 10",
    "center": "0 0 0",
    "up": "0 1 0"
  },
  "general": {
    "clearcolor": "0 0 0",
    "fov": 45.0,
    "nearz": 0.1,
    "farz": 1000.0,
    "orthogonalprojection": null
  },
  "objects": [
    {
      "id": 20,
      "name": "fx_layer",
      "image": "models/_plain.json",
      "origin": "0 0 0",
      "scale": "1 1 1",
      "angles": "0 0 0",
      "visible": true,
      "effects": [
        { "id": 1, "name": "reflect_fx", "visible": true, "file": "effects/reflect_fx.json" }
      ]
    }
  ]
}
)JSON";

        audio::SoundManager sm;
        WPUserProperties    props;
        WPSceneParser       parser;
        auto                scene = parser.Parse("refl_effect_reader", kSceneJson, *vfs, sm, props);
        REQUIRE(scene != nullptr);
        CHECK(scene->cameras.count("reflected_perspective") == 1u);
    }
}

TEST_SUITE("ReflectedCamera_FrameSync") {
    TEST_CASE("WPShaderValueUpdater::FrameBegin syncs reflected_perspective from activeCamera "
              "path pose, fov, and aspect") {
        Scene      scene;
        auto       mainCam = std::make_shared<SceneCamera>(16.0f / 9.0f, 0.1f, 1000.0f, 45.0f);
        CameraPath path;
        path.duration = 10.0;
        path.keyframes.push_back(CameraKeyframe {
            Eigen::Vector3d(0.0, 5.0, 10.0),
            Eigen::Vector3d(0.0, 0.0, 0.0),
            Eigen::Vector3d(0.0, 1.0, 0.0),
            0.0,
        });
        path.keyframes.push_back(CameraKeyframe {
            Eigen::Vector3d(10.0, 7.0, 14.0),
            Eigen::Vector3d(2.0, 1.0, 0.0),
            Eigen::Vector3d(0.0, 1.0, 0.0),
            10.0,
        });
        mainCam->LoadPaths({ path });
        mainCam->SetFov(60.0);
        mainCam->SetAspect(2.39);
        mainCam->Update();
        scene.cameras["global"] = mainCam;
        scene.activeCamera      = mainCam.get();

        // Reflected camera starts stale (different fov/aspect/pose, no own paths).
        auto reflCam = std::make_shared<SceneCamera>(16.0f / 9.0f, 0.1f, 1000.0f, 34.0f);
        reflCam->SetReflectY0(true);
        reflCam->SetDirectLookAt(Eigen::Vector3d(0.0, 5.0, 10.0),
                                 Eigen::Vector3d(0.0, 0.0, 0.0),
                                 Eigen::Vector3d(0.0, 1.0, 0.0));
        scene.cameras["reflected_perspective"] = reflCam;

        WPShaderValueUpdater updater(&scene);
        scene.PassFrameTime(5.0);
        updater.FrameBegin();

        CHECK(reflCam->IsReflectY0());
        CHECK(reflCam->Fov() == doctest::Approx(60.0));
        CHECK(reflCam->Aspect() == doctest::Approx(2.39));
        CHECK(reflCam->GetEye().isApprox(mainCam->GetEye()));
        CHECK(reflCam->GetCenter().isApprox(mainCam->GetCenter()));
        CHECK(reflCam->GetUp().isApprox(mainCam->GetUp()));
    }

    TEST_CASE("Scene::SyncReflectedCamera propagates script fov and lookAt updates and ignores "
              "orthographic active cameras") {
        Scene scene;
        auto  mainCam = std::make_shared<SceneCamera>(16.0f / 9.0f, 0.1f, 1000.0f, 45.0f);
        mainCam->SetDirectLookAt(Eigen::Vector3d(0.0, 4.0, 8.0),
                                 Eigen::Vector3d(0.0, 0.0, 0.0),
                                 Eigen::Vector3d(0.0, 1.0, 0.0));
        auto reflCam = std::make_shared<SceneCamera>(1.0f, 0.1f, 100.0f, 30.0f);
        SyncReflectedCamera(*mainCam, *reflCam);

        scene.cameras["global"]                = mainCam;
        scene.cameras["reflected_perspective"] = reflCam;
        scene.activeCamera                     = mainCam.get();

        // Simulate SceneScript camera.fov + camera.lookAt writes.
        mainCam->SetFov(62.0);
        mainCam->SetDirectLookAt(Eigen::Vector3d(3.0, 6.0, 12.0),
                                 Eigen::Vector3d(1.0, 0.5, -2.0),
                                 Eigen::Vector3d(0.0, 1.0, 0.0));
        scene.SyncReflectedCamera();

        CHECK(reflCam->Fov() == doctest::Approx(62.0));
        CHECK(reflCam->GetEye().isApprox(Eigen::Vector3d(3.0, 6.0, 12.0)));
        CHECK(reflCam->GetCenter().isApprox(Eigen::Vector3d(1.0, 0.5, -2.0)));
        CHECK(reflCam->GetPosition().isApprox(Eigen::Vector3d(3.0, -6.0, 12.0)));
        CHECK(reflCam->IsReflectY0());

        // Switching activeCamera to ortho must not clobber reflected_perspective.
        auto orthoCam      = std::make_shared<SceneCamera>(1920, 1080, -5000.0f, 5000.0f);
        scene.activeCamera = orthoCam.get();
        scene.SyncReflectedCamera();
        CHECK(reflCam->IsPerspective());
        CHECK(reflCam->Fov() == doctest::Approx(62.0));
        CHECK(reflCam->IsReflectY0());
    }
}

TEST_SUITE("ReflectedCamera_ParseGate_Extra") {
    TEST_CASE("perspective scene with camera layer fov and no camera.paths sets "
              "reflected_perspective fov and pose from the camera layer") {
        ensureGlslangInit();
        auto        vfs        = makeReflectionVfs();
        const char* kSceneJson = R"JSON(
{
  "camera": {
    "eye": "0 5 10",
    "center": "0 0 0",
    "up": "0 1 0"
  },
  "general": {
    "clearcolor": "0 0 0",
    "fov": 34.0,
    "nearz": 0.1,
    "farz": 1000.0,
    "orthogonalprojection": null
  },
  "objects": [
    {
      "id": 1,
      "name": "camera",
      "camera": "default",
      "origin": "1 4 8",
      "angles": "0 0 0",
      "fov": 50.0
    },
    {
      "id": 10,
      "name": "grid_floor",
      "model": "models/floor.mdl",
      "origin": "0 0 0",
      "scale": "1 1 1",
      "angles": "0 0 0",
      "visible": true
    }
  ]
}
)JSON";

        audio::SoundManager sm;
        WPUserProperties    props;
        WPSceneParser       parser;
        auto scene = parser.Parse("refl_layer_fov_no_paths", kSceneJson, *vfs, sm, props);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->cameras.count("reflected_perspective") == 1u);

        const auto& refl = *scene->cameras.at("reflected_perspective");
        CHECK(refl.Fov() == doctest::Approx(50.0));
        CHECK(refl.GetEye().isApprox(scene->activeCamera->GetEye()));
        CHECK(refl.GetCenter().isApprox(scene->activeCamera->GetCenter()));
        CHECK(refl.IsReflectY0());
    }

    TEST_CASE("orthographic scene reading _rt_Reflection does not create reflected_perspective") {
        ensureGlslangInit();
        auto        vfs        = makeReflectionVfs();
        const char* kSceneJson = R"JSON(
{
  "camera": {
    "eye": "0 0 1",
    "center": "0 0 0",
    "up": "0 1 0"
  },
  "general": {
    "clearcolor": "0 0 0",
    "orthogonalprojection": { "width": 1280, "height": 720 }
  },
  "objects": [
    {
      "id": 10,
      "name": "grid_floor",
      "model": "models/floor.mdl",
      "origin": "0 0 0",
      "scale": "1 1 1",
      "angles": "0 0 0",
      "visible": true
    }
  ]
}
)JSON";

        audio::SoundManager sm;
        WPUserProperties    props;
        WPSceneParser       parser;
        auto                scene = parser.Parse("refl_ortho_scene", kSceneJson, *vfs, sm, props);
        REQUIRE(scene != nullptr);
        REQUIRE(scene->activeCamera != nullptr);
        CHECK_FALSE(scene->activeCamera->IsPerspective());
        CHECK(scene->cameras.count("reflected_perspective") == 0u);
    }
}

TEST_SUITE("ReflectedCamera_SyncHelper") {
    TEST_CASE("SyncReflectedCamera copies aspect, fov, clip planes, pose, sets ReflectY0, and "
              "aligns floor-plane projection") {
        SceneCamera src(16.0f / 9.0f, 0.25f, 2500.0f, 45.0f);
        src.SetAspect(2.39);
        src.SetFov(60.0);
        src.SetDirectLookAt(Eigen::Vector3d(2.0, 5.0, 9.0),
                            Eigen::Vector3d(-1.0, 1.0, 0.0),
                            Eigen::Vector3d(0.0, 1.0, 0.0));

        SceneCamera refl(1.0f, 0.01f, 100.0f, 34.0f);
        CHECK_FALSE(refl.IsReflectY0());

        SyncReflectedCamera(src, refl);

        CHECK(refl.IsPerspective());
        CHECK(refl.IsReflectY0());
        CHECK(refl.Aspect() == doctest::Approx(2.39));
        CHECK(refl.Fov() == doctest::Approx(60.0));
        CHECK(refl.NearClip() == doctest::Approx(0.25));
        CHECK(refl.FarClip() == doctest::Approx(2500.0));
        CHECK(refl.GetEye().isApprox(src.GetEye()));
        CHECK(refl.GetCenter().isApprox(src.GetCenter()));
        CHECK(refl.GetUp().isApprox(src.GetUp()));
        CHECK(refl.GetPosition().isApprox(Eigen::Vector3d(2.0, -5.0, 9.0)));

        // A floor point (y = 0) must project to the exact same screen X and Z
        // (and negated Y to compensate the Vulkan viewport flip) in both cameras.
        const Eigen::Vector4d floorPt(1.5, 0.0, -2.0, 1.0);
        const Eigen::Vector4d clipMain = src.GetViewProjectionMatrix() * floorPt;
        const Eigen::Vector4d clipRefl = refl.GetViewProjectionMatrix() * floorPt;
        const Eigen::Vector3d ndcMain  = clipMain.head<3>() / clipMain.w();
        const Eigen::Vector3d ndcRefl  = clipRefl.head<3>() / clipRefl.w();
        CHECK(ndcRefl.x() == doctest::Approx(ndcMain.x()));
        CHECK(ndcRefl.y() == doctest::Approx(-ndcMain.y()));
        CHECK(ndcRefl.z() == doctest::Approx(ndcMain.z()));

        // A point at y = +3 above the floor must match the main camera's view of y = -3.
        const Eigen::Vector4d abovePt(1.5, 3.0, -2.0, 1.0);
        const Eigen::Vector4d belowPt(1.5, -3.0, -2.0, 1.0);
        const Eigen::Vector4d vReflAbove = refl.GetViewMatrix() * abovePt;
        const Eigen::Vector4d vMainBelow = src.GetViewMatrix() * belowPt;
        CHECK(vReflAbove.isApprox(vMainBelow));
    }

    TEST_CASE("SyncReflectedCamera skips Update when unchanged so VpEpoch stays stable") {
        SceneCamera src(2.39f, 0.1f, 1000.0f, 55.0f);
        src.SetDirectLookAt(Eigen::Vector3d(0.0, 4.0, 10.0),
                            Eigen::Vector3d(0.0, 0.0, 0.0),
                            Eigen::Vector3d(0.0, 1.0, 0.0));
        SceneCamera refl(1.0f, 0.1f, 100.0f, 34.0f);

        SyncReflectedCamera(src, refl);
        const auto epochAfterFirst = refl.VpEpoch();
        CHECK(epochAfterFirst > 0u);

        SyncReflectedCamera(src, refl);
        CHECK(refl.VpEpoch() == epochAfterFirst);

        src.SetFov(65.0);
        SyncReflectedCamera(src, refl);
        CHECK(refl.VpEpoch() == epochAfterFirst + 1u);
        CHECK(refl.Fov() == doctest::Approx(65.0));
    }

    TEST_CASE("SyncReflectedCamera ignores an orthographic source camera") {
        SceneCamera ortho(1920, 1080, -5000.0f, 5000.0f);
        ortho.Update();

        SceneCamera refl(16.0f / 9.0f, 0.1f, 1000.0f, 50.0f);
        refl.SetReflectY0(true);
        refl.SetDirectLookAt(Eigen::Vector3d(0.0, 5.0, 10.0),
                             Eigen::Vector3d(0.0, 0.0, 0.0),
                             Eigen::Vector3d(0.0, 1.0, 0.0));
        const auto vpBefore = refl.GetViewProjectionMatrix();

        SyncReflectedCamera(ortho, refl);

        CHECK(refl.IsPerspective());
        CHECK(refl.Fov() == doctest::Approx(50.0));
        CHECK(refl.IsReflectY0());
        CHECK(refl.GetViewProjectionMatrix().isApprox(vpBefore));
    }

    TEST_CASE("SyncReflectedCamera mirrors a node-attached perspective camera") {
        SceneCamera src(16.0f / 9.0f, 0.1f, 1000.0f, 52.0f);
        auto        node = std::make_shared<SceneNode>(Eigen::Vector3f(3.0f, 6.0f, 9.0f),
                                                       Eigen::Vector3f(1.0f, 1.0f, 1.0f),
                                                       Eigen::Vector3f::Zero());
        src.AttatchNode(node);

        SceneCamera refl(1.0f, 0.1f, 100.0f, 30.0f);
        SyncReflectedCamera(src, refl);

        CHECK(refl.IsPerspective());
        CHECK(refl.IsReflectY0());
        CHECK(refl.Fov() == doctest::Approx(52.0));
        CHECK(refl.GetPosition().isApprox(Eigen::Vector3d(3.0, -6.0, 9.0)));
    }

    TEST_CASE("ApplyPerspectiveFillModeAspect propagates framebuffer aspect to global, "
              "global_ortho, linked followers, and reflected_perspective") {
        Scene scene;
        auto  gCam = std::make_shared<SceneCamera>(16.0f / 9.0f, 0.1f, 1000.0f, 50.0f);
        gCam->SetDirectLookAt(Eigen::Vector3d(0.0, 5.0, 10.0),
                              Eigen::Vector3d(0.0, 0.0, 0.0),
                              Eigen::Vector3d(0.0, 1.0, 0.0));
        auto orthoCam      = std::make_shared<SceneCamera>(1920, 1080, -5000.0f, 5000.0f);
        auto orthoFollower = std::make_shared<SceneCamera>(2, 1, -1.0f, 1.0f);
        auto perspFollower = std::make_shared<SceneCamera>(16.0f / 9.0f, 0.1f, 1000.0f, 50.0f);
        auto reflCam       = std::make_shared<SceneCamera>(16.0f / 9.0f, 0.1f, 1000.0f, 50.0f);
        SyncReflectedCamera(*gCam, *reflCam);

        scene.cameras["global"]                = gCam;
        scene.cameras["global_ortho"]          = orthoCam;
        scene.cameras["ortho_follower"]        = orthoFollower;
        scene.cameras["persp_follower"]        = perspFollower;
        scene.cameras["reflected_perspective"] = reflCam;
        scene.linkedCameras["global_ortho"]    = { "ortho_follower" };
        scene.linkedCameras["global"]          = { "persp_follower" };
        scene.activeCamera                     = gCam.get();

        const double ultrawide = 3440.0 / 1440.0;
        ApplyPerspectiveFillModeAspect(scene, ultrawide);

        CHECK(gCam->Aspect() == doctest::Approx(ultrawide));
        CHECK(orthoCam->Width() == doctest::Approx(ultrawide));
        CHECK(orthoCam->Height() == doctest::Approx(1.0));
        CHECK(orthoFollower->Width() == doctest::Approx(ultrawide));
        CHECK(perspFollower->Aspect() == doctest::Approx(ultrawide));
        CHECK(reflCam->Aspect() == doctest::Approx(ultrawide));
        CHECK(reflCam->IsReflectY0());

        // Floor point projects to matching screen X under the new ultrawide aspect.
        const Eigen::Vector4d floorPt(2.0, 0.0, -1.0, 1.0);
        const Eigen::Vector4d cMain = gCam->GetViewProjectionMatrix() * floorPt;
        const Eigen::Vector4d cRefl = reflCam->GetViewProjectionMatrix() * floorPt;
        CHECK((cRefl.x() / cRefl.w()) == doctest::Approx(cMain.x() / cMain.w()));
        CHECK((cRefl.y() / cRefl.w()) == doctest::Approx(-(cMain.y() / cMain.w())));
    }
}
