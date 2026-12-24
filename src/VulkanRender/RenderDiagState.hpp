#pragma once
#include <algorithm>

namespace wallpaper
{
namespace vulkan
{

// Counters the passes bump while recording a frame and the periodic DIAG line
// reports and clears.  One set lives in each RenderingResources, so a second
// renderer in the same process (one per screen) never shares them.
struct PassDiagCounters {
    // Reported and cleared by each DIAG tick.
    int cache_hits { 0 };
    int cache_misses { 0 };
    int invisible_skips { 0 };

    // First-frame EXEC trace: pass ordinal within the frame, and the frame
    // number the trace is gated on (< 1 means "log this frame").
    int exec_pass { 0 };
    int exec_frame { 0 };

    void resetWindow() { cache_hits = cache_misses = invisible_skips = 0; }

    PassDiagCounters& operator+=(const PassDiagCounters& o) {
        cache_hits += o.cache_hits;
        cache_misses += o.cache_misses;
        invisible_skips += o.invisible_skips;
        return *this;
    }
};

// Frame-to-frame gap accumulated between two DIAG ticks.
struct FrameTimeWindow {
    double sum_ms { 0 };
    double max_ms { 0 };
    int    count { 0 };

    void add(double ms) {
        sum_ms += ms;
        max_ms = std::max(max_ms, ms);
        count++;
    }
    double avg() const { return count > 0 ? sum_ms / count : 0.0; }
    void   reset() { *this = {}; }
};

// Gate for the one-shot "render frame" summary and the frame number the EXEC
// trace keys on.  Reset when a new render graph is compiled so each scene
// gets its own first-frame dump.
struct FirstFrameDump {
    bool dumped { false };
    int  frame { 0 };

    // True exactly once until reset.
    bool takeDump() {
        if (dumped) return false;
        dumped = true;
        return true;
    }
    void reset() { *this = {}; }
};

} // namespace vulkan
} // namespace wallpaper
