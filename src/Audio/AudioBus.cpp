#include "Audio/AudioBus.h"
#include "Audio/AudioAnalyzer.h"
#include "Audio/AudioCapture.h"
#include "Utils/Logging.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace wallpaper
{
namespace audio
{
namespace
{

// All bus state lives behind g_mutex.  The Process thread holds the same
// mutex only briefly (to copy out the current analyzer pointer + check
// the shutdown flag), so the 60Hz tick rate is unaffected by subscriber
// churn.
std::mutex                     g_mutex;
std::shared_ptr<AudioAnalyzer> g_analyzer_strong; // bus-internal owning ref
std::weak_ptr<AudioAnalyzer>   g_analyzer_handle; // observation handle for tests
std::unique_ptr<AudioCapture>  g_capture;
// Total subscribers (anyone holding an Acquire-returned shared_ptr).
int g_subscriber_count { 0 };
// How many of those subscribers asked for system capture.  When this
// drops to zero, the capture is torn down even if other (playback-tap-only)
// subscribers are still alive.
int g_capture_want_count { 0 };
// How many subscribers actually read the spectrum.  Zero means no FFT.
int g_spectrum_want_count { 0 };
// Address handed out as the spectrum-lease handle's pointee.  Never
// dereferenced — the shared_ptr exists purely for its deleter.
char                    g_spectrum_lease_tag { 0 };
int                     g_init_count { 0 }; // test-only counter (capture opens)
bool                    g_capture_active { false };
std::thread             g_process_thread;
std::condition_variable g_process_wake;
// One quit flag per Process thread.  A shared flag would let a thread that
// teardownAll has already told to stop miss its signal when Acquire starts a
// replacement and clears the flag before the old thread wakes.
std::shared_ptr<bool> g_process_quit;
bool                  g_in_null_mode_for_test { false };
// The capture is opened with g_mutex released, since connecting to Pulse and
// querying the default sink can stall on a slow server.  g_opening marks an
// open in flight.  Everything except Acquire(true) carries on regardless.
// An Acquire(true) waits on g_open_done until the flag clears, because its
// caller reads HasSystemCapture() right after and picks between the system
// capture and the playback tap on the answer.  That wait has no deadline, so
// an Acquire(true) that lands during a stalled open stalls with it, whatever
// thread it is on.  g_generation is bumped by every full teardown; an open
// that finishes under a different generation belongs to a bus that no longer
// exists and is stopped instead of installed.
bool                    g_opening { false };
std::condition_variable g_open_done;
uint64_t                g_generation { 0 };
// Test hooks, read under g_mutex and invoked with it released.
std::function<bool()> g_capture_init_hook;   // stands in for Init in null mode
std::function<void()> g_teardown_gap_hook;   // runs between teardownAll's two sections
std::function<void()> g_teardown_entry_hook; // runs between a deleter's unlock and teardownAll

bool isNullCaptureMode() {
    const char* e = std::getenv("WEK_TEST_AUDIO_NULL_CAPTURE");
    return e && e[0] == '1';
}

// 60 Hz Process loop — the ONLY caller of analyzer->Process() in the
// whole process.  Subscribers sample read-side spectrum APIs only,
// preserving the MPSC + lock-free-read invariants.
//
// The FFT runs only while somebody holds a spectrum lease.  Leaving the
// analyzer null when nobody does skips a 512-sample stereo transform 60
// times a second for every scene that never looks at the spectrum.
void processLoop(std::shared_ptr<bool> quit) {
    while (true) {
        std::shared_ptr<AudioAnalyzer> analyzer;
        {
            std::unique_lock<std::mutex> lk(g_mutex);
            g_process_wake.wait_for(lk, std::chrono::milliseconds(16), [&quit] {
                return *quit;
            });
            if (*quit) return;
            if (g_spectrum_want_count > 0) analyzer = g_analyzer_strong;
        }
        if (analyzer) analyzer->Process();
    }
}

// Tears down the entire bus.  Must be called with g_mutex unlocked
// (signals + joins the Process thread, which itself needs the mutex
// for its wait_for predicate check).
//
// Unless forced, the teardown backs out whenever a subscriber is present,
// at both of its critical sections: the last subscriber's deleter drops the
// count to zero and unlocks before calling here, and the join in between
// runs unlocked, so an Acquire can land in either gap.  Acquire restarts the
// Process thread itself when it finds none running, so backing out leaves a
// working bus.  Force is for process exit and the test reset, where handles
// may still be outstanding.
//
// Production safety: capture->Stop() below relies on AudioCapture's
// rebind-thread join completing promptly.  That join is racy if the
// shutdown flag is stored outside the rebind-mutex (see
// AudioCapture::Stop, where we now take the rebind-mutex before
// `shutdown = true; notify_all` to keep the predicate store/check pair
// serialised).  Without that property, the bus dtor could wedge the
// scene unload path indefinitely under suite-ordering / desktop-tear-
// down pressure — the same lost-wakeup window that failed under the
// `after Init failure, no orphan worker thread blocks Stop()` test.
void teardownAll(bool force) {
    std::thread           joiner;
    std::function<void()> gapHook;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (! force && g_subscriber_count > 0) return;
        if (g_process_thread.joinable()) {
            *g_process_quit = true;
            g_process_wake.notify_all();
            joiner.swap(g_process_thread);
        }
        gapHook = g_teardown_gap_hook;
    }
    if (joiner.joinable()) joiner.join();
    if (gapHook) gapHook();

    // Stopped after the lock is released: Stop() joins the rebind thread.
    std::unique_ptr<AudioCapture> dead;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (! force && g_subscriber_count > 0) return;
        ++g_generation;
        g_opening = false;
        g_open_done.notify_all();
        // AudioCapture holds a shared_ptr<AudioAnalyzer> — destroying the
        // capture drops that ref so the strong refcount can fall to 0 once
        // we reset our own strong ref below.
        dead                 = std::move(g_capture);
        g_capture_active     = false;
        g_subscriber_count   = 0;
        g_capture_want_count = 0;
        g_analyzer_strong.reset();
        // g_analyzer_handle's weak_ptr will now observe expiry the next
        // time anyone calls .lock() / .expired().
        g_in_null_mode_for_test = false;
    }
    if (dead) dead->Stop();
}

// Detaches the running capture so the caller can Stop() it after releasing
// g_mutex.  Must be called with g_mutex held.  The analyzer and Process
// thread are left alone.
std::unique_ptr<AudioCapture> takeCaptureLocked() {
    if (! g_capture_active) return nullptr;
    g_capture_active = false;
    return std::move(g_capture);
}

// Custom deleter installed on every Acquire-returned shared_ptr.  The
// deleter does NOT destroy the analyzer — that's owned by the bus's
// internal strong ref.  It decrements both the subscriber count and
// (if this subscriber wanted system capture) the capture-want count;
// when the totals hit zero, the bus tears down the relevant pieces.
//
// IMPORTANT: this deleter may run on any thread (Qt main, render
// thread, scene loader thread).  teardownAll handles that — it joins
// the Process thread without holding g_mutex during the join.
struct SubscriberDeleter {
    bool wantedSystemCapture;
    void operator()(AudioAnalyzer* /*p*/) const {
        bool                          needTeardown = false;
        std::function<void()>         entryHook;
        std::unique_ptr<AudioCapture> released;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            if (g_subscriber_count > 0) {
                if (--g_subscriber_count == 0) {
                    needTeardown = true;
                    entryHook    = g_teardown_entry_hook;
                }
            }
            if (wantedSystemCapture && g_capture_want_count > 0) {
                if (--g_capture_want_count == 0) {
                    // Nobody wants system capture anymore — release the
                    // capture stream.  If other subscribers remain the bus
                    // stays up; if not, the teardown below finds it gone.
                    LOG_INFO("Audio spectrum: last capture-wanter dropped, "
                             "releasing AudioBus system capture");
                    released = takeCaptureLocked();
                }
            }
        }
        if (released) released->Stop();
        if (needTeardown) {
            LOG_INFO("Audio spectrum: last subscriber dropped, tearing down AudioBus");
            // The bus is unlocked here; an Acquire landing now must survive teardownAll.
            if (entryHook) entryHook();
            teardownAll(false);
        }
    }
};

