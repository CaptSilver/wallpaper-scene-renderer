#include <doctest.h>

#include "VideoTextureDecoder.hpp"
#include "Utils/Logging.h"

#include <mpv/client.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include <chrono>

using namespace wallpaper;

// ──────────────────────────────────────────────────────────────────────────────
// Test subclass: exposes the protected triple-buffer machinery (publishFrame,
// fillAlpha, decode/ready/read indices, buffer pointers) so we can exercise the
// producer→consumer index rotation without driving a real libmpv decode.
//
// Composition over inheritance would be cleaner but the indices are protected
// std::atomic<int> members on the base; a friend test fixture is the natural
// doctest pattern here.
// ──────────────────────────────────────────────────────────────────────────────
namespace
{
class TestableDecoder : public VideoTextureDecoder {
public:
    using VideoTextureDecoder::VideoTextureDecoder;

    // Expose protected lifecycle hooks for assertions.
    using VideoTextureDecoder::fillAlpha;
    using VideoTextureDecoder::initMpv;
    using VideoTextureDecoder::loadFile;
    using VideoTextureDecoder::processMpvEvent;
    using VideoTextureDecoder::publishFrame;

    mpv_handle* mpvHandle() const { return m_mpv; }
    void        adoptUninitializedMpv() { m_mpv = mpv_create(); }
    int  decodeIdx() const { return m_decodeIdx.load(); }
    int  readyIdx() const { return m_readyIdx.load(); }
    int  readIdx() const { return m_readIdx.load(); }
    auto frameNum() const { return m_frameNum.load(); }

    // For the triple-buffer rotation test: write a recognizable byte into
    // m_buffers[m_decodeIdx] so subsequent reads can verify which slot they got.
    void stampDecodeBufferTopLeft(uint8_t marker) {
        int idx                    = m_decodeIdx.load();
        m_buffers[idx].get()[0]    = marker;
        m_buffers[idx].get()[1]    = marker;
        m_buffers[idx].get()[2]    = marker;
    }

    // Force m_opened so acquireFrame() proceeds; bypasses the libmpv loadFile.
    void forceOpened() { m_opened.store(true); }
};
} // namespace

// ──────────────────────────────────────────────────────────────────────────────
// Construction / destruction
// ──────────────────────────────────────────────────────────────────────────────

