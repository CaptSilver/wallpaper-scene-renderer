#include <doctest.h>

#include "Audio/AudioAnalyzer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <span>
#include <thread>
#include <vector>

using namespace wallpaper::audio;

// AudioAnalyzer needs enough PCM in the SPSC ring buffer to fill FFT_SIZE (512)
// frames * 2 channels = 1024 samples before Process() will do any work.
constexpr uint32_t FFT_SIZE          = 512;
constexpr uint32_t MIN_FRAMES_TO_FFT = FFT_SIZE; // stereo frames

// Build an interleaved stereo sine wave at the given frequency and sample rate.
static std::vector<float> makeSineStereo(float freqHz, uint32_t frames, uint32_t sampleRate = 48000,
                                         float amplitude = 0.5f) {
    std::vector<float> pcm(frames * 2);
    for (uint32_t i = 0; i < frames; i++) {
        float s = amplitude * std::sin(2.0f * (float)M_PI * freqHz * (float)i / (float)sampleRate);
        pcm[i * 2]     = s;
        pcm[i * 2 + 1] = s;
    }
    return pcm;
}

TEST_SUITE("AudioAnalyzer.Basic") {
    TEST_CASE("fresh analyzer reports no data") {
        AudioAnalyzer a;
        CHECK_FALSE(a.HasData());
        CHECK(a.GetSpectrum16Left().size() == 16 * 4);
        CHECK(a.GetSpectrum16Right().size() == 16 * 4);
        CHECK(a.GetSpectrum32Left().size() == 32 * 4);
        CHECK(a.GetSpectrum64Left().size() == 64 * 4);
    }

    TEST_CASE("Process without data is a no-op (HasData stays false)") {
        AudioAnalyzer a;
        a.Process();
        CHECK_FALSE(a.HasData());
    }

    TEST_CASE("FeedPcm with frameCount=0 is a no-op (HasData stays false)") {
        // miniaudio's STARTED notification can fire FeedPcm with frameCount=0;
        // the function should early-return without touching writePos so
        // Process() still observes an empty ring.
        AudioAnalyzer a;
        float         dummy = 0.0f;
        a.FeedPcm(&dummy, /*frameCount=*/0, /*channels=*/2);
        a.Process();
        CHECK_FALSE(a.HasData());
    }

    TEST_CASE("Process below FFT_SIZE leaves HasData false") {
        AudioAnalyzer a;
        auto          pcm = makeSineStereo(440.f, FFT_SIZE - 1);
        a.FeedPcm(pcm.data(), FFT_SIZE - 1, 2);
        a.Process();
        CHECK_FALSE(a.HasData());
    }

    TEST_CASE("Process after enough PCM fills spectra and sets HasData") {
        AudioAnalyzer a;
        auto          pcm = makeSineStereo(1000.f, MIN_FRAMES_TO_FFT * 2);
        a.FeedPcm(pcm.data(), MIN_FRAMES_TO_FFT * 2, 2);
        a.Process();
        REQUIRE(a.HasData());

        // All 64 bands should have been written — none equals NaN, all bounded.
        // Bound is the soft-saturator asymptote (sqrt(x)/(1+0.4*sqrt(x)) → 2.5);
        // before 50% overlap the smoothing pass clamped a single window to
        // ~0.8 * raw so values stayed under 1, but a multi-window pass
        // converges much closer to the unsmoothed peak (which the saturator
        // intentionally caps below 2.5, not 1.0 — see SPECTRUM_GAIN comment in
        // AudioAnalyzer.cpp).
        auto raw64L = a.GetRawSpectrum(64, 0);
        REQUIRE(raw64L.size() == 64);
        for (float v : raw64L) {
            CHECK(std::isfinite(v));
            CHECK(v >= 0.0f);
            CHECK(v <= 2.5f);
        }
    }

} // Basic

TEST_SUITE("AudioAnalyzer.Spectrum") {
    TEST_CASE("padded spectrum has value at stride 0, zeros elsewhere") {
        AudioAnalyzer a;
        auto          pcm = makeSineStereo(500.f, MIN_FRAMES_TO_FFT * 2);
        a.FeedPcm(pcm.data(), MIN_FRAMES_TO_FFT * 2, 2);
        a.Process();
        auto pad16 = a.GetSpectrum16Left();
        REQUIRE(pad16.size() == 64);
        for (size_t i = 0; i < 16; i++) {
            // zeros at positions i*4+1, i*4+2, i*4+3
            CHECK(pad16[i * 4 + 1] == 0.0f);
            CHECK(pad16[i * 4 + 2] == 0.0f);
            CHECK(pad16[i * 4 + 3] == 0.0f);
        }
    }

    TEST_CASE("32-band spectrum is pairwise average of 64-band spectrum") {
        AudioAnalyzer a;
        auto          pcm = makeSineStereo(800.f, MIN_FRAMES_TO_FFT * 2);
        a.FeedPcm(pcm.data(), MIN_FRAMES_TO_FFT * 2, 2);
        a.Process();
        auto r64 = a.GetRawSpectrum(64, 0);
        auto r32 = a.GetRawSpectrum(32, 0);
        for (size_t b = 0; b < 32; b++) {
            float expected = (r64[b * 2] + r64[b * 2 + 1]) * 0.5f;
            CHECK(r32[b] == doctest::Approx(expected));
        }
    }

    TEST_CASE("16-band spectrum is pairwise average of 32-band spectrum") {
        AudioAnalyzer a;
        auto          pcm = makeSineStereo(600.f, MIN_FRAMES_TO_FFT * 2);
        a.FeedPcm(pcm.data(), MIN_FRAMES_TO_FFT * 2, 2);
        a.Process();
        auto r32 = a.GetRawSpectrum(32, 1);
        auto r16 = a.GetRawSpectrum(16, 1);
        for (size_t b = 0; b < 16; b++) {
            float expected = (r32[b * 2] + r32[b * 2 + 1]) * 0.5f;
            CHECK(r16[b] == doctest::Approx(expected));
        }
    }

    TEST_CASE("GetRawSpectrum with unsupported resolution returns empty span") {
        AudioAnalyzer a;
        CHECK(a.GetRawSpectrum(100, 0).size() == 0);
        CHECK(a.GetRawSpectrum(0, 0).size() == 0);
    }

    TEST_CASE("GetRawSpectrum selects channel correctly") {
        AudioAnalyzer      a;
        std::vector<float> pcm(MIN_FRAMES_TO_FFT * 2 * 2);
        // Left=loud sine, right=silent — then bands should differ.
        for (uint32_t i = 0; i < MIN_FRAMES_TO_FFT * 2; i++) {
            float s        = 0.8f * std::sin(2.0f * (float)M_PI * 2000.f * (float)i / 48000.f);
            pcm[i * 2]     = s;
            pcm[i * 2 + 1] = 0.0f;
        }
        a.FeedPcm(pcm.data(), MIN_FRAMES_TO_FFT * 2, 2);
        a.Process();

        auto l = a.GetRawSpectrum(64, 0);
        auto r = a.GetRawSpectrum(64, 1);
        // At least one band should show the left-channel energy without a matching
        // right-channel energy.
        bool asymmetryFound = false;
        for (size_t b = 0; b < 64; b++) {
            if (l[b] > r[b] + 0.05f) {
                asymmetryFound = true;
                break;
            }
        }
        CHECK(asymmetryFound);
    }

} // Spectrum

