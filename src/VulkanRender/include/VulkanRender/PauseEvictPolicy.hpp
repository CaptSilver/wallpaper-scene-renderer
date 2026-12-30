#pragma once

#include "Core/NoCopyMove.hpp"

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <thread>
#include <utility>

namespace wallpaper::vulkan
{

// Default sustained-pause delay before evicting resident managed render targets.
// Long enough that brief alt-tabs or lock-screen flashes never churn VRAM; short
// enough that fullscreen games and VR sessions reclaim hundreds of MiB promptly.
constexpr std::uint32_t kDefaultPauseEvictMs = 15000;
constexpr std::uint32_t kMaxPauseEvictMs     = 3'600'000; // 1 hour cap; avoids clock overflow

// Parse WEKDE_PAUSE_EVICT_MS.
// - "0" explicitly disables pause eviction (returns 0).
// - Positive whole decimal values are accepted and clamped at kMaxPauseEvictMs.
// - Null, empty, signed, leading-whitespace, or trailing-garbage values fall
//   back to kDefaultPauseEvictMs.
inline std::uint32_t ParsePauseEvictDelayMs(const char* env) {
    if (env == nullptr || ! std::isdigit(static_cast<unsigned char>(env[0])))
        return kDefaultPauseEvictMs;
    char* end                  = nullptr;
    errno                      = 0;
    const unsigned long long v = std::strtoull(env, &end, 10);
    if (end == env || *end != '\0') return kDefaultPauseEvictMs;
    if (errno == ERANGE) return kMaxPauseEvictMs;
    if (v == 0) return 0;
    return static_cast<std::uint32_t>(std::min<unsigned long long>(v, kMaxPauseEvictMs));
}

// Render-thread state machine guarding delayed RT eviction during pause.
// Every pause, resume, or scene invalidation advances a non-zero generation
// counter so a delayed eviction message already in flight from an earlier
// pause can never fire after resume, after a rapid pause/resume/pause cycle,
// or across a scene switch.
class PauseEvictSchedule {
public:
    explicit PauseEvictSchedule(std::uint32_t delay_ms = kDefaultPauseEvictMs)
        : m_delay_ms(delay_ms) {}

    std::uint32_t delayMs() const noexcept { return m_delay_ms; }
    bool          enabled() const noexcept { return m_delay_ms > 0; }
    bool          paused() const noexcept { return m_paused; }
    bool          pending() const noexcept { return m_pending; }
    std::uint32_t generation() const noexcept { return m_generation; }

    // Enter paused state.  Returns the generation token to stamp onto the
    // delayed eviction message, or nullopt if already paused (idempotent) or
    // eviction is disabled (delay_ms == 0).
    std::optional<std::uint32_t> onPause() noexcept {
        if (m_paused) return std::nullopt;
        m_paused = true;
        advanceGeneration();
        if (m_delay_ms == 0) {
            m_pending = false;
            return std::nullopt;
        }
        m_pending = true;
        return m_generation;
    }

    // Leave paused state and invalidate any pending eviction.
    void onResume() noexcept {
        m_paused  = false;
        m_pending = false;
        advanceGeneration();
    }

    // Scene switch, HDR rebuild, device-lost teardown, or destruction:
    // invalidate any pending eviction without altering paused state.
    void onInvalidate() noexcept {
        m_pending = false;
        advanceGeneration();
    }

    // After a new scene finishes compiling while still paused, start a fresh
    // delay window for its newly allocated render targets.
    std::optional<std::uint32_t> rearmIfPaused() noexcept {
        if (! m_paused || m_delay_ms == 0) return std::nullopt;
        advanceGeneration();
        m_pending = true;
        return m_generation;
    }

