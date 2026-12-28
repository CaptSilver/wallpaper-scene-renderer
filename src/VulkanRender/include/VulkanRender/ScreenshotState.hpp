#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

namespace wallpaper::vulkan
{

enum class ScreenshotStatus : uint8_t
{
    Pending = 0,
    Ok      = 1,
    Failed  = 2,
};

// Thread-safe state machine for a single pending screenshot request and its
// completion outcome.  Each request() increments a sequence counter and clears
// completion state; takePending() claims the path and sequence number under
// the lock so the render thread performs GPU readback and disk I/O unlocked;
// complete(seq, ok) publishes the result only if seq is still current, so a
// slow capture finishing after a newer request arrived cannot overwrite it.
class ScreenshotState {
public:
    struct Claim {
        uint64_t    seq { 0 };
        std::string path;
        bool        valid() const noexcept { return ! path.empty(); }
    };

    void request(std::string path) {
        std::lock_guard<std::mutex> lk(m_mutex);
        ++m_request_seq;
        m_pending_path = std::move(path);
        m_done         = false;
        m_ok           = false;
    }

    bool hasPending() const {
        std::lock_guard<std::mutex> lk(m_mutex);
        return ! m_pending_path.empty();
    }

    Claim takePending() {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_pending_path.empty()) return {};
        Claim c { m_request_seq, std::move(m_pending_path) };
        m_pending_path.clear();
        return c;
    }

    bool complete(uint64_t seq, bool ok) {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (seq == 0 || seq != m_request_seq) return false;
        m_done = true;
        m_ok   = ok;
        return true;
    }

    template<class WriteFn>
    bool runIfPending(WriteFn&& write_fn) {
        Claim claim = takePending();
        if (! claim.valid()) return false;
        const bool ok = static_cast<bool>(write_fn(claim.path));
        complete(claim.seq, ok);
        return true;
    }

    bool done() const {
        std::lock_guard<std::mutex> lk(m_mutex);
        return m_done;
    }

    bool ok() const {
        std::lock_guard<std::mutex> lk(m_mutex);
        return m_done && m_ok;
    }

    ScreenshotStatus status() const {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (! m_done) return ScreenshotStatus::Pending;
        return m_ok ? ScreenshotStatus::Ok : ScreenshotStatus::Failed;
    }

private:
    mutable std::mutex m_mutex;
    std::string        m_pending_path;
    uint64_t           m_request_seq { 0 };
    bool               m_done { false };
    bool               m_ok { false };
};

} // namespace wallpaper::vulkan
