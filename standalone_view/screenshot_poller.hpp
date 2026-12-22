#pragma once
// Cancellable waits for the viewer's screenshot thread.  main() owns the
// thread and joins it before tearing down the wallpaper and GLFW, so every
// sleep and poll loop has to wake as soon as the token is stopped; a plain
// sleep_for would stall shutdown for up to 30 s.  Kept free of GLFW and Qt so
// a doctest can cover it.
#include <chrono>
#include <condition_variable>
#include <mutex>

class StopToken {
public:
    void Stop() {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_stopped = true;
        }
        m_cv.notify_all();
    }

    bool stopped() const {
        std::lock_guard<std::mutex> lk(m_mutex);
        return m_stopped;
    }

    // Sleeps for `ms`; true when the token was stopped before or during the wait.
    bool WaitFor(std::chrono::milliseconds ms) {
        std::unique_lock<std::mutex> lk(m_mutex);
        return m_cv.wait_for(lk, ms, [this] {
            return m_stopped;
        });
    }

    // Sleeps until `tp`; true when the token was stopped before or during the wait.
    bool WaitUntil(std::chrono::steady_clock::time_point tp) {
        std::unique_lock<std::mutex> lk(m_mutex);
        return m_cv.wait_until(lk, tp, [this] {
            return m_stopped;
        });
    }

private:
    mutable std::mutex      m_mutex;
    std::condition_variable m_cv;
    bool                    m_stopped { false };
};

// Calls `done()` up to `max_polls` times, `interval` apart.  Returns true when
// `done()` reported completion; false when the polls ran out or the token was
// stopped.  `done()` is never called once the token is stopped, because the
// object it talks to may be going away.
template<typename Pred>
bool PollUntil(Pred&& done, int max_polls, std::chrono::milliseconds interval, StopToken& token) {
    for (int i = 0; i < max_polls; i++) {
        if (token.stopped()) return false;
        if (done()) return true;
        if (token.WaitFor(interval)) return false;
    }
    return false;
}
