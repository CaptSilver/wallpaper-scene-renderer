#include <doctest.h>

#include "Timer/FrameTimerResume.hpp"

TEST_SUITE("frame timer resume after a renderer rebuild") {
    struct FakeTimer {
        int  runs { 0 };
        void Run() { runs++; }
    };

    TEST_CASE("a running scene restarts its timer") {
        FakeTimer t;
        wallpaper::RunUnlessStopped(t, false);
        CHECK(t.runs == 1);
    }

    TEST_CASE("a paused scene stays paused") {
        FakeTimer t;
        wallpaper::RunUnlessStopped(t, true);
        CHECK(t.runs == 0);
    }
}
