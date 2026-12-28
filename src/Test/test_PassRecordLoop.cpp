#include <doctest.h>

#include "VulkanRender/PassRecordLoop.h"
#include "Utils/Logging.h"

#include <string>
#include <string_view>
#include <vector>

using wallpaper::vulkan::FirstFrameDump;
using wallpaper::vulkan::PassDiagCounters;
using wallpaper::vulkan::PassRecordOps;
using wallpaper::vulkan::runPassRecordLoop;
using wallpaper::vulkan::runPendingReadback;
using wallpaper::vulkan::VulkanPass;

namespace
{

class TestPass : public VulkanPass {
public:
    TestPass(std::string name, bool ready): m_name(std::move(name)) { setPrepared(ready); }
    const std::string& name() const { return m_name; }

    void prepare(wallpaper::Scene&, const wallpaper::vulkan::Device&,
                 wallpaper::vulkan::RenderingResources&) override {}
    void execute(const wallpaper::vulkan::Device&,
                 wallpaper::vulkan::RenderingResources&) override {}
    void destory(const wallpaper::vulkan::Device&,
                 wallpaper::vulkan::RenderingResources&) override {}

private:
    std::string m_name;
};

struct CapturedLog {
    int         level;
    std::string message;
};

struct LogSinkGuard {
    LogSinkGuard() {
        entries().clear();
        wallpaper_log_test::setSink(&append);
    }
    ~LogSinkGuard() { wallpaper_log_test::setSink(nullptr); }

    LogSinkGuard(const LogSinkGuard&)            = delete;
    LogSinkGuard& operator=(const LogSinkGuard&) = delete;

    static std::vector<CapturedLog>& entries() {
        static std::vector<CapturedLog> v;
        return v;
    }
    static void append(int level, const char* msg) { entries().push_back({ level, msg }); }

    static int countLevelContaining(int level, std::string_view needle) {
        int n = 0;
        for (const auto& e : entries()) {
            if (e.level == level && e.message.find(needle) != std::string::npos) n++;
        }
        return n;
    }
};

struct LogInfoGuard {
    explicit LogInfoGuard(bool enabled): prev(wallpaper::LogInfoEnabled()) {
        wallpaper::SetLogInfoEnabled(enabled);
    }
    ~LogInfoGuard() { wallpaper::SetLogInfoEnabled(prev); }
    bool prev;
};

} // namespace