// Deleter for AcquireSpectrumConsumer's handle.  Withdraws one
// spectrum declaration; the analyzer itself is untouched (the bus owns
// it).  Runs on whatever thread drops the last reference.
//
// teardownAll deliberately does NOT zero g_spectrum_want_count: every
// lease holder also holds an Acquire() handle, so a teardown implies the
// leases are already gone.  Zeroing would hide a leaked lease instead of
// letting the count stay honest; the floor check below keeps a stray
// deleter from driving it negative.
struct SpectrumConsumerDeleter {
    void operator()(void* /*tag*/) const {
        std::lock_guard<std::mutex> lk(g_mutex);
        if (g_spectrum_want_count > 0) --g_spectrum_want_count;
    }
};

struct OpenedCapture {
    bool                          ok { false };
    std::unique_ptr<AudioCapture> capture; // null in null mode
};

// Opens an AudioCapture (or pretends to, in test mode).  Runs with g_mutex
// released: the Pulse connect and default-sink query can take as long as the
// server does.
OpenedCapture openCapture(const std::shared_ptr<AudioAnalyzer>& analyzer, bool nullMode,
                          const std::function<bool()>& initHook) {
    if (nullMode) {
        // Test path: don't touch PulseAudio.  Pretend capture is up so
        // HasSystemCapture reports true and TEST_getInitCount
        // increments — the test driver feeds PCM into the analyzer
        // directly via AudioAnalyzer::FeedPcm.
        return { initHook ? initHook() : true, nullptr };
    }
    auto capture = std::make_unique<AudioCapture>();
    if (! capture->Init(analyzer)) return {};
    return { true, std::move(capture) };
}

