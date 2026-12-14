#pragma once

#include <chrono>
#include <cstdint>

namespace wallpaper::vulkan
{

// Spaces out device rebuilds when the failure repeats.  A one-off device loss
// recovers at once, but a fault that survives the rebuild (a driver that keeps
// failing the same submit, a GPU that keeps resetting) would otherwise tear
// down and recreate the device on every frame the timer delivers.
//
// Pure bookkeeping on injected time points so the schedule is testable without
// a device or a clock.  The caller owns the waiting: it asks remaining() on
// each tick and only rebuilds once that reaches zero.
class RecoveryBackoff {
public:
    using Clock = std::chrono::steady_clock;

    // The first retry waits kBase, each further one doubles it up to kCap.
    static constexpr std::chrono::milliseconds kBase { 1000 };
    static constexpr std::chrono::milliseconds kCap { 30000 };
    // Frames that must draw after a rebuild before the next loss counts as a
    // fresh one rather than a continuation of the same failure.
    static constexpr std::uint32_t kStableFrames { 60 };

    // How long the caller still has to wait before it may rebuild.
    std::chrono::milliseconds remaining(Clock::time_point now) const {
        if (m_consecutive == 0) return std::chrono::milliseconds::zero();
        const auto due = m_last + delayAfter(m_consecutive);
        if (now >= due) return std::chrono::milliseconds::zero();
        // Rounded up so a caller that sleeps for exactly this long is never
        // woken a hair early.
        return std::chrono::ceil<std::chrono::milliseconds>(due - now);
    }

    // Records a rebuild that is starting now.
    void recoveryStarted(Clock::time_point now) {
        ++m_consecutive;
        m_last         = now;
        m_frames_drawn = 0;
    }

    // Records one frame that reached the end of a draw without a device loss.
    void frameDrawn() {
        if (m_consecutive == 0) return;
        if (++m_frames_drawn >= kStableFrames) m_consecutive = 0;
    }

    // A rebuild whose init failed leaves a renderer that does not report a
    // device loss, so "a rebuild is still owed" has to be recorded here or the
    // draw loop never tries again.  The wait schedule is untouched: the next
    // attempt is throttled by remaining() like any other.
    void rebuildFailed() { m_pending = true; }
    void rebuildSucceeded() { m_pending = false; }
    bool pending() const { return m_pending; }

    // Wording for the recovery logs.  A retry entered only because an earlier
    // rebuild failed to init has no loss of its own, so it must not claim one.
    static const char* cause(bool deviceLost, bool strandedFence, bool rebuildOwed) {
        if (deviceLost)
            return strandedFence ? "stranded frame fence (failed submit)" : "VK_ERROR_DEVICE_LOST";
        return rebuildOwed ? "failed device rebuild (init error)" : "VK_ERROR_DEVICE_LOST";
    }

    // Rebuilds started since the last stable run, for logging.
    std::uint32_t attempts() const { return m_consecutive; }

    // Wait that follows `consecutive` rebuilds in a row.
    static std::chrono::milliseconds delayAfter(std::uint32_t consecutive) {
        if (consecutive == 0) return std::chrono::milliseconds::zero();
        auto delay = kBase;
        for (std::uint32_t i = 1; i < consecutive && delay < kCap; ++i) delay *= 2;
        return delay < kCap ? delay : kCap;
    }

private:
    std::uint32_t     m_consecutive { 0 };
    std::uint32_t     m_frames_drawn { 0 };
    Clock::time_point m_last {};
    bool              m_pending { false };
};

} // namespace wallpaper::vulkan
