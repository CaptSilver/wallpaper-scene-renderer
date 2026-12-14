#include <doctest.h>

#include <string>

#include "VulkanRender/RecoveryBackoff.hpp"

using namespace std::chrono_literals;
using wallpaper::vulkan::RecoveryBackoff;

namespace
{
const RecoveryBackoff::Clock::time_point kT0 { 1000s };

// Waits out whatever the policy asks for and starts the next rebuild there.
RecoveryBackoff::Clock::time_point rebuildAfterWaiting(RecoveryBackoff&                   b,
                                                       RecoveryBackoff::Clock::time_point now) {
    now += b.remaining(now);
    b.recoveryStarted(now);
    return now;
}
} // namespace

TEST_SUITE("device recovery backoff") {
    TEST_CASE("the first recovery is immediate") {
        RecoveryBackoff b;
        CHECK(b.remaining(kT0) == 0ms);
        CHECK(b.attempts() == 0);
    }

    TEST_CASE("a second recovery right after the first waits a second") {
        RecoveryBackoff b;
        b.recoveryStarted(kT0);
        CHECK(b.attempts() == 1);
        CHECK(b.remaining(kT0) == 1000ms);
        CHECK(b.remaining(kT0 + 400ms) == 600ms);
        CHECK(b.remaining(kT0 + 1000ms) == 0ms);
        CHECK(b.remaining(kT0 + 5s) == 0ms);
    }

    TEST_CASE("consecutive recoveries double the wait") {
        RecoveryBackoff b;
        auto            now = kT0;
        b.recoveryStarted(now);
        const std::chrono::milliseconds expected[] = { 1000ms, 2000ms, 4000ms, 8000ms, 16000ms };
        for (auto want : expected) {
            CAPTURE(want.count());
            CHECK(b.remaining(now) == want);
            now = rebuildAfterWaiting(b, now);
        }
    }

    TEST_CASE("the wait is capped") {
        RecoveryBackoff b;
        auto            now = kT0;
        b.recoveryStarted(now);
        for (int i = 0; i < 12; ++i) now = rebuildAfterWaiting(b, now);
        CHECK(b.remaining(now) == RecoveryBackoff::kCap);
        CHECK(b.remaining(now) == 30000ms);
        // A huge streak must not overflow the shift into a short wait.
        for (int i = 0; i < 200; ++i) b.recoveryStarted(now);
        CHECK(b.remaining(now) == RecoveryBackoff::kCap);
    }

    TEST_CASE("a full stable run of frames resets the schedule") {
        RecoveryBackoff b;
        auto            now = kT0;
        b.recoveryStarted(now);
        now = rebuildAfterWaiting(b, now);
        REQUIRE(b.remaining(now) == 2000ms);

        for (std::uint32_t i = 0; i < RecoveryBackoff::kStableFrames; ++i) b.frameDrawn();
        CHECK(b.attempts() == 0);
        CHECK(b.remaining(now) == 0ms);
        // and the next loss starts from the short wait again
        b.recoveryStarted(now);
        CHECK(b.remaining(now) == 1000ms);
    }

    TEST_CASE("a streak shorter than the stable run does not reset") {
        RecoveryBackoff b;
        auto            now = kT0;
        b.recoveryStarted(now);
        now = rebuildAfterWaiting(b, now);

        for (std::uint32_t i = 0; i + 1 < RecoveryBackoff::kStableFrames; ++i) b.frameDrawn();
        CHECK(b.attempts() == 2);
        CHECK(b.remaining(now) == 2000ms);
    }

    TEST_CASE("a new recovery restarts the stable-frame count") {
        RecoveryBackoff b;
        auto            now = kT0;
        b.recoveryStarted(now);
        for (std::uint32_t i = 0; i + 1 < RecoveryBackoff::kStableFrames; ++i) b.frameDrawn();
        now = rebuildAfterWaiting(b, now);
        // One more frame would have completed the first run's count; the
        // rebuild in between voids it.
        b.frameDrawn();
        CHECK(b.attempts() == 2);
    }

    TEST_CASE("frames drawn with no recovery pending change nothing") {
        RecoveryBackoff b;
        for (int i = 0; i < 500; ++i) b.frameDrawn();
        CHECK(b.attempts() == 0);
        CHECK(b.remaining(kT0) == 0ms);
    }

    TEST_CASE("a fresh backoff owes no rebuild") {
        RecoveryBackoff b;
        CHECK_FALSE(b.pending());
    }

    TEST_CASE("a failed rebuild stays owed until one succeeds") {
        RecoveryBackoff b;
        b.recoveryStarted(kT0);
        b.rebuildFailed();
        CHECK(b.pending());
        // Drawing nothing is not recovery: frames cannot clear the debt.
        for (std::uint32_t i = 0; i < RecoveryBackoff::kStableFrames * 2; ++i) b.frameDrawn();
        CHECK(b.pending());
        b.rebuildSucceeded();
        CHECK_FALSE(b.pending());
    }

    TEST_CASE("a failed rebuild leaves the wait schedule alone") {
        RecoveryBackoff b;
        auto            now = kT0;
        b.recoveryStarted(now);
        b.rebuildFailed();
        CHECK(b.attempts() == 1);
        CHECK(b.remaining(now + 500ms) == 500ms);
        // Each retry that fails again doubles the wait.
        now = rebuildAfterWaiting(b, now);
        b.rebuildFailed();
        CHECK(b.attempts() == 2);
        CHECK(b.remaining(now + 1500ms) == 500ms);
        CHECK(b.remaining(now + 2000ms) == 0ms);
        now = rebuildAfterWaiting(b, now);
        b.rebuildFailed();
        CHECK(b.remaining(now) == 4000ms);
    }

    TEST_CASE("a successful rebuild keeps the attempt count until frames are stable") {
        RecoveryBackoff b;
        b.recoveryStarted(kT0);
        b.rebuildFailed();
        b.rebuildSucceeded();
        CHECK(b.attempts() == 1);
        CHECK(b.remaining(kT0) == 1000ms);
    }

    TEST_CASE("a reported loss names the loss, a stranded fence names the fence") {
        CHECK(std::string(RecoveryBackoff::cause(true, false, false)) == "VK_ERROR_DEVICE_LOST");
        CHECK(std::string(RecoveryBackoff::cause(true, true, false)) ==
              "stranded frame fence (failed submit)");
        CHECK(std::string(RecoveryBackoff::cause(true, false, true)) == "VK_ERROR_DEVICE_LOST");
    }

    TEST_CASE("a retry after a failed init does not blame a device loss") {
        CHECK(std::string(RecoveryBackoff::cause(false, false, true)) ==
              "failed device rebuild (init error)");
    }
}
