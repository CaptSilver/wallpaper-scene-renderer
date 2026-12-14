#include <doctest.h>

#include "EffectUniformAnimation.hpp"
#include "Scene/SceneMesh.h"

#include <memory>

using namespace wallpaper;

namespace
{
PropertyAnimation fadeOut() {
    PropertyAnimation a;
    a.mode      = PropertyAnimMode::Single;
    a.fps       = 1.0f;
    a.length    = 2.0f;
    a.keyframes = { { 0.0f, 1.0f }, { 2.0f, 0.0f } };
    a.playing   = true;
    return a;
}

// A media-cover crossfade: held at 1 until a script plays it, then one second
// (60 frames at 60 fps) down to 0.
PropertyAnimation startPausedCrossfade() {
    PropertyAnimation a;
    a.mode      = PropertyAnimMode::Single;
    a.fps       = 60.0f;
    a.length    = 120.0f;
    a.keyframes = { { -2.0f, 0.972f }, { 0.0f, 1.0f }, { 60.0f, 0.0f }, { 120.0f, 0.0f } };
    a.playing   = false;
    return a;
}

struct CrossfadeFixture {
    std::shared_ptr<SceneMesh>                 mesh = std::make_shared<SceneMesh>();
    std::vector<Scene::EffectUniformAnimation> anims;

    CrossfadeFixture() {
        mesh->AddMaterial(SceneMaterial {});
        mesh->Material()->customShader.constValues["g_Multiply"] = { 1.0f };
        Scene::EffectUniformAnimation a;
        a.mesh      = mesh;
        a.uniform   = "g_Multiply";
        a.constName = "multiply";
        a.layerId   = 326;
        a.effectIdx = 2;
        a.anim      = { { 1.0f }, { { 0, startPausedCrossfade() } } };
        anims.push_back(std::move(a));
    }
    float value() const { return mesh->Material()->customShader.constValues.at("g_Multiply")[0]; }
    bool  playing() const { return anims[0].anim.tracks[0].second.playing; }
};

EffectAnimCommand cmd(const char* c, i32 layer = 326, i32 eff = 2,
                      const char* uniform = "multiply") {
    return { layer, eff, uniform, c };
}
} // namespace

TEST_SUITE("ApplyEffectAnimCommands misses") {
    TEST_CASE("unmatched commands are handed back with their address") {
        CrossfadeFixture               f;
        std::vector<EffectAnimCommand> misses;
        const i32                      n = ApplyEffectAnimCommands(
            f.anims, { cmd("play"), cmd("play", 326, 9, "multiply"), cmd("noop", 1, 1) }, &misses);
        CHECK(n == 1);
        REQUIRE(misses.size() == 1);
        CHECK(misses[0].effectIdx == 9);
        CHECK(misses[0].layerId == 326);
        CHECK(misses[0].uniform == "multiply");
        CHECK(misses[0].cmd == "play");
    }

    TEST_CASE("the miss log reports each layer, effect and uniform once") {
        EffectAnimMissLog log;
        CHECK(log.firstMiss(cmd("play", 326, 9)));
        CHECK_FALSE(log.firstMiss(cmd("stop", 326, 9)));
        CHECK(log.firstMiss(cmd("play", 326, 8)));
        CHECK(log.firstMiss(cmd("play", 327, 9)));
        CHECK(log.firstMiss(cmd("play", 326, 9, "other")));
    }
}

