// Process-singleton AudioBus — Scene + Web wallpapers share one
// AudioCapture + AudioAnalyzer pair instead of each spinning their own
// PulseAudio monitor stream + miniaudio thread + FFT.
//
// Tests run under WEK_TEST_AUDIO_NULL_CAPTURE=1 so the bus pretends the
// capture is active without actually opening PulseAudio/PipeWire (which
// would require a working sound server in the test environment).

#include <doctest.h>
#include "Audio/AudioBus.h"
#include "Audio/AudioAnalyzer.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace
{
struct NullCaptureGuard {
    NullCaptureGuard() { setenv("WEK_TEST_AUDIO_NULL_CAPTURE", "1", 1); }
    ~NullCaptureGuard() {
        unsetenv("WEK_TEST_AUDIO_NULL_CAPTURE");
        // Drop any stale bus state from a previous test so the next test
        // sees a clean weak_ptr.  TEST_resetForNextCase blocks until the
        // background Process thread has joined.
        wallpaper::audio::AudioBus::TEST_resetForNextCase();
    }
};
} // namespace

TEST_CASE("AudioBus::Acquire returns same analyzer for concurrent subscribers") {
    NullCaptureGuard g;
    auto             a = wallpaper::audio::AudioBus::Acquire(true);
    auto             b = wallpaper::audio::AudioBus::Acquire(true);
    REQUIRE(a);
    REQUIRE(b);
    CHECK(a.get() == b.get());
}

TEST_CASE("AudioBus survives first subscriber drop") {
    NullCaptureGuard g;
    auto             a = wallpaper::audio::AudioBus::Acquire(true);
    auto             b = wallpaper::audio::AudioBus::Acquire(true);
    REQUIRE(a);
    REQUIRE(b);
    a.reset();
    // b still functional; HasData callable without crash.
    CHECK_NOTHROW((void)b->HasData());
}

TEST_CASE("AudioBus expires when last subscriber drops") {
    NullCaptureGuard g;
    {
        auto a = wallpaper::audio::AudioBus::Acquire(true);
        REQUIRE(a);
    }
    // The custom deleter has fired by now.  The bus's weak_ptr observes
    // expiry; TEST_isExpired reports it under the bus mutex.
    CHECK(wallpaper::audio::AudioBus::TEST_isExpired());
}

TEST_CASE("AudioBus upgrade: false-then-true acquirer enables capture") {
    NullCaptureGuard g;
    auto             a = wallpaper::audio::AudioBus::Acquire(false);
    REQUIRE(a);
    CHECK(! wallpaper::audio::AudioBus::HasSystemCapture());
    auto b = wallpaper::audio::AudioBus::Acquire(true);
    REQUIRE(b);
    CHECK(wallpaper::audio::AudioBus::HasSystemCapture());
    CHECK(a.get() == b.get()); // upgrade returns the same shared analyzer
}

TEST_CASE("AudioBus reinit after full teardown mints fresh capture") {
    NullCaptureGuard g;
    int              before = wallpaper::audio::AudioBus::TEST_getInitCount();
    {
        auto a = wallpaper::audio::AudioBus::Acquire(true);
        REQUIRE(a);
    }
    // Bus torn down — next Acquire opens a fresh capture.
    auto b = wallpaper::audio::AudioBus::Acquire(true);
    REQUIRE(b);
    int after = wallpaper::audio::AudioBus::TEST_getInitCount();
    CHECK(after == before + 2); // one open at first Acquire, one at re-Acquire
}

TEST_CASE("the bus thread runs no FFT while nothing declares a spectrum consumer") {
    // The FFT costs a 512-sample stereo transform 60 times a second.  A
    // wallpaper with no spectrum uniform, no audio-reactive particle and no
    // SceneScript audio buffer reads nothing, so the bus must stay idle
    // rather than burn that work for every scene on the desktop.
    NullCaptureGuard g;
    auto             a = wallpaper::audio::AudioBus::Acquire(true);
    REQUIRE(a);

    // Two full FFT windows are queued and ready to consume.
    std::vector<float> pcm(2048, 0.25f);
    a->FeedPcm(pcm.data(), 1024, 2);

    // Ten bus ticks' worth of wall clock (the loop wakes every 16 ms).
    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    CHECK(a->WindowsProcessedForTest() == 0);
}

