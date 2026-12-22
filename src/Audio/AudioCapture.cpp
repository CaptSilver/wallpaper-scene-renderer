#include "Audio/AudioCapture.h"
#include "Audio/AudioAnalyzer.h"
#include "Audio/MaDeviceShutdown.hpp"
#include "Audio/RebindRetry.hpp"
#include "Utils/Logging.h"

// miniaudio header-only (implementation already in miniaudio-wrapper.hpp)
#include <miniaudio/miniaudio.h>

#ifdef WEK_HAVE_LIBPULSE
#    include "Audio/PulseContextWait.hpp"
#    include "Audio/PulseQueryWait.hpp"
#    include "Audio/PulseSubscribe.hpp"
#    include <pulse/pulseaudio.h>
#    include <pulse/thread-mainloop.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

using namespace wallpaper::audio;

namespace
{

constexpr const char* kPulseClientName = "wallpaper-engine-kde-plugin";

#ifdef WEK_HAVE_LIBPULSE
// Lock + signal helpers — pa_threaded_mainloop_signal must always be paired
// with the mainloop lock being held on the caller side; we centralize that.
struct PALock {
    pa_threaded_mainloop* loop;
    explicit PALock(pa_threaded_mainloop* l): loop(l) { pa_threaded_mainloop_lock(loop); }
    ~PALock() { pa_threaded_mainloop_unlock(loop); }
};
#endif

} // namespace

struct AudioCapture::Impl {
    // ---- miniaudio: actual PCM capture ----
    ma_context maContext {};
    ma_device  maDevice {};
    bool       maContextInited { false };
    bool       maDeviceInited { false };

    std::shared_ptr<AudioAnalyzer> analyzer;
    std::atomic<bool>              active { false };

#ifdef WEK_HAVE_LIBPULSE
    // ---- libpulse: default-sink discovery + change subscription ----
    pa_threaded_mainloop* paLoop { nullptr };
    pa_context*           paContext { nullptr };
    bool                  paReady { false };

    // ---- rebind worker (we can't manipulate ma_device from PA callback) ----
    std::thread             rebindThread;
    std::mutex              rebindMutex;
    std::condition_variable rebindCV;
    std::string             targetSink; // protected by rebindMutex
    std::string             boundSink;  // protected by rebindMutex; empty while nothing is bound
    bool                    rebindInProgress { false }; // protected by rebindMutex
    std::atomic<bool>       rebindPending { false };
    std::atomic<bool>       shutdown { false };
#endif

    static void captureCallback(ma_device* pDevice, void* pOutput, const void* pInput,
                                ma_uint32 frameCount) {
        (void)pOutput;
        auto* impl = static_cast<Impl*>(pDevice->pUserData);
        if (impl->active && pInput) {
            const float* input = static_cast<const float*>(pInput);
            impl->analyzer->FeedPcm(input, frameCount, pDevice->capture.channels);
        }
    }

    bool OpenMaDevice(const std::string& sinkName) {
        if (maDeviceInited) {
            StopAndUninitDevice(&maDevice);
            maDeviceInited = false;
        }
        std::string  monitorName = sinkName + ".monitor";
        ma_device_id devId {};
        std::strncpy(devId.pulse, monitorName.c_str(), sizeof(devId.pulse) - 1);

        ma_device_config cfg  = ma_device_config_init(ma_device_type_capture);
        cfg.capture.pDeviceID = &devId;
        cfg.capture.format    = ma_format_f32;
        cfg.capture.channels  = 2;
        cfg.sampleRate        = 48000;
        cfg.dataCallback      = captureCallback;
        cfg.pUserData         = this;

        ma_result r = ma_device_init(&maContext, &cfg, &maDevice);
        if (r != MA_SUCCESS) {
            LOG_INFO(
                "AudioCapture: ma_device_init('%s') failed (r=%d)", monitorName.c_str(), (int)r);
            return false;
        }
        maDeviceInited = true;
        r              = ma_device_start(&maDevice);
        if (r != MA_SUCCESS) {
            LOG_INFO("AudioCapture: ma_device_start failed (r=%d)", (int)r);
            StopAndUninitDevice(&maDevice);
            maDeviceInited = false;
            return false;
        }
        return true;
    }