TEST_SUITE("ApplyEffectAnimCommands") {
    TEST_CASE("a start-paused constant holds its first keyframe until a script plays it") {
        CrossfadeFixture f;
        TickEffectUniformAnimations(f.anims, 1.0);
        CHECK(f.value() == doctest::Approx(1.0f));
        CHECK_FALSE(f.playing());

        ApplyEffectAnimCommands(f.anims, { cmd("play") });
        CHECK(f.playing());
        TickEffectUniformAnimations(f.anims, 0.5);
        CHECK(f.value() == doctest::Approx(0.5f));
        TickEffectUniformAnimations(f.anims, 0.5);
        CHECK(f.value() == doctest::Approx(0.0f));
    }

    TEST_CASE("stop rewinds to the first keyframe and flags the uniform for upload") {
        CrossfadeFixture f;
        ApplyEffectAnimCommands(f.anims, { cmd("play") });
        TickEffectUniformAnimations(f.anims, 0.5);
        f.mesh->Material()->customShader.constValuesDirty = false;

        ApplyEffectAnimCommands(f.anims, { cmd("stop") });
        CHECK_FALSE(f.playing());
        CHECK(f.anims[0].anim.tracks[0].second.time == doctest::Approx(0.0));
        CHECK(f.value() == doctest::Approx(1.0f));
        CHECK(f.mesh->Material()->customShader.constValuesDirty);

        TickEffectUniformAnimations(f.anims, 1.0);
        CHECK(f.value() == doctest::Approx(1.0f)); // stopped: stays rewound
    }

    TEST_CASE("stop then play in one batch restarts the fade from the top") {
        CrossfadeFixture f;
        ApplyEffectAnimCommands(f.anims, { cmd("play") });
        TickEffectUniformAnimations(f.anims, 0.8);
        ApplyEffectAnimCommands(f.anims, { cmd("stop"), cmd("play") });
        CHECK(f.playing());
        TickEffectUniformAnimations(f.anims, 0.5);
        CHECK(f.value() == doctest::Approx(0.5f));
    }

    TEST_CASE("pause freezes the fade where it is") {
        CrossfadeFixture f;
        ApplyEffectAnimCommands(f.anims, { cmd("play") });
        TickEffectUniformAnimations(f.anims, 0.25);
        ApplyEffectAnimCommands(f.anims, { cmd("pause") });
        const float held = f.value();
        TickEffectUniformAnimations(f.anims, 1.0);
        CHECK(f.value() == doctest::Approx(held));
        CHECK(held == doctest::Approx(0.75f));
    }

    TEST_CASE("a command addressed to another layer, effect or uniform is ignored") {
        CrossfadeFixture f;
        ApplyEffectAnimCommands(
            f.anims, { cmd("play", 999), cmd("play", 326, 1), cmd("play", 326, 2, "alpha") });
        CHECK_FALSE(f.playing());
    }

    TEST_CASE("commands that match no track are counted, matched ones are not") {
        CrossfadeFixture f;
        CHECK(ApplyEffectAnimCommands(f.anims, { cmd("play") }) == 0);
        CHECK(ApplyEffectAnimCommands(f.anims, { cmd("play", 326, 1), cmd("stop") }) == 1);
        CHECK(ApplyEffectAnimCommands(f.anims, { cmd("rewind", 999) }) == 0); // unknown verb
    }

    TEST_CASE("the GLSL uniform name addresses the same constant as the author's name") {
        CrossfadeFixture f;
        ApplyEffectAnimCommands(f.anims, { cmd("play", 326, 2, "g_Multiply") });
        CHECK(f.playing());
    }

    TEST_CASE("an unknown verb changes nothing") {
        CrossfadeFixture f;
        ApplyEffectAnimCommands(f.anims, { cmd("rewind") });
        CHECK_FALSE(f.playing());
    }
}

TEST_SUITE("TickEffectUniformAnimations") {
    TEST_CASE("a moving curve writes its uniform and marks the material dirty") {
        auto mesh = std::make_shared<SceneMesh>();
        mesh->AddMaterial(SceneMaterial {});
        auto& mat                               = *mesh->Material();
        mat.customShader.constValues["g_Alpha"] = { 1.0f };
        std::vector<Scene::EffectUniformAnimation> anims;
        anims.push_back({ mesh, "g_Alpha", { { 1.0f }, { { 0, fadeOut() } } } });

        TickEffectUniformAnimations(anims, 1.0);
        CHECK(mat.customShader.constValues.at("g_Alpha")[0] == doctest::Approx(0.5f));
        CHECK(mat.customShader.constValuesDirty);
    }

    TEST_CASE("a curve that holds still leaves the material clean") {
        auto mesh = std::make_shared<SceneMesh>();
        mesh->AddMaterial(SceneMaterial {});
        auto& mat                               = *mesh->Material();
        mat.customShader.constValues["g_Alpha"] = { 0.0f };
        std::vector<Scene::EffectUniformAnimation> anims;
        anims.push_back({ mesh, "g_Alpha", { { 0.0f }, { { 0, fadeOut() } } } });
        TickEffectUniformAnimations(anims, 5.0); // jumps to the end: 1 -> 0 is a change
        mat.customShader.constValuesDirty = false;
        TickEffectUniformAnimations(anims, 1.0);
        CHECK_FALSE(mat.customShader.constValuesDirty);
    }

    TEST_CASE("the record keeps a dropped effect's material alive") {
        // An effect discarded after registration (a later pass failed, or its
        // shader did not compile) frees its node; the tick must not write
        // into freed memory.
        std::vector<Scene::EffectUniformAnimation> anims;
        {
            auto mesh = std::make_shared<SceneMesh>();
            mesh->AddMaterial(SceneMaterial {});
            anims.push_back({ mesh, "g_Alpha", { { 1.0f }, { { 0, fadeOut() } } } });
        }
        TickEffectUniformAnimations(anims, 1.0);
        CHECK(anims[0].mesh->Material()->customShader.constValues.at("g_Alpha")[0] ==
              doctest::Approx(0.5f));
    }
}