// ── Process-exit teardown guard ──────────────────────────────────────────────
// Without this, a process that exits without explicitly dropping every
// subscriber (sceneviewer cut short by --screenshot exit; plasmashell
// killed mid-load; any unit test that leaks an AudioBus handle) hits
// std::thread::~thread on the still-joinable g_process_thread inside
// __run_exit_handlers, which calls std::terminate() and aborts the
// process.  Reproducer (the original symptom):
//     terminate called without an active exception
//     #7 std::thread::~thread (this=g_process_thread) at std_thread.h:184
//     #8 __run_exit_handlers
//
// The guard's destructor runs in reverse declaration order, so since it
// is declared AFTER g_process_thread in this TU it runs FIRST at exit —
// teardownAll() joins the thread cleanly before g_process_thread's own
// destructor fires.  Same-TU static destruction order is well-defined by
// the standard, so this is reliable.
struct AudioBusShutdownGuard {
    ~AudioBusShutdownGuard() { teardownAll(true); }
};
static AudioBusShutdownGuard g_shutdown_guard;

} // namespace

std::shared_ptr<AudioAnalyzer> AudioBus::Acquire(bool wantSystemCapture) {
    std::shared_ptr<AudioAnalyzer> handle;
    std::shared_ptr<AudioAnalyzer> analyzerForOpen;
    std::function<bool()>          initHook;
    bool                           nullMode       = false;
    uint64_t                       openGeneration = 0;
    {
        std::unique_lock<std::mutex> lk(g_mutex);

        // Another thread's capture open is in flight: wait for its outcome
        // so HasSystemCapture() is truthful when this call returns.  The wait
        // releases g_mutex, so the open itself and every other caller proceed.
        if (wantSystemCapture)
            g_open_done.wait(lk, [] {
                return ! g_opening;
            });

        // Lazy-init the singleton analyzer on the first Acquire.
        if (! g_analyzer_strong) {
            g_analyzer_strong       = std::make_shared<AudioAnalyzer>();
            g_analyzer_handle       = g_analyzer_strong;
            g_in_null_mode_for_test = isNullCaptureMode();
        }

        // Start the Process thread whenever none is running, not only on
        // first init: a teardown that lost a race with this Acquire has
        // already joined the old one but left the analyzer in place.
        if (! g_process_thread.joinable()) {
            g_process_quit   = std::make_shared<bool>(false);
            g_process_thread = std::thread(processLoop, g_process_quit);
            LOG_INFO("Audio spectrum: AudioBus Process thread started (60Hz)");
        }

        ++g_subscriber_count;
        if (wantSystemCapture) ++g_capture_want_count;

        // Open the capture on the first wantSystemCapture=true Acquire.
        // Init runs below with the lock released.  g_opening is always false
        // here for a capture-wanting call (it waited above), so an already
        // capturing bus is the only reason not to open again.
        if (wantSystemCapture && ! g_capture_active) {
            g_opening       = true;
            openGeneration  = g_generation;
            analyzerForOpen = g_analyzer_strong;
            nullMode        = g_in_null_mode_for_test;
            initHook        = g_capture_init_hook;
        }

        // Return a shared_ptr aliased to the bus's analyzer but with
        // our subscriber deleter — drops the refcounts, doesn't actually
        // free the analyzer.
        handle = std::shared_ptr<AudioAnalyzer>(g_analyzer_strong.get(),
                                                SubscriberDeleter { wantSystemCapture });
    }

    if (analyzerForOpen) {
        // Capture-init failure (no PulseAudio / no .monitor source) is
        // non-fatal: subscribers still get the analyzer, they just won't
        // see system audio.
        OpenedCapture opened     = openCapture(analyzerForOpen, nullMode, initHook);
        const bool    initFailed = ! opened.ok;
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            // A teardown since the open began cleared g_opening itself and
            // may have started a newer open; leave that one's flag alone.
            if (openGeneration == g_generation) {
                g_opening = false;
                g_open_done.notify_all();
                // The opening Acquire's own want count is still held, and only
                // a teardown (which bumps the generation) clears it, so a
                // same-generation open is always still wanted.
                if (opened.ok) {
                    g_capture        = std::move(opened.capture);
                    g_capture_active = true;
                    ++g_init_count;
                }
            }
        }
        // Whatever was not installed (torn down or no longer wanted) is
        // stopped here, outside the lock.
        if (opened.capture) opened.capture->Stop();
        if (initFailed) {
            LOG_INFO("Audio spectrum: AudioBus capture init failed, "
                     "subscribers will see analyzer-only mode");
        }
    }

    return handle;
}

