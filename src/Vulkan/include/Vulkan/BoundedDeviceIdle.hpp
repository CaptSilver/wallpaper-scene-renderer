#pragma once

#include "Vulkan/DeviceIdleWait.hpp"
#include "vvk/vulkan_wrapper.hpp"

#include <array>
#include <utility>
#include <vector>

namespace wallpaper::vulkan
{

// vkDeviceWaitIdle with a bound.  An empty batch with a fence goes on the
// graphics queue and, when it is a different VkQueue, on the present queue
// too; queue order makes each fence signal once earlier work has finished.
// See waitIdleBounded for the failure handling.  When the work is not known to
// have finished, the marker fences are moved into *stranded (if given) rather
// than destroyed under a submit that may still be pending.
inline IdleWaitResult waitDeviceIdleBounded(const vvk::Device& device, const vvk::Queue& graphics,
                                            const vvk::Queue&        present,
                                            uint64_t                 wait_ns  = kFenceWaitNs,
                                            std::vector<vvk::Fence>* stranded = nullptr) {
    const bool                two_queues = usesTwoQueues(*graphics, *present);
    std::array<vvk::Fence, 2> fences;
    IdleWaitResult            res = waitIdleBounded(
        [&] {
            return submitQueueMarkers(two_queues, [&](int i) {
                VkResult r = device.CreateFence(
                    VkFenceCreateInfo {
                        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                        .pNext = nullptr,
                        .flags = 0,
                    },
                    fences[i]);
                if (r != VK_SUCCESS) return r;
                VkSubmitInfo empty { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
                return markerQueue(i, graphics, present).Submit(empty, *fences[i]);
            });
        },
        [&](uint64_t t) {
            return waitQueueMarkers(
                two_queues,
                [&](int i, uint64_t ns) {
                    return fences[i].Wait(ns);
                },
                t);
        },
        wait_ns,
        [&] {
            return device.WaitIdle();
        });
    if (! res.settled && stranded != nullptr) {
        for (auto& f : fences)
            if (f) stranded->push_back(std::move(f));
    }
    return res;
}

} // namespace wallpaper::vulkan
