#include <doctest.h>

#include "Vulkan/DeviceIdleWait.hpp"
#include <vulkan/vulkan.h>

using wallpaper::vulkan::IdleWaitResult;
using wallpaper::vulkan::idleWaitSkippable;
using wallpaper::vulkan::markerQueue;
using wallpaper::vulkan::submitQueueMarkers;
using wallpaper::vulkan::usesTwoQueues;
using wallpaper::vulkan::WaitFailureLatch;
using wallpaper::vulkan::waitIdleBounded;
using wallpaper::vulkan::waitQueueMarkers;

namespace
{
struct Calls {
    int submits { 0 };
    int waits { 0 };
    int idles { 0 };
};

IdleWaitResult run(Calls& c, VkResult submit, VkResult wait, VkResult idle) {
    return waitIdleBounded(
        [&] {
            c.submits++;
            return submit;
        },
        [&](uint64_t) {
            c.waits++;
            return wait;
        },
        1000,
        [&] {
            c.idles++;
            return idle;
        });
}
} // namespace

TEST_SUITE("VulkanRender bounded idle wait") {
    TEST_CASE("success once the marker fence retires, device not flagged") {
        Calls c;
        auto  r = run(c, VK_SUCCESS, VK_SUCCESS, VK_SUCCESS);
        CHECK(r.result == VK_SUCCESS);
        CHECK_FALSE(r.device_lost);
        CHECK(r.settled);
        CHECK(c.submits == 1);
        CHECK(c.idles == 0);
    }

    TEST_CASE("a fence that never signals is flagged lost after bounded retries") {
        Calls c;
        auto  r = run(c, VK_SUCCESS, VK_TIMEOUT, VK_SUCCESS);
        CHECK(r.result == VK_ERROR_DEVICE_LOST);
        CHECK(r.device_lost);
        CHECK_FALSE(r.settled);
        CHECK(c.waits == 3);
        // An unbounded idle here would hang on the GPU that stopped answering.
        CHECK(c.idles == 0);
    }

    TEST_CASE("a marker submit that reports DEVICE_LOST is flagged lost without waiting") {
        Calls c;
        auto  r = run(c, VK_ERROR_DEVICE_LOST, VK_SUCCESS, VK_SUCCESS);
        CHECK(r.result == VK_ERROR_DEVICE_LOST);
        CHECK(r.device_lost);
        CHECK_FALSE(r.settled);
        CHECK(c.waits == 0);
        CHECK(c.idles == 0);
    }

    TEST_CASE("a marker submit that fails otherwise drains the device, settled, not lost") {
        Calls c;
        auto  r = run(c, VK_ERROR_OUT_OF_HOST_MEMORY, VK_SUCCESS, VK_SUCCESS);
        CHECK(r.result == VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK_FALSE(r.device_lost);
        CHECK(r.settled);
        CHECK(c.waits == 0);
        CHECK(c.idles == 1);
    }

    TEST_CASE("a non-lost wait error drains the device, settled, not lost") {
        Calls c;
        auto  r = run(c, VK_SUCCESS, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_SUCCESS);
        CHECK(r.result == VK_ERROR_OUT_OF_DEVICE_MEMORY);
        CHECK_FALSE(r.device_lost);
        CHECK(r.settled);
        CHECK(c.idles == 1);
    }

    TEST_CASE("a drain that reports DEVICE_LOST flags the device lost") {
        Calls c;
        auto  r = run(c, VK_ERROR_OUT_OF_HOST_MEMORY, VK_SUCCESS, VK_ERROR_DEVICE_LOST);
        CHECK(r.result == VK_ERROR_DEVICE_LOST);
        CHECK(r.device_lost);
        CHECK_FALSE(r.settled);
    }

    TEST_CASE("a drain that fails otherwise leaves the work unsettled") {
        Calls c;
        auto  r = run(c, VK_ERROR_OUT_OF_HOST_MEMORY, VK_SUCCESS, VK_ERROR_OUT_OF_DEVICE_MEMORY);
        CHECK(r.result == VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK_FALSE(r.device_lost);
        CHECK_FALSE(r.settled);
    }
}

TEST_SUITE("VulkanRender idle wait skipping") {
    TEST_CASE("a lost device with no stranded fence needs no wait") {
        CHECK(idleWaitSkippable(true, false));
    }
    TEST_CASE("a healthy device is waited on") {
        CHECK_FALSE(idleWaitSkippable(false, false));
        CHECK_FALSE(idleWaitSkippable(false, true));
    }
    TEST_CASE("a stranded frame fence still waits, the other slot may be running") {
        CHECK_FALSE(idleWaitSkippable(true, true));
    }
}

TEST_SUITE("VulkanRender queue markers") {
    TEST_CASE("the present queue gets its own marker only when it is a different queue") {
        int a = 1, b = 2;
        CHECK(usesTwoQueues(&a, &b));
        CHECK_FALSE(usesTwoQueues(&a, &a));
    }
    TEST_CASE("marker 0 goes on the graphics queue and marker 1 on the present queue") {
        int g = 1, p = 2;
        CHECK(&markerQueue(0, g, p) == &g);
        CHECK(&markerQueue(1, g, p) == &p);
    }
    TEST_CASE("one queue submits and waits on one marker") {
        int  submitted = 0;
        int  waited    = 0;
        auto s         = submitQueueMarkers(false, [&](int i) {
            CHECK(i == 0);
            submitted++;
            return VK_SUCCESS;
        });
        auto w         = waitQueueMarkers(
            false,
            [&](int i, uint64_t) {
                CHECK(i == 0);
                waited++;
                return VK_SUCCESS;
            },
            5);
        CHECK(s == VK_SUCCESS);
        CHECK(w == VK_SUCCESS);
        CHECK(submitted == 1);
        CHECK(waited == 1);
    }

    TEST_CASE("two queues submit and wait on both markers") {
        int  submitted = 0;
        int  waited    = 0;
        auto s         = submitQueueMarkers(true, [&](int) {
            submitted++;
            return VK_SUCCESS;
        });
        auto w         = waitQueueMarkers(
            true,
            [&](int, uint64_t ns) {
                CHECK(ns == 5);
                waited++;
                return VK_SUCCESS;
            },
            5);
        CHECK(s == VK_SUCCESS);
        CHECK(w == VK_SUCCESS);
        CHECK(submitted == 2);
        CHECK(waited == 2);
    }

    TEST_CASE("a failed graphics marker stops before the present marker") {
        int  submitted = 0;
        int  waited    = 0;
        auto s         = submitQueueMarkers(true, [&](int) {
            submitted++;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        });
        auto w         = waitQueueMarkers(
            true,
            [&](int, uint64_t) {
                waited++;
                return VK_TIMEOUT;
            },
            5);
        CHECK(s == VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK(w == VK_TIMEOUT);
        CHECK(submitted == 1);
        CHECK(waited == 1);
    }

    TEST_CASE("a present marker failure is reported") {
        auto s = submitQueueMarkers(true, [](int i) {
            return i == 1 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
        });
        auto w = waitQueueMarkers(
            true,
            [](int i, uint64_t) {
                return i == 1 ? VK_TIMEOUT : VK_SUCCESS;
            },
            5);
        CHECK(s == VK_ERROR_DEVICE_LOST);
        CHECK(w == VK_TIMEOUT);
    }
}

TEST_SUITE("VulkanRender wait failure latch") {
    TEST_CASE("an unsettled wait latches and later uses are refused") {
        WaitFailureLatch latch;
        CHECK(latch.allowed());
        CHECK_FALSE(latch.note({ VK_SUCCESS, false, true }));
        CHECK(latch.allowed());
        CHECK(latch.note({ VK_ERROR_DEVICE_LOST, true, false }));
        CHECK_FALSE(latch.allowed());
        // A later success does not clear it: the earlier copy may still run.
        latch.note({ VK_SUCCESS, false, true });
        CHECK_FALSE(latch.allowed());
    }

    TEST_CASE("a failure that was drained does not latch") {
        WaitFailureLatch latch;
        CHECK_FALSE(latch.note({ VK_ERROR_OUT_OF_HOST_MEMORY, false, true }));
        CHECK(latch.allowed());
    }

    TEST_CASE("a failure whose drain also failed latches") {
        WaitFailureLatch latch;
        CHECK(latch.note({ VK_ERROR_OUT_OF_HOST_MEMORY, false, false }));
        CHECK_FALSE(latch.allowed());
    }
}
