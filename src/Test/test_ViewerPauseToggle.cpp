#include <doctest.h>

#include "../../standalone_view/pause_toggle.hpp"

namespace
{
struct FakeTarget {
    int  pauses { 0 };
    int  plays { 0 };
    void pause() { ++pauses; }
    void play() { ++plays; }
};
} // namespace

TEST_SUITE("standalone_view::pause_toggle") {
    TEST_CASE("first toggle pauses the target and reports paused") {
        FakeTarget t;
        bool       paused = false;
        paused            = TogglePause(t, paused);
        CHECK(paused);
        CHECK(t.pauses == 1);
        CHECK(t.plays == 0);
    }

    TEST_CASE("second toggle resumes the target and reports running") {
        FakeTarget t;
        bool       paused = true;
        paused            = TogglePause(t, paused);
        CHECK_FALSE(paused);
        CHECK(t.pauses == 0);
        CHECK(t.plays == 1);
    }

    TEST_CASE("state and calls stay in step over repeated toggles") {
        FakeTarget t;
        bool       paused = false;
        for (int i = 1; i <= 5; ++i) {
            paused = TogglePause(t, paused);
            CHECK(paused == (i % 2 == 1));
            CHECK(t.pauses == (i + 1) / 2);
            CHECK(t.plays == i / 2);
        }
    }
}
