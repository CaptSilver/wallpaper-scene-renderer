#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>
#include <functional>

#include "Utils/Logging.h"

namespace wallpaper::vulkan
{

// Per-attempt wait for a fence (10 s).  Every bounded wait in the renderer
// uses it with waitFenceWithRetry, so a GPU that stops answering is given up
// on after the same time everywhere.
constexpr uint64_t kFenceWaitNs { 10ull * 1000u * 1000000u };

// Bounded-retry wrapper for vvk::Fence::Wait.  Used for the per-slot frame
// fences, the scene upload fence, the texture re-upload copy fences and the
// marker fences that stand in for vkDeviceWaitIdle.
// Returns:
//   VK_SUCCESS / VK_SUBOPTIMAL_KHR - fence retired (or sub-success).
//   VK_ERROR_DEVICE_LOST          - retries exhausted (operational timeout
//                                   promoted to terminal so the caller's
//                                   VVK_CHECK_DEVICE_LOST routes through
//                                   the existing device-lost recovery path
//                                   instead of leaking the frame).
//   Any other VkResult            - passthrough from the underlying Wait
//                                   (genuine driver error, not TIMEOUT).
//
// The Vulkan spec treats VK_TIMEOUT as an *operational* result ("GPU isn't
// done yet") - retry is the correct response, not an abort.  3 retries at
// 10s each = 30s total before promotion to DEVICE_LOST.  In normal desktop
// use the GPU is never 10 s behind; under gaming + video encoding +
// wallpaper coexistence, sustained starvation can briefly hit it.
//
// Pure-callable signature (takes std::function<VkResult(uint64_t)> rather
// than a real vvk::Fence&) so the retry policy is unit-testable without a
// Vulkan device.  Production callers wrap fence.Wait in a lambda.
// Defined inline so the Vulkan layer (TextureCache) can use it without
// linking against the render library that depends on it.
inline VkResult waitFenceWithRetry(const std::function<VkResult(uint64_t)>& wait_fn,
                                   uint64_t wait_ns, int max_retries = 3) {
    for (int i = 0; i < max_retries; ++i) {
        VkResult r = wait_fn(wait_ns);
        if (r != VK_TIMEOUT) return r;
        LOG_INFO("vk fence wait timed out (%d/%d) - retrying", i + 1, max_retries);
    }
    LOG_ERROR("vk fence wait exhausted retries (%d * %llu ns); treating as device-lost",
              max_retries,
              (unsigned long long)wait_ns);
    return VK_ERROR_DEVICE_LOST;
}

// Wait for the one-shot upload fence at scene compile.  A persistent timeout
// comes back as VK_ERROR_DEVICE_LOST so the caller's VVK_CHECK_DEVICE_LOST
// flags the device and recovery recompiles the scene.  For any other failure
// the submit may still be pending, and the caller destroys the fence on
// return, so idle_fn drains the queue first.  It is skipped for DEVICE_LOST:
// the device is about to be rebuilt, and an unbounded idle wait would hang on
// the GPU that just stopped answering.  A DEVICE_LOST coming back from the
// drain itself is returned in place of the original error.
inline VkResult waitUploadFenceOrIdle(const std::function<VkResult(uint64_t)>& wait_fn,
                                      uint64_t wait_ns, const std::function<VkResult()>& idle_fn) {
    VkResult r = waitFenceWithRetry(wait_fn, wait_ns);
    if (r != VK_SUCCESS && r != VK_ERROR_DEVICE_LOST) {
        if (idle_fn() == VK_ERROR_DEVICE_LOST) return VK_ERROR_DEVICE_LOST;
    }
    return r;
}

// Whether a scene compile that has just returned left the renderer with nothing
// to draw and no recovery on its way.  compileRenderGraph returns early on a
// failed command-buffer Begin/End, fence creation, or a Submit that fails
// without DEVICE_LOST; none of those flag the device, and drawFrame skips every
// frame while the pass is unloaded.  A device loss is excluded because the
// loss recovery already rebuilds and reloads.
inline bool sceneLoadNeedsRecovery(bool pass_loaded, bool device_lost) {
    return ! pass_loaded && ! device_lost;
}

} // namespace wallpaper::vulkan
