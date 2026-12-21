#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>
#include <functional>

#include "Vulkan/FenceWaitRetry.hpp"

namespace wallpaper::vulkan
{

// Result of a bounded idle wait.  device_lost is the caller's cue to treat the
// device as gone; it is true only for DEVICE_LOST (reported by the driver or
// synthesised when the retries run out), never for other failures.
// settled says the queued work is known to have finished: the marker retired,
// or it failed some other way and the drain that followed succeeded.  When it
// is false the work may still be running and nothing it uses may be reused.
struct IdleWaitResult {
    VkResult result;
    bool     device_lost;
    bool     settled;
};

// Bounded replacement for vkDeviceWaitIdle, which has no timeout and so
// blocks forever on a GPU that really hung.  The caller submits an empty
// batch with a fence on each queue that may hold work (submit_fn); queue
// order makes the fence signal once everything queued before it has
// finished, and the wait goes through waitFenceWithRetry.
//
// When the marker fails some other way (out of memory, a wait error) the work
// may still be running, so idle_fn drains the device before the caller
// destroys anything; a DEVICE_LOST from the drain is reported as lost.
// idle_fn is not called for DEVICE_LOST: the device is about to be rebuilt and
// an unbounded wait would hang on the GPU that stopped answering.
//
// Callable-based (no vvk types) so it is testable without a device.
inline IdleWaitResult waitIdleBounded(const std::function<VkResult()>&         submit_fn,
                                      const std::function<VkResult(uint64_t)>& wait_fn,
                                      uint64_t wait_ns, const std::function<VkResult()>& idle_fn) {
    VkResult r = submit_fn();
    if (r == VK_SUCCESS) r = waitFenceWithRetry(wait_fn, wait_ns);
    if (r == VK_SUCCESS) return { r, false, true };
    if (r == VK_ERROR_DEVICE_LOST) return { r, true, false };
    VkResult drained = idle_fn();
    if (drained == VK_ERROR_DEVICE_LOST) return { drained, true, false };
    return { r, false, drained == VK_SUCCESS };
}

// Whether a device idle wait can be skipped.  The loss verdict usually comes
// from a fence wait that ran out of retries, and skipping saves another 30 s
// of waiting on a GPU that is not answering.  A frame fence or re-upload copy
// that was given up on is different: the device stays usable with work
// possibly still running, so that case still waits.
inline bool idleWaitSkippable(bool device_lost, bool fence_stranded) {
    return device_lost && ! fence_stranded;
}

// Whether the present queue needs its own marker: only when it is a different
// VkQueue from the graphics queue.
template<typename Q>
inline bool usesTwoQueues(const Q& graphics, const Q& present) {
    return graphics != present;
}

// The queue marker i goes on: 0 is graphics, 1 is present.
template<typename Q>
inline const Q& markerQueue(int i, const Q& graphics, const Q& present) {
    return i == 0 ? graphics : present;
}

// One empty-batch marker per queue that may hold work: the graphics queue
// always, the present queue too when it is a different VkQueue.  submit(i) and
// wait(i, ns) act on marker i (0 graphics, 1 present).  Stops at the first
// failure; markers already submitted are covered by the caller's drain.
inline VkResult submitQueueMarkers(bool two_queues, const std::function<VkResult(int)>& submit) {
    VkResult r = submit(0);
    if (r == VK_SUCCESS && two_queues) r = submit(1);
    return r;
}
inline VkResult waitQueueMarkers(bool                                          two_queues,
                                 const std::function<VkResult(int, uint64_t)>& wait, uint64_t ns) {
    VkResult r = wait(0, ns);
    if (r == VK_SUCCESS && two_queues) r = wait(1, ns);
    return r;
}

// Sticky "stop using this resource" latch for a bounded wait that gave up.
// A copy that may still be running owns the staging buffers and command buffer
// it was recorded with, so once its completion is unconfirmed, nothing is
// allowed to reuse them.  The owner checks allowed() before touching them
// rather than relying on its callers to act on a returned error.
class WaitFailureLatch {
public:
    bool allowed() const { return ! m_tripped; }
    // Records an idle wait's outcome.  Returns true when the work may still be
    // running (the caller must keep whatever it uses alive).  A failure that
    // was drained is not a reason to refuse later uses.
    bool note(const IdleWaitResult& r) {
        if (r.settled) return false;
        m_tripped = true;
        return true;
    }

private:
    bool m_tripped { false };
};

} // namespace wallpaper::vulkan