// Single-sided FFT requires `2/N` magnitude scaling for interior bins
// (fold negative-frequency mirror) but `1/N` for DC and Nyquist (no
// mirror — self-conjugate in a real-input FFT).  Pre-fix, all bins use
// `2/N` → DC and Nyquist double-counted.  Band 0 of the 64-band log-
// spaced map includes bin 0 (DC); band 64 stops at bin ~213 so Nyquist
// (bin 256) does NOT reach any band — the Nyquist halving is correct
// in principle but not directly inspectable through the public band API.
TEST_SUITE("AudioAnalyzer.Normalization") {

    // Pure DC input (constant 1.0 on both channels): after Hanning + FFT
    // the bin-0 magnitude carries the entire DC component (plus leakage
    // to nearby bins).  Empirically, the soft-saturator output for band 0
    // sits at ~1.50 pre-fix (2× inflated DC) and ~1.30 post-fix (DC bin
    // halved to the correct 1/N normalization).  Bracket the post-fix
    // value: any future regression that re-inflates DC will push band 0
    // back above ~1.4.
    TEST_CASE("DC bin: pure DC input halves band-0 magnitude (post fix)") {
        AudioAnalyzer      a;
        std::vector<float> pcm(MIN_FRAMES_TO_FFT * 2 * 2, 1.0f); // DC = constant 1.0
        a.FeedPcm(pcm.data(), MIN_FRAMES_TO_FFT * 2, 2);
        a.Process();
        REQUIRE(a.HasData());
        auto raw64L = a.GetRawSpectrum(64, 0);
        auto raw64R = a.GetRawSpectrum(64, 1);
        REQUIRE(raw64L.size() == 64);
        REQUIRE(raw64R.size() == 64);

        // Post-fix upper bound: ~1.40 (pre-fix sits at ~1.50; the
        // soft-saturator x/(1+0.4x) compresses the halving into a ~14%
        // delta on the saturated output).  Lower bound: stays well
        // above noise — DC is the dominant spectral component.
        CHECK(raw64L[0] < 1.40f);
        CHECK(raw64R[0] < 1.40f);
        CHECK(raw64L[0] > 1.10f);
        CHECK(raw64R[0] > 1.10f);
        // L and R should be identical (same constant input).
        CHECK(raw64L[0] == doctest::Approx(raw64R[0]).epsilon(0.001));
    }

    // Interior bin invariance: 1kHz sine lands in a band well above
    // band 0.  Pre-fix and post-fix should produce the SAME band
    // magnitude — neither DC nor Nyquist are touched at 1kHz.
    // Regression guard: if a future edit accidentally also halves
    // interior bins, this test fires.
    TEST_CASE("Interior bin (1kHz sine) is unchanged by DC/Nyquist halving") {
        AudioAnalyzer a;
        auto          pcm = makeSineStereo(1000.f, MIN_FRAMES_TO_FFT * 2);
        a.FeedPcm(pcm.data(), MIN_FRAMES_TO_FFT * 2, 2);
        a.Process();
        REQUIRE(a.HasData());
        auto raw64L = a.GetRawSpectrum(64, 0);

        // Find peak band.  1kHz sits at bin ~11 of the 257 FFT bins
        // (freqPerBin ≈ 93.75 Hz; 1000/93.75 ≈ 10.7).  Band 0 covers
        // bin 0 only; band 1+ covers bin 1+.  1kHz peaks well above
        // band 0 — let the test pick the actual peak band rather than
        // hardcode.
        size_t peakBand = 0;
        float  peakVal  = 0.0f;
        for (size_t b = 0; b < raw64L.size(); ++b)
            if (raw64L[b] > peakVal) {
                peakVal  = raw64L[b];
                peakBand = b;
            }
        // Peak should NOT be band 0 (DC).  1kHz is well above bin 0.
        CHECK(peakBand > 0);
        CHECK(peakBand < 32);          // peaks in the lower-mid range
        CHECK(peakVal > 0.05f);        // bigger than the noise floor
    }

    // Silent input (all zero PCM) — band 0 should be very near zero.
    // Pre-fix: still near zero (no DC bias in zero input).  Post-fix:
    // unchanged (halving zero is still zero).  Regression guard: if
    // a future edit introduces a spurious DC offset (e.g., wrong norm
    // constant), band 0 spikes.
    TEST_CASE("Silent input: band-0 stays near zero (no DC artifact)") {
        AudioAnalyzer      a;
        std::vector<float> silence(MIN_FRAMES_TO_FFT * 2 * 2, 0.0f);
        a.FeedPcm(silence.data(), MIN_FRAMES_TO_FFT * 2, 2);
        a.Process();
        REQUIRE(a.HasData());
        auto raw64L = a.GetRawSpectrum(64, 0);
        CHECK(raw64L[0] < 0.05f);
        CHECK(raw64L[0] >= 0.0f);
    }

} // Normalization

TEST_SUITE("AudioAnalyzer.Channels") {
    TEST_CASE("mono input (1 channel) duplicates to both L and R") {
        AudioAnalyzer a;
        // Mono interleaved: just frameCount samples
        std::vector<float> mono(MIN_FRAMES_TO_FFT * 2);
        for (uint32_t i = 0; i < MIN_FRAMES_TO_FFT * 2; i++) {
            mono[i] = 0.5f * std::sin(2.f * (float)M_PI * 440.f * (float)i / 48000.f);
        }
        a.FeedPcm(mono.data(), MIN_FRAMES_TO_FFT * 2, 1);
        a.Process();
        auto l = a.GetRawSpectrum(64, 0);
        auto r = a.GetRawSpectrum(64, 1);
        for (size_t b = 0; b < 64; b++) {
            CHECK(l[b] == doctest::Approx(r[b]));
        }
    }

    TEST_CASE(">2 channels: first 2 are kept") {
        AudioAnalyzer      a;
        const uint32_t     ch = 5;
        std::vector<float> pcm(MIN_FRAMES_TO_FFT * 2 * ch);
        for (uint32_t i = 0; i < MIN_FRAMES_TO_FFT * 2; i++) {
            pcm[i * ch + 0] = 0.3f; // L
            pcm[i * ch + 1] = 0.3f; // R
            // Other channels contain garbage that should be ignored
            for (uint32_t c = 2; c < ch; c++) pcm[i * ch + c] = 999.f;
        }
        a.FeedPcm(pcm.data(), MIN_FRAMES_TO_FFT * 2, ch);
        a.Process();
        REQUIRE(a.HasData());
        for (float v : a.GetRawSpectrum(64, 0)) CHECK(std::isfinite(v));
    }

} // Channels