TEST_SUITE("PassRecordLoop") {
    TEST_CASE("runs state reset and residency before executing prepared passes in order") {
        TestPass                 p0("pre", true);
        TestPass                 p1("unprepared", false);
        TestPass                 p2("fin", true);
        std::vector<VulkanPass*> passes { &p0, &p1, &p2 };

        PassDiagCounters         diag {};
        bool                     group_abandoned = false;
        FirstFrameDump           first_frame {};
        std::vector<std::string> events;

        const auto counts = runPassRecordLoop(
            PassRecordOps {
                .reset_frame_state =
                    [&]() {
                        events.emplace_back("reset");
                    },
                .residency_step =
                    [&]() {
                        events.emplace_back("residency");
                    },
                .execute_pass =
                    [&](VulkanPass& pass) {
                        events.push_back("pass:" + static_cast<TestPass&>(pass).name());
                    },
            },
            passes,
            diag,
            group_abandoned,
            first_frame,
            "render frame");

        CHECK(counts.executed == 2);
        CHECK(counts.skipped == 1);
        CHECK(counts.total == 3u);
        REQUIRE(events.size() == 4u);
        CHECK(events[0] == "reset");
        CHECK(events[1] == "residency");
        CHECK(events[2] == "pass:pre");
        CHECK(events[3] == "pass:fin");
    }

    TEST_CASE(
        "resets exec_pass, copies exec_frame before incrementing, and clears group_abandoned") {
        TestPass                 p0("only", true);
        std::vector<VulkanPass*> passes { &p0 };

        PassDiagCounters diag {};
        diag.exec_pass                 = 9;
        diag.exec_frame                = 99;
        bool           group_abandoned = true;
        FirstFrameDump first_frame {};
        first_frame.frame = 3;

        int  seen_exec_pass_at_reset  = -1;
        int  seen_exec_frame_at_reset = -1;
        bool seen_abandoned_at_reset  = true;

        int  seen_exec_pass_at_exec  = -1;
        int  seen_exec_frame_at_exec = -1;
        bool seen_abandoned_at_exec  = true;

        auto run_once = [&]() {
            return runPassRecordLoop(PassRecordOps {
                                         .reset_frame_state =
                                             [&]() {
                                                 seen_exec_pass_at_reset  = diag.exec_pass;
                                                 seen_exec_frame_at_reset = diag.exec_frame;
                                                 seen_abandoned_at_reset  = group_abandoned;
                                             },
                                         .residency_step =
                                             []() {
                                             },
                                         .execute_pass =
                                             [&](VulkanPass&) {
                                                 seen_exec_pass_at_exec  = diag.exec_pass;
                                                 seen_exec_frame_at_exec = diag.exec_frame;
                                                 seen_abandoned_at_exec  = group_abandoned;
                                                 diag.exec_pass++;
                                                 group_abandoned = true;
                                             },
                                     },
                                     passes,
                                     diag,
                                     group_abandoned,
                                     first_frame,
                                     "render frame");
        };

        run_once();
        CHECK(seen_exec_pass_at_reset == 0);
        CHECK(seen_exec_frame_at_reset == 3);
        CHECK_FALSE(seen_abandoned_at_reset);
        CHECK(seen_exec_pass_at_exec == 0);
        CHECK(seen_exec_frame_at_exec == 3);
        CHECK_FALSE(seen_abandoned_at_exec);
        CHECK(first_frame.frame == 4);
        CHECK(diag.exec_pass == 1);
        CHECK(group_abandoned);

        // Next frame must clear the dirty exec_pass and group_abandoned from
        // the previous frame and expose the incremented frame counter.
        run_once();
        CHECK(seen_exec_pass_at_exec == 0);
        CHECK(seen_exec_frame_at_exec == 4);
        CHECK_FALSE(seen_abandoned_at_exec);
        CHECK(first_frame.frame == 5);
    }

    TEST_CASE("logs first-frame summary once under label and re-arms after reset") {
        TestPass                 p0("a", true);
        TestPass                 p1("b", false);
        TestPass                 p2("c", true);
        std::vector<VulkanPass*> passes { &p0, &p1, &p2 };

        PassDiagCounters diag {};
        bool             group_abandoned = false;
        FirstFrameDump   first_frame {};

        const PassRecordOps noop_ops {
            .reset_frame_state =
                []() {
                },
            .residency_step =
                []() {
                },
            .execute_pass =
                [](VulkanPass&) {
                },
        };

        LogInfoGuard info_on(true);
        {
            LogSinkGuard logs;
            runPassRecordLoop(
                noop_ops, passes, diag, group_abandoned, first_frame, "render frame (offscreen)");
            CHECK(LogSinkGuard::countLevelContaining(LOGLEVEL_INFO,
                                                     "render frame (offscreen): 2 passes executed, "
                                                     "1 skipped (not prepared), 3 total") == 1);
        }
        {
            LogSinkGuard logs;
            runPassRecordLoop(
                noop_ops, passes, diag, group_abandoned, first_frame, "render frame (offscreen)");
            CHECK(LogSinkGuard::countLevelContaining(LOGLEVEL_INFO, "passes executed") == 0);
        }

        first_frame.reset();
        {
            LogSinkGuard logs;
            runPassRecordLoop(noop_ops, passes, diag, group_abandoned, first_frame, "render frame");
            CHECK(diag.exec_frame == 0);
            CHECK(LogSinkGuard::countLevelContaining(
                      LOGLEVEL_INFO,
                      "render frame: 2 passes executed, 1 skipped (not prepared), 3 total") == 1);
        }
    }

    TEST_CASE("handles an empty pass list cleanly") {
        std::vector<VulkanPass*> passes;
        PassDiagCounters         diag {};
        bool                     group_abandoned = true;
        FirstFrameDump           first_frame {};
        int                      reset_calls     = 0;
        int                      residency_calls = 0;

        const auto counts = runPassRecordLoop(PassRecordOps {
                                                  .reset_frame_state =
                                                      [&]() {
                                                          reset_calls++;
                                                      },
                                                  .residency_step =
                                                      [&]() {
                                                          residency_calls++;
                                                      },
                                                  .execute_pass =
                                                      [](VulkanPass&) {
                                                      },
                                              },
                                              passes,
                                              diag,
                                              group_abandoned,
                                              first_frame,
                                              "render frame");

        CHECK(counts.executed == 0);
        CHECK(counts.skipped == 0);
        CHECK(counts.total == 0u);
        CHECK(reset_calls == 1);
        CHECK(residency_calls == 1);
        CHECK_FALSE(group_abandoned);
        CHECK(first_frame.frame == 1);
    }
}

TEST_SUITE("PendingReadback") {
    TEST_CASE("skips fence wait and capture callback when no readback is pending") {
        int wait_calls    = 0;
        int capture_calls = 0;

        const VkResult res = runPendingReadback(
            false,
            [&]() {
                wait_calls++;
                return VK_SUCCESS;
            },
            [&]() {
                capture_calls++;
            });

        CHECK(res == VK_SUCCESS);
        CHECK(wait_calls == 0);
        CHECK(capture_calls == 0);
    }

    TEST_CASE("waits on fence before running capture callback when readback is pending") {
        std::vector<std::string> events;

        const VkResult res = runPendingReadback(
            true,
            [&]() {
                events.emplace_back("wait");
                return VK_SUCCESS;
            },
            [&]() {
                events.emplace_back("capture");
            });

        CHECK(res == VK_SUCCESS);
        REQUIRE(events.size() == 2u);
        CHECK(events[0] == "wait");
        CHECK(events[1] == "capture");
    }

    TEST_CASE("treats VK_SUBOPTIMAL_KHR from fence wait as success and runs capture") {
        int capture_calls = 0;

        const VkResult res = runPendingReadback(
            true,
            []() {
                return VK_SUBOPTIMAL_KHR;
            },
            [&]() {
                capture_calls++;
            });

        CHECK(res == VK_SUCCESS);
        CHECK(capture_calls == 1);
    }

    TEST_CASE("skips capture callback and propagates error when fence wait fails") {
        int capture_calls = 0;

        const VkResult lost = runPendingReadback(
            true,
            []() {
                return VK_ERROR_DEVICE_LOST;
            },
            [&]() {
                capture_calls++;
            });
        CHECK(lost == VK_ERROR_DEVICE_LOST);
        CHECK(capture_calls == 0);

        const VkResult oom = runPendingReadback(
            true,
            []() {
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            },
            [&]() {
                capture_calls++;
            });
        CHECK(oom == VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK(capture_calls == 0);
    }
}