    // Fallback when libpulse is not available — enumerate via miniaudio and pick
    // any .monitor source.  No live re-bind; user has to restart plasmashell if
    // the chosen source disappears.
    bool InitLegacy() {
        ma_device_info* pCaptureInfos = nullptr;
        ma_uint32       captureCount  = 0;
        if (ma_context_get_devices(&maContext, nullptr, nullptr, &pCaptureInfos, &captureCount) !=
            MA_SUCCESS) {
            LOG_INFO("AudioCapture: ma_context_get_devices failed in legacy path");
            return false;
        }

        int monitorIdx = -1;
        for (ma_uint32 i = 0; i < captureCount; i++) {
            std::string name(pCaptureInfos[i].name);
            // PulseAudio descriptions: "Monitor of <sink description>"
            bool isMonitor =
                name.find(".monitor") != std::string::npos || name.find("Monitor of ") == 0;
            if (isMonitor) {
                monitorIdx = (int)i;
            }
        }
        if (monitorIdx < 0) {
            LOG_INFO("AudioCapture: no monitor source found in %u capture devices "
                     "(legacy enumeration)",
                     (unsigned)captureCount);
            return false;
        }

        ma_device_config cfg  = ma_device_config_init(ma_device_type_capture);
        cfg.capture.pDeviceID = &pCaptureInfos[monitorIdx].id;
        cfg.capture.format    = ma_format_f32;
        cfg.capture.channels  = 2;
        cfg.sampleRate        = 48000;
        cfg.dataCallback      = captureCallback;
        cfg.pUserData         = this;
        ma_result r           = ma_device_init(&maContext, &cfg, &maDevice);
        if (r != MA_SUCCESS) {
            LOG_INFO("AudioCapture: legacy ma_device_init failed (r=%d, device='%s')",
                     (int)r,
                     pCaptureInfos[monitorIdx].name);
            return false;
        }
        maDeviceInited = true;
        r              = ma_device_start(&maDevice);
        if (r != MA_SUCCESS) {
            LOG_INFO("AudioCapture: legacy ma_device_start failed (r=%d, device='%s')",
                     (int)r,
                     pCaptureInfos[monitorIdx].name);
            StopAndUninitDevice(&maDevice);
            maDeviceInited = false;
            return false;
        }
        return true;
    }

#ifdef WEK_HAVE_LIBPULSE
    static void paContextStateCb(pa_context* c, void* userdata) {
        auto*              impl = static_cast<Impl*>(userdata);
        pa_context_state_t st   = pa_context_get_state(c);
        if (st == PA_CONTEXT_READY || st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED)
            pa_threaded_mainloop_signal(impl->paLoop, 0);
    }

    // server-info callback used by both initial query and subscription
    struct ServerInfoQuery {
        std::string           name;
        bool                  done { false };
        bool                  ok { false };
        pa_threaded_mainloop* loop { nullptr };
    };

    static void paQueryServerInfoCb(pa_context* /*c*/, const pa_server_info* info, void* userdata) {
        auto* q = static_cast<ServerInfoQuery*>(userdata);
        if (info && info->default_sink_name) {
            q->name = info->default_sink_name;
            q->ok   = true;
        }
        q->done = true;
        pa_threaded_mainloop_signal(q->loop, 0);
    }

