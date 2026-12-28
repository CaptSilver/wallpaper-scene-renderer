#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

struct mpv_handle;
struct mpv_event;
struct mpv_render_context;

namespace wallpaper
{

/// Base class for video texture decoders. Provides triple-buffered frame handoff
/// between decoder and render threads.
class VideoTextureDecoder {
public:
    VideoTextureDecoder(int width, int height);
    virtual ~VideoTextureDecoder();

    /// Load video file and start decoding. Returns false on failure.
    /// `outError`, when non-null, is populated with a short English diagnostic
    /// on failure (empty on success).  Default-arg keeps legacy bool-only
    /// callers source-compatible.
    virtual bool open(const std::string& path, std::string* outError = nullptr);

    /// Playback control
    virtual void play();
    virtual void pause();
    virtual void stop();
    bool         isPlaying() const { return m_playing.load(); }

    /// Script-originated playback control.  Records the script's paused intent
    /// separately from visibility/wallpaper pauses so subsequent DRAWs do not
    /// undo an explicit script pause(), stop(), or rate <= 0.
    void scriptPlay();
    void scriptPause();
    void scriptStop();
    void scriptSetRate(double r);
    bool isScriptPaused() const { return m_scriptPaused.load(std::memory_order_acquire); }

    /// libmpv property queries. Return 0 / no-op when the decoder's mpv handle
    /// isn't yet initialized or the property isn't available yet (pre-frame).
    /// Thread-safe: libmpv property R/W is safe across threads.
    double getCurrentTimeSec() const;
    double getDurationSec() const;
    void   setCurrentTimeSec(double t);
    void   setRate(double r);

    /// Returns true if a new frame is available since last acquireFrame().
    virtual bool hasNewFrame();

    /// Get pointer to the latest decoded frame (RGBA8, width*height*4 bytes).
    /// Returns nullptr if no frame decoded yet.
    /// Caller must call releaseFrame() when done reading.
    const uint8_t* acquireFrame();
    void           releaseFrame();

    /// True once mpv has reported that the file could not be loaded or
    /// decoded.  Set from the mpv event queue, which hasNewFrame() drains, so
    /// it only turns true while the owner keeps polling.
    bool        hasFailed() const { return m_failed.load(); }
    std::string failureMessage() const;

    int width() const { return m_width; }
    int height() const { return m_height; }

protected:
    static void  onMpvRenderUpdate(void* ctx);
    virtual void renderFrame();

    int    m_width;
    int    m_height;
    size_t m_stride;

    mpv_handle*         m_mpv { nullptr };
    mpv_render_context* m_renderCtx { nullptr };

    // Triple buffer: 0=decode target, 1=ready, 2=read target
    static constexpr int       NUM_BUFFERS = 3;
    std::unique_ptr<uint8_t[]> m_buffers[NUM_BUFFERS];
    std::atomic<int>           m_decodeIdx { 0 };
    std::atomic<int>           m_readyIdx { 1 };
    std::atomic<int>           m_readIdx { 2 };
    std::atomic<uint64_t>      m_frameNum { 0 };
    uint64_t                   m_lastReadFrame { 0 };

    std::atomic<bool> m_playing { false };
    std::atomic<bool> m_scriptPaused { false };
    std::atomic<bool> m_opened { false };
    std::atomic<bool> m_needsRender { false };
    std::mutex        m_renderMutex;

    std::atomic<bool>  m_failed { false };
    mutable std::mutex m_failureMutex;
    std::string        m_failureMessage;

    /// Reads every queued mpv event without blocking.  Single consumer: only
    /// the thread that calls hasNewFrame() may reach it.
    void drainMpvEvents();
    /// Handles one mpv event.  Returns false for the empty event that ends a
    /// drain, true otherwise.
    bool processMpvEvent(const mpv_event& ev);
    void recordFailure(const std::string& msg);

    /// Publish a newly decoded frame (called after writing to m_buffers[m_decodeIdx])
    void publishFrame();
    /// Set alpha channel to 255 for the given buffer
    void fillAlpha(uint8_t* buf);

    /// Initialize mpv handle with common options. Subclasses call this then
    /// create their own render context.  `outError`, when non-null, is
    /// populated on failure (same contract as `open`).
    bool initMpv(std::string* outError = nullptr);
    /// Load video file into an already-initialized mpv instance.
    bool loadFile(const std::string& path);
};

/// Decides whether an mpv end-of-file event means the file failed to load or
/// decode.  `reason` and `error` are the mpv_event_end_file fields.  On a
/// failure, writes mpv's own description of `error` to `*outMsg` (when
/// non-null) and returns true; EOF, stop, quit and redirect return false.
bool videoEndFileFailure(int reason, int error, std::string* outMsg);

/// True when an mpv_command return code means the command was rejected
/// (negative).  On a rejection, writes mpv's description of `rc` to `*outMsg`
/// when non-null.
bool videoCommandFailure(int rc, std::string* outMsg);

/// True for mpv log levels worth an error line (error and fatal); warnings
/// and below go to the info log.
bool videoLogIsError(int mpvLogLevel);

/// Strips trailing CR and LF from an mpv log line, which ends in a newline.
std::string videoTrimLineEnd(std::string text);

/// Plays or pauses `decoder` for this frame and returns whether to read its
/// frames.  A video plays only while the wallpaper runs, one of its layers
/// is visible, and scripts have not paused/stopped it: DRAWs can still arrive
/// after STOP (queued behind it, or from a timer restarted by an HDR switch),
/// and a script pause/stop must survive across DRAWs and visibility toggles.
template<typename Decoder>
bool syncVideoPlayback(Decoder& decoder, bool visible, bool stopped) {
    if (! visible || stopped || decoder.isScriptPaused()) {
        if (decoder.isPlaying()) decoder.pause();
        return false;
    }
    if (! decoder.isPlaying()) decoder.play();
    return true;
}

/// Pauses every decoder in `entries` that is still playing; returns how many
/// it paused.  `entries` is any range whose elements carry a `decoder`
/// pointer; null ones are skipped.
template<typename Entries>
int pausePlayingVideoDecoders(const Entries& entries) {
    int paused = 0;
    for (const auto& entry : entries) {
        if (! entry.decoder || ! entry.decoder->isPlaying()) continue;
        entry.decoder->pause();
        ++paused;
    }
    return paused;
}

} // namespace wallpaper
