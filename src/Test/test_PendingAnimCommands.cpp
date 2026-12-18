#include <doctest.h>

#include "Scene/PendingAnimCommands.hpp"

using namespace wallpaper;

namespace
{
PropertyAnimation named(const char* name, bool playing) {
    PropertyAnimation a;
    a.name    = name;
    a.playing = playing;
    return a;
}

EffectAnimCommand deadCommand() { return { 7, 3, "amount", "play" }; }
} // namespace

TEST_SUITE("PendingAnimCommands") {
    TEST_CASE("property commands are drained when the scene has no node animations") {
        PendingAnimCommands                                     q;
        std::unordered_map<i32, std::vector<PropertyAnimation>> none;
        q.pushProperty(1, "pulse", "play");
        q.applyProperty(none);

        // A later scene that does animate that node must not see the old command.
        std::unordered_map<i32, std::vector<PropertyAnimation>> later;
        later[1].push_back(named("pulse", false));
        q.applyProperty(later);
        CHECK_FALSE(later[1][0].playing);
    }

    TEST_CASE("reset drops property commands queued for the previous scene") {
        PendingAnimCommands q;
        q.pushProperty(1, "pulse", "play");
        q.reset();

        std::unordered_map<i32, std::vector<PropertyAnimation>> next;
        next[1].push_back(named("pulse", false));
        q.applyProperty(next);
        CHECK_FALSE(next[1][0].playing);
    }

    TEST_CASE("reset drops effect commands queued for the previous scene") {
        PendingAnimCommands                        q;
        std::vector<Scene::EffectUniformAnimation> anims;
        q.pushEffect(7, 3, "amount", "play");
        q.reset();
        CHECK(q.applyEffect(anims).empty());
    }

    TEST_CASE("an effect miss is reported once until the queue is reset") {
        PendingAnimCommands                        q;
        std::vector<Scene::EffectUniformAnimation> anims;
        const auto                                 c = deadCommand();

        q.pushEffect(c.layerId, c.effectIdx, c.uniform, c.cmd);
        CHECK(q.applyEffect(anims).size() == 1);

        q.pushEffect(c.layerId, c.effectIdx, c.uniform, c.cmd);
        CHECK(q.applyEffect(anims).empty());

        q.reset();
        q.pushEffect(c.layerId, c.effectIdx, c.uniform, c.cmd);
        CHECK(q.applyEffect(anims).size() == 1);
    }

    TEST_CASE("matching property commands play, pause and stop; others are dropped") {
        PendingAnimCommands                                     q;
        std::unordered_map<i32, std::vector<PropertyAnimation>> anims;
        anims[1].push_back(named("pulse", false));
        anims[1][0].time = 2.0;

        q.pushProperty(1, "pulse", "play");
        q.pushProperty(2, "pulse", "stop"); // no such node
        q.pushProperty(1, "other", "stop"); // no such animation
        q.applyProperty(anims);
        CHECK(anims[1][0].playing);
        CHECK(anims[1][0].time == 2.0);

        q.pushProperty(1, "pulse", "pause");
        q.applyProperty(anims);
        CHECK_FALSE(anims[1][0].playing);

        q.pushProperty(1, "pulse", "stop");
        q.applyProperty(anims);
        CHECK(anims[1][0].time == 0.0);
    }
}