AudioBus::SpectrumConsumer AudioBus::AcquireSpectrumConsumer() {
    std::lock_guard<std::mutex> lk(g_mutex);
    ++g_spectrum_want_count;
    return SpectrumConsumer(&g_spectrum_lease_tag, SpectrumConsumerDeleter {});
}

bool AudioBus::HasSystemCapture() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_capture_active;
}

bool AudioBus::TEST_isExpired() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_analyzer_handle.expired();
}

int AudioBus::TEST_getInitCount() {
    std::lock_guard<std::mutex> lk(g_mutex);
    return g_init_count;
}

void AudioBus::TEST_resetForNextCase() {
    // Force teardown even if a stray subscriber leaked from a previous
    // test (defensive — every test should be self-contained, but
    // doctest case ordering isn't guaranteed under -j).
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_capture_init_hook   = nullptr;
        g_teardown_gap_hook   = nullptr;
        g_teardown_entry_hook = nullptr;
    }
    teardownAll(true);
}

void AudioBus::TEST_setCaptureInitHook(std::function<bool()> hook) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_capture_init_hook = std::move(hook);
}

void AudioBus::TEST_setTeardownGapHook(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_teardown_gap_hook = std::move(hook);
}

void AudioBus::TEST_setTeardownEntryHook(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_teardown_entry_hook = std::move(hook);
}

} // namespace audio
} // namespace wallpaper