TEST_CASE("a spectrum lease starts the bus FFT, dropping it stops it again") {
    NullCaptureGuard g;
    auto             a = wallpaper::audio::AudioBus::Acquire(true);
    REQUIRE(a);

    auto lease = wallpaper::audio::AudioBus::AcquireSpectrumConsumer();
    REQUIRE(lease);

    std::vector<float> pcm(4096, 0.25f);
    a->FeedPcm(pcm.data(), 2048, 2);

    // Poll rather than sleep a fixed span: the bus wakes every 16 ms but the
    // test host's scheduling is not ours to assume.
    uint64_t processed = 0;
    for (int i = 0; i < 200 && processed == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        processed = a->WindowsProcessedForTest();
    }
    REQUIRE(processed > 0);

    lease.reset();
    // Give the loop a moment to observe the withdrawal, then confirm fresh
    // PCM sits unconsumed.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const uint64_t after_withdraw = a->WindowsProcessedForTest();
    a->FeedPcm(pcm.data(), 2048, 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    CHECK(a->WindowsProcessedForTest() == after_withdraw);
}

namespace
{
// Points libpulse at a socket nobody listens on, so a real capture attempt fails fast without
// touching whatever sound server the host runs. Naming the server explicitly also keeps
// libpulse from autospawning one.
struct UnreachableSoundServerGuard {
    UnreachableSoundServerGuard() {
        const char* old = std::getenv("PULSE_SERVER");
        m_hadOld        = old != nullptr;
        if (old) m_old = old;
        setenv("PULSE_SERVER", "unix:/nonexistent/wek-test-pulse.sock", 1);
        unsetenv("WEK_TEST_AUDIO_NULL_CAPTURE");
        wallpaper::audio::AudioBus::TEST_resetForNextCase();
    }
    ~UnreachableSoundServerGuard() {
        wallpaper::audio::AudioBus::TEST_resetForNextCase();
        if (m_hadOld)
            setenv("PULSE_SERVER", m_old.c_str(), 1);
        else
            unsetenv("PULSE_SERVER");
    }

private:
    bool        m_hadOld { false };
    std::string m_old;
};
} // namespace

TEST_SUITE("AudioBus capture init failure") {
    TEST_CASE("AudioBus: a failed capture init leaves the subscriber on analyzer-only mode") {
        UnreachableSoundServerGuard g;
        const int                   before = wallpaper::audio::AudioBus::TEST_getInitCount();

        auto a = wallpaper::audio::AudioBus::Acquire(true);
        REQUIRE(a);
        CHECK_FALSE(wallpaper::audio::AudioBus::HasSystemCapture());
        CHECK(wallpaper::audio::AudioBus::TEST_getInitCount() == before);
    }
}

TEST_SUITE("AudioBus races") {
    TEST_CASE("an Acquire that lands while the last subscriber's teardown is joining keeps a live "
              "bus") {
        using wallpaper::audio::AudioBus;
        NullCaptureGuard g;

        auto first = AudioBus::Acquire(true);
        REQUIRE(first);

        // The mutex is free in the teardown's gap, so a subscriber arriving there is the
        // race the bus has to survive.
        std::shared_ptr<wallpaper::audio::AudioAnalyzer> late;
        AudioBus::TEST_setTeardownGapHook([&late] {
            late = AudioBus::Acquire(false);
        });
        first.reset();
        // One-shot: the end-of-scope teardown must not run the hook again.
        AudioBus::TEST_setTeardownGapHook(nullptr);

        REQUIRE(late);
        REQUIRE_FALSE(AudioBus::TEST_isExpired());
        // The capture was wanted only by the dropped subscriber.
        CHECK_FALSE(AudioBus::HasSystemCapture());

        // The Process thread must be running again: a lease makes it consume PCM.
        auto lease = AudioBus::AcquireSpectrumConsumer();
        REQUIRE(lease);
        std::vector<float> pcm(4096, 0.25f);
        late->FeedPcm(pcm.data(), 2048, 2);
        uint64_t processed = 0;
        for (int i = 0; i < 200 && processed == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            processed = late->WindowsProcessedForTest();
        }
        CHECK(processed > 0);

        // And a further Acquire shares the same analyzer.
        auto again = AudioBus::Acquire(false);
        CHECK(again.get() == late.get());
    }

    TEST_CASE("an Acquire between the last drop and the teardown's first lock keeps a live "
              "bus") {
        using wallpaper::audio::AudioBus;
        NullCaptureGuard g;

        auto first = AudioBus::Acquire(false);
        REQUIRE(first);

        std::shared_ptr<wallpaper::audio::AudioAnalyzer> late;
        AudioBus::TEST_setTeardownEntryHook([&late] {
            late = AudioBus::Acquire(false);
        });
        first.reset();
        AudioBus::TEST_setTeardownEntryHook(nullptr);

        REQUIRE(late);
        REQUIRE_FALSE(AudioBus::TEST_isExpired());

        // The teardown must have backed out rather than joining the Process thread of
        // a bus that has a subscriber again.
        auto lease = AudioBus::AcquireSpectrumConsumer();
        REQUIRE(lease);
        std::vector<float> pcm(4096, 0.25f);
        late->FeedPcm(pcm.data(), 2048, 2);
        uint64_t processed = 0;
        for (int i = 0; i < 200 && processed == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            processed = late->WindowsProcessedForTest();
        }
        CHECK(processed > 0);
    }

    TEST_CASE("a stalled capture open does not block other bus users") {
        using wallpaper::audio::AudioBus;
        NullCaptureGuard g;

        std::promise<void>       release;
        std::shared_future<void> released = release.get_future().share();
        std::atomic<bool>        entered { false };
        AudioBus::TEST_setCaptureInitHook([&] {
            entered = true;
            released.wait();
            return true;
        });
        const int before = AudioBus::TEST_getInitCount();

        std::shared_ptr<wallpaper::audio::AudioAnalyzer> opener;
        std::thread                                      t([&opener] {
            opener = AudioBus::Acquire(true);
        });
        for (int i = 0; i < 500 && ! entered; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        REQUIRE(entered);

        // While the open is parked, the other entry points must still answer.
        std::promise<bool> others;
        std::thread        u([&others] {
            bool ok    = ! AudioBus::HasSystemCapture();
            auto lease = AudioBus::AcquireSpectrumConsumer();
            auto b     = AudioBus::Acquire(false);
            ok         = ok && lease && b;
            others.set_value(ok);
        });
        auto               answered = others.get_future();
        const bool         timedOut =
            answered.wait_for(std::chrono::seconds(2)) != std::future_status::ready;

        // A second capture-wanting caller reads HasSystemCapture() right after
        // Acquire, so it must not return until the open in flight has an outcome.
        std::atomic<bool>                                joinerDone { false };
        std::shared_ptr<wallpaper::audio::AudioAnalyzer> joiner;
        std::thread                                      v([&] {
            joiner     = AudioBus::Acquire(true);
            joinerDone = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const bool joinedEarly = joinerDone;

        release.set_value(); // unpark either way so the threads can be joined
        t.join();
        u.join();
        v.join();
        REQUIRE_FALSE(timedOut);
        CHECK(answered.get());
        CHECK_FALSE(joinedEarly);
        CHECK(joinerDone);

        CHECK(AudioBus::HasSystemCapture());
        CHECK(AudioBus::TEST_getInitCount() == before + 1); // opened once, not per Acquire(true)
    }

    TEST_CASE("an Acquire(true) on a bus that already captures does not open again") {
        using wallpaper::audio::AudioBus;
        NullCaptureGuard g;

        std::atomic<int> opens { 0 };
        AudioBus::TEST_setCaptureInitHook([&opens] {
            ++opens;
            return true;
        });
        const int before = AudioBus::TEST_getInitCount();

        auto first  = AudioBus::Acquire(true);
        auto second = AudioBus::Acquire(true);
        REQUIRE(first);
        REQUIRE(second);

        CHECK(AudioBus::HasSystemCapture());
        CHECK(opens == 1);
        CHECK(AudioBus::TEST_getInitCount() == before + 1);
    }

    TEST_CASE("a stale open finishing while a newer open is in flight changes nothing") {
        using wallpaper::audio::AudioBus;
        NullCaptureGuard g;

        std::promise<void>       release1, release2;
        std::shared_future<void> released1 = release1.get_future().share();
        std::shared_future<void> released2 = release2.get_future().share();
        std::atomic<int>         calls { 0 };
        std::atomic<bool>        entered1 { false }, entered2 { false };
        auto                     hook = [&] {
            if (++calls == 1) {
                entered1 = true;
                released1.wait();
            } else {
                entered2 = true;
                released2.wait();
            }
            return true;
        };
        auto waitFor = [](const std::atomic<bool>& flag) {
            for (int i = 0; i < 500 && ! flag; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return flag.load();
        };
        AudioBus::TEST_setCaptureInitHook(hook);
        const int before = AudioBus::TEST_getInitCount();

        // The handles stay alive to the end: dropping one early would release
        // counts that belong to the bus the next Acquire built.
        std::shared_ptr<wallpaper::audio::AudioAnalyzer> hA, hB, hC;
        std::thread                                      a([&hA] {
            hA = AudioBus::Acquire(true);
        });
        REQUIRE(waitFor(entered1));

        // Tear the bus down, then start a newer open that parks as well.
        AudioBus::TEST_resetForNextCase();
        AudioBus::TEST_setCaptureInitHook(hook);
        std::thread b([&hB] {
            hB = AudioBus::Acquire(true);
        });
        REQUIRE(waitFor(entered2));

        // The first open finishes into a bus it no longer belongs to.
        release1.set_value();
        a.join();
        CHECK_FALSE(AudioBus::HasSystemCapture());
        CHECK(AudioBus::TEST_getInitCount() == before);

        // The newer open must still count as in flight: a further Acquire(true)
        // waits for it instead of starting a third open.
        std::atomic<bool> cDone { false };
        std::thread       c([&cDone, &hC] {
            hC    = AudioBus::Acquire(true);
            cDone = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const bool cEarly = cDone;

        release2.set_value();
        b.join();
        c.join();
        CHECK_FALSE(cEarly);
        CHECK(calls == 2);
        CHECK(AudioBus::HasSystemCapture());
        CHECK(AudioBus::TEST_getInitCount() == before + 1);
    }

    TEST_CASE("a capture that finishes opening after a teardown is discarded") {
        using wallpaper::audio::AudioBus;
        NullCaptureGuard g;

        std::promise<void>       release;
        std::shared_future<void> released = release.get_future().share();
        std::atomic<bool>        entered { false };
        AudioBus::TEST_setCaptureInitHook([&] {
            entered = true;
            released.wait();
            return true;
        });
        const int before = AudioBus::TEST_getInitCount();

        std::thread t([] {
            (void)AudioBus::Acquire(true);
        });
        for (int i = 0; i < 500 && ! entered; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        REQUIRE(entered);

        AudioBus::TEST_resetForNextCase(); // tears the bus down mid-open
        release.set_value();
        t.join();

        CHECK_FALSE(AudioBus::HasSystemCapture());
        CHECK(AudioBus::TEST_getInitCount() == before);
    }
}