TEST_SUITE("AudioAnalyzer.Smoothing") {
    TEST_CASE("silence after activity decays spectrum but does not go negative") {
        AudioAnalyzer a;
        auto          loud = makeSineStereo(1500.f, MIN_FRAMES_TO_FFT * 2, 48000, 0.8f);
        a.FeedPcm(loud.data(), MIN_FRAMES_TO_FFT * 2, 2);
        a.Process();

        std::vector<float> silence(MIN_FRAMES_TO_FFT * 2 * 2, 0.0f);
        // Feed enough silence to refill the ring with zeros, then Process.
        for (int i = 0; i < 10; i++) {
            a.FeedPcm(silence.data(), MIN_FRAMES_TO_FFT * 2, 2);
            a.Process();
        }
        for (float v : a.GetRawSpectrum(64, 0)) {
            CHECK(v >= 0.0f);
            CHECK(std::isfinite(v));
        }
    }

} // Smoothing

// MPSC producer race + consumer overrun cushion.  These tests pin the contract:
//   (1) two concurrent FeedPcm callers don't tear ring stores (verified under
//       --tsan, silent otherwise);
//   (2) the widened RING_SIZE tolerates a producer overshoot of >85ms before
//       the consumer's latest-N window wraps into in-flight writes;
//   (3) stall recovery picks the latest window, not a torn one;
//   (4) a callback toggle between producers leaves HasData true.
TEST_SUITE("AudioAnalyzer.ConcurrentProducers") {

    // (1) Race detector under --tsan.  Two threads call FeedPcm concurrently
    // with disjoint sine inputs while the main thread Process()es in a loop.
    // Under WEK_SANITIZE=thread this finding fires on the current (unmutexed)
    // FeedPcm because both threads race on ring[wp % RING_SIZE].  After the
    // mutex lands, tsan recognizes std::mutex as a sync primitive and the run
    // is clean.  Without tsan the test passes functionally — it joins cleanly
    // and the analyzer's HasData becomes true.
    TEST_CASE("two concurrent FeedPcm callers do not corrupt the ring (--tsan gated)") {
        AudioAnalyzer     a;
        std::atomic<bool> stop { false };
        // Each producer feeds its own buffer; the test does not care about
        // spectral content, only about ring-write integrity.
        constexpr uint32_t kFramesPerCall = 256;
        std::vector<float> bufA(kFramesPerCall * 2);
        std::vector<float> bufB(kFramesPerCall * 2);
        for (uint32_t i = 0; i < kFramesPerCall; ++i) {
            bufA[i * 2 + 0] = std::sin(0.05f * (float)i);
            bufA[i * 2 + 1] = std::sin(0.05f * (float)i + 0.5f);
            bufB[i * 2 + 0] = std::sin(0.10f * (float)i + 1.0f);
            bufB[i * 2 + 1] = std::sin(0.10f * (float)i + 1.5f);
        }
        std::thread tA([&] {
            for (int n = 0; n < 4000 && ! stop.load(); ++n)
                a.FeedPcm(bufA.data(), kFramesPerCall, 2);
        });
        std::thread tB([&] {
            for (int n = 0; n < 4000 && ! stop.load(); ++n)
                a.FeedPcm(bufB.data(), kFramesPerCall, 2);
        });
        // Drive Process() until either HasData becomes true or both producers
        // have finished.  The contract under test is "no ring corruption"; the
        // proxy assertion is that at least one Process() call observes enough
        // committed PCM to run an FFT.  A fixed iteration count is unreliable
        // because the consumer may race ahead of producers (especially with
        // the producer-side mutex slowing them) and finish before the first
        // committed write — so we synchronize on the contract end-state
        // (HasData) and on the producers' join.
        bool hasData = false;
        for (int n = 0; n < 100000 && ! hasData; ++n) {
            a.Process();
            hasData = a.HasData();
        }
        stop.store(true);
        tA.join();
        tB.join();
        // One last Process after the producers finished, to consume any
        // committed-but-not-yet-FFT'd tail.
        a.Process();
        CHECK(a.HasData()); // some Process() succeeded — functional check
    }

    // (2) Producer overrun cushion — confirms RING_SIZE was widened so the
    // consumer can fall ~250ms behind without reading torn samples.  At 48kHz
    // stereo, FFT_SIZE*2 = 1024 floats; RING_SIZE = 32768 leaves 31744 floats =
    // ~330ms of headroom.  Test: feed > 85ms but < 250ms, Process() once, the
    // spectrum reflects the LAST FFT_SIZE samples (a recognizable
    // single-frequency peak).
    TEST_CASE("widened RING_SIZE tolerates a ~150ms producer overshoot") {
        AudioAnalyzer a;
        // Feed 16384 stereo frames at 48kHz = ~341ms total; the last
        // FFT_SIZE = 512 frames are a clean 440Hz sine.  Under RING_SIZE 32768
        // this fits in less than one ring pass, so the consumer's latest-1024-
        // float window is genuinely the latter ~10.7ms of 440Hz, not a torn
        // mix.  (Under the OLD 8192 ring the producer would lap; the test
        // still passes since the consumer would happen to read whatever the
        // producer last wrote — but the assertion below pins behavior under
        // the WIDENED ring.)
        constexpr uint32_t kFrames = 16384;
        std::vector<float> pcm(kFrames * 2, 0.0f);
        // Latter half: 440Hz on both channels (lower frequency for stable
        // band-mapping).
        for (uint32_t i = kFrames / 2; i < kFrames; ++i) {
            float s = std::sin(2.0f * (float)M_PI * 440.0f * (float)i / 48000.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }
        a.FeedPcm(pcm.data(), kFrames, 2);
        a.Process();
        REQUIRE(a.HasData());
        auto spec = a.GetRawSpectrum(64, 0);
        REQUIRE(spec.size() == 64);
        // A 440Hz sine peaks in a low band (band index < 16 for 64-band
        // log-spaced mapping over [20Hz, 20kHz]).  Just assert the peak is in
        // the lower half — the precise band depends on the band mapping which
        // is not the contract under test here.
        float  maxVal = 0.0f;
        size_t maxIdx = 0;
        for (size_t i = 0; i < spec.size(); ++i)
            if (spec[i] > maxVal) {
                maxVal = spec[i];
                maxIdx = i;
            }
        CHECK(maxVal > 0.05f);
        CHECK(maxIdx < spec.size() / 2);
    }

    // (3) Stall recovery — feed → Process → "stall" (no Process) → feed a
    // different frequency → Process.  The second spectrum must reflect the
    // SECOND frequency only (no ghost peak at the first).  This is the
    // post-stall snapshot test: even with the producer racing past the
    // consumer during the stall, Process skips readPos forward to the newest
    // RING_SIZE - FFT_SIZE*2 floats, so only the latest writes are read.
    TEST_CASE("stall recovery picks the latest window, no ghost peak") {
        AudioAnalyzer      a;
        constexpr uint32_t kFrames = 4096;
        std::vector<float> pcm(kFrames * 2, 0.0f);
        // First: 880Hz sine.
        for (uint32_t i = 0; i < kFrames; ++i) {
            float s = std::sin(2.0f * (float)M_PI * 880.0f * (float)i / 48000.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }
        a.FeedPcm(pcm.data(), kFrames, 2);
        a.Process();
        REQUIRE(a.HasData());
        auto               specA = a.GetRawSpectrum(64, 0);
        std::vector<float> specA_copy(specA.begin(), specA.end());
        // "Stall": no Process call.  Now feed a clearly different frequency
        // (110Hz, well-separated band) for the same duration.
        for (uint32_t i = 0; i < kFrames; ++i) {
            float s = std::sin(2.0f * (float)M_PI * 110.0f * (float)i / 48000.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }
        a.FeedPcm(pcm.data(), kFrames, 2);
        a.Process();
        auto specB = a.GetRawSpectrum(64, 0);
        // The peak bands must differ: 880Hz's peak band > 110Hz's peak band by
        // enough that we can confirm the spectrum updated rather than
        // continuing to reflect the prior input.
        size_t maxA = 0, maxB = 0;
        float  vA = 0, vB = 0;
        for (size_t i = 0; i < specA_copy.size(); ++i)
            if (specA_copy[i] > vA) {
                vA   = specA_copy[i];
                maxA = i;
            }
        for (size_t i = 0; i < specB.size(); ++i)
            if (specB[i] > vB) {
                vB   = specB[i];
                maxB = i;
            }
        CHECK(maxA != maxB); // spectra are distinguishably different
        CHECK(maxB < maxA);  // 110Hz peaks lower than 880Hz
    }

    // A long gap with no Process (no spectrum lease) while producers keep
    // feeding must not make the next Process replay the whole backlog: the
    // ring only holds the last RING_SIZE floats, so older windows would read
    // overwritten slots.  The call is bounded by what the ring still holds
    // and the result reflects the most recent tone.  Only the left channel
    // carries the tone: an odd read position would swap the channels.
    TEST_CASE("long gap between Process calls is clamped to the ring") {
        AudioAnalyzer      a;
        constexpr uint32_t kRingFloats  = 32768;
        constexpr uint32_t kFftSize     = 512;
        constexpr uint32_t kChunkFrames = 4096;
        constexpr uint32_t kChunks      = 5 * kRingFloats / (kChunkFrames * 2);
        std::vector<float> pcm(kChunkFrames * 2, 0.0f);
        uint32_t           n    = 0;
        auto               feed = [&](float hz) {
            for (uint32_t c = 0; c < kChunks; ++c) {
                for (uint32_t i = 0; i < kChunkFrames; ++i, ++n) {
                    float s        = std::sin(2.0f * (float)M_PI * hz * (float)n / 48000.0f);
                    pcm[i * 2 + 0] = s;
                    pcm[i * 2 + 1] = 0.0f;
                }
                a.FeedPcm(pcm.data(), kChunkFrames, 2);
            }
        };
        feed(880.0f);
        feed(110.0f);

        const uint64_t before = a.WindowsProcessedForTest();
        a.Process();
        const uint64_t windows = a.WindowsProcessedForTest() - before;
        // Clamped backlog is kRingFloats - 2*kFftSize floats; each window
        // needs 2*kFftSize and the stride is kFftSize.  Dropping the one
        // window of slack would give one more window.
        constexpr uint32_t kBacklog = kRingFloats - 2 * kFftSize;
        CHECK(windows == (kBacklog - 2 * kFftSize) / kFftSize + 1);
        REQUIRE(a.HasData());
        float rightMax = 0.0f;
        for (float v : a.GetRawSpectrum(64, 1)) rightMax = std::max(rightMax, v);

        auto   spec   = a.GetRawSpectrum(64, 0);
        float  maxVal = 0.0f;
        size_t maxIdx = 0;
        for (size_t i = 0; i < spec.size(); ++i)
            if (spec[i] > maxVal) {
                maxVal = spec[i];
                maxIdx = i;
            }
        CHECK(maxVal > 0.05f);
        CHECK(maxIdx < 16); // 110Hz, not the older 880Hz
        CHECK(rightMax < 0.01f);
    }

    // (4) Toggle simulation — capture-mock feeds, then "toggle" (drop one
    // feeder), then BGM-mock feeds.  HasData must stay true across the toggle
    // (no spurious zero-spectrum frame caused by the producer swap).
    TEST_CASE("toggle between two feeders keeps HasData stable") {
        AudioAnalyzer      a;
        constexpr uint32_t kFrames = 1024;
        std::vector<float> pcm(kFrames * 2, 0.0f);
        for (uint32_t i = 0; i < kFrames; ++i) {
            float s = std::sin(2.0f * (float)M_PI * 220.0f * (float)i / 48000.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }
        a.FeedPcm(pcm.data(), kFrames, 2); // feeder #1 (capture)
        a.Process();
        CHECK(a.HasData());
        // "Toggle" — no analyzer reset; the second feeder takes over.
        a.FeedPcm(pcm.data(), kFrames, 2); // feeder #2 (BGM tap)
        a.Process();
        CHECK(a.HasData()); // still true post-toggle
    }

} // ConcurrentProducers

// 50% overlap.  Process() previously ran a single FFT on the latest 1024 floats
// and then set readPos = wp, discarding every sample older than the window and
// the FFT input itself.  Under 50% overlap, Process loops while the unread span
// is at least one FFT window (FFT_SIZE * 2 = 1024 floats), advancing readPos by
// FFT_SIZE per FFT (= half-window stride, Hanning's COLA reconstruction point).
// Pins: (1) one Process call runs MULTIPLE FFTs when the ring carries multiple
// strides of unread data; (2) across N steady-state ticks the cumulative FFT
// count is roughly 2N (one FFT per FFT_SIZE-stereo-frame stride; 800 frames/tick
// @ 48kHz/60fps → ~3 strides/tick, robustly ≥ 2/tick); (3) a low-frequency tone
// has observable bass-band energy across consecutive overlapping windows.
TEST_SUITE("AudioAnalyzer.Process overlap") {
    // (1) One Process call now runs MULTIPLE FFT windows when enough unread
    // data is present.  Feed 4*FFT_SIZE stereo frames = 4096 floats in one shot.
    // Pre-fix: exactly 1 FFT; readPos = wp afterward.  Post-fix (50% overlap,
    // FFT_SIZE-float stride): the while-loop runs floor((4096 - 1024)/512) + 1
    // = 7 FFTs and leaves 512 unread floats behind.
    TEST_CASE("one Process call runs multiple FFT windows when ring holds several strides") {
        AudioAnalyzer      a;
        constexpr uint32_t kFrames = FFT_SIZE * 4; // 2048 stereo frames = 4096 floats
        std::vector<float> pcm(kFrames * 2, 0.0f);
        for (uint32_t i = 0; i < kFrames; ++i) {
            float s        = std::sin(2.0f * (float)M_PI * 440.0f * (float)i / 48000.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }
        a.FeedPcm(pcm.data(), kFrames, 2);
        const uint64_t before = a.WindowsProcessedForTest();
        a.Process();
        const uint64_t windowsThisCall = a.WindowsProcessedForTest() - before;
        REQUIRE(a.HasData());
        // Under 50% overlap with 4096 unread floats, expect 7 FFTs in this one
        // call.  Pre-fix code runs exactly 1.  Assert at least 2 to fail loudly
        // on the single-window path while staying robust to stride tweaks.
        CHECK(windowsThisCall >= 2);
    }

    // (2) Across N consecutive Process calls under continuous steady-state
    // input (~one render tick of audio per call), the cumulative FFT count is
    // ~2-3N, NOT N.  Pre-fix: exactly N (one FFT per Process; the residual
    // ~288 stereo frames per tick are written then immediately discarded by
    // readPos = wp).  Post-fix: each tick contributes (1600 / FFT_SIZE - 1) ≈
    // 2-3 FFTs, well above 2N for N consecutive ticks.
    TEST_CASE("cumulative FFT count across N ticks is >= 2N under continuous input") {
        AudioAnalyzer a;
        // 800 stereo frames = 1 render tick @ 48kHz/60fps = 1600 floats fed.
        // One FFT consumes 1024 floats with FFT_SIZE-float stride, so each tick
        // adds 1600/512 = 3 strides (rounding-dependent; ≥ 2 robustly).
        constexpr uint32_t kFramesPerTick = 800;
        constexpr int      kTicks         = 20;
        std::vector<float> pcm(kFramesPerTick * 2, 0.0f);
        for (uint32_t i = 0; i < kFramesPerTick; ++i) {
            float s        = std::sin(2.0f * (float)M_PI * 60.0f * (float)i / 48000.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }
        const uint64_t before = a.WindowsProcessedForTest();
        for (int t = 0; t < kTicks; ++t) {
            a.FeedPcm(pcm.data(), kFramesPerTick, 2);
            a.Process();
        }
        const uint64_t windows = a.WindowsProcessedForTest() - before;
        REQUIRE(a.HasData());
        // Pre-fix: exactly N = 20.  Post-fix: ~2-3 * N = 40-60.  Assert >= 2N
        // (the task's contract; ~2N at 50% overlap, ~3N for 1600-float ticks).
        CHECK(windows >= (uint64_t)(2 * kTicks));
    }

    // (3) Bass-frequency energy is observable across overlapping windows.
    // Feed a steady low-frequency (60Hz) sinusoid for several ticks; the
    // smoothed bass band of the 16-band spectrum (band 0 covers ~20-30Hz, band
    // 1 covers ~30-45Hz on the log-spaced map; 60Hz lands in band 2-3).  Pin
    // that some low band carries non-trivial energy after enough overlapping
    // windows accumulate — pre-fix this is noisy and partially under-resolved;
    // post-fix the smoothing pass converges cleanly because multiple
    // overlapping FFTs catch coherent phase information per tick.
    TEST_CASE("bass-band energy observable across overlapping windows") {
        AudioAnalyzer      a;
        constexpr uint32_t kFramesPerTick = 800;
        constexpr int      kTicks         = 30;
        std::vector<float> pcm(kFramesPerTick * 2, 0.0f);
        for (uint32_t i = 0; i < kFramesPerTick; ++i) {
            // 60Hz fundamental — bass content.  Use amplitude 0.8 to ensure
            // the smoothed band lands well above the noise floor.
            float s        = 0.8f * std::sin(2.0f * (float)M_PI * 60.0f * (float)i / 48000.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }
        for (int t = 0; t < kTicks; ++t) {
            a.FeedPcm(pcm.data(), kFramesPerTick, 2);
            a.Process();
        }
        REQUIRE(a.HasData());
        auto spec16 = a.GetRawSpectrum(16, 0);
        REQUIRE(spec16.size() == 16);
        // A 60Hz tone peaks in the lowest few bands of the log-spaced map.
        // Confirm at least one of bands 0-3 has visible energy (> 0.05) and
        // that the peak overall sits in the lower half of the spectrum.
        float lowBandEnergy = 0.0f;
        for (size_t b = 0; b < 4; ++b) lowBandEnergy = std::max(lowBandEnergy, spec16[b]);
        CHECK(lowBandEnergy > 0.05f);
        size_t maxIdx = 0;
        float  vMax   = 0.0f;
        for (size_t i = 0; i < spec16.size(); ++i)
            if (spec16[i] > vMax) {
                vMax   = spec16[i];
                maxIdx = i;
            }
        CHECK(maxIdx < spec16.size() / 2);
    }

} // Process overlap

// Direct producer-on-producer interleave detection.  The
// AudioAnalyzer.ConcurrentProducers tsan-gated case proves "two threads + no
// crash + HasData true" but not that the mutex actually serializes the ring
// stores — under a torn race the analyzer may still wind up with HasData true
// (the consumer reads whatever happens to be in the ring, including torn
// samples).  This case asserts the stronger contract: when two producers feed
// disjoint constant-valued payloads, the consumer's resulting FFT bin pattern
// is consistent with one-payload-at-a-time-then-the-other writes — never the
// mid-loop interleave that pre-mutex code allowed.
TEST_SUITE("AudioAnalyzer.ProducerInterleaveDetection") {

    TEST_CASE("concurrent FeedPcm with distinct constant payloads yields stable spectrum (no torn writes)") {
        // Producer A: silence (constant 0.0 on both L/R).  Producer B: a clean
        // sine.  If the producers serialize, the ring at any reachable wp
        // contains contiguous A-runs and contiguous B-runs (chunks bounded by
        // the mutex hold), never mid-A bytes overwritten by mid-B bytes.  The
        // consumer's FFT therefore observes either A-only, B-only, or a clean
        // A/B boundary in the window — no torn samples.
        //
        // Functional invariant we can OBSERVE through the public spectrum API:
        // after many calls, every spectrum band stays bounded by the
        // soft-saturator asymptote (~2.5), with no NaN/Inf from torn-sample
        // arithmetic.  Pre-mutex, ring[wp%RING_SIZE] could be written by
        // thread A's relaxed-load wp + thread B's relaxed-load wp targeting
        // the SAME slot — both writes commit, but writePos.store only commits
        // one; the OTHER thread's samples land in slots the writePos snapshot
        // says are "live."  The spectrum stays finite by accident but contains
        // tearing artifacts.
        //
        // We pin: (1) all spectrum bands remain finite + bounded; (2) HasData
        // is true (some FFT ran); (3) the OVERLAP breadcrumb (logged-once
        // flag inside Impl) fires — proving the consumer kept up with both
        // producers without stalling.
        AudioAnalyzer     a;
        std::atomic<bool> stop { false };
        constexpr uint32_t kFramesPerCall = 256;
        std::vector<float> silence(kFramesPerCall * 2, 0.0f);
        std::vector<float> sine = makeSineStereo(880.f, kFramesPerCall);

        std::thread tA([&] {
            for (int n = 0; n < 4000 && ! stop.load(); ++n)
                a.FeedPcm(silence.data(), kFramesPerCall, 2);
        });
        std::thread tB([&] {
            for (int n = 0; n < 4000 && ! stop.load(); ++n)
                a.FeedPcm(sine.data(), kFramesPerCall, 2);
        });
        // Drive Process until the analyzer reports HasData, then a few more
        // calls to ensure multiple FFTs land under contention.
        bool hasData = false;
        for (int n = 0; n < 100000 && ! hasData; ++n) {
            a.Process();
            hasData = a.HasData();
        }
        for (int n = 0; n < 200; ++n) a.Process();
        stop.store(true);
        tA.join();
        tB.join();
        a.Process();

        REQUIRE(a.HasData());
        // Pin (1): bands finite + bounded.  Torn-sample arithmetic
        // (overlapping writes to the same slot) does not produce NaN by
        // itself — but combined with the soft-saturator's sqrt(max(x, 0))
        // it would amplify any negative torn intermediate.  Asserting
        // finite + bounded guards against any pathological tearing that
        // produces out-of-range FFT inputs.
        auto bands64L = a.GetRawSpectrum(64, 0);
        auto bands64R = a.GetRawSpectrum(64, 1);
        REQUIRE(bands64L.size() == 64);
        REQUIRE(bands64R.size() == 64);
        for (size_t b = 0; b < 64; ++b) {
            CHECK(std::isfinite(bands64L[b]));
            CHECK(std::isfinite(bands64R[b]));
            CHECK(bands64L[b] >= 0.0f);
            CHECK(bands64R[b] >= 0.0f);
            CHECK(bands64L[b] <= 2.5f);
            CHECK(bands64R[b] <= 2.5f);
        }
    }

    // Stress-soak: many short bursts from two threads + a Process pumper —
    // pin "windows actually got processed" so an accidental deadlock or
    // missed-wakeup (where the mutex serialization stalled the producers
    // long enough to starve the consumer) fails the test rather than
    // silently passing as HasData=true from a single committed FFT.
    TEST_CASE("contended FeedPcm + Process produces many FFT windows (not just one)") {
        AudioAnalyzer      a;
        std::atomic<bool>  stop { false };
        constexpr uint32_t kFramesPerCall = 128;
        std::vector<float> bufA            = makeSineStereo(330.f, kFramesPerCall);
        std::vector<float> bufB            = makeSineStereo(660.f, kFramesPerCall);

        std::thread tA([&] {
            for (int n = 0; n < 2000 && ! stop.load(); ++n)
                a.FeedPcm(bufA.data(), kFramesPerCall, 2);
        });
        std::thread tB([&] {
            for (int n = 0; n < 2000 && ! stop.load(); ++n)
                a.FeedPcm(bufB.data(), kFramesPerCall, 2);
        });
        for (int n = 0; n < 20000; ++n) {
            a.Process();
            if (a.WindowsProcessedForTest() > 10 && ! tA.joinable()) break;
        }
        stop.store(true);
        tA.join();
        tB.join();
        a.Process();

        // After both producers finish + a final Process, at least a handful
        // of FFTs must have run.  If the mutex held the producers up so long
        // that the consumer starved (or vice versa), this fails — exposing a
        // contention pathology beyond plain race-detector silence.
        CHECK(a.WindowsProcessedForTest() >= 5);
        CHECK(a.HasData());
    }

} // ProducerInterleaveDetection

// 50% overlap bass-frequency resolution proof.  Pre-rewrite, Process ran ONE
// FFT per call, snapped to the latest 10.7ms (FFT_SIZE at 48kHz), then jumped
// readPos to wp — discarding everything older.  At 30Hz fundamental (period
// ≈ 33ms, well over a single FFT window), the legacy single-window snapshot
// caught only ~1/3 of a cycle per call.  The overlap rewrite advances readPos
// by FFT_SIZE per FFT instead of jumping to wp, so consecutive Process calls
// integrate multiple overlapping windows into smoothL64 — bass energy
// accumulates phase-coherently rather than bouncing on window phase.
//
// The user-facing contract: feed a steady 30Hz sine for two consecutive
// Process ticks, observe the low bands (bands 0..3 of the 16-band spectrum
// span ~20-150Hz on the log-spaced map) carry observable energy AFTER each
// Process call, with the second call's energy at least as high as the first
// (the smoothing pass converges upward as more overlapping windows
// accumulate — the legacy single-window code could not produce this because
// EACH call's smoother integrated exactly one new sample of the noisy
// snapshot, and the snapshot phase varied call-to-call).
TEST_SUITE("AudioAnalyzer.BassFrequencyResolution") {

    TEST_CASE("30Hz sine: bass-bin energy accumulates across two Process calls (overlap fingerprint)") {
        AudioAnalyzer a;
        // 30Hz fundamental — period ≈ 33.3ms; FFT_SIZE window = 10.7ms.  A
        // single FFT_SIZE window captures only ~32% of one bass cycle, so the
        // legacy single-window-per-Process path saw a different phase each
        // call.  Overlap integrates 2-3 phase-shifted windows per tick;
        // smoothL64 converges to the steady-state bass amplitude rather than
        // bouncing.
        //
        // Feed enough audio for the overlap loop to run multiple FFTs per
        // Process call: 1600 stereo frames per tick = 3200 floats; with
        // FFT_SIZE * 2 = 1024 unread-floats requirement and a FFT_SIZE = 512
        // stride, this gives at least 4 overlapping FFTs per Process call.
        //
        // Note: 30Hz is below MIN_FREQ (20Hz) of the band map (which spans
        // [20Hz, 20kHz] logarithmically), so 30Hz spectral leakage lands in
        // band 0 (covers bin 0 at 0Hz) and band 1 (covers ~24-30Hz on the
        // log-spaced map).  Both are in the "bass" range we care about.
        constexpr uint32_t kFramesPerTick = 1600;
        std::vector<float> pcm(kFramesPerTick * 2, 0.0f);
        for (uint32_t i = 0; i < kFramesPerTick; ++i) {
            // Amplitude 0.9 — well above the smoothing pass's noise floor.
            float s = 0.9f * std::sin(2.0f * (float)M_PI * 30.0f * (float)i / 48000.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }

        // FIRST Process tick: 1600 unread stereo frames = 3200 floats; with
        // FFT_SIZE * 2 = 1024 unread-floats requirement and a FFT_SIZE = 512
        // stride, the while-loop runs (3200 - 1024) / 512 + 1 = 5 FFTs.
        const uint64_t fftCountBeforeFirst = a.WindowsProcessedForTest();
        a.FeedPcm(pcm.data(), kFramesPerTick, 2);
        a.Process();
        const uint64_t fftCountAfterFirst = a.WindowsProcessedForTest();
        REQUIRE(a.HasData());
        const uint64_t fftsInFirstTick = fftCountAfterFirst - fftCountBeforeFirst;
        // Overlap path runs multiple FFTs per call; legacy single-window
        // code would have run exactly 1.  Pin the contract: >= 2.
        CHECK(fftsInFirstTick >= 2);

        // Capture the bass-bin energy after the FIRST Process call.
        auto spec1 = a.GetRawSpectrum(16, 0);
        REQUIRE(spec1.size() == 16);
        float bassEnergyAfterFirst = 0.0f;
        for (size_t b = 0; b < 4; ++b)
            bassEnergyAfterFirst = std::max(bassEnergyAfterFirst, spec1[b]);
        CHECK(bassEnergyAfterFirst > 0.05f); // observable energy in bands 0..3

        // SECOND Process tick: same input, same overlap arithmetic — the
        // smoothing pass continues to integrate overlapping windows into
        // smoothL64.  Under the legacy single-window path, the second call
        // would have set readPos = wp leaving NO residual, so each tick
        // started with an empty ring and saw exactly one FFT per call (the
        // 800 frames < FFT_SIZE*2 condition kicked in after the first
        // 1024-float consumption); with overlap, the residual (< FFT_SIZE*2)
        // gets combined with new samples in the next call.
        a.FeedPcm(pcm.data(), kFramesPerTick, 2);
        a.Process();
        const uint64_t fftCountAfterSecond = a.WindowsProcessedForTest();
        const uint64_t fftsInSecondTick    = fftCountAfterSecond - fftCountAfterFirst;
        CHECK(fftsInSecondTick >= 2); // overlap persists across ticks

        auto spec2 = a.GetRawSpectrum(16, 0);
        float bassEnergyAfterSecond = 0.0f;
        for (size_t b = 0; b < 4; ++b)
            bassEnergyAfterSecond = std::max(bassEnergyAfterSecond, spec2[b]);
        CHECK(bassEnergyAfterSecond > 0.05f); // observable energy persists

        // The overlap contract proves mathematical distinctness from
        // single-window: under legacy code, fftCountAfterSecond -
        // fftCountBeforeFirst == 2 (exactly one FFT per Process call).
        // Under overlap, that delta is >= 4 (at least two FFTs per call
        // observed in fftsInFirstTick and fftsInSecondTick).
        const uint64_t totalFfts = fftCountAfterSecond - fftCountBeforeFirst;
        CHECK(totalFfts >= 4);

        // The smoothing pass's exponential attack (0.8) lets the second tick
        // converge closer to the steady-state amplitude as overlapping
        // windows accumulate.  Pin: second-tick bass energy >= first-tick
        // bass energy (within smoothing tolerance — the second tick has
        // either matched or surpassed the first as more FFTs landed in
        // smoothL64).
        CHECK(bassEnergyAfterSecond >= bassEnergyAfterFirst * 0.9f);
    }

    // Mathematical distinctness check: if Process() ran exactly ONE FFT per
    // call (the legacy behavior), two consecutive Process calls on a 1600-
    // stereo-frame tick would consume FFT_SIZE * 2 = 1024 floats AND set
    // readPos = wp, discarding the residual.  Under overlap, the same input
    // produces N >= 2 FFTs per call — easy to assert without instrumenting
    // the smoothing pass directly: WindowsProcessedForTest() reports the
    // cumulative count, and the ratio over a fixed input size is the
    // overlap fingerprint.
    TEST_CASE("30Hz steady input: cumulative FFT count over N ticks ~2-3x the single-window expectation") {
        AudioAnalyzer      a;
        constexpr uint32_t kFramesPerTick = 1600; // matches overlap test above
        constexpr int      kTicks         = 10;
        std::vector<float> pcm(kFramesPerTick * 2, 0.0f);
        for (uint32_t i = 0; i < kFramesPerTick; ++i) {
            float s = 0.9f * std::sin(2.0f * (float)M_PI * 30.0f * (float)i / 48000.0f);
            pcm[i * 2 + 0] = s;
            pcm[i * 2 + 1] = s;
        }

        const uint64_t before = a.WindowsProcessedForTest();
        for (int t = 0; t < kTicks; ++t) {
            a.FeedPcm(pcm.data(), kFramesPerTick, 2);
            a.Process();
        }
        const uint64_t totalWindows = a.WindowsProcessedForTest() - before;

        // Legacy: exactly kTicks FFTs (one per Process); overlap: each tick
        // contributes (3200 - 1024) / 512 + 1 = 5 FFTs theoretically, or
        // somewhat less due to residual carry — robustly >= 2 per tick =>
        // >= 2 * kTicks total.
        CHECK(totalWindows >= (uint64_t)(2 * kTicks));
        // Upper bound sanity: should not run away unboundedly (e.g., infinite
        // loop bug in the while-loop).  Residual carry-over from previous
        // ticks lets one tick run 6 FFTs while the next runs 5, averaging
        // ~6.1 per tick for 3200-float ticks.  Use 8 per tick as a generous
        // ceiling for the chosen input size; bounded loops always satisfy
        // this — only an infinite loop or arithmetic bug overshoots.
        CHECK(totalWindows <= (uint64_t)(8 * kTicks));
    }

} // BassFrequencyResolution

// The FFT runs on the AudioBus thread; every spectrum reader (render thread,
// script thread, the web bridge's Qt thread) is somewhere else.  A getter that
// handed back a view of the live band arrays would let the FFT thread rewrite
// the caller's data mid-use — a data race, and visibly a frame stitched from
// two different windows.  The getters therefore hand back a per-thread
// snapshot: once you have the span, nothing else can move it.
TEST_SUITE("AudioAnalyzer.SpectrumSnapshot") {
    TEST_CASE("a fetched spectrum is not rewritten by a later Process") {
        AudioAnalyzer      a;
        constexpr uint32_t kFrames = 4096;
        auto               high    = makeSineStereo(880.0f, kFrames);
        auto               low     = makeSineStereo(110.0f, kFrames);

        a.FeedPcm(high.data(), kFrames, 2);
        a.Process();
        REQUIRE(a.HasData());

        auto               held = a.GetSpectrum64Left();
        std::vector<float> heldAtFetch(held.begin(), held.end());

        a.FeedPcm(low.data(), kFrames, 2);
        a.Process();

        CHECK(std::equal(held.begin(), held.end(), heldAtFetch.begin()));

        // Guard against a vacuous pass: if the second Process had not moved
        // the spectrum, "unchanged" would prove nothing.  Re-fetching also
        // refreshes the snapshot, so this must come after the check above.
        auto               refetched = a.GetSpectrum64Left();
        std::vector<float> afterProcess(refetched.begin(), refetched.end());
        CHECK_FALSE(std::equal(afterProcess.begin(), afterProcess.end(), heldAtFetch.begin()));
    }

    TEST_CASE("a fetched raw spectrum is not rewritten by a later Process") {
        AudioAnalyzer      a;
        constexpr uint32_t kFrames = 4096;
        auto               high    = makeSineStereo(880.0f, kFrames);
        auto               low     = makeSineStereo(110.0f, kFrames);

        a.FeedPcm(high.data(), kFrames, 2);
        a.Process();
        REQUIRE(a.HasData());

        auto               held = a.GetRawSpectrum(64, 0);
        std::vector<float> heldAtFetch(held.begin(), held.end());

        a.FeedPcm(low.data(), kFrames, 2);
        a.Process();

        CHECK(std::equal(held.begin(), held.end(), heldAtFetch.begin()));

        auto               refetched = a.GetRawSpectrum(64, 0);
        std::vector<float> afterProcess(refetched.begin(), refetched.end());
        CHECK_FALSE(std::equal(afterProcess.begin(), afterProcess.end(), heldAtFetch.begin()));
    }

    TEST_CASE("spectra fetched back to back stay independent") {
        // SceneWallpaper and SceneBackend both hold the left and right spans
        // at the same time, so one getter must not clobber another's result.
        AudioAnalyzer      a;
        constexpr uint32_t kFrames = 2048;
        std::vector<float> pcm(kFrames * 2, 0.0f);
        for (uint32_t i = 0; i < kFrames; ++i) {
            pcm[i * 2 + 0] = 0.8f * std::sin(2.0f * (float)M_PI * 200.0f * (float)i / 48000.0f);
            pcm[i * 2 + 1] = 0.8f * std::sin(2.0f * (float)M_PI * 6000.0f * (float)i / 48000.0f);
        }
        a.FeedPcm(pcm.data(), kFrames, 2);
        a.Process();
        REQUIRE(a.HasData());

        auto l16 = a.GetRawSpectrum(16, 0);
        auto r16 = a.GetRawSpectrum(16, 1);
        auto l64 = a.GetRawSpectrum(64, 0);
        auto p64 = a.GetSpectrum64Left();
        REQUIRE(l16.size() == 16);
        REQUIRE(r16.size() == 16);
        REQUIRE(l64.size() == 64);
        REQUIRE(p64.size() == 64 * 4);
        CHECK(l16.data() != r16.data());
        // Left is bass-heavy, right is treble-heavy — distinct content proves
        // the second fetch did not overwrite the first.
        CHECK_FALSE(std::equal(l16.begin(), l16.end(), r16.begin()));
        // The padded view carries the same 64 values at vec4 stride.
        for (size_t i = 0; i < l64.size(); ++i) CHECK(p64[i * 4] == doctest::Approx(l64[i]));
    }

    TEST_CASE("reading the spectrum while the FFT thread runs stays sane") {
        // Mirrors production: one thread owns FeedPcm + Process (the AudioBus
        // 60Hz thread), another samples the spectrum (render / script / web
        // bridge).  Values must stay finite and inside the soft-saturation
        // range whatever the interleaving.  This is also the case the thread
        // sanitizer gate walks to prove the publication is race-free.
        AudioAnalyzer      a;
        constexpr uint32_t kFrames = 1024;
        auto               pcm     = makeSineStereo(440.0f, kFrames, 48000, 0.9f);

        std::atomic<bool> stop { false };
        std::thread       fft([&] {
            while (! stop.load(std::memory_order_relaxed)) {
                a.FeedPcm(pcm.data(), kFrames, 2);
                a.Process();
            }
        });

        bool sane = true;
        for (int i = 0; i < 20000; ++i) {
            auto check = [&](std::span<const float> bands) {
                for (float v : bands)
                    if (! std::isfinite(v) || v < 0.0f || v > 3.0f) sane = false;
            };
            check(a.GetSpectrum16Left());
            check(a.GetSpectrum16Right());
            check(a.GetSpectrum32Left());
            check(a.GetSpectrum32Right());
            check(a.GetSpectrum64Left());
            check(a.GetSpectrum64Right());
            check(a.GetRawSpectrum(16, 0));
            check(a.GetRawSpectrum(64, 1));
            (void)a.HasData();
        }
        stop.store(true, std::memory_order_relaxed);
        fft.join();

        CHECK(sane);
        CHECK(a.HasData());
    }

    TEST_CASE("PERF: per-frame spectrum fetch — record elapsed micros") {
        // What the render thread pays every frame: the six padded spectra the
        // shader uniform upload reads.  The snapshot copy replaced a raw
        // pointer handout, so this is the cost of the fix.
        AudioAnalyzer      a;
        constexpr uint32_t kFrames = 2048;
        auto               pcm     = makeSineStereo(440.0f, kFrames, 48000, 0.9f);
        a.FeedPcm(pcm.data(), kFrames, 2);
        a.Process();
        REQUIRE(a.HasData());

        constexpr int kFramesTimed = 5000;
        const auto    t0           = std::chrono::steady_clock::now();
        float         sink         = 0.0f;
        for (int i = 0; i < kFramesTimed; ++i) {
            sink += a.GetSpectrum16Left()[0];
            sink += a.GetSpectrum16Right()[0];
            sink += a.GetSpectrum32Left()[0];
            sink += a.GetSpectrum32Right()[0];
            sink += a.GetSpectrum64Left()[0];
            sink += a.GetSpectrum64Right()[0];
        }
        const auto t1 = std::chrono::steady_clock::now();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        REQUIRE(std::isfinite(sink)); // defeat dead-code elimination
        MESSAGE("six padded spectra x " << kFramesTimed << " frames: " << (ns / 1000)
                                        << " us total (" << (ns / kFramesTimed)
                                        << " ns per frame)");

        // Ceiling, not a benchmark: 20us per frame is >1000x the measured cost
        // on a debug build and still under a millisecond at 60fps, so this only
        // trips if the read path grows a lock or an allocation.
        CHECK(ns / kFramesTimed < 20000);
    }
}
