#pragma once

#include <vulkan/vulkan.h>

#include "RenderDiagState.hpp"
#include "VulkanPass.hpp"
#include "Utils/Logging.h"

#include <cstddef>
#include <functional>
#include <span>

namespace wallpaper::vulkan
{

struct PassRecordCounts {
    int         executed { 0 };
    int         skipped { 0 };
    std::size_t total { 0 };
};

// Callbacks for the shared per-frame pass-record body, letting the ordering
// and per-frame state resets stay unit-testable without a Vulkan device.
struct PassRecordOps {
    // Resets per-frame render tracking (depth-init set, rewritten-frame sets)
    // before residencyStep and pass execution.
    std::function<void()> reset_frame_state;
    // Runs the per-frame render-target residency step before executing passes.
    std::function<void()> residency_step;
    // Records commands for one prepared pass.
    std::function<void(VulkanPass&)> execute_pass;
};

// Shared pass-record body for both drawFrameSwapchain and drawFrameOffscreen.
// Resets per-frame diagnostic/group/tracking state, runs the residency step,
// executes prepared passes in order (counting unprepared skips), emits the
// one-shot first-frame summary under `label`, and advances the frame counter.
inline PassRecordCounts runPassRecordLoop(const PassRecordOps&         ops,
                                          std::span<VulkanPass* const> passes,
                                          PassDiagCounters& diag, bool& group_abandoned,
                                          FirstFrameDump& first_frame, const char* label) {
    PassRecordCounts counts {};
    counts.total    = passes.size();
    diag.exec_pass  = 0;
    diag.exec_frame = first_frame.frame;
    group_abandoned = false;
    ops.reset_frame_state();
    ops.residency_step();
    for (VulkanPass* pass : passes) {
        if (pass->prepared()) {
            ops.execute_pass(*pass);
            counts.executed++;
        } else {
            counts.skipped++;
        }
    }
    if (first_frame.takeDump()) {
        LOG_INFO("%s: %d passes executed, %d skipped (not prepared), %zu total",
                 label,
                 counts.executed,
                 counts.skipped,
                 counts.total);
    }
    first_frame.frame++;
    return counts;
}

// Runs the readback fence wait and capture callback only when a screenshot or
// pass dump is pending.  Returns VK_SUCCESS immediately on the common idle
// path; skips the capture callback and returns the failing VkResult when the
// wait fails.
inline VkResult runPendingReadback(bool pending, const std::function<VkResult()>& wait_fence,
                                   const std::function<void()>& run_readback) {
    if (! pending) return VK_SUCCESS;
    const VkResult res = wait_fence();
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) return res;
    run_readback();
    return VK_SUCCESS;
}

} // namespace wallpaper::vulkan
