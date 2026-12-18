#pragma once
// Scheduling decisions for the viewer's interval (time-lapse) screenshots.
// Kept free of Qt so a doctest can cover them.
//
// The clock starts at the first rendered frame, not at window creation: a
// scene can spend many seconds loading, and a clock that ticks through the
// load yields captures at scene time ~0 where authored fade-ins still read
// as black.
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

struct IntervalClock {
    int64_t start_ms { -1 };

    bool started() const { return start_ms >= 0; }

    // First call latches the start; later calls are ignored so a repeated
    // first-frame signal cannot rewind the clock.  Returns true when it latched.
    bool Start(int64_t now_ms) {
        if (started()) return false;
        start_ms = now_ms;
        return true;
    }

    // Milliseconds since the first frame; 0 while the clock has not started.
    int64_t ElapsedMs(int64_t now_ms) const {
        if (! started() || now_ms < start_ms) return 0;
        return now_ms - start_ms;
    }
};

// Unset (<= 0) max time defaults to ten intervals so a bare
// --screenshot-interval still gives a bounded run.
inline double IntervalMaxTimeS(double interval_s, double max_time_s) {
    return max_time_s > 0.0 ? max_time_s : interval_s * 10.0;
}

// True once the capture window (measured from the first frame) is used up.
inline bool IntervalWindowDone(int64_t elapsed_ms, double max_time_s) {
    return (double)elapsed_ms / 1000.0 >= max_time_s;
}

// Seconds to wait for the first frame before giving up.  Matches the cap the
// single-shot screenshot path uses; a load failure or missing GL/Vulkan
// interop never emits firstFrame, so without this the run never ends.
inline constexpr double kIntervalFirstFrameDeadlineS = 30.0;

// True when the first frame has not arrived and the load allowance is spent.
inline bool IntervalNoFrameGiveUp(const IntervalClock& clock, int64_t since_setup_ms,
                                  double deadline_s) {
    return ! clock.started() && (double)since_setup_ms / 1000.0 >= deadline_s;
}

// For the callback of a timer armed with the deadline itself: the timer has
// already measured the wait, so only the clock state matters.  Re-reading
// elapsed time here breaks when Qt fires a coarse timer early.
inline bool IntervalNoFrameDeadlineExpired(const IntervalClock& clock) { return ! clock.started(); }

// One-shot flag the render side raises on the first frame and a capture
// thread waits on.  The first-frame callback fires on another thread, so the
// latch is shared (shared_ptr) between the callback and the waiter.
class FirstFrameLatch {
public:
    void Signal() {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_fired = true;
        }
        m_cv.notify_all();
    }

    bool fired() const {
        std::lock_guard<std::mutex> lk(m_mutex);
        return m_fired;
    }

    // Blocks until signalled or `seconds` pass; true when signalled.
    bool WaitFor(double seconds) {
        std::unique_lock<std::mutex> lk(m_mutex);
        return m_cv.wait_for(lk, std::chrono::duration<double>(seconds), [this] {
            return m_fired;
        });
    }

private:
    mutable std::mutex      m_mutex;
    std::condition_variable m_cv;
    bool                    m_fired { false };
};

// `_NNNNNN` ms suffix, zero-padded so `ls` sorts chronologically.
inline std::string IntervalShotSuffix(int64_t elapsed_ms) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "_%06d", (int)elapsed_ms);
    return buf;
}
