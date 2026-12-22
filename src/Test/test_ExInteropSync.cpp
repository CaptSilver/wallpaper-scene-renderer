#include <doctest.h>

#include "Swapchain/ExInteropSync.hpp"

using wallpaper::ExInprogressWait;
using wallpaper::ExSemaphoreImportsUsable;
using wallpaper::InteropSyncEnabled;
using wallpaper::PlanExSubmitSync;

TEST_SUITE("ExInteropSync") {
    TEST_CASE("with sync off a submit waits on and signals nothing") {
        for (auto wait : { ExInprogressWait::None,
                           ExInprogressWait::Release,
                           ExInprogressWait::DrainRenderDone }) {
            auto plan = PlanExSubmitSync(wait, false);
            CHECK_FALSE(plan.wait_release);
            CHECK_FALSE(plan.drain_submit);
            CHECK_FALSE(plan.signal_render_done);
        }
    }

    TEST_CASE("with sync on every submit signals the image's render-done") {
        for (auto wait : { ExInprogressWait::None,
                           ExInprogressWait::Release,
                           ExInprogressWait::DrainRenderDone }) {
            CHECK(PlanExSubmitSync(wait, true).signal_render_done);
        }
    }

    TEST_CASE("an image that was never presented is rendered without waiting") {
        auto plan = PlanExSubmitSync(ExInprogressWait::None, true);
        CHECK_FALSE(plan.wait_release);
        CHECK_FALSE(plan.drain_submit);
    }

    TEST_CASE("an image the consumer retired waits for its release only") {
        auto plan = PlanExSubmitSync(ExInprogressWait::Release, true);
        CHECK(plan.wait_release);
        CHECK_FALSE(plan.drain_submit);
    }

    TEST_CASE("a dropped frame's render-done is drained in its own submit ahead of the frame") {
        auto plan = PlanExSubmitSync(ExInprogressWait::DrainRenderDone, true);
        CHECK(plan.drain_submit);
        CHECK_FALSE(plan.wait_release);
        // The frame itself only signals, so it is not held up behind the drain.
        CHECK(plan.signal_render_done);
    }

    TEST_CASE("only a dropped frame's image needs a drain submit") {
        CHECK_FALSE(PlanExSubmitSync(ExInprogressWait::Release, true).drain_submit);
        CHECK_FALSE(PlanExSubmitSync(ExInprogressWait::None, true).drain_submit);
        CHECK_FALSE(PlanExSubmitSync(ExInprogressWait::DrainRenderDone, false).drain_submit);
    }

    TEST_CASE("sync is on when GL can import semaphores and nothing turns it off") {
        CHECK(InteropSyncEnabled(true, nullptr));
        CHECK(InteropSyncEnabled(true, ""));
        CHECK(InteropSyncEnabled(true, "1"));
    }

    TEST_CASE("WEKDE_INTEROP_SYNC=0 turns sync off") { CHECK_FALSE(InteropSyncEnabled(true, "0")); }

    TEST_CASE("sync stays off when GL cannot import semaphores, whatever the variable says") {
        CHECK_FALSE(InteropSyncEnabled(false, nullptr));
        CHECK_FALSE(InteropSyncEnabled(false, "1"));
    }

    TEST_CASE("imports are usable when every held fd imported to a semaphore") {
        CHECK(ExSemaphoreImportsUsable(true, 3, true, 4));
        CHECK(ExSemaphoreImportsUsable(false, 0, false, 0));
        CHECK(ExSemaphoreImportsUsable(true, 3, false, 0));
        CHECK(ExSemaphoreImportsUsable(false, 0, true, 4));
    }

    TEST_CASE("imports are unusable when a held fd failed to import") {
        CHECK_FALSE(ExSemaphoreImportsUsable(true, 0, true, 4));
        CHECK_FALSE(ExSemaphoreImportsUsable(true, 3, true, 0));
        CHECK_FALSE(ExSemaphoreImportsUsable(true, 0, true, 0));
        CHECK_FALSE(ExSemaphoreImportsUsable(true, 0, false, 0));
        CHECK_FALSE(ExSemaphoreImportsUsable(false, 0, true, 0));
    }
}
