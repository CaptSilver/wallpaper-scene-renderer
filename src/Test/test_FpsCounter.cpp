#include <doctest.h>
#include <thread>
#include <chrono>
#include <cstdlib>

#include "Utils/FpsCounter.h"

using wallpaper::FpsCounter;
using namespace std::chrono_literals;

TEST_SUITE("FpsCounter") {
    TEST_CASE("histogram disabled without env returns empty snapshot") {
        // histogramEnabled() reads the env per call, so unsetenv suffices —
        // no need to worry about test ordering or a cached first observation.
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
        FpsCounter c;
        for (int i = 0; i < 100; ++i) {
            c.RegisterFrame();
            std::this_thread::sleep_for(1ms);
        }
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 0u);
    }

    TEST_CASE("WEKDE_DEBUG_FRAMETIME follows the shared non-empty and not-0 rule") {
        struct EnvRestore {
            std::string old;
            bool        had;
            EnvRestore() {
                const char* cur = std::getenv("WEKDE_DEBUG_FRAMETIME");
                had             = cur != nullptr;
                if (had) old = cur;
            }
            ~EnvRestore() {
                if (had)
                    ::setenv("WEKDE_DEBUG_FRAMETIME", old.c_str(), 1);
                else
                    ::unsetenv("WEKDE_DEBUG_FRAMETIME");
            }
        } restore;

        auto sampleCountFor = [](const char* val) {
            if (val != nullptr)
                ::setenv("WEKDE_DEBUG_FRAMETIME", val, 1);
            else
                ::unsetenv("WEKDE_DEBUG_FRAMETIME");
            FpsCounter c;
            auto       t = std::chrono::steady_clock::now();
            c.RegisterFrame(t);
            c.RegisterFrame(t + 16ms);
            return c.CollectHistogram().sampleCount;
        };

        CHECK(sampleCountFor(nullptr) == 0u);
        CHECK(sampleCountFor("") == 0u);
        CHECK(sampleCountFor("0") == 0u);
        CHECK(sampleCountFor("1") == 1u);
        CHECK(sampleCountFor("00") == 1u);
    }

    TEST_CASE("histogram bins sub-2ms frame intervals into bucket 0") {
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        FpsCounter c;
        // Drive 50 RegisterFrame() calls with ~1ms spacing.  Most intervals
        // should land in bucket 0 (0-2 ms); some scheduler jitter pushes a
        // few into bucket 1, which is fine — the assertion allows that.
        for (int i = 0; i < 50; ++i) {
            std::this_thread::sleep_for(1ms);
            c.RegisterFrame();
        }
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 49u);
        CHECK(snap.buckets[0] >= 35u);
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("histogram computes p95/p99/max from bucket walk") {
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        FpsCounter c;
        // 90 fast frames (~1 ms) + 10 hitch frames (~20 ms).  A 10% hitch
        // rate puts both the 95th and 99th percentile inside the 20 ms
        // bucket: the running accumulator over ascending buckets only
        // crosses 95 once the hitches start landing.  Allows scheduler
        // jitter slack on the lower-bound assertion.
        for (int i = 0; i < 90; ++i) {
            std::this_thread::sleep_for(1ms);
            c.RegisterFrame();
        }
        for (int i = 0; i < 10; ++i) {
            std::this_thread::sleep_for(20ms);
            c.RegisterFrame();
        }
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 99u);
        CHECK(snap.p95_ms >= 18u);
        CHECK(snap.p99_ms >= 18u);
        CHECK(snap.max_ms >= 18u);
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("p95 crosses at the exact target count, not one bucket later") {
        // 95 fast frames + 5 hitch frames, total 100: p95Target is exactly
        // 95, so the running total crosses it the instant the fast frames'
        // bucket(s) finish being counted -- before the hitch bucket is ever
        // added. `acc >= target` catches that boundary; `acc > target`
        // misses it and only crosses once the hitch bucket's count is
        // folded in, reporting the hitch bucket's edge for p95 too.
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        FpsCounter c;
        c.RegisterFrame(); // consume construction-time discard
        for (int i = 0; i < 95; ++i) {
            std::this_thread::sleep_for(1ms);
            c.RegisterFrame();
        }
        for (int i = 0; i < 5; ++i) {
            std::this_thread::sleep_for(20ms);
            c.RegisterFrame();
        }
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 100u);
        CHECK(snap.p95_ms < 20u);
        CHECK(snap.p99_ms >= 20u);
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("a single-sample window reports that frame's bucket, not bucket 0") {
        // One 30 ms frame: nearest-rank targets are both 1, so the walk must
        // skip the empty 0-2 ms bucket and land on the 30 ms bucket.
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        FpsCounter c;
        c.RegisterFrame(); // consumes the construction-time discard
        std::this_thread::sleep_for(30ms);
        c.RegisterFrame();
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 1u);
        CHECK(snap.p95_ms >= 30u);
        CHECK(snap.p99_ms >= 30u);
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("p99 of a sparse window includes the slowest frame") {
        // 10 samples: rank ceil(10 * 0.99) = 10, so the one 100 ms hitch is
        // the p99 sample. A floored target of 9 would stop at the fast bucket.
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        FpsCounter c;
        c.RegisterFrame(); // consumes the construction-time discard
        for (int i = 0; i < 9; ++i) {
            std::this_thread::sleep_for(1ms);
            c.RegisterFrame();
        }
        std::this_thread::sleep_for(100ms);
        c.RegisterFrame();
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 10u);
        CHECK(snap.p99_ms >= 100u);
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("widened buckets report p95/p99 above the old 30 ms cap for 54 ms frames") {
        // Old scheme: bucket = min(ms/2, 15), reported as bucket*2 -> max 30ms.
        // A 54ms frame and a 2000ms frame were indistinguishable under that
        // cap. The widened edge table must report at or above the real
        // duration for both p95 and p99 here.
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        FpsCounter c;
        c.RegisterFrame(); // consumes the construction-time discard (m_discardNext defaults true)
        for (int i = 0; i < 30; ++i) {
            std::this_thread::sleep_for(54ms);
            c.RegisterFrame();
        }
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 30u);
        CHECK(snap.p95_ms >= 54u);
        CHECK(snap.p99_ms >= 54u);
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("a mid-range frame lands in its own bucket, not the unbounded catch-all") {
        // The bucket scan walks every edge (2, 3, 5, ..., 500) looking for
        // the first one the frame time is under; a scan that only ever
        // inspects index 0 (e.g. a mis-stepped loop) falls straight through
        // to the unbounded catch-all (15) for everything above bucket 0.
        // 54ms sits between edges[8]=52 and edges[9]=77, so every sample
        // here must land in bucket 9, and 15 must stay empty.
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        FpsCounter c;
        c.RegisterFrame(); // consume construction-time discard
        for (int i = 0; i < 10; ++i) {
            std::this_thread::sleep_for(54ms);
            c.RegisterFrame();
        }
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 10u);
        CHECK(snap.buckets[9] == 10u);
        CHECK(snap.buckets[15] == 0u);
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("a frame lasting exactly a bucket edge lands in the bucket above, not on the edge") {
        // Bucket assignment is `ms < kBucketEdgesMs[i]`, so a frame of
        // EXACTLY 2ms (the smallest edge) belongs in bucket 1 (2 < 3), never
        // bucket 0 (2 < 2 is false). FpsCounter has no injectable clock, and
        // sleep_for routinely overshoots by more than the 1ms window this
        // needs, so busy-spin to the boundary instead -- steady_clock's
        // resolution is far finer than a millisecond, so a tight spin lands
        // on the boundary far more reliably than a sleep would.
        //
        // An occasional overshoot past 2ms proves nothing either way, so
        // retry a few times and only assert once an attempt demonstrably
        // hit the boundary: bucket 1 covers only the single integer value 2,
        // so landing there is proof ms was exactly 2.
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        bool hit_boundary = false;
        for (int attempt = 0; attempt < 50 && ! hit_boundary; ++attempt) {
            FpsCounter c;
            c.RegisterFrame(); // consume construction-time discard
            auto t0 = std::chrono::steady_clock::now();
            while (std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t0)
                       .count() < 2) {
            }
            c.RegisterFrame();
            auto snap = c.CollectHistogram();
            if (snap.buckets[1] == 1u) {
                CHECK(snap.buckets[0] == 0u);
                hit_boundary = true;
            }
        }
        REQUIRE(hit_boundary); // never landed exactly on the 2ms boundary in 50 tries
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("an unbounded-tail outlier reports p99 near its real duration, not the last edge") {
        // 98 fast frames + 2 ~700ms outliers. The catch-all bucket (15) must
        // report the tracked exact max, not a synthetic upper edge, or a
        // multi-second stall would still read back as ~500ms.
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        FpsCounter c;
        c.RegisterFrame();
        for (int i = 0; i < 98; ++i) {
            std::this_thread::sleep_for(1ms);
            c.RegisterFrame();
        }
        for (int i = 0; i < 2; ++i) {
            std::this_thread::sleep_for(700ms);
            c.RegisterFrame();
        }
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 100u);
        CHECK(snap.p95_ms < 50u);
        CHECK(snap.p99_ms >= 650u);
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("DiscardNextInterval excludes the following stall from the histogram and max") {
        // A caller (e.g. SET_SCENE) marks the NEXT interval as a known-long
        // gap (compileRenderGraph, asset load) so it never pollutes the
        // frame-time histogram or the tracked max.
        ::setenv("WEKDE_DEBUG_FRAMETIME", "1", 1);
        FpsCounter c;
        c.RegisterFrame();
        for (int i = 0; i < 5; ++i) {
            std::this_thread::sleep_for(1ms);
            c.RegisterFrame();
        }
        c.DiscardNextInterval();
        std::this_thread::sleep_for(300ms);
        c.RegisterFrame(); // must not become a sample
        for (int i = 0; i < 5; ++i) {
            std::this_thread::sleep_for(1ms);
            c.RegisterFrame();
        }
        auto snap = c.CollectHistogram();
        CHECK(snap.sampleCount == 10u);
        CHECK(snap.max_ms < 50u);
        ::unsetenv("WEKDE_DEBUG_FRAMETIME");
    }

    TEST_CASE("starts at 0 fps before any frame registered") {
        FpsCounter c;
        CHECK(c.Fps() == 0u);
    }

    TEST_CASE("Fps() stays 0 until the first publish window elapses") {
        // Publish window is 500ms.  Registering a few frames immediately must
        // not move Fps() — the counter only updates the atomic at window end.
        FpsCounter c;
        for (int i = 0; i < 30; i++) c.RegisterFrame();
        CHECK(c.Fps() == 0u);
    }

    TEST_CASE("publishes a non-zero Fps after the window") {
        // Register at ~60Hz for slightly longer than the window, then check.
        // Allow a generous range to absorb scheduler jitter on busy CI.
        FpsCounter c;
        auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < 600ms) {
            c.RegisterFrame();
            std::this_thread::sleep_for(16ms);
        }
        c.RegisterFrame(); // trigger publish
        unsigned int fps = c.Fps();
        CHECK(fps >= 40u);
        CHECK(fps <= 70u);
    }

    TEST_CASE("Fps() is thread-safe — reader sees consistent value") {
        // Smoke check that concurrent Fps()/RegisterFrame() doesn't tear the
        // u32.  The atomic guarantees this; the test catches accidental
        // regressions if anyone makes m_fps non-atomic again.
        FpsCounter        c;
        std::atomic<bool> stop { false };
        std::thread       reader([&] {
            while (! stop.load()) {
                volatile unsigned int v = c.Fps();
                (void)v;
            }
        });
        auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < 200ms) {
            c.RegisterFrame();
            std::this_thread::sleep_for(1ms);
        }
        stop.store(true);
        reader.join();
        // We just care that nothing crashed and Fps() is in a sane range.
        CHECK(c.Fps() <= 2000u);
    }

    // Drives frames on a synthetic clock so the stall cases don't need real sleeps.
    static std::chrono::steady_clock::time_point feed(FpsCounter & c,
                                                      std::chrono::steady_clock::time_point t,
                                                      int                                   frames,
                                                      std::chrono::milliseconds             step) {
        for (int i = 0; i < frames; ++i) {
            c.RegisterFrame(t);
            t += step;
        }
        return t;
    }

    TEST_CASE("fps keeps its value across a long render pause") {
        FpsCounter c;
        auto       t      = std::chrono::steady_clock::now();
        t                 = feed(c, t, 40, 16ms);
        const auto before = c.Fps();
        REQUIRE(before >= 55u);
        REQUIRE(before <= 65u);

        // Resume after a 5 s pause; the next window must not be diluted by it.
        t += 5s;
        feed(c, t, 20, 16ms);
        CHECK(c.Fps() == before);
    }

    TEST_CASE("fps republishes after a pause once a full window has run") {
        FpsCounter c;
        auto       t = std::chrono::steady_clock::now();
        t            = feed(c, t, 40, 16ms);
        t += 5s;
        feed(c, t, 60, 33ms);
        CHECK(c.Fps() >= 28u);
        CHECK(c.Fps() <= 31u);
    }

    TEST_CASE("fps still publishes for a scene running at one frame per second") {
        FpsCounter c;
        auto       t = std::chrono::steady_clock::now();
        feed(c, t, 4, 1000ms);
        CHECK(c.Fps() == 1u);
    }

    TEST_CASE("fps is rounded, not truncated") {
        FpsCounter c;
        auto       t = std::chrono::steady_clock::now();
        // 31 frames over 510 ms is 60.78 fps.
        feed(c, t, 31, 17ms);
        CHECK(c.Fps() == 61u);
    }

    TEST_CASE("DiscardNextInterval keeps the published fps through a scene switch") {
        FpsCounter c;
        auto       t      = std::chrono::steady_clock::now();
        t                 = feed(c, t, 40, 16ms);
        const auto before = c.Fps();
        REQUIRE(before >= 55u);

        c.DiscardNextInterval();
        t += 1500ms; // below the stall threshold, so only the explicit mark can save it
        feed(c, t, 10, 16ms);
        CHECK(c.Fps() == before);
    }

    TEST_CASE("the first value published after a pause counts only the frames in its window") {
        FpsCounter c;
        auto       t = std::chrono::steady_clock::now();
        t            = feed(c, t, 40, 16ms);
        t += 5s;
        // 17 frames at 33 ms: the window opens at the first and closes at the
        // 17th, so 16 intervals over 528 ms is 30.3 fps. Counting the opening
        // frame too would publish 32.
        feed(c, t, 17, 33ms);
        CHECK(c.Fps() == 30u);
    }

    TEST_CASE("the first value published after DiscardNextInterval counts only its window") {
        FpsCounter c;
        auto       t = std::chrono::steady_clock::now();
        t            = feed(c, t, 40, 16ms);
        c.DiscardNextInterval();
        t += 1500ms;
        // 3 frames 500 ms apart: two intervals over 1 s is 2 fps, not 3.
        feed(c, t, 3, 500ms);
        CHECK(c.Fps() == 2u);
    }

    TEST_CASE("DiscardNextInterval only restarts one window, later windows publish") {
        FpsCounter c;
        auto       t = std::chrono::steady_clock::now();
        t            = feed(c, t, 40, 16ms);
        REQUIRE(c.Fps() >= 55u);

        c.DiscardNextInterval();
        t += 1500ms;
        // A full run at a new cadence must replace the old value; if the mark
        // were never cleared every frame would restart the window.
        feed(c, t, 60, 33ms);
        CHECK(c.Fps() == 30u);
    }

    TEST_CASE("fps publishes for frames 1.9 s apart without any explicit mark") {
        // Slow scenes between 1 and 2 s per frame are not pauses.
        FpsCounter c;
        auto       t = std::chrono::steady_clock::now();
        feed(c, t, 4, 1900ms);
        CHECK(c.Fps() == 1u);
    }

    TEST_CASE("a gap of exactly 2 s is a slow frame, not a pause") {
        FpsCounter c;
        auto       t = std::chrono::steady_clock::now();
        feed(c, t, 4, 2000ms);
        CHECK(c.Fps() == 1u);
    }
}