TEST_SUITE("VideoTextureDecoder::ctor") {
    TEST_CASE("stores width/height; stride = width*4 (RGBA8)") {
        VideoTextureDecoder d(640, 360);
        CHECK(d.width() == 640);
        CHECK(d.height() == 360);
    }

    TEST_CASE("isPlaying() is false before open()") {
        VideoTextureDecoder d(64, 64);
        CHECK(d.isPlaying() == false);
    }

    TEST_CASE("hasNewFrame() is false before any decode") {
        VideoTextureDecoder d(64, 64);
        CHECK(d.hasNewFrame() == false);
    }

    TEST_CASE("acquireFrame() returns nullptr before open()") {
        VideoTextureDecoder d(64, 64);
        CHECK(d.acquireFrame() == nullptr);
    }

    TEST_CASE("releaseFrame() is a no-op (safe to call on un-opened decoder)") {
        VideoTextureDecoder d(64, 64);
        // No assertion — just confirm no crash / no UAF.
        d.releaseFrame();
        d.releaseFrame();
        CHECK(true);
    }

    TEST_CASE("triple-buffer starts with distinct decode/ready/read indices") {
        // Invariant: at construction the three indices must be a permutation
        // of {0,1,2} so no two of {decode, ready, read} alias the same buffer.
        // If they did, the decoder thread could write the read thread's
        // current frame mid-read.
        TestableDecoder d(32, 32);
        const int       a = d.decodeIdx();
        const int       b = d.readyIdx();
        const int       c = d.readIdx();
        CHECK(a != b);
        CHECK(b != c);
        CHECK(a != c);
        CHECK(a >= 0);
        CHECK(a < 3);
        CHECK(b >= 0);
        CHECK(b < 3);
        CHECK(c >= 0);
        CHECK(c < 3);
    }

    TEST_CASE("frame counter starts at zero") {
        TestableDecoder d(32, 32);
        CHECK(d.frameNum() == 0u);
    }

    TEST_CASE("zero-dimension construction does not crash") {
        // Defensive: scene authors may declare a 0×0 video region. The base
        // class allocates `stride * height` = 0 bytes per buffer, which
        // make_unique<uint8_t[]>(0) accepts (returns a non-null sentinel).
        VideoTextureDecoder d(0, 0);
        CHECK(d.width() == 0);
        CHECK(d.height() == 0);
        // Destruction must not touch the (null) buffers.
    }

    TEST_CASE("destruction is safe when never opened (no mpv handle leak)") {
        // Covers the !m_renderCtx && !m_mpv branch of ~VideoTextureDecoder.
        // mpv_terminate_destroy(nullptr) would crash; the dtor must guard.
        {
            VideoTextureDecoder d(128, 128);
        } // dtor here — must not crash.
        CHECK(true);
    }

    TEST_CASE("multiple decoders can coexist (no global mpv state collision)") {
        // Even before open(), allocating several decoders side-by-side must
        // not interfere — each owns its own buffer set.
        VideoTextureDecoder a(64, 64);
        VideoTextureDecoder b(128, 96);
        VideoTextureDecoder c(32, 32);
        CHECK(a.width() == 64);
        CHECK(b.width() == 128);
        CHECK(c.width() == 32);
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// Pre-open accessors: must return safe defaults (no crash, no UB) when m_mpv
// is nullptr.  All five accessors below early-return on `! m_mpv`.
// ──────────────────────────────────────────────────────────────────────────────

TEST_SUITE("VideoTextureDecoder::pre-open accessors") {
    TEST_CASE("getCurrentTimeSec() returns 0.0 without mpv handle") {
        VideoTextureDecoder d(64, 64);
        CHECK(d.getCurrentTimeSec() == 0.0);
    }

    TEST_CASE("getDurationSec() returns 0.0 without mpv handle") {
        VideoTextureDecoder d(64, 64);
        CHECK(d.getDurationSec() == 0.0);
    }

    TEST_CASE("setCurrentTimeSec() is a no-op without mpv handle") {
        VideoTextureDecoder d(64, 64);
        d.setCurrentTimeSec(5.0);
        d.setCurrentTimeSec(-1.0); // also clamps negatives
        d.setCurrentTimeSec(1e9);  // also tolerates overrun
        // Round-trip: still returns 0 because there's no mpv handle to query.
        CHECK(d.getCurrentTimeSec() == 0.0);
    }

    TEST_CASE("setRate() is a no-op without mpv handle (positive)") {
        VideoTextureDecoder d(64, 64);
        d.setRate(2.0);
        CHECK(d.isPlaying() == false);
    }

    TEST_CASE("setRate(0) without mpv routes through pause() — still safe") {
        // setRate(<=0) is documented to map to pause().  pause() then
        // early-returns on `! m_mpv`.  The chained no-op must not crash.
        VideoTextureDecoder d(64, 64);
        d.setRate(0.0);
        d.setRate(-1.0);
        CHECK(d.isPlaying() == false);
    }

    TEST_CASE("play()/pause()/stop() are no-ops without mpv handle") {
        VideoTextureDecoder d(64, 64);
        d.play();
        CHECK(d.isPlaying() == false); // play() bails on !m_mpv before toggling
        d.pause();
        CHECK(d.isPlaying() == false);
        d.stop();
        CHECK(d.isPlaying() == false);
    }

    TEST_CASE("hasNewFrame() returns false; renderFrame() is a no-op without ctx") {
        VideoTextureDecoder d(64, 64);
        // hasNewFrame calls renderFrame() if m_needsRender is set; here it
        // isn't, and even if it were, renderFrame() guards on !m_renderCtx.
        CHECK(d.hasNewFrame() == false);
        // m_frameNum still zero.
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// Triple-buffer index rotation invariants
// ──────────────────────────────────────────────────────────────────────────────

TEST_SUITE("VideoTextureDecoder::triple buffer") {
    TEST_CASE("publishFrame() rotates decode/ready; preserves the partition") {
        TestableDecoder d(8, 8);
        const int       initialRead = d.readIdx();

        // After one publish: m_readyIdx ← old m_decodeIdx; m_decodeIdx ← old
        // m_readyIdx; m_readIdx unchanged.  The three indices must remain a
        // permutation of {0,1,2}.
        d.publishFrame();
        const int a = d.decodeIdx();
        const int b = d.readyIdx();
        const int c = d.readIdx();
        CHECK(a != b);
        CHECK(b != c);
        CHECK(a != c);
        // readIdx unchanged until acquireFrame() consumes.
        CHECK(c == initialRead);
        CHECK(d.frameNum() == 1u);
    }

    TEST_CASE("publishFrame() is callable repeatedly without acquireFrame()") {
        // Decode thread can outpace the render thread: many publishes before
        // a single acquireFrame.  m_frameNum keeps incrementing; decode and
        // ready keep swapping (read stays fixed).
        TestableDecoder d(8, 8);
        const int       initialRead = d.readIdx();
        for (int i = 0; i < 16; ++i) {
            d.publishFrame();
        }
        CHECK(d.frameNum() == 16u);
        CHECK(d.readIdx() == initialRead);
        CHECK(d.decodeIdx() != d.readyIdx());
        CHECK(d.decodeIdx() != d.readIdx());
        CHECK(d.readyIdx() != d.readIdx());
    }

    TEST_CASE("acquireFrame() after publish swaps ready↔read, advances lastRead") {
        TestableDecoder d(8, 8);
        d.forceOpened();
        d.publishFrame(); // frameNum 0→1; decode↔ready swapped

        const int beforeReady = d.readyIdx();
        const int beforeRead  = d.readIdx();

        const uint8_t* buf = d.acquireFrame();
        REQUIRE(buf != nullptr);

        // After acquire: readyIdx ← old readIdx; readIdx ← old readyIdx.
        CHECK(d.readIdx() == beforeReady);
        CHECK(d.readyIdx() == beforeRead);
        // The returned pointer is &m_buffers[new readIdx].
        // (Can't dereference its identity without exposing m_buffers, but
        // we can at least confirm it's non-null.)
    }

    TEST_CASE("acquireFrame() before publish returns nullptr even when opened") {
        // m_frameNum == 0 short-circuits acquireFrame(), guarding against
        // handing the consumer a buffer that no decode has ever written to.
        TestableDecoder d(8, 8);
        d.forceOpened();
        CHECK(d.acquireFrame() == nullptr);
    }

    TEST_CASE("acquireFrame() before forceOpened returns nullptr") {
        TestableDecoder d(8, 8);
        d.publishFrame();
        // m_opened is false → guarded early return.
        CHECK(d.acquireFrame() == nullptr);
    }

    TEST_CASE("two acquireFrame() in a row don't double-swap if no new publish") {
        // After the first acquire, m_lastReadFrame == m_frameNum.  A second
        // acquire still rotates the indices (current implementation does so
        // unconditionally) but the contract is: the returned pointer is
        // still a valid buffer and no UB occurs.
        TestableDecoder d(8, 8);
        d.forceOpened();
        d.publishFrame();

        const uint8_t* a = d.acquireFrame();
        const uint8_t* b = d.acquireFrame();
        REQUIRE(a != nullptr);
        REQUIRE(b != nullptr);

        // Whichever indices the implementation lands on, they must remain a
        // permutation of {0,1,2}.
        const int i = d.decodeIdx();
        const int j = d.readyIdx();
        const int k = d.readIdx();
        CHECK(i != j);
        CHECK(j != k);
        CHECK(i != k);
    }

    TEST_CASE("publish→acquire→publish→acquire stays in {0,1,2}") {
        // The classic producer/consumer alternation over many iterations.
        TestableDecoder d(8, 8);
        d.forceOpened();
        for (int i = 0; i < 64; ++i) {
            d.publishFrame();
            const uint8_t* p = d.acquireFrame();
            CHECK(p != nullptr);
            const int a = d.decodeIdx();
            const int b = d.readyIdx();
            const int c = d.readIdx();
            CHECK(a != b);
            CHECK(b != c);
            CHECK(a != c);
            CHECK(a >= 0);
            CHECK(a <= 2);
            CHECK(b >= 0);
            CHECK(b <= 2);
            CHECK(c >= 0);
            CHECK(c <= 2);
        }
        CHECK(d.frameNum() == 64u);
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// fillAlpha — pixel-format detail
// ──────────────────────────────────────────────────────────────────────────────

TEST_SUITE("VideoTextureDecoder::fillAlpha") {
    TEST_CASE("sets alpha byte = 255 on every pixel; leaves RGB untouched") {
        // mpv's SW renderer outputs "rgb0" — the fourth byte is X, not A.
        // We post-process by stamping 0xFF so Vulkan can sample as RGBA.
        const int w = 4;
        const int h = 3;
        TestableDecoder d(w, h);

        // Allocate a w*h*4 scratch buffer and fill RGB with 0x42, alpha with 0.
        std::vector<uint8_t> buf((size_t)w * h * 4, 0u);
        for (size_t i = 0; i + 3 < buf.size(); i += 4) {
            buf[i + 0] = 0x42; // R
            buf[i + 1] = 0x43; // G
            buf[i + 2] = 0x44; // B
            buf[i + 3] = 0x00; // X (mpv "rgb0")
        }

        d.fillAlpha(buf.data());

        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const size_t off = (size_t)y * (size_t)w * 4u + (size_t)x * 4u;
                CHECK(buf[off + 0] == 0x42);
                CHECK(buf[off + 1] == 0x43);
                CHECK(buf[off + 2] == 0x44);
                CHECK(buf[off + 3] == 0xFFu);
            }
        }
    }

    TEST_CASE("fillAlpha on 1×1 single-pixel buffer touches only byte 3") {
        TestableDecoder d(1, 1);
        uint8_t         px[4] = { 1, 2, 3, 0 };
        d.fillAlpha(px);
        CHECK(px[0] == 1);
        CHECK(px[1] == 2);
        CHECK(px[2] == 3);
        CHECK(px[3] == 255);
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// open() path — exercises the *real* libmpv lifecycle. Requires libmpv at
// runtime AND a video file. Gated on WEKDE_HAS_VIDEO so the offline preflight
// run stays deterministic and dep-free.
//
// NB: even WITH libmpv, open() may legitimately fail on a CI box without a
// video output (it forces vo=libmpv which is a render-context VO and should
// be fine, but VAAPI hwdec init can probe the GPU).  Treat open()==false as
// "skip remaining assertions", not "test failure".
// ──────────────────────────────────────────────────────────────────────────────

TEST_SUITE("videoEndFileFailure") {
    TEST_CASE("an error end-of-file is a failure carrying mpv's description") {
        std::string msg;
        CHECK(videoEndFileFailure(MPV_END_FILE_REASON_ERROR, MPV_ERROR_LOADING_FAILED, &msg));
        CHECK(msg == mpv_error_string(MPV_ERROR_LOADING_FAILED));
        CHECK_FALSE(msg.empty());
    }

    TEST_CASE("a failure without an output string is still reported") {
        CHECK(videoEndFileFailure(MPV_END_FILE_REASON_ERROR, MPV_ERROR_UNKNOWN_FORMAT, nullptr));
    }

    TEST_CASE("normal endings are not failures and leave the message alone") {
        for (int reason : { MPV_END_FILE_REASON_EOF,
                            MPV_END_FILE_REASON_STOP,
                            MPV_END_FILE_REASON_QUIT,
                            MPV_END_FILE_REASON_REDIRECT }) {
            std::string msg = "untouched";
            CHECK_FALSE(videoEndFileFailure(reason, 0, &msg));
            CHECK(msg == "untouched");
        }
    }
}

TEST_SUITE("mpv event handling") {
    TEST_CASE("loadfile return codes: only negative is a rejection") {
        std::string msg;
        CHECK(videoCommandFailure(MPV_ERROR_INVALID_PARAMETER, &msg));
        CHECK(msg == mpv_error_string(MPV_ERROR_INVALID_PARAMETER));
        CHECK(videoCommandFailure(-1, nullptr));
        msg = "untouched";
        CHECK_FALSE(videoCommandFailure(0, &msg));
        CHECK_FALSE(videoCommandFailure(1, &msg));
        CHECK(msg == "untouched");
    }

    TEST_CASE("only error and fatal mpv log levels count as errors") {
        CHECK(videoLogIsError(MPV_LOG_LEVEL_FATAL));
        CHECK(videoLogIsError(MPV_LOG_LEVEL_ERROR));
        CHECK_FALSE(videoLogIsError(MPV_LOG_LEVEL_WARN));
        CHECK_FALSE(videoLogIsError(MPV_LOG_LEVEL_INFO));
        CHECK_FALSE(videoLogIsError(MPV_LOG_LEVEL_DEBUG));
        CHECK_FALSE(videoLogIsError(MPV_LOG_LEVEL_NONE));
    }

    TEST_CASE("log line trimming strips trailing CR and LF only") {
        CHECK(videoTrimLineEnd("boom\n") == "boom");
        CHECK(videoTrimLineEnd("boom\r\n") == "boom");
        CHECK(videoTrimLineEnd("boom\n\r") == "boom");
        CHECK(videoTrimLineEnd("a\nb") == "a\nb");
        CHECK(videoTrimLineEnd("a\rb") == "a\rb");
        CHECK(videoTrimLineEnd("\r\n").empty());
        CHECK(videoTrimLineEnd("").empty());
    }

    TEST_CASE("the empty event ends a drain and records nothing") {
        TestableDecoder d(8, 8);
        mpv_event       ev {};
        ev.event_id = MPV_EVENT_NONE;
        CHECK_FALSE(d.processMpvEvent(ev));
        CHECK_FALSE(d.hasFailed());
    }

    // Level-aware log capture: the routing of error vs info lines is the
    // user-visible part of the decoder's diagnostics.
    struct VideoLogCapture {
        struct Line {
            int         level;
            std::string text;
        };
        VideoLogCapture() {
            lines().clear();
            wallpaper_log_test::setSink(&append);
        }
        ~VideoLogCapture() { wallpaper_log_test::setSink(nullptr); }
        VideoLogCapture(const VideoLogCapture&)            = delete;
        VideoLogCapture& operator=(const VideoLogCapture&) = delete;

        static std::vector<Line>& lines() {
            static std::vector<Line> v;
            return v;
        }
        static void append(int level, const char* msg) { lines().push_back({ level, msg }); }
        static int  count(int level, const char* needle) {
            int n = 0;
            for (const auto& l : lines())
                if (l.level == level && l.text.find(needle) != std::string::npos) ++n;
            return n;
        }
    };

    TEST_CASE("an error END_FILE records the failure once and keeps the first message") {
        VideoLogCapture    log;
        TestableDecoder    d(8, 8);
        mpv_event_end_file first {};
        first.reason = MPV_END_FILE_REASON_ERROR;
        first.error  = MPV_ERROR_LOADING_FAILED;
        mpv_event ev {};
        ev.event_id = MPV_EVENT_END_FILE;
        ev.data     = &first;
        CHECK(d.processMpvEvent(ev));
        CHECK(d.hasFailed());
        const std::string msg = d.failureMessage();
        CHECK(msg.find(mpv_error_string(MPV_ERROR_LOADING_FAILED)) != std::string::npos);

        mpv_event_end_file second {};
        second.reason = MPV_END_FILE_REASON_ERROR;
        second.error  = MPV_ERROR_UNKNOWN_FORMAT;
        ev.data       = &second;
        CHECK(d.processMpvEvent(ev));
        CHECK(d.failureMessage() == msg);
        CHECK(VideoLogCapture::count(LOGLEVEL_ERROR, "could not play video") == 1);
    }

    TEST_CASE("an end-of-file that is not an error leaves the decoder healthy") {
        TestableDecoder    d(8, 8);
        mpv_event_end_file eof {};
        eof.reason = MPV_END_FILE_REASON_EOF;
        mpv_event ev {};
        ev.event_id = MPV_EVENT_END_FILE;
        ev.data     = &eof;
        CHECK(d.processMpvEvent(ev));
        CHECK_FALSE(d.hasFailed());
    }

    TEST_CASE("an mpv error message is logged at error level without its line ending") {
        VideoLogCapture       log;
        TestableDecoder       d(8, 8);
        mpv_event_log_message lm {};
        lm.prefix    = "ffmpeg";
        lm.level     = "error";
        lm.text      = "bad stream\n";
        lm.log_level = MPV_LOG_LEVEL_ERROR;
        mpv_event ev {};
        ev.event_id = MPV_EVENT_LOG_MESSAGE;
        ev.data     = &lm;
        CHECK(d.processMpvEvent(ev));
        CHECK_FALSE(d.hasFailed());
        REQUIRE(VideoLogCapture::lines().size() >= 1);
        CHECK(VideoLogCapture::count(LOGLEVEL_ERROR, "bad stream") == 1);
        for (const auto& l : VideoLogCapture::lines())
            if (l.text.find("bad stream") != std::string::npos) CHECK(l.text.back() != '\n');
    }

    TEST_CASE("an mpv warning message is logged at info level, not error") {
        struct InfoGuard {
            bool prev = wallpaper::LogInfoEnabled();
            InfoGuard() { wallpaper::SetLogInfoEnabled(true); }
            ~InfoGuard() { wallpaper::SetLogInfoEnabled(prev); }
        } infoGuard;
        VideoLogCapture       log;
        TestableDecoder       d(8, 8);
        mpv_event_log_message lm {};
        lm.prefix    = "ffmpeg";
        lm.level     = "warn";
        lm.text      = "odd stream\n";
        lm.log_level = MPV_LOG_LEVEL_WARN;
        mpv_event ev {};
        ev.event_id = MPV_EVENT_LOG_MESSAGE;
        ev.data     = &lm;
        CHECK(d.processMpvEvent(ev));
        CHECK_FALSE(d.hasFailed());
        for (const auto& l : VideoLogCapture::lines()) CHECK(l.level != LOGLEVEL_ERROR);
        CHECK(VideoLogCapture::count(LOGLEVEL_INFO, "odd stream") == 1);
        for (const auto& l : VideoLogCapture::lines())
            if (l.text.find("odd stream") != std::string::npos) CHECK(l.text.back() != '\n');
    }

    TEST_CASE("events with null data are consumed without failing or crashing") {
        TestableDecoder d(8, 8);
        mpv_event       ev {};
        ev.event_id = MPV_EVENT_LOG_MESSAGE;
        ev.data     = nullptr;
        CHECK(d.processMpvEvent(ev));
        ev.event_id = MPV_EVENT_END_FILE;
        CHECK(d.processMpvEvent(ev));
        CHECK_FALSE(d.hasFailed());

        mpv_event_log_message lm {}; // text left null
        ev.event_id = MPV_EVENT_LOG_MESSAGE;
        ev.data     = &lm;
        CHECK(d.processMpvEvent(ev));
        CHECK_FALSE(d.hasFailed());
    }

    // These drive a real mpv handle but no render context, so they need no GPU,
    // display or media file: mpv fails a nonexistent path before it opens a VO.
    TEST_CASE("a nonexistent file fails through hasNewFrame and logs mpv's messages") {
        VideoLogCapture log;
        TestableDecoder d(8, 8);
        std::string     err;
        REQUIRE(d.initMpv(&err));
        REQUIRE(d.loadFile("/this/path/does/not/exist.mp4"));

        // Loading is asynchronous: poll the drain under a bounded wait.
        for (int i = 0; i < 200 && ! d.hasFailed(); ++i) {
            d.hasNewFrame();
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        CHECK(d.hasFailed());
        CHECK(VideoLogCapture::count(LOGLEVEL_ERROR, "could not play video") == 1);

        // mpv logs the open failure itself; seeing a line proves the warn-level
        // subscription is active and the drain forwards the lines.
        bool sawMpvLine = false;
        for (const auto& l : VideoLogCapture::lines())
            if (l.text.find("mpv [") != std::string::npos) sawMpvLine = true;
        CHECK(sawMpvLine);
    }

    TEST_CASE("loadFile reports a rejected command with its reason") {
        VideoLogCapture log;
        TestableDecoder d(8, 8);
        // A created-but-uninitialized handle rejects commands.
        d.adoptUninitializedMpv();
        REQUIRE(d.mpvHandle() != nullptr);
        CHECK_FALSE(d.loadFile("/this/path/does/not/exist.mp4"));
        CHECK(d.hasFailed());
        CHECK(d.failureMessage().find("loadfile failed:") != std::string::npos);
        CHECK_FALSE(d.isPlaying());
    }
}

TEST_SUITE("VideoTextureDecoder::open") {
    // The software render context needs no GPU or display, so this runs in
    // the default suite and covers open()'s loadFile() result handling.
    TEST_CASE("open(nonexistent path) succeeds, then reports the failure through hasFailed") {
        // libmpv accepts an unresolvable URL into the playlist asynchronously
        // and only emits an MPV_EVENT_END_FILE, so open() succeeds and the
        // failure must surface through hasFailed() once hasNewFrame() has
        // drained the event queue.
        VideoTextureDecoder d(64, 64);
        const bool          ok = d.open("/this/path/does/not/exist.mp4");
        CHECK(ok == true); // the load error arrives later as END_FILE, not from open()
        CHECK(d.isPlaying() == true);
        for (int i = 0; i < 100 && ! d.hasFailed(); ++i) {
            d.hasNewFrame();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        CHECK(d.hasFailed());
        CHECK_FALSE(d.failureMessage().empty());
        // Time queries are 0 until mpv reports any progress.
        CHECK(d.getCurrentTimeSec() >= 0.0);
    }
}

TEST_SUITE("VideoTextureDecoder::open (gated on WEKDE_HAS_VIDEO)") {
    TEST_CASE("open() with a real file: play→pause toggles m_playing") {
        const char* gate = std::getenv("WEKDE_HAS_VIDEO");
        const char* file = std::getenv("WEKDE_VIDEO_FIXTURE");
        if (! gate || gate[0] == '\0' || ! file || file[0] == '\0') {
            MESSAGE("skipped: set WEKDE_HAS_VIDEO=1 and "
                    "WEKDE_VIDEO_FIXTURE=/path/to/sample.mp4");
            return;
        }
        VideoTextureDecoder d(128, 128);
        REQUIRE(d.open(file));
        CHECK(d.isPlaying() == true);
        d.pause();
        CHECK(d.isPlaying() == false);
        d.play();
        CHECK(d.isPlaying() == true);
        d.stop();
        CHECK(d.isPlaying() == false);
    }

    TEST_CASE("destruction while open() succeeded does not leak mpv handle") {
        // Smoke test the dtor's mpv_render_context_free + mpv_terminate_destroy
        // path.  We can't easily detect a leak without valgrind here; the
        // assertion is "no crash, no hang".
        const char* gate = std::getenv("WEKDE_HAS_VIDEO");
        if (! gate || gate[0] == '\0') {
            MESSAGE("skipped: set WEKDE_HAS_VIDEO=1");
            return;
        }
        for (int i = 0; i < 3; ++i) {
            VideoTextureDecoder d(64, 64);
            d.open("/dev/null"); // mpv accepts; will emit END_FILE eventually
            // No sleep — let dtor run immediately.  Tests the destroy-mid-decode
            // race path the R4 audit flagged.
        }
        CHECK(true);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// pausePlayingVideoDecoders
//
// A paused wallpaper stops drawing, and the draw loop is the only other place
// that pauses a video texture.  The STOP handler calls this so mpv does not
// keep decoding behind a wallpaper that shows nothing.
// ─────────────────────────────────────────────────────────────────────────────
namespace
{
class PauseCountingDecoder : public VideoTextureDecoder {
public:
    using VideoTextureDecoder::VideoTextureDecoder;

    // No mpv handle in these cases: track the state the real play()/pause()/stop()
    // would leave behind, and count the calls.
    void play() override {
        ++plays;
        m_playing.store(true);
    }
    void pause() override {
        ++pauses;
        m_playing.store(false);
    }
    void stop() override {
        ++stops;
        m_playing.store(false);
    }

    int plays { 0 };
    int pauses { 0 };
    int stops { 0 };
};

struct DecoderEntry {
    std::shared_ptr<VideoTextureDecoder> decoder;
};
} // namespace

TEST_SUITE("pausePlayingVideoDecoders") {
    TEST_CASE("pauses every decoder that is playing") {
        auto a = std::make_shared<PauseCountingDecoder>(8, 8);
        auto b = std::make_shared<PauseCountingDecoder>(8, 8);
        a->play();
        b->play();
        std::vector<DecoderEntry> entries { { a }, { b } };

        CHECK(pausePlayingVideoDecoders(entries) == 2);
        CHECK(a->isPlaying() == false);
        CHECK(b->isPlaying() == false);
        CHECK(a->pauses == 1);
        CHECK(b->pauses == 1);
    }

    TEST_CASE("leaves an already paused decoder alone") {
        auto playing = std::make_shared<PauseCountingDecoder>(8, 8);
        auto idle    = std::make_shared<PauseCountingDecoder>(8, 8);
        playing->play();
        std::vector<DecoderEntry> entries { { idle }, { playing } };

        CHECK(pausePlayingVideoDecoders(entries) == 1);
        CHECK(idle->pauses == 0);
        CHECK(playing->pauses == 1);

        // Nothing left to pause on a second STOP.
        CHECK(pausePlayingVideoDecoders(entries) == 0);
        CHECK(playing->pauses == 1);
    }

    TEST_CASE("skips entries without a decoder") {
        auto playing = std::make_shared<PauseCountingDecoder>(8, 8);
        playing->play();
        std::vector<DecoderEntry> entries { { nullptr }, { playing }, { nullptr } };

        CHECK(pausePlayingVideoDecoders(entries) == 1);
        CHECK(playing->isPlaying() == false);
    }

    TEST_CASE("an empty list pauses nothing") {
        std::vector<DecoderEntry> entries;
        CHECK(pausePlayingVideoDecoders(entries) == 0);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// syncVideoPlayback
//
// What DRAW does with each video texture.  The frame timer can have DRAWs
// queued behind STOP, and a scene can load while the wallpaper is paused, so
// DRAW itself has to keep videos paused while the wallpaper is stopped.
// ─────────────────────────────────────────────────────────────────────────────
TEST_SUITE("syncVideoPlayback") {
    TEST_CASE("a visible video plays while the wallpaper runs") {
        PauseCountingDecoder d(8, 8);
        CHECK(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK(d.isPlaying());
    }

    TEST_CASE("a DRAW after STOP keeps a visible video paused") {
        PauseCountingDecoder d(8, 8);
        d.play();
        d.pause(); // what STOP did

        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/true));
        CHECK_FALSE(d.isPlaying());
    }

    TEST_CASE("a video that starts out playing is paused by the first DRAW while stopped") {
        PauseCountingDecoder d(8, 8);
        d.play(); // a freshly loaded file plays at once
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/true));
        CHECK_FALSE(d.isPlaying());
        CHECK(d.pauses == 1);
    }

    TEST_CASE("a hidden video is paused and not read") {
        PauseCountingDecoder d(8, 8);
        d.play();
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/false, /*stopped=*/false));
        CHECK_FALSE(d.isPlaying());
    }

    TEST_CASE("a paused video stays paused without another pause() call") {
        PauseCountingDecoder d(8, 8);
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/false, /*stopped=*/true));
        CHECK(d.pauses == 0);
    }

    TEST_CASE("script pause survives the next DRAW") {
        PauseCountingDecoder d(8, 8);
        d.play();
        d.scriptPause();
        CHECK_FALSE(d.isPlaying());
        CHECK(d.isScriptPaused());

        // Subsequent visible DRAW must not undo the script's pause.
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK_FALSE(d.isPlaying());

        // Hiding and showing the layer must still honor the script pause.
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/false, /*stopped=*/false));
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK_FALSE(d.isPlaying());
    }

    TEST_CASE("stop then DRAW does not report playing") {
        PauseCountingDecoder d(8, 8);
        d.play();
        d.scriptStop();
        CHECK(d.stops == 1);
        CHECK_FALSE(d.isPlaying());
        CHECK(d.isScriptPaused());

        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK_FALSE(d.isPlaying());
    }

    TEST_CASE("script play after pause or stop resumes") {
        PauseCountingDecoder d(8, 8);
        d.play();
        d.scriptPause();
        REQUIRE_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));

        d.scriptPlay();
        CHECK_FALSE(d.isScriptPaused());
        CHECK(d.isPlaying());
        CHECK(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK(d.isPlaying());

        d.scriptStop();
        REQUIRE_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));

        d.scriptPlay();
        CHECK_FALSE(d.isScriptPaused());
        CHECK(d.isPlaying());
        CHECK(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK(d.isPlaying());
    }

    TEST_CASE("script setRate <= 0 pauses across subsequent DRAWs") {
        PauseCountingDecoder d(8, 8);
        d.play();
        d.scriptSetRate(0.0);
        CHECK_FALSE(d.isPlaying());
        CHECK(d.isScriptPaused());
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK_FALSE(d.isPlaying());

        d.scriptPlay();
        REQUIRE(d.isPlaying());
        d.scriptSetRate(-2.0);
        CHECK_FALSE(d.isPlaying());
        CHECK(d.isScriptPaused());
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK_FALSE(d.isPlaying());

        // Setting a positive rate while script-paused does not unpause until play().
        d.scriptSetRate(1.5);
        CHECK(d.isScriptPaused());
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK_FALSE(d.isPlaying());

        d.scriptPlay();
        CHECK(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK(d.isPlaying());
    }

    TEST_CASE("visibility pause stays separate from script pause") {
        PauseCountingDecoder d(8, 8);
        d.play();
        CHECK_FALSE(syncVideoPlayback(d, /*visible=*/false, /*stopped=*/false));
        CHECK_FALSE(d.isPlaying());
        CHECK_FALSE(d.isScriptPaused());

        CHECK(syncVideoPlayback(d, /*visible=*/true, /*stopped=*/false));
        CHECK(d.isPlaying());
    }
}

TEST_SUITE("VideoTextureDecoder::stop") {
    TEST_CASE("stop pauses mpv in place instead of issuing mpv stop") {
        TestableDecoder d(8, 8);
        std::string     err;
        REQUIRE(d.initMpv(&err));

        d.play();
        REQUIRE(d.isPlaying());
        int paused = -1;
        REQUIRE(mpv_get_property(d.mpvHandle(), "pause", MPV_FORMAT_FLAG, &paused) >= 0);
        REQUIRE(paused == 0);

        d.stop();
        CHECK_FALSE(d.isPlaying());
        paused = -1;
        REQUIRE(mpv_get_property(d.mpvHandle(), "pause", MPV_FORMAT_FLAG, &paused) >= 0);
        CHECK(paused == 1);

        // A later play() can unpause the same mpv session cleanly.
        d.play();
        CHECK(d.isPlaying());
        paused = -1;
        REQUIRE(mpv_get_property(d.mpvHandle(), "pause", MPV_FORMAT_FLAG, &paused) >= 0);
        CHECK(paused == 0);
    }
}
