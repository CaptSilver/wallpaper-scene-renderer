#pragma once
#include <functional>
#include <memory>

namespace wallpaper
{
namespace audio
{

class AudioAnalyzer;

// Process-singleton audio fan-out: one AudioCapture + AudioAnalyzer pair
// shared across every subscriber (Scene wallpaper, Web wallpaper, future
// MPV taps).  Each subscriber Acquires a shared_ptr<AudioAnalyzer>; the
// underlying capture stays alive while any returned shared_ptr is alive
// and is torn down (via a custom deleter on the analyzer's shared_ptr)
// when the last subscriber drops.
//
// Process() ownership stays single-consumer via a bus-internal 60Hz
// thread; subscribers only read the spectrum via the analyzer's getters
// (GetRawSpectrum / GetSpectrum16Left etc.), which snapshot the last
// published frame without blocking the bus thread or each other.  That
// keeps one FFT pipeline for the whole process behind an MPSC feed and
// lock-free reads.  Nobody else may call Process() — a second caller
// races the bus thread on readPos and the kissfft scratch.
//
// Acquire is thread-safe.  When wantSystemCapture is true and capture
// init fails (no PulseAudio / PipeWire monitor source available) the
// returned analyzer is still valid — it just won't see system audio.
// Subscribers detect that case via the analyzer's HasData()/spectrum
// being empty (matching the pre-bus qWarning fall-through path).
class AudioBus {
public:
    // Returns the shared analyzer.  wantSystemCapture=true requests the
    // PulseAudio/PipeWire monitor stream (lazily opened on the first
    // true-Acquire).  Returns a usable analyzer even when capture init
    // fails — subscribers that need real audio detect via HasData().
    static std::shared_ptr<AudioAnalyzer> Acquire(bool wantSystemCapture);

    // RAII declaration that the holder reads the spectrum.  The bus thread
    // runs the FFT only while at least one of these is alive, so a wallpaper
    // with no spectrum uniform, no audio-reactive particle and no SceneScript
    // audio buffer costs nothing.  Reset the handle to withdraw the
    // declaration; re-acquire to reinstate it.  Callers must also hold an
    // Acquire() handle — a lease alone doesn't keep the bus up.
    using SpectrumConsumer = std::shared_ptr<void>;
    static SpectrumConsumer AcquireSpectrumConsumer();

    // True when an AudioCapture (or the WEK_TEST_AUDIO_NULL_CAPTURE
    // stand-in) is currently feeding the shared analyzer.  Subscribers
    // use this after Acquire(true) to decide whether to fall back to the
    // SoundManager playback tap.  Returns false when no subscriber has
    // yet requested system capture, or when capture-init failed.  The
    // capture opens without holding the bus lock, but an Acquire(true)
    // arriving during another thread's open waits for it to finish, so the
    // answer right after Acquire(true) is final.  Other callers may read
    // false while an open is in flight.
    static bool HasSystemCapture();

    // Test-only inspectors.  Implementation detail — never call from
    // production code.
    static bool TEST_isExpired();
    static int  TEST_getInitCount();
    // Joins the background Process thread (if any) and clears all bus
    // state.  Required between doctest cases — the static analyzer's
    // custom deleter joins the thread asynchronously, so without this
    // sync point a subsequent TEST_isExpired() can race against an
    // in-flight teardown.
    static void TEST_resetForNextCase();
    // Under WEK_TEST_AUDIO_NULL_CAPTURE, replaces the capture open: the hook
    // runs where Init would, outside the bus lock, and its result is the
    // outcome.  It may block.  Cleared by TEST_resetForNextCase.
    static void TEST_setCaptureInitHook(std::function<bool()> hook);
    // Runs with the bus unlocked between the two halves of a teardown, where
    // an Acquire from another thread can land.  Cleared by
    // TEST_resetForNextCase.
    static void TEST_setTeardownGapHook(std::function<void()> hook);
    // Runs with the bus unlocked after the last subscriber's deleter has
    // dropped the count and before the teardown takes its first lock.
    // Cleared by TEST_resetForNextCase.
    static void TEST_setTeardownEntryHook(std::function<void()> hook);
};

} // namespace audio
} // namespace wallpaper
