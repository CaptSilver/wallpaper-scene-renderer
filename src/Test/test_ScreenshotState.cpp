#include <doctest.h>

#include "VulkanRender/ScreenshotState.hpp"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

using wallpaper::vulkan::ScreenshotState;
using wallpaper::vulkan::ScreenshotStatus;

TEST_SUITE("ScreenshotState") {
    TEST_CASE("starts pending with no queued request") {
        ScreenshotState state;
        CHECK_FALSE(state.hasPending());
        CHECK_FALSE(state.done());
        CHECK_FALSE(state.ok());
        CHECK(state.status() == ScreenshotStatus::Pending);
        CHECK_FALSE(state.takePending().valid());
    }

    TEST_CASE("successful capture publishes done and ok") {
        ScreenshotState state;
        state.request("out.ppm");
        CHECK(state.hasPending());
        CHECK_FALSE(state.done());
        CHECK_FALSE(state.ok());
        CHECK(state.status() == ScreenshotStatus::Pending);

        std::string capturedPath;
        const bool  ran = state.runIfPending([&](const std::string& path) {
            capturedPath = path;
            CHECK_FALSE(state.hasPending());
            CHECK_FALSE(state.done());
            return true;
        });

        CHECK(ran);
        CHECK(capturedPath == "out.ppm");
        CHECK_FALSE(state.hasPending());
        CHECK(state.done());
        CHECK(state.ok());
        CHECK(state.status() == ScreenshotStatus::Ok);
    }

    TEST_CASE("failed capture publishes done without ok") {
        ScreenshotState state;
        state.request("/nonexistent/dir/x.ppm");

        const bool ran = state.runIfPending([](const std::string&) {
            return false;
        });

        CHECK(ran);
        CHECK(state.done());
        CHECK_FALSE(state.ok());
        CHECK(state.status() == ScreenshotStatus::Failed);
    }

    TEST_CASE("runIfPending is a no-op when nothing is queued") {
        ScreenshotState state;
        bool            called = false;
        const bool      ran    = state.runIfPending([&](const std::string&) {
            called = true;
            return true;
        });
        CHECK_FALSE(ran);
        CHECK_FALSE(called);
        CHECK_FALSE(state.done());
        CHECK_FALSE(state.ok());
    }

    TEST_CASE("a new request resets prior done and ok state") {
        ScreenshotState state;
        state.request("first.ppm");
        CHECK(state.runIfPending([](const std::string&) {
            return true;
        }));
        REQUIRE(state.done());
        REQUIRE(state.ok());

        state.request("second.ppm");
        CHECK(state.hasPending());
        CHECK_FALSE(state.done());
        CHECK_FALSE(state.ok());
        CHECK(state.status() == ScreenshotStatus::Pending);

        // Also resets after a failed attempt.
        CHECK(state.runIfPending([](const std::string&) {
            return false;
        }));
        REQUIRE(state.done());
        REQUIRE_FALSE(state.ok());

        state.request("third.ppm");
        CHECK(state.hasPending());
        CHECK_FALSE(state.done());
        CHECK_FALSE(state.ok());
        CHECK(state.status() == ScreenshotStatus::Pending);
    }

    TEST_CASE("a newer request arriving mid-write drops the stale completion") {
        ScreenshotState state;
        state.request("slow_shot1.ppm");

        // Interleave a second request inside the writer callback: proves both
        // that the mutex is not held during I/O (no deadlock) and that shot 1's
        // completion cannot mark shot 2 done.
        const bool ran1 = state.runIfPending([&](const std::string& path) {
            CHECK(path == "slow_shot1.ppm");
            state.request("shot2.ppm");
            return true;
        });
        CHECK(ran1);
        CHECK(state.hasPending());
        CHECK_FALSE(state.done());
        CHECK_FALSE(state.ok());
        CHECK(state.status() == ScreenshotStatus::Pending);

        std::string secondPath;
        const bool  ran2 = state.runIfPending([&](const std::string& path) {
            secondPath = path;
            return false;
        });
        CHECK(ran2);
        CHECK(secondPath == "shot2.ppm");
        CHECK_FALSE(state.hasPending());
        CHECK(state.done());
        CHECK_FALSE(state.ok());
        CHECK(state.status() == ScreenshotStatus::Failed);
    }

    TEST_CASE("stale sequence number cannot overwrite a later completed result") {
        ScreenshotState state;
        state.request("a.ppm");
        auto claim1 = state.takePending();
        REQUIRE(claim1.valid());

        state.request("b.ppm");
        auto claim2 = state.takePending();
        REQUIRE(claim2.valid());
        CHECK(claim2.seq > claim1.seq);

        CHECK(state.complete(claim2.seq, true));
        CHECK_FALSE(state.complete(claim1.seq, false));
        CHECK_FALSE(state.complete(0, false));
        CHECK(state.done());
        CHECK(state.ok());
        CHECK(state.status() == ScreenshotStatus::Ok);
    }

    TEST_CASE("empty path clears pending request without marking done") {
        ScreenshotState state;
        state.request("queued.ppm");
        REQUIRE(state.hasPending());

        state.request("");
        CHECK_FALSE(state.hasPending());
        CHECK_FALSE(state.done());
        CHECK_FALSE(state.ok());
        CHECK_FALSE(state.takePending().valid());
    }

    TEST_CASE("concurrent requests and completions stay consistent") {
        ScreenshotState   state;
        std::atomic<bool> stop { false };
        std::thread       worker([&] {
            while (! stop.load(std::memory_order_acquire)) {
                state.runIfPending([](const std::string& path) {
                    return path.find("ok") != std::string::npos;
                });
            }
        });

        for (int i = 0; i < 200; ++i) {
            const bool expectOk = (i % 2) == 0;
            state.request(expectOk ? ("ok_" + std::to_string(i)) : ("fail_" + std::to_string(i)));
            while (! state.done()) {
                std::this_thread::yield();
            }
            CHECK(state.ok() == expectOk);
        }

        stop.store(true, std::memory_order_release);
        worker.join();
    }
}