    // Decide whether a delayed eviction message carrying `token_gen` should
    // evict now.  Consumes the pending flag so a duplicate delivery is a no-op.
    bool shouldEvict(std::uint32_t token_gen, bool stopped) noexcept {
        if (! stopped || ! m_paused || ! m_pending || m_delay_ms == 0) return false;
        if (token_gen == 0 || token_gen != m_generation) return false;
        m_pending = false;
        return true;
    }

private:
    void advanceGeneration() noexcept {
        ++m_generation;
        if (m_generation == 0) m_generation = 1;
    }

    std::uint32_t m_delay_ms { kDefaultPauseEvictMs };
    std::uint32_t m_generation { 0 };
    bool          m_paused { false };
    bool          m_pending { false };
};

// Cancellable single-slot one-shot delayed callback runner.  Spawns at most
// one thread lazily while a delay is armed and joins it synchronously in
// cancel()/destructor so resume and shutdown never wait out a 15-second delay.
class PauseEvictTimer : NoCopy, NoMove {
public:
    using Clock = std::chrono::steady_clock;

    PauseEvictTimer() = default;
    ~PauseEvictTimer() { cancel(); }

    void arm(std::chrono::milliseconds delay, std::function<void()> callback) {
        cancel();
        if (! callback) return;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_cancelled = false;
        }
        const auto deadline = Clock::now() + delay;
        m_thread            = std::thread([this, deadline, cb = std::move(callback)]() mutable {
            pthread_setname_np(pthread_self(), "wek:evict");
            {
                std::unique_lock<std::mutex> lk(m_mutex);
                const bool                   cancelled = m_cv.wait_until(lk, deadline, [this] {
                    return m_cancelled;
                });
                if (cancelled) return;
            }
            cb();
        });
    }

    void cancel() {
        assert(std::this_thread::get_id() != m_thread.get_id());
        if (! m_thread.joinable()) return;
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_cancelled = true;
        }
        m_cv.notify_all();
        m_thread.join();
    }

private:
    std::mutex              m_mutex;
    std::condition_variable m_cv;
    bool                    m_cancelled { false };
    std::thread             m_thread;
};

struct PauseEvictCounts {
    std::uint32_t released { 0 };
    std::size_t   drained { 0 };
    bool          waited_idle { false };
    bool          settled { false };
};

// Evicts every resident managed slot after confirming the GPU is idle, then
// drains the retire ring so VMA destroys the images and empty blocks at once.
//
// Invariants pinned here and shared with VulkanRender::Impl::releaseManagedRenderTargets:
// - No-op when release_enabled is false (WEKDE_RT_RESIDENCY=0).
// - Skips the GPU wait when no managed slot is resident and nothing is retired.
// - Never releases slots or drains the retire ring if wait_idle() reports the
//   device did not settle (prevents destroying in-flight Vulkan handles).
// - Leaves persistent (!managed()) slots untouched.
template<typename SlotPtrRange, typename ReleaseSlotFn, typename WaitIdleFn,
         typename RetiredCountFn, typename DrainRetiredFn>
PauseEvictCounts ReleaseManagedSlots(bool release_enabled, const SlotPtrRange& slots,
                                     ReleaseSlotFn&& release_slot, WaitIdleFn&& wait_idle,
                                     RetiredCountFn&& retired_count,
                                     DrainRetiredFn&& drain_retired) {
    PauseEvictCounts out {};
    if (! release_enabled) return out;

    bool has_resident_managed = false;
    for (auto* s : slots) {
        if (s != nullptr && s->managed() && s->resident()) {
            has_resident_managed = true;
            break;
        }
    }
    if (! has_resident_managed && retired_count() == 0) return out;

    out.waited_idle = true;
    out.settled     = static_cast<bool>(wait_idle());
    if (! out.settled) return out;

    for (auto* s : slots) {
        if (s == nullptr || ! s->managed() || ! s->resident()) continue;
        release_slot(*s);
        ++out.released;
    }
    out.drained = retired_count();
    drain_retired();
    return out;
}

} // namespace wallpaper::vulkan