    // server-info callback used by the subscription path: schedule a rebind if
    // the default sink moved.
    static void paSubscribedServerInfoCb(pa_context* /*c*/, const pa_server_info* info,
                                         void* userdata) {
        auto* impl = static_cast<Impl*>(userdata);
        if (! info || ! info->default_sink_name) return;
        std::string newSink = info->default_sink_name;
        {
            std::lock_guard<std::mutex> lk(impl->rebindMutex);
            if (! ShouldScheduleRebind(
                    newSink, impl->targetSink, impl->boundSink, impl->rebindInProgress))
                return;
            impl->targetSink = newSink;
            // Stored under the lock, like Stop() does for shutdown: set after
            // unlocking, it could land between the worker checking its wait
            // predicate and parking, and the notify below would be lost.
            impl->rebindPending = true;
        }
        impl->rebindCV.notify_one();
    }

    static void paSubscribeCb(pa_context* c, pa_subscription_event_type_t t, uint32_t /*idx*/,
                              void* userdata) {
        if (ShouldRecheckDefaultSink(t)) {
            pa_operation* op = pa_context_get_server_info(c, paSubscribedServerInfoCb, userdata);
            if (op) pa_operation_unref(op);
        }
    }

    bool ConnectPulse() {
        paLoop = pa_threaded_mainloop_new();
        if (! paLoop) return false;
        if (pa_threaded_mainloop_start(paLoop) < 0) {
            pa_threaded_mainloop_free(paLoop);
            paLoop = nullptr;
            return false;
        }
        // If anything inside the PALock block fails, set failed=true so the
        // post-lock cleanup can stop and free the now-orphan threaded
        // mainloop. Without it, the idle PA worker thread runs for the full
        // scene lifetime until Stop() eventually disposes of it (the
        // previous early-returns from inside PALock leaked paLoop).
        bool failed = false;
        {
            PALock lk(paLoop);
            paContext = pa_context_new(pa_threaded_mainloop_get_api(paLoop), kPulseClientName);
            if (! paContext) {
                failed = true;
            } else {
                pa_context_set_state_callback(paContext, paContextStateCb, this);
                if (pa_context_connect(paContext, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
                    pa_context_unref(paContext);
                    paContext = nullptr;
                    failed    = true;
                } else {
                    paReady = WaitForContextReady(
                        [this] {
                            return pa_context_get_state(paContext);
                        },
                        [this] {
                            pa_threaded_mainloop_wait(paLoop);
                        });
                    if (! paReady) {
                        // Drop the dead context here: DisconnectPulse only runs
                        // while paLoop is set, and the cleanup below frees it.
                        pa_context_set_state_callback(paContext, nullptr, nullptr);
                        pa_context_unref(paContext);
                        paContext = nullptr;
                        failed    = true;
                    }
                    if (paReady) {
                        pa_context_set_subscribe_callback(paContext, paSubscribeCb, this);
                        pa_operation* op = pa_context_subscribe(
                            paContext,
                            static_cast<pa_subscription_mask_t>(PA_SUBSCRIPTION_MASK_SERVER |
                                                                PA_SUBSCRIPTION_MASK_SINK),
                            nullptr,
                            nullptr);
                        if (op) pa_operation_unref(op);
                    }
                }
            }
        }
        if (failed) {
            pa_threaded_mainloop_stop(paLoop);
            pa_threaded_mainloop_free(paLoop);
            paLoop = nullptr;
            return false;
        }
        return paReady;
    }

    bool QueryDefaultSinkBlocking(std::string& out) {
        if (! paReady || ! paContext) return false;
        ServerInfoQuery q;
        q.loop = paLoop;
        {
            PALock        lk(paLoop);
            pa_operation* op = pa_context_get_server_info(paContext, paQueryServerInfoCb, &q);
            if (! op) return false;
            // The context going FAILED cancels the operation without calling the
            // callback; the state callback wakes us and the op state tells us to leave.
            WaitForQueryDone(
                q.done,
                [op] {
                    return pa_operation_get_state(op);
                },
                [this] {
                    pa_threaded_mainloop_wait(paLoop);
                });
            pa_operation_unref(op);
        }
        if (! q.ok) return false;
        out = std::move(q.name);
        return true;
    }

    void DisconnectPulse() {
        if (paLoop && paContext) {
            LOG_INFO("AudioCapture::DisconnectPulse: locking + disconnecting context...");
            PALock lk(paLoop);
            pa_context_disconnect(paContext);
            pa_context_unref(paContext);
            paContext = nullptr;
            paReady   = false;
            LOG_INFO("AudioCapture::DisconnectPulse: context torn down");
        }
        if (paLoop) {
            LOG_INFO("AudioCapture::DisconnectPulse: pa_threaded_mainloop_stop...");
            pa_threaded_mainloop_stop(paLoop);
            LOG_INFO("AudioCapture::DisconnectPulse: pa_threaded_mainloop_free...");
            pa_threaded_mainloop_free(paLoop);
            paLoop = nullptr;
            LOG_INFO("AudioCapture::DisconnectPulse: paLoop freed");
        }
    }

    void RebindLoop() {
        LOG_INFO("AudioCapture::RebindLoop: started (impl=%p)", (void*)this);
        while (! shutdown) {
            std::string newSink;
            {
                std::unique_lock<std::mutex> lk(rebindMutex);
                rebindCV.wait(lk, [this] {
                    return shutdown.load() || rebindPending.load();
                });
                LOG_INFO("AudioCapture::RebindLoop: woke (shutdown=%d, rebindPending=%d)",
                         (int)shutdown.load(),
                         (int)rebindPending.load());
                if (shutdown) return;
                rebindPending = false;
                if (! ClaimRebindTarget(targetSink, boundSink, rebindInProgress, newSink)) continue;
            }
            LOG_INFO("AudioCapture: default sink changed → rebinding to monitor of '%s'",
                     newSink.c_str());
            // OpenMaDevice stops the old device before freeing it.  Freeing it
            // while it still runs can block this thread for good when the old
            // sink has gone quiet (see StopAndUninitDevice).  The retries end
            // early on shutdown or on a newer rebindPending, so the worker
            // never sits out the whole schedule for a sink nobody wants.
            auto openWithRetry = [this](const std::string& sink) {
                auto open = [this](const std::string& s) {
                    return OpenMaDevice(s);
                };
                return RetryOpenWithBackoff(
                    sink, shutdown, rebindPending, rebindCV, rebindMutex, open);
            };
            RebindTo(newSink, boundSink, rebindInProgress, rebindMutex, openWithRetry);
        }
    }
#endif // WEK_HAVE_LIBPULSE
};

AudioCapture::AudioCapture(): m_impl(std::make_unique<Impl>()) {}

AudioCapture::~AudioCapture() { Stop(); }

bool AudioCapture::Init(std::shared_ptr<AudioAnalyzer> analyzer) {
    if (! analyzer) return false;
    m_impl->analyzer = analyzer;

    // Init miniaudio context against the PulseAudio backend (works on
    // PipeWire-pulse too).
    ma_context_config ctxConfig  = ma_context_config_init();
    ma_backend        backends[] = { ma_backend_pulseaudio };
    ma_result         result     = ma_context_init(backends, 1, &ctxConfig, &m_impl->maContext);
    if (result != MA_SUCCESS) {
        LOG_INFO("AudioCapture: Failed to init PulseAudio context (result=%d), "
                 "system audio capture unavailable",
                 (int)result);
        return false;
    }
    m_impl->maContextInited = true;

#ifdef WEK_HAVE_LIBPULSE
    if (m_impl->ConnectPulse()) {
        std::string defaultSink;
        if (! m_impl->QueryDefaultSinkBlocking(defaultSink) || defaultSink.empty()) {
            LOG_INFO("AudioCapture: no default sink reported by PulseAudio");
            defaultSink.clear();
        }
        const bool opened = ! defaultSink.empty() && m_impl->OpenMaDevice(defaultSink);
        {
            std::lock_guard<std::mutex> lk(m_impl->rebindMutex);
            if (opened) {
                RecordInitialBind(defaultSink, m_impl->targetSink, m_impl->boundSink);
            } else {
                RecordDeferredInitialBind(
                    defaultSink, m_impl->targetSink, m_impl->boundSink, m_impl->rebindPending);
            }
        }
        // Read the device format before the worker exists: once it runs, a
        // rebind can uninit and reinit maDevice in place under us.
        const unsigned boundRate     = opened ? m_impl->maDevice.sampleRate : 0;
        const unsigned boundChannels = opened ? m_impl->maDevice.capture.channels : 0;
        m_impl->active               = true;
        m_impl->rebindThread         = std::thread([impl = m_impl.get()] {
            impl->RebindLoop();
        });
        if (opened) {
            LOG_INFO("AudioCapture: active on monitor of '%s' (%u Hz, %u ch) — live-rebind enabled",
                     defaultSink.c_str(),
                     boundRate,
                     boundChannels);
        } else {
            // Returning false here would drop the Pulse subscription too, leaving
            // nothing to recover when the sink's monitor becomes openable (a
            // Bluetooth headset still coming up) or the server names a default
            // sink.  Stay alive and let the rebind worker retry.
            LOG_INFO("AudioCapture: monitor of default sink '%s' not open yet; "
                     "rebind worker will retry",
                     defaultSink.c_str());
            m_impl->rebindCV.notify_one();
        }
        return true;
    }
    LOG_INFO("AudioCapture: libpulse unavailable, falling back to one-shot enumeration");
#endif

    if (! m_impl->InitLegacy()) {
        LOG_INFO("AudioCapture: no monitor source found");
        return false;
    }
    m_impl->active = true;
    LOG_INFO("AudioCapture: active via legacy enumeration (%u Hz, %u ch) — no live-rebind",
             m_impl->maDevice.sampleRate,
             m_impl->maDevice.capture.channels);
    return true;
}

bool AudioCapture::IsActive() const { return m_impl->active; }

void AudioCapture::Stop() {
    LOG_INFO("AudioCapture::Stop: enter (this=%p)", (void*)this);
    m_impl->active = false;
#ifdef WEK_HAVE_LIBPULSE
    {
        // Acquire rebindMutex before signaling shutdown so the rebind
        // thread's predicate check observes the store; without this
        // ordering, a notify that races the wait() lock-release window
        // can be lost (the futex registration races the predicate flag
        // store on weak hardware).  Holding the lock during notify_all
        // is safe — wait() releases lk before parking, so the notifier
        // never serializes with a parked waiter.
        std::lock_guard<std::mutex> lk(m_impl->rebindMutex);
        m_impl->shutdown = true;
        m_impl->rebindCV.notify_all();
    }
    LOG_INFO("AudioCapture::Stop: joining rebind thread (joinable=%d)",
             (int)m_impl->rebindThread.joinable());
    if (m_impl->rebindThread.joinable()) m_impl->rebindThread.join();
    LOG_INFO("AudioCapture::Stop: rebind joined; DisconnectPulse...");
    m_impl->DisconnectPulse();
    LOG_INFO("AudioCapture::Stop: DisconnectPulse done");
#endif
    if (m_impl->maDeviceInited) {
        LOG_INFO("AudioCapture::Stop: stopping and freeing the capture device...");
        StopAndUninitDevice(&m_impl->maDevice);
        m_impl->maDeviceInited = false;
        LOG_INFO("AudioCapture::Stop: capture device freed");
    }
    if (m_impl->maContextInited) {
        LOG_INFO("AudioCapture::Stop: ma_context_uninit...");
        ma_context_uninit(&m_impl->maContext);
        m_impl->maContextInited = false;
        LOG_INFO("AudioCapture::Stop: ma_context_uninit done");
    }
    LOG_INFO("AudioCapture::Stop: exit (this=%p)", (void*)this);
}
