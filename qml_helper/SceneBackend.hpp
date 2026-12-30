#pragma once

#include <QtQuick/QQuickFramebufferObject>
#include <QtQuick/QQuickWindow>
#include <QtQuick/QSGTexture>
#include <QtCore/QLoggingCategory>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtCore/QElapsedTimer>
#include <QtCore/QJsonObject>
#include <QtCore/QSet>
#include <QtGui/QImage>
#include <QtGui/QMouseEvent>
#include <QtGui/QHoverEvent>
#include <QtGui/QScreen>
#include <QtQml/QJSEngine>
#include <QtQml/QJSValue>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "HoverLeaveDebounce.h"
#include "JsWatchdog.h"
#include "LocalStorageQuota.hpp"
#include "MediaThumbnailCrossfade.hpp"
#include "ScriptDiagState.h"
#include "SceneWallpaper.hpp"
#include "Utils/Platform.hpp"
#include "IPropertyDispatchSink.hpp"

#include <memory>

Q_DECLARE_LOGGING_CATEGORY(wekdeScene)

namespace scenebackend
{

// 1x1 transparent image backing TextureNode's initial placeholder QSGTexture
// before the first Vulkan frame arrives (or when an external import fails).
QImage makePlaceholderTextureImage();

template<typename WindowT>
QSGTexture* createPlaceholderTextureImpl(WindowT* window) {
    if (! window) return nullptr;
    return window->createTextureFromImage(makePlaceholderTextureImage(),
                                          QQuickWindow::TextureHasAlphaChannel);
}

QSGTexture* createPlaceholderTexture(QQuickWindow* window);

class SceneTimerBridge;
class SceneScriptBridge;

class SceneObject : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(QUrl source READ source WRITE setSource NOTIFY sourceChanged)
    Q_PROPERTY(QUrl assets READ assets WRITE setAssets)
    Q_PROPERTY(int fps READ fps WRITE setFps NOTIFY fpsChanged)
    // Swapchain present-mode policy (0=Auto / 1=Fifo / 2=FifoRelaxed / 3=Mailbox / 4=Immediate).
    // Matches PresentModePolicy in src/backend_scene/src/Vulkan/include/Vulkan/Swapchain.hpp.
    // Default 0 (Auto) preserves today's FIFO behaviour for matched Fps/refresh.
    Q_PROPERTY(int presentMode READ presentMode WRITE setPresentMode NOTIFY presentModeChanged)
    // Display refresh in millihertz (59.94Hz -> 59940), plumbed from
    // Window.screen.refreshRate.  Feeds the engine's snap-to-refresh frame
    // pacing, and a rounded-Hz mirror feeds the surface-only Auto present
    // policy.  0 = unknown until the window is mapped.
    Q_PROPERTY(int outputRefreshMillihertz READ outputRefreshMillihertz WRITE
                   setOutputRefreshMillihertz NOTIFY outputRefreshMillihertzChanged)
    Q_PROPERTY(int fillMode READ fillMode WRITE setFillMode NOTIFY fillModeChanged)
    Q_PROPERTY(float speed READ speed WRITE setSpeed NOTIFY speedChanged)
    Q_PROPERTY(float volume READ volume WRITE setVolume NOTIFY volumeChanged)
    Q_PROPERTY(bool muted READ muted WRITE setMuted)
    Q_PROPERTY(QString userProperties READ userProperties WRITE setUserProperties NOTIFY
                   userPropertiesChanged)
    Q_PROPERTY(bool hdrOutput READ hdrOutput WRITE setHdrOutput)
    Q_PROPERTY(bool systemAudioCapture READ systemAudioCapture WRITE setSystemAudioCapture)
    // Override scene.general.orthogonalprojection.postprocessing.  Empty string
    // means "use the scene's own value".  Common values: "low", "medium",
    // "ultra" (HDR mip-chain bloom), "displayhdr".  Effective when scene also
    // declares hdr+bloom; otherwise the legacy LDR bloom path runs.
    Q_PROPERTY(
        QString postprocessingOverride READ postprocessingOverride WRITE setPostprocessingOverride)
    // Anti-aliasing sample count chosen by the user: 0 = automatic (the
    // renderer tiers it by output size, pass count and how many screens are
    // drawing), 1 = off, 2 or 4 = pinned.  The sample count is baked into the
    // render passes at scene load, so a change reloads the scene.
    Q_PROPERTY(int msaaMode READ msaaMode WRITE setMsaaMode)
    // Fraction of the display's native resolution to render at, 1.0 = native.
    // Almost everything the renderer does is per-pixel and per-pass, so
    // rendering below native and letting Qt upscale is the largest single
    // lever on a wallpaper that is too heavy for the screen it is on.  The
    // Vulkan target size is fixed when the scene-graph node is built, so a
    // change takes effect when the backend is next loaded.
    Q_PROPERTY(qreal renderScale MEMBER m_renderScale)
    // Standalone viewer override: when non-zero, initVulkan() uses these
    // values verbatim instead of item-width * devicePixelRatio.  Lets -R
    // on sceneviewer-script land an exact physical pixel size regardless of
    // Wayland fractional-scaling / HiDPI quirks that make dpr racy at
    // window-show time.  The KDE plugin leaves this at 0 and uses the
    // regular dpr path.
    Q_PROPERTY(int renderPixelWidth MEMBER m_renderPixelWidth)
    Q_PROPERTY(int renderPixelHeight MEMBER m_renderPixelHeight)
    // Wallpaper's native aspect ratio (orthoW / orthoH from the parsed scene).
    // 0.0 until the scene finishes loading; QML uses that sentinel to fall
    // back to anchors.fill while the scene comes up.  Lets QML size this
    // QQuickItem to the wallpaper's native aspect in Keep-Aspect-Ratio mode
    // so the wrapper's BackgroundColor Rectangle shows through the bars
    // instead of the renderer drawing them itself.
    Q_PROPERTY(qreal nativeAspectRatio READ nativeAspectRatio NOTIFY nativeAspectRatioChanged)
public:
    constexpr static std::string_view CACHE_DIR { wallpaper::platform::kRendererCacheDir };
    static std::string                GetDefaultCachePath();

    enum FillMode
    {
        STRETCH,
        ASPECTFIT,
        ASPECTCROP
    };
    Q_ENUM(FillMode)

    QUrl source() const;
    QUrl assets() const;
    void setSource(const QUrl& source);
    void setAssets(const QUrl& assets);

    int     fps() const;
    int     presentMode() const;
    int     outputRefreshMillihertz() const;
    int     fillMode() const;
    float   speed() const;
    float   volume() const;
    bool    muted() const;
    bool    hdrOutput() const;
    bool    systemAudioCapture() const;
    QString userProperties() const;
    QString postprocessingOverride() const;
    int     msaaMode() const;
    qreal   nativeAspectRatio() const;

    void setFps(int);
    void setPresentMode(int);
    void setOutputRefreshMillihertz(int);
    void setFillMode(int);
    void setSpeed(float);
    void setVolume(float);
    void setMuted(bool);
    void setUserProperties(const QString&);
    void setHdrOutput(bool);
    void setSystemAudioCapture(bool);
    void setPostprocessingOverride(const QString&);
    void setMsaaMode(int);

    // debug
    bool vulkanValid() const;
    void enableVulkanValid();
    void enableGenGraphviz();
    bool deterministic() const;
    void enableDeterministic();

    // CLI-viewer-only override for the SPIR-V shader cache / localStorage
    // directory.  Never wire this into Scene.qml or the production plugin
    // path — nothing there should redirect a live wallpaper's persisted
    // state away from the real cache dir.
    std::string cachePath() const;
    void        setCachePath(const std::string& path);

    Q_INVOKABLE void setAcceptMouse(bool);
    Q_INVOKABLE void setAcceptHover(bool);

    // Headless test hooks — let standalone viewers drive cursor + capture
    // frames without an X11/Wayland event pump.  Same dispatch path as the
    // normal Qt event handlers, so JS cursorEnter/Leave/Click scripts fire.
    Q_INVOKABLE void simulateHoverAt(double x, double y);
    Q_INVOKABLE void simulateClickAt(double x, double y);
    // Press at (x1,y1) → drag through optional midpoint → release at (x2,y2).
    // Drives the same event handlers as real Qt input so SceneScript drag
    // handlers (cursorDown/cursorMove/cursorUp) fire end-to-end.
    Q_INVOKABLE void simulateDragAt(double x1, double y1, double x2, double y2);
    Q_INVOKABLE void requestScreenshot(const QString& path);
    Q_INVOKABLE void requestScreenshotAtFrame(const QString& path, qint64 frame);
    // The render thread's frame counter, or -1 with no scene.
    Q_INVOKABLE qint64 frameIndex() const;
    Q_INVOKABLE bool   screenshotDone() const;
    Q_INVOKABLE bool   screenshotOk() const;
    Q_INVOKABLE void   requestPassDump(const QString& dir);
    Q_INVOKABLE bool   passDumpDone() const;
    // Debug: pass through to SceneWallpaper::setHidePattern so
    // sceneviewer-script can isolate visual contributions of named layers
    // (e.g. `--hide-pattern audio_bars` to confirm a layer is the source
    // of an artifact).  Must be set before the scene loads — applied at
    // CMD_SET_SCENE parse time, not retroactively.
    Q_INVOKABLE void setHidePattern(const QString& pattern);
    // Debug hook — evaluate an arbitrary JS snippet in the SceneScript
    // QJSEngine.  Used by sceneviewer-script --js-eval to force state
    // machine transitions (e.g. `shared.rst=1` to trigger 3body's universe
    // reset without needing the right cursor conditions to line up).
    Q_INVOKABLE QString debugEvalJs(const QString& src);
    QString             m_pendingJsEval;

    // Media integration events (called from QML MprisMonitor, dispatched to JS)
    Q_INVOKABLE void mediaPlaybackChanged(int state);
    Q_INVOKABLE void mediaPropertiesChanged(const QString& title, const QString& artist,
                                            const QString& albumTitle, const QString& albumArtist,
                                            const QString& genres, double duration = 0.0);
    // `image` defaults to a null QImage so every existing plain-C++ call site
    // (property/color/shader-value dispatch tests that only care about the
    // colour payload) keeps compiling unchanged -- this is a normal function
    // default, not a Qt signal, so there's no arity surprise on the QML side.
    Q_INVOKABLE void mediaThumbnailChanged(bool hasThumbnail, const QVariantList& colors,
                                           const QImage& image = QImage());
    Q_INVOKABLE void mediaTimelineChanged(double position, double duration, int state = 0);
    Q_INVOKABLE void mediaStatusChanged(bool enabled);

    // Video texture control — bridge for thisLayer.getVideoTexture().
    // Takes a layer name; all methods are safe no-ops / zero-return on unknown
    // layers.  Bound into QJSEngine as __sceneBridge so JS proxies can call them.
    Q_INVOKABLE double videoGetCurrentTime(const QString& layerName) const;
    Q_INVOKABLE double videoGetDuration(const QString& layerName) const;
    Q_INVOKABLE bool   videoIsPlaying(const QString& layerName) const;
    Q_INVOKABLE void   effectAnimCommand(int layerId, int effectIdx, const QString& uniform,
                                         const QString& cmd);
    Q_INVOKABLE void   videoPlay(const QString& layerName);
    Q_INVOKABLE void   videoPause(const QString& layerName);
    Q_INVOKABLE void   videoStop(const QString& layerName);
    Q_INVOKABLE void   videoSetCurrentTime(const QString& layerName, double t);
    Q_INVOKABLE void   videoSetRate(const QString& layerName, double rate);

    // Material uniform bridge — thisLayer.getMaterial().setValue(name, value).
    // Resolves layerName -> nodeId via m_nodeNameToId; unknown layers, empty
    // names, and malformed values are silently no-ops (matching the JS-side
    // _packMaterialValue guards).
    Q_INVOKABLE void materialSetValue(const QString& layerName, const QString& name,
                                      const QJSValue& value);

    // Per-effect material bridge — thisLayer.getEffect(name).getMaterial()
    // returns an IMaterial proxy whose writes route through this call instead
    // of materialSetValue.  effectIdx is the 0-based index into the layer's
    // effect chain (matches the order parsed from scene.json `effects[]`).
    // Render thread resolves effectIdx → SceneImageEffect → first-pass material.
    Q_INVOKABLE void effectMaterialSetValue(const QString& layerName, int effectIdx,
                                            const QString& name, const QJSValue& value);

    // thisLayer.getTextureAnimation().setFrame(N) / .play() / .pause() bridge.
    // wantsManual=true pins the sprite to frameIdx; false restores
    // time-driven auto-advance.  Applied per-pass each render tick in
    // WPShaderValueUpdater::UpdateUniforms.
    Q_INVOKABLE void setLayerSpriteFrame(const QString& layerName, bool wantsManual, int frameIdx);

    // thisLayer.getTextureAnimation() read-back bridge.  Returns a JS object
    // `{frameCount, currentFrame, duration, isManualPin}` populated from the
    // per-node snapshot WPShaderValueUpdater publishes each render tick.
    // Empty/zero fields when the layer has no sprite or hasn't drawn yet —
    // the JS proxy maps that to `frameCount:1, currentFrame:0, duration:0,
    // isPlaying:true` so scripts that touch missing-sprite layers don't crash.
    // Lets authoring patterns like `frame === ani.frameCount - 1` (Rella
    // firework 3363252053) observe real playback instead of a hardcoded `1`
    // that fired the end-of-cycle branch on every tick.
    Q_INVOKABLE QJSValue getLayerSpriteInfo(const QString& layerName) const;

    // Text-style bridge — thisLayer.{horizontalalign,verticalalign,alignment,font}.
    // Each string is "" to leave that field unchanged.  Font name is resolved
    // to bytes on the render thread.  The JS shim parses `alignment` into its
    // h/v components before calling this so we only deal with two axes here.
    Q_INVOKABLE void setTextStyle(const QString& layerName, const QString& halign,
                                  const QString& valign, const QString& fontName);

    // World-transform readback for thisLayer.getTransformMatrix().  Returns a
    // 16-element flat array (column-major) snapshotted at the end of the most
    // recent drawFrame.  Identity for unknown layers.  Scripts mainly read
    // [12]/[13] for world X/Y translation.
    Q_INVOKABLE QJSValue getLayerWorldTransform(const QString& layerName) const;

    // thisLayer.size for text layers: [w, h] of the laid-out text box, or
    // undefined for any other layer.
    Q_INVOKABLE QJSValue getLayerTextBox(const QString& layerName) const;

    // thisLayer.getBoneIndex(name) — resolves the named MDAT attachment in the
    // layer's puppet (or its parent's puppet, mirroring WE rigging semantics)
    // and returns the attachment's bone_index.  Returns 0 when not found,
    // matching WE's "origin / missing" sentinel that authoring scripts treat
    // as the absence signal.
    Q_INVOKABLE int getBoneIndex(const QString& layerName, const QString& boneName) const;

    // Layer-hierarchy bridge — thisLayer.setParent(other) JS path enqueues
    // a (childId, parentId) pair into Scene::m_pending_parent_changes,
    // which is drained at the start of RenderHandler::CMD_DRAW.  parentId
    // == -1 means "reattach to scene root".  Unknown ids are silently
    // dropped during drain (no-op).  Named `setLayerParent` instead of
    // `setParent` to avoid collision with QObject::setParent.
    Q_INVOKABLE void setLayerParent(int childId, int parentId);

    // SceneScript thisScene.sortLayer(layer, index) bridge.  Enqueues a
    // (childId, targetIndex) pair into Scene::m_pending_child_sorts, drained
    // at the start of RenderHandler::CMD_DRAW.  Reorders the child within
    // its current parent's children list — `targetIndex` clamps to
    // [0, parent->children.size() - 1].  Used by Blue Archive (2764537029)
    // visualizer to keep all 64 dynamically-spawned audio bars at the same
    // depth as the template layer.  Unknown ids are silently dropped during
    // drain.
    Q_INVOKABLE void sortLayer(int childId, int targetIndex);

    // engine.openUserShortcut(name) — routes a named user-shortcut fired from
    // SceneScript.  Emits userShortcutRequested() for the main plugin to map
    // to MPRIS (media-control names like "bplay"/"b11"/"bprev") and fires a
    // `userShortcut` event on the scene bus so wallpapers can add their own
    // `scene.on('userShortcut', ...)` handlers.  Unmapped names are logged so
    // per feedback_no_stubs they surface rather than silently vanishing.
    Q_INVOKABLE void openUserShortcut(const QString& name);

    // localStorage bridge — backs the JS localStorage shim with disk-backed
    // stores.  `loc` is 0 (LOCATION_GLOBAL, shared across every wallpaper in
    // the cache) or 1 (LOCATION_SCREEN, per-scene keyed by the workshop id or
    // project directory name).  Writes debounce-flush to JSON files under
    // ~/.cache/wescene-renderer/ so user-configured state (icon visibility
    // toggles, hit counters etc.) survives across sceneviewer/plasmashell
    // restarts.  Any other `loc` value is treated as LOCATION_SCREEN since
    // WE scripts sometimes omit the argument.
    Q_INVOKABLE QJSValue lsGet(int loc, const QString& key);
    Q_INVOKABLE void     lsSet(int loc, const QString& key, const QJSValue& value);
    Q_INVOKABLE void     lsRemove(int loc, const QString& key);
    Q_INVOKABLE void     lsClear(int loc);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void hoverMoveEvent(QHoverEvent* event) override;

public slots:
    void resizeFb();
    void play();
    void pause();

private slots:
    // QGuiApplication::screenRemoved hook.  When the wallpaper's screen is
    // unplugged (or KVM-switched off), starts a 500 ms debounce timer; if
    // QGuiApplication::screenAdded fires within that window (KVM switch /
    // brief monitor sleep), the timer is cancelled.  Otherwise the timer
    // calls SceneWallpaper::abortLoad to stop the parse thread mid-load.
    // Removals on other screens are ignored.
    void onScreenRemoved(QScreen* removed);
    // The display rate is read from the QScreen the item's window sits on.
    // QQuickWindowAttached has no `screen` member, so QML cannot supply it —
    // this is the only path that produces a real rate.
    void updateDetectedRefresh();
    void onWindowChangedForRefresh(QQuickWindow* win);

signals:
    void sourceChanged();
    void fpsChanged();
    void presentModeChanged();
    void outputRefreshMillihertzChanged();
    void fillModeChanged();
    void speedChanged();
    void volumeChanged();
    void userPropertiesChanged();
    void nativeAspectRatioChanged();
    void firstFrame();
    // Emitted when SceneScript calls engine.openUserShortcut(name).  The main
    // plugin's Scene.qml maps common media-control names to MPRIS actions;
    // standalone sceneviewer has no listener, so the action surfaces only
    // through LOG_INFO and the in-scene `userShortcut` event bus.
    void userShortcutRequested(const QString& name);
    // Bundled per-load summary of video-texture decoder failures.  Emitted
    // once per scene load when at least one videoTexture's open() failed for
    // both HW and SW backends.  The summary is newline-joined "Video texture
    // <name>: HW=<err>; SW=<err>" lines suitable for a transient overlay
    // (Scene.qml).  Deliberately bundled (not per-texture) to avoid stacked
    // overlays on scenes with multiple failed textures.
    void videoDecodeFailed(const QString& summary);
    // The scene will never produce a frame.  Carries a short human-readable
    // reason so Scene.qml can name the failure in the recovery pane instead of
    // leaving the desktop on the bare background colour.
    void sceneLoadFailed(const QString& reason);

private:
    QUrl m_source;
    QUrl m_assets;

    int m_fps { 15 };
    // Default to Auto policy + 60Hz so an unset QML (e.g. headless / standalone
    // viewer) lands the same FIFO behaviour the plugin had before this surface
    // existed.
    int      m_presentMode { 0 };
    int      m_outputRefreshMillihertz { 0 }; // resolved value pushed to the engine
    unsigned m_detectedRefreshMhz { 0 };      // from QScreen::refreshRate
    // Explicit request from QML / the viewer's --refresh-mhz; <= 0 = unset.
    // Wins over the detected rate so a 59.94Hz panel can be simulated.
    int                     m_refreshOverrideMhz { 0 };
    QMetaObject::Connection m_screenRefreshConn;

    // Recompute m_outputRefreshMillihertz from detected + override and push
    // it down if it moved.
    void        applyResolvedRefresh();
    int         m_fillMode { FillMode::ASPECTCROP };
    float       m_speed { 1.0f };
    float       m_volume { 1.0f };
    bool        m_muted { false };
    bool        m_hdrOutput { false };
    bool        m_deterministic { false };
    std::string m_cache_path_override; // empty = use GetDefaultCachePath()
    bool        m_systemAudioCapture { false };
    QString     m_postprocessingOverride;
    int         m_msaaMode { 0 };
    qreal       m_renderScale { 1.0 };
    QString     m_userProperties;
    int         m_renderPixelWidth { 0 };
    int         m_renderPixelHeight { 0 };
    // Latches the GL-interop failure so a rebuilt scene graph node cannot
    // stack a second recovery pane on top of the first.
    bool m_glInitFailed { false };

public:
    static void on_update(void* ctx);

    explicit SceneObject(QQuickItem* parent = nullptr);
    virtual ~SceneObject();

    // ── Test-only hooks (do not call from production) ────────────────────────
    // These let scenescript_tests drive the 30 Hz dispatch against a recording
    // IPropertyDispatchSink with m_scene null (set WEKDE_TEST_NO_SCENE before
    // constructing so the ctor leaves m_scene / the default sink null).

    // Swap the dispatch sink (takes ownership).  Test injects a recording fake.
    void setDispatchSinkForTesting(std::unique_ptr<scenebackend::IPropertyDispatchSink> sink);

    // Mirror of PropertyScriptState::Kind for the test seed API — same
    // underlying values so routing (Visible/Vec3/Alpha/ParticleRate) matches.
    enum class TestScriptKind : uint8_t
    {
        Visible      = 0,
        Vec3         = 1,
        Alpha        = 2,
        ParticleRate = 3
    };
    // Seed one property script (compiling `jsSource` to a function) into the
    // dispatch state, building the minimal JS engine + `_runAllPropertyScripts`
    // machinery on first call.  Bypasses setupTextScripts (which reads m_scene).
    void seedPropertyScriptForTesting(int32_t id, TestScriptKind kind, const std::string& property,
                                      const std::string& jsSource, int32_t effectIndex = -1);
    // Seed a text-style change so the next evaluateTextScripts tick dispatches
    // updateTextStyle(id, halign, valign, fontName).
    void seedTextStyleScriptForTesting(int32_t id, const std::string& halign,
                                       const std::string& valign, const std::string& fontName);
    // Seed one media handler (`event` is the export name, e.g.
    // "mediaTimelineChanged") so a test can drive the real media dispatchers
    // without a scene.  `jsSource` must evaluate to a function.
    void seedMediaHandlerForTesting(int32_t id, const std::string& property,
                                    const std::string& event, const std::string& jsSource);
    // Drives mediaThumbnailChanged's texture path directly against explicit
    // slots, bypassing m_scene (null under WEKDE_TEST_NO_SCENE, and even a
    // real SceneWallpaper only carries a media-texture registry after a full
    // asset-backed loadScene() -- see extract-to-testable-header.md).
    void replayMediaStateForTesting() { replayMediaState(); }
    void dispatchMediaTextureForTesting(bool hasThumbnail, const QImage& image,
                                        std::optional<wallpaper::MediaTextureSlot> currentSlot,
                                        std::optional<wallpaper::MediaTextureSlot> previousSlot);
    // Seed a cursor target whose hover-leave grace has already elapsed, so
    // flushPendingCursorLeavesForTesting() fires its cursorLeave immediately.
    void seedExpiredCursorLeaveForTesting(const std::string& layerName,
                                          const std::string& jsSource);
    void flushPendingCursorLeavesForTesting();
    // Seed one colour script (its `update` function) so the next colour tick
    // runs it.  currentColor starts black, the same seed production uses for
    // a script whose layer colour has not been read back yet.
    void seedColorScriptForTesting(int32_t id, const std::string& jsSource);
    // Seed one shader-value script.  argShape is how many components the
    // script's argument carries (1 = scalar, 2/3/4 = VecN), matching the
    // uniform it drives.  `builtEffectIdx` defaults to effectIdx (no earlier
    // effect went unbuilt).
    void seedShaderValueScriptForTesting(int32_t id, int32_t effectIdx,
                                         const std::string& uniformName, int argShape,
                                         const std::string&     jsSource,
                                         std::optional<int32_t> builtEffectIdx = std::nullopt);
    // Compile `jsSource` through the real text-script IIFE wrapper
    // (setupTextScripts' own compile path, not a hand-copied stand-in), so a
    // test catches an export dropped at compile time — the class of bug
    // seedMediaHandlerForTesting can't see, since it hands the JS engine a
    // bare function and skips the wrapper entirely.
    // A non-empty `layerName` registers that layer and leaves its proxy bound
    // as `thisLayer`, the way setupTextScripts binds the script's own layer.
    void seedTextScriptFromSourceForTesting(int32_t id, const std::string& jsSource,
                                            const std::string& layerName = {});
    // Same, through the real color-script IIFE wrapper.
    void seedColorScriptFromSourceForTesting(int32_t id, const std::string& jsSource);
    // Same, through the real shader-value-script IIFE wrapper.
    void seedShaderValueScriptFromSourceForTesting(int32_t id, int32_t effectIdx,
                                                   const std::string& uniformName, int argShape,
                                                   const std::string& jsSource);
    // Same idea, for an effect-attached `visible` property script (Album
    // Cover's Current/Previous crossfade shape): builds just enough
    // _layerInitStates/getEffect machinery for `layerName` to resolve, with
    // `effectNames` standing in for the layer's real effect list (getEffect
    // resolves by index, so the names themselves don't have to match a real
    // scene -- see resolvePropertyScriptThisObject's own comment).
    void seedEffectVisibleScriptFromSourceForTesting(int32_t id, const std::string& layerName,
                                                     const std::vector<std::string>& effectNames,
                                                     int32_t                         effectIndex,
                                                     const std::string&              jsSource);
    // Install the JS globals a wallpaper script sees, in production order:
    // the createScriptProperties builder, then the SceneScript API layer.
    void installScriptApiGlobalsForTesting();
    // Thin public wrapper around the private resolvePropertyScriptThisObject,
    // so a test can exercise the thisObject-resolution decision directly.
    QJSValue resolvePropertyScriptThisObjectForTesting(const QJSValue& thisLayerProxy,
                                                       int32_t         effectIndex,
                                                       int32_t         animationLayerIndex) {
        return resolvePropertyScriptThisObject(thisLayerProxy, effectIndex, animationLayerIndex);
    }
    // Thin public wrapper around bootstrapLayerProxyForTesting, for a test
    // that wants a real thisLayer proxy (with a working getEffect()) to hand
    // straight to resolvePropertyScriptThisObjectForTesting.
    QJSValue layerProxyForTesting(int32_t id, const std::string& layerName,
                                  const std::vector<std::string>& effectNames) {
        return bootstrapLayerProxyForTesting(id, layerName, effectNames);
    }
    // Pushes an effect visibility the renderer changed (a bound user property)
    // into the script-side effect proxy, without queueing it back as a script
    // write.  Called from the property-script tick; public so a test can drive it
    // without a render thread.
    void applyHostEffectVisibility(int32_t nodeId, int32_t effectIndex, bool visible);
    // Public aliases for the private eval slots so a test can tick dispatch.
    void evaluatePropertyScriptsForTesting();
    void evaluateTextScriptsForTesting();
    void evaluateColorScriptsForTesting();
    // Create and start m_propertyTimer, m_textTimer, and m_colorTimer so
    // pause()/play() and watchdog latch-off can be tested under WEKDE_TEST_NO_SCENE.
    void startScriptTimersForTesting();
    void setWatchdogBudgetMsForTesting(int64_t ms) { m_jsWatchdogBudgetMs = ms; }
    bool isPausedForTesting() const { return m_paused; }
    bool propertyTimerActiveForTesting() const {
        return m_propertyTimer != nullptr && m_propertyTimer->isActive();
    }
    bool textTimerActiveForTesting() const {
        return m_textTimer != nullptr && m_textTimer->isActive();
    }
    bool colorTimerActiveForTesting() const {
        return m_colorTimer != nullptr && m_colorTimer->isActive();
    }
    // Re-runs the __sceneBridge install the way fireDestroyEvent does before it
    // calls destroy handlers.  Not Q_INVOKABLE — scripts never see SceneObject.
    void reinstallSceneBridgeForTesting();
    // Runs the debounced localStorage disk write immediately, and reports
    // whether a scope is still waiting to be written.
    void    flushLocalStorageForTesting();
    bool    localStorageDirtyForTesting(bool global) const;
    QString localStoragePathForTesting(bool global) const { return localStoragePath(global); }

private:
    // Build the minimal JS engine (Vec shims + property-dispatch loop) used by
    // the test seed API when there is no scene to run setupTextScripts.
    void bootstrapScriptEngineForTesting();
    void setScenePropertyQurl(std::string_view, QUrl);
    void setupTextScripts();
    // Resolve a property script's `thisObject` from its `thisLayer` proxy and
    // attachment (Object / AnimationLayer / Effect). Pulled out of
    // setupTextScripts' compile loop so the Effect branch -- unreachable from
    // a doctest otherwise, since it needs a real getEffect() proxy -- has
    // something a test can call directly.
    // thisObject for a shader-value script: the layer proxy, except that
    // getAnimation() (no name, or the constant's own name) controls the
    // script's own keyframed constant instead of a layer animation.
    QJSValue makeShaderValueThisObject(const QJSValue& thisLayerProxy, int32_t id,
                                       int32_t effectIdx, const std::string& uniformName);
    QJSValue resolvePropertyScriptThisObject(const QJSValue& thisLayerProxy, int32_t effectIndex,
                                             int32_t animationLayerIndex);
    // Shared by seedEffectVisibleScriptFromSourceForTesting and
    // layerProxyForTesting: builds (once per engine) the minimal
    // _layerInitStates + getLayer/getEffect machinery a test needs without a
    // real m_scene, and returns the resulting thisLayer proxy. `id` seeds
    // _layerNameToId so a dirty-flag write on the resulting proxy (or an
    // effect proxy pulled off it) resolves to a real id instead of being
    // dropped as unresolved by evaluatePropertyScripts' dirty-layer flush.
    QJSValue bootstrapLayerProxyForTesting(int32_t id, const std::string& layerName,
                                           const std::vector<std::string>& effectNames);
    void     setupEngineGlobals();
    void     installScriptPropertiesGlobal();
    void     installScriptApiGlobals();
    void     installTimerBridge();
    void     installSceneBridge();
    void     buildLayerProxyStates();
    void     buildSoundStates();
    void     buildCursorTargets();
    void     refreshEngineTickGlobals(qint64& lastTickMs, double frametimeFallback,
                                      int64_t frametimeClampMs);
    void     refreshJsUserProperties();
    void     fireApplyUserProperties();
    // Fires the "applyGeneralSettings" scene event (distinct from
    // applyUserProperties, which is per-wallpaper user config).  Dispatched
    // once during setup so scripts can key off it for init-time app-level
    // state, and is safe to call again later if plugin-wide settings change.
    void fireApplyGeneralSettings();
    // Populates engine.scriptId / scriptName / getScriptHash() from a
    // stable fingerprint of the loaded property scripts.  Must be called
    // AFTER m_propertyScriptStates is populated; the init-time stub writes
    // zero values that this overrides.
    void setScriptIdentity();
    void fireDestroyEvent();
    void fireResizeScreen(int width, int height);
    void evaluateTextScripts();
    void evaluateColorScripts();
    void evaluatePropertyScripts();
    // Pulls renderer-side effect visibility changes into the JS effect proxies.
    void drainHostEffectVisibility();
    // Test seeding: re-sorts the property script states and rebuilds the JS-side run list.
    void rebuildAllPropertyScriptsForTesting();
    void cleanupTextScripts();

    // A3-T2 — run an untrusted-JS dispatch under the off-thread watchdog.
    // Arms the deadline, invokes `fn` (the QJSEngine::call() site), disarms, and
    // clears the engine's interrupted flag if the watchdog fired.  `fn` is
    // wrapped in try/catch so the interrupt-induced JS exception (or any C++
    // throw) is contained, not propagated up the GUI-thread event loop.  Sets
    // `*outInterrupted` (when non-null) to whether the watchdog tripped, so the
    // property tick can drive the consecutive-interrupt back-off.  Returns the
    // call's QJSValue (undefined on interrupt/throw).
    QJSValue callJsGuarded(const std::function<QJSValue()>& fn, bool* outInterrupted = nullptr);

    // Evaluate an author script wrapper under the watchdog with the load budget.
    // The wrapper runs the script's top-level body, so it can hang like a tick.
    // An interrupted evaluate returns an error value; `*outInterrupted` lets the
    // caller skip retries that would just run the runaway again.
    QJSValue compileGuarded(const QString& wrapped, bool* outInterrupted = nullptr);

    // A3-T2 back-off shared by the property/text/color tick loops.  On an
    // interrupted tick increments `consecutive`; once the run reaches
    // JsWatchdog::kDisableAfterInterrupts (and not already disabled) it latches
    // `disabledFlag`, stops `timer`, logs once, and returns true (caller bails
    // this tick).  A clean tick zeroes `consecutive`.  `what` names the loop.
    bool applyInterruptBackoff(bool tickInterrupted, int& consecutive, bool& disabledFlag,
                               QTimer* timer, const char* what);

    bool m_enable_valid { false };
    // Set by pause()/play().  Gates the property + color script loops (F19) via
    // scenebackend::scriptLoopShouldRun so a paused wallpaper (TTY-switch /
    // suspend / battery / occlusion) stops burning its 125Hz/30Hz GUI-thread JS
    // evaluation.  pause()/play() also stop/restart the timers themselves; this
    // flag is the belt that idles the seed eval + any already-queued timer tick.
    bool m_paused { false };

    std::shared_ptr<wallpaper::SceneWallpaper> m_scene { nullptr };

    // Seam for the 30 Hz script-driven mutation dispatch (update*/
    // setLayerSpriteFrame/applyLayerBatch).  Points at a
    // SceneWallpaperDispatchSink wrapping m_scene in production; a test can swap
    // it for a recording fake via setDispatchSinkForTesting() with m_scene null.
    std::unique_ptr<scenebackend::IPropertyDispatchSink> m_dispatch;

    // Decides which image lands in $mediaThumbnail vs $mediaPreviousThumbnail
    // on a track change. GUI-thread state, same lifetime as this SceneObject
    // (survives a scene reload -- reset in cleanupTextScripts() so a cover
    // from the previous wallpaper isn't promoted into the new one's slot).
    scenebackend::MediaThumbnailCrossfade m_media_crossfade;

    // The latest of each media event, kept so a scene whose scripts come up
    // after MprisMonitor first reported (the usual start: music already
    // playing while the wallpaper loads) still hears the current track.
    // Describes the player, not the wallpaper, so it survives scene reloads.
    struct MediaState {
        std::optional<bool> status;
        struct Properties {
            QString title, artist, albumTitle, albumArtist, genres;
            double  duration;
        };
        std::optional<Properties> properties;
        struct Thumbnail {
            bool         hasThumbnail;
            QVariantList colors;
            QImage       image;
        };
        std::optional<Thumbnail> thumbnail;
        std::optional<int>       playback;
        struct Timeline {
            double position, duration;
            int    state;
        };
        std::optional<Timeline> timeline;
    } m_media_state;
    // Re-delivers m_media_state through the normal handlers, once the scene
    // and its scripts exist (on firstFrame, after setupTextScripts).
    void replayMediaState();

    // 500 ms debounce timer for QGuiApplication::screenRemoved.  Lazy-created
    // the first time a screen is removed on this backend's window; cancelled
    // by screenAdded.  QPointer guards against late-destruction races when
    // the QQuickItem parent is torn down before the timer fires.
    QPointer<QTimer> m_screenRemoveTimer;

    // Text script evaluation
    struct TextScriptState {
        int32_t  id;
        QJSValue updateFn;
        QJSValue applyUserPropertiesFn;
        QString  currentText;
        // Media-event handlers (see PropertyScriptState's siblings below).  A
        // text-property script — the idiom Wallpaper Engine's own "Now
        // Playing" templates use for title/artist/album text — exports these
        // the same way a property script does; dispatchMediaEvent() walks
        // this vector too so a track change actually reaches the text.
        QJSValue mediaPlaybackChangedFn;
        QJSValue mediaPropertiesChangedFn;
        QJSValue mediaThumbnailChangedFn;
        QJSValue mediaTimelineChangedFn;
        QJSValue mediaStatusChangedFn;
    };
    // Color script evaluation
    // Shader-value script state — drives per-effect uniform updates from
    // inline scripts attached to `effects[N].passes[M].constantshadervalues[X]`.
    // Game of Life (3453251764) Canvas: ~50 scripts per scene driving
    // mouseDown/mousePos/cmd/drawRadius/birthSurvive into the cell shader.
    struct ShaderValueScriptState {
        int32_t id { -1 };
        int32_t effectIdx { 0 };
        // Index the render thread resolves the write against; the animation
        // commands keep using effectIdx.  -1: the effect never built.
        int32_t     builtEffectIdx { 0 };
        std::string uniformName;
        std::string layerName;
        QJSValue    updateFn;
        QJSValue    thisLayerProxy;
        QJSValue    thisObjectProxy;
        QJSValue    cursorEnterFn;
        QJSValue    cursorLeaveFn;
        QJSValue    cursorUpFn;
        QJSValue    cursorDownFn;
        QJSValue    cursorClickFn;
        QJSValue    cursorMoveFn;
        // Media-event handlers — an effect-pass constantshadervalues script
        // (e.g. a "Dynamic Color" tint keyed on the current track's album
        // art) exports these the same way a property script does.
        QJSValue           mediaPlaybackChangedFn;
        QJSValue           mediaPropertiesChangedFn;
        QJSValue           mediaThumbnailChangedFn;
        QJSValue           mediaTimelineChangedFn;
        QJSValue           mediaStatusChangedFn;
        int                argShape { 1 };
        std::vector<float> cachedValue;
    };

    struct ColorScriptState {
        int32_t     id;
        std::string layerName; // resolved from id via nodeNameToId
        QJSValue    updateFn;
        QJSValue    thisLayerProxy;
        QJSValue    thisObjectProxy;
        // Cursor handlers exported by the color script.  Game of Life
        // (3453251764) buttons attach their hover/click logic to the
        // layer's `color` property script (not a top-level property
        // script), so the cursor-target collection has to walk these
        // alongside m_propertyScriptStates or the buttons stay inert.
        QJSValue cursorEnterFn;
        QJSValue cursorLeaveFn;
        QJSValue cursorUpFn;
        QJSValue cursorDownFn;
        QJSValue cursorClickFn;
        QJSValue cursorMoveFn;
        // Media-event handlers — a layer's color script (e.g. an accent tint
        // keyed on the current track's album art) exports these the same way
        // a property script does.
        QJSValue             mediaPlaybackChangedFn;
        QJSValue             mediaPropertiesChangedFn;
        QJSValue             mediaThumbnailChangedFn;
        QJSValue             mediaTimelineChangedFn;
        QJSValue             mediaStatusChangedFn;
        std::array<float, 3> currentColor;
    };
    // Property script evaluation
    struct PropertyScriptState {
        // kind is computed once from `property` at load-time so the hot tick
        // loop can dispatch via a single integer compare instead of two
        // `property == "visible"` / `property == "alpha"` std::string checks.
        // Values are ordered so a stable partition by kind yields the
        // (visible, vec3, alpha) execution order that dependent scripts rely
        // on (visibles compute shared.* that vec3/alpha scripts then read).
        // ParticleRate (NieR:Automata audio-reactive starfields) returns a
        // scalar just like Alpha, so the JS dispatch loop handles it with
        // the same [xe, N) scalar code path — we only need a distinct Kind
        // so the C++ switch routes the value to updateParticleRate instead
        // of updateNodeAlpha.
        enum class Kind : uint8_t
        {
            Visible      = 0,
            Vec3         = 1,
            Alpha        = 2,
            ParticleRate = 3
        };
        int32_t     id;
        std::string property;
        std::string layerName;
        Kind        kind { Kind::Vec3 };
        QJSValue    updateFn;
        QJSValue    initFn;
        QJSValue    cursorClickFn; // optional cursorClick handler from IIFE
        QJSValue    cursorEnterFn;
        QJSValue    cursorLeaveFn;
        QJSValue    cursorDownFn;
        QJSValue    cursorUpFn;
        QJSValue    cursorMoveFn;
        QJSValue    applyUserPropertiesFn; // optional applyUserProperties handler
        QJSValue    destroyFn;             // optional destroy handler
        QJSValue    resizeScreenFn;        // optional resizeScreen handler
        QJSValue    mediaPlaybackChangedFn;
        QJSValue    mediaPropertiesChangedFn;
        QJSValue    mediaThumbnailChangedFn;
        QJSValue    mediaTimelineChangedFn;
        QJSValue    mediaStatusChangedFn;
        QJSValue    animationEventFn; // optional animationEvent(event,value) handler
        QJSValue    thisLayerProxy;   // cached layer proxy (avoids evaluate per frame)
        // Per-call thisObject proxy.  For Object-attached scripts this is
        // equivalent to thisLayerProxy; for AnimationLayer-attached scripts
        // (e.g. Lucy's per-rig offset scripts on /objects[N]/animationlayers[M])
        // this resolves to thisLayer.getAnimationLayer(animationLayerIndex),
        // so scripts can call thisObject.setFrame / play / frameCount on the
        // specific rig layer rather than the parent image.
        QJSValue thisObjectProxy;
        int32_t  animationLayerIndex { -1 };
        // >= 0 for a script attached to effects[N].visible on the owning
        // object (Album Cover's Current/Previous crossfade). thisObject then
        // resolves to thisLayer.getEffect(effectIndex) instead of the layer
        // itself, so thisObject.visible = ... toggles just that one effect.
        int32_t              effectIndex { -1 };
        bool                 currentVisible { true };
        std::array<float, 3> currentVec3 { 0, 0, 0 };
        float                currentFloat { 1.0f };
    };
    // Sound volume script evaluation
    struct SoundVolumeAnimState {
        std::string name;
        std::string mode; // "loop", "single", "mirror"
        float       fps { 1 };
        float       length { 0 };
        struct Keyframe {
            float frame;
            float value;
        };
        std::vector<Keyframe> keyframes;
        double                time { 0 }; // current animation time (seconds)
        bool                  playing { false };
        // Scene-time of the last eval (for computing delta against scene clock).
        // Negative sentinel means "not yet sampled" — first eval skips the delta.
        double lastSceneTime { -1.0 };
        // Evaluate at current time → interpolated value
        float evaluate() const;
    };
    struct SoundVolumeScriptState {
        int32_t              index;
        QJSValue             updateFn;
        QJSValue             applyUserPropertiesFn;
        QJSValue             thisLayerProxy;
        std::string          layerName;
        float                currentVolume { 1.0f };
        bool                 hasAnimation { false };
        SoundVolumeAnimState anim;
    };
    QJSEngine*        m_jsEngine { nullptr };
    SceneTimerBridge* m_timerBridge { nullptr };
    // The narrow `__sceneBridge` facade handed to untrusted scene scripts.
    // Parented to this SceneObject, so it survives the QJSEngine being deleted
    // and recreated on a wallpaper switch — a reload re-wraps it, never rebuilds
    // it.  See SceneScriptBridge.h for why scripts must not see `this`.
    SceneScriptBridge* m_scriptBridge { nullptr };
    // JS closure that rebinds the __sceneBridge accessor's backing variable.
    // Deliberately kept off the global object — a script-reachable handle would
    // reopen the hijack the accessor exists to close.  Reset in
    // cleanupTextScripts along with the engine that owns it.
    QJSValue m_sceneBridgeSetter;
    // A3-T2 — off-GUI-thread watchdog that aborts a runaway author script via
    // QJSEngine::setInterrupted(true) when a JS .call() exceeds its budget.
    // Armed/disarmed around each dispatch site (property/text/color/lifecycle).
    // Stopped (thread joined) before m_jsEngine is deleted in cleanupTextScripts.
    JsWatchdog m_jsWatchdog;
    // Count of consecutive watchdog interrupts on the property tick; a clean
    // tick resets it.  After JsWatchdog::kDisableAfterInterrupts, the property
    // timer is disabled (the wallpaper stops animating instead of freezing the
    // shell) and m_propertyScriptsDisabled latches so we log only once.
    int  m_consecutivePropInterrupts { 0 };
    bool m_propertyScriptsDisabled { false };
    // A3-T2 back-off for the text and color tick loops — separate methods/timers
    // (m_textTimer/m_colorTimer), so they can't reuse the property latch.  Same
    // disable-after-K policy via applyInterruptBackoff.  (Sound-volume rides the
    // property latch via tickInterrupted; shader-value rides the color latch —
    // same method/timer.)  Reset on wallpaper switch (setup/cleanupTextScripts).
    int  m_consecutiveTextInterrupts { 0 };
    bool m_textScriptsDisabled { false };
    int  m_consecutiveColorInterrupts { 0 };
    bool m_colorScriptsDisabled { false };
    // Drives the watchdog deadline (ms).  Overridable so a unit/integration
    // test can inject a tiny budget without waiting 250ms; production leaves
    // it at the default.
    int64_t       m_jsWatchdogBudgetMs { JsWatchdog::kDefaultBudgetMs };
    QTimer*       m_textTimer { nullptr };
    QTimer*       m_colorTimer { nullptr };
    QTimer*       m_propertyTimer { nullptr };
    QElapsedTimer m_runtimeTimer;
    qint64        m_lastPropertyTickMs { -1 };
    qint64        m_lastColorTickMs { -1 };
    qint64        m_lastTextTickMs { -1 };
    // Cached timeOfDay (0.0=midnight, 1.0=midnight) with 1-second refresh gate.
    // QTime::currentTime() is a syscall (clock_gettime) called every tick across
    // three loops; timeOfDay is seconds-resolution so caching at 1Hz is exact.
    // m_cachedTimeOfDay < 0.0 is the uninitialized sentinel (forces first-tick fetch).
    double m_cachedTimeOfDay { -1.0 };
    qint64 m_lastTimeOfDayMs { -1 };
    // Last render-thread frame index seen by evaluateTextScripts.  The text
    // timer polls SceneWallpaper::getFrameIdx() at ~125Hz; eval only fires
    // when the index advances, so user scripts that compute FPS as
    // `1000 / (Date.now() - prev)` measure the actual render rate instead of
    // the QTimer cadence (was: 2Hz, hard-coded — Miku 3363252053 was stuck at
    // "fps: 2" because of that).
    uint64_t m_lastTextFrameIdx { 0 };
    // last render-thread frame index seen by evaluatePropertyScripts.
    // The property timer polls getFrameIdx() at ~125Hz; eval only fires when the
    // index advances (or on the seed eval / a high-rate scene), so a non-high-
    // rate scripted wallpaper stops burning ~5.7ms/tick on ticks that no
    // rendered frame ever reads.
    uint64_t m_lastPropertyFrameIdx { 0 };
    // When true this wallpaper opted into sub-frame physics stepping and the
    // property loop runs at the full timer rate (~125Hz), bypassing the
    // render-frame gate.  Default off; set from WEKDE_SCRIPT_HIGHRATE=1 or a
    // workshop-id allowlist (3body 3509243656) in setupTextScripts.
    bool m_propertyHighRate { false };
    // Last render frame index for which the audio buffers were
    // refreshed.  The property/text/color loops all call refreshAudioBuffers();
    // this de-dups them to one actual rebuild per drawn frame (the analyzer only
    // produces new spectrum data per processed render frame).
    uint64_t m_lastAudioBufFrameIdx { 0 };
    // Monotonic frame counter exposed to scripts as `engine.frameCount`.
    // Ticked once per property-script evaluation (the 120Hz/8ms pulse,
    // not the render FIF).
    qint64                              m_propFrameCount { 0 };
    std::vector<TextScriptState>        m_textScriptStates;
    std::vector<ColorScriptState>       m_colorScriptStates;
    std::vector<ShaderValueScriptState> m_shaderValueScriptStates;
    std::vector<PropertyScriptState>    m_propertyScriptStates;
    std::vector<SoundVolumeScriptState> m_soundVolumeScriptStates;
    // Per-load diagnostics dedup / one-shot state (Item 15) — one per SceneObject
    // (per monitor), cleared in cleanupTextScripts() on each wallpaper switch.
    // Was six function-local statics (process-global).
    ScriptDiagState                          m_scriptDiag;
    std::unordered_map<std::string, int32_t> m_nodeNameToId;
    QJSValue                                 m_collectDirtyLayersFn;
    QJSValue                                 m_collectDirtySceneFn;
    QJSValue                                 m_fireSceneEventFn;
    QJSValue                                 m_hasSceneListenersFn;
    // Batched property-script dispatch — see `_runAllPropertyScripts` in
    // SceneBackend.cpp.  One C++->JS call per tick instead of N.
    QJSValue m_runAllPropertyScriptsFn;
    // Cached Vec2/Vec3/Vec4 shim constructors (kVecClassesJs, installed at the
    // top of setupTextScripts).  The color + shader-value tick loops box their
    // float arguments into these every tick at the render rate; calling the
    // cached constructor directly avoids a full QJSEngine::evaluate() JS compile
    // of a "VecN(...)" source string per script per tick.  Mirrors the property
    // loop, which already caches Vec3 locally.  Cleared in cleanupTextScripts.
    QJSValue m_vec2Fn;
    QJSValue m_vec3Fn;
    QJSValue m_vec4Fn;
    // Cached handles to the 'engine' global JS object, the 'input' global,
    // and the input.cursorWorldPosition Vec2 sub-object.  All three are
    // installed once in setupTextScripts and never reassigned; caching them
    // avoids three globalObject().property() hash lookups per tick across the
    // property, text, and color loops.  Mirrors the m_vec2Fn/m_vec3Fn/m_vec4Fn
    // pattern.  Cleared in cleanupTextScripts.
    QJSValue m_engineObj; // globalObject().property("engine")
    // Cached globalObject() handle.  Every globalObject().setProperty(...) call
    // path went `m_jsEngine->globalObject().setProperty(...)` — that is a virtual
    // call on QJSEngine plus a QJSValue ctor wrapping the returned handle for
    // each setProperty.  Caching the handle once at setupEngineGlobals() entry
    // (right after the engine itself is constructed) and clearing it in
    // cleanupTextScripts collapses the per-call overhead to a direct
    // QJSValue::setProperty.  Same lifetime invariant as m_engineObj: invalid
    // before setupEngineGlobals and after cleanupTextScripts; setProperty on a
    // default-constructed QJSValue is a documented no-op so out-of-window touches
    // are not a crash class.
    QJSValue m_globalObj;
    QJSValue m_inputObj; // globalObject().property("input")
    QJSValue m_cwpObj;   // m_inputObj.property("cursorWorldPosition")
    // input.cursorScreenPosition Vec2 — refreshed per-tick alongside m_cwpObj.
    // Real-Time Earth (3557068717) `视角控制` drag/follow script reads it every
    // frame to normalize the mouse position to [-1, 1] for camera rotation;
    // before this, the value was init at (0, 0) and never updated, so the
    // drag script saw a stationary cursor and Earth never rotated.
    QJSValue m_cspObj;     // m_inputObj.property("cursorScreenPosition")
    QJSValue m_consoleObj; // globalObject().property("console"); stable after setupTextScripts
    void     fireSceneEventListeners(const QString& eventName, const QJSValueList& args = {});
    // Fire one media event on every property/text/color/shader-value script
    // that exports a handler for it, then on the scene bus.  Each `*Handler`
    // picks which export to call on its own state vector, so the five MPRIS
    // entry points share one loop per state type instead of twenty copies
    // that drift.  All four script kinds can carry the "Now Playing" idiom
    // WE wallpapers use (title/artist/album text, an accent-color tint, an
    // effect-pass shader value) so all four need to hear the event.
    void dispatchMediaEvent(const char* eventName, QJSValue PropertyScriptState::* propHandler,
                            QJSValue TextScriptState::* textHandler,
                            QJSValue ColorScriptState::* colorHandler,
                            QJSValue ShaderValueScriptState::* shaderValueHandler,
                            const QJSValue&                    event);
    // Shared loop body for dispatchMediaEvent(): call `handler` on every
    // state in `states` that exports it.  Property/color/shader-value states
    // carry a layerName + thisLayer/thisObject proxy pair that has to be
    // restored on the engine's globals before the call (their handler
    // functions reference the global `thisObject`, not a closure-captured
    // one — see dispatchMediaEvent's original property-only comment); text
    // scripts capture `thisLayer` in their IIFE closure at compile time, so
    // they have no such fields and the restore is skipped for them.
    template<typename StateT>
    void dispatchMediaEventToStates(std::vector<StateT>& states, const char* eventName,
                                    QJSValue StateT::* handler, const QJSValue& event);

    // The texture half of mediaThumbnailChanged, split out so a test can
    // drive it against explicit slots without a live m_scene (see
    // dispatchMediaTextureForTesting). `currentSlot`/`previousSlot` are
    // mediaThumbnailChanged's own getMediaTextureSize lookups, already
    // resolved by the caller.
    void dispatchMediaTexture(bool hasThumbnail, const QImage& image,
                              std::optional<wallpaper::MediaTextureSlot> currentSlot,
                              std::optional<wallpaper::MediaTextureSlot> previousSlot);

    // Sound layer control state for SceneScript play/stop/pause API
    struct SoundLayerState {
        int32_t     index;
        std::string name;
    };
    std::vector<SoundLayerState>             m_soundLayerStates;
    std::unordered_map<std::string, int32_t> m_soundLayerNameToIndex;
    QJSValue                                 m_collectDirtySoundLayersFn;

    // Audio buffer registrations for SceneScript
    struct AudioBufferReg {
        int      resolution; // 16, 32, or 64
        QJSValue leftArray;
        QJSValue rightArray;
        QJSValue averageArray;
    };
    std::vector<AudioBufferReg> m_audioBufferRegs;
    // FFT gate already switched on for script audio (setup or a late registration).
    bool m_scriptAudioGateOn = false;
    // The audio-buffer cap warning has been logged.
    bool m_audioRegCapWarned = false;
    void refreshAudioBuffers();

    // Cursor event targets (deduplicated by layer name)
    struct CursorTarget {
        std::string layerName;
        QJSValue    clickFn;
        QJSValue    enterFn;
        QJSValue    leaveFn;
        QJSValue    downFn;
        QJSValue    upFn;
        QJSValue    moveFn;
        QJSValue    thisLayerProxy;
        QJSValue    thisObjectProxy; // == thisLayerProxy for Object-attached; rig layer otherwise
    };
    std::vector<CursorTarget>       m_cursorTargets;
    std::unordered_set<std::string> m_hoveredLayers; // layers cursor is over
    std::string                     m_dragTarget;    // layer being dragged

    // Hover-leave debounce: when the cursor briefly leaves a layer we delay
    // firing cursorLeave by a short window; if the cursor re-enters within
    // the window, the pending leave is cancelled.  This is what lets the
    // user graze the edge of the music-player hover zone on wallpaper
    // 2866203962 without the UI fading out before they can click a button.
    // State machine lives in qml_helper/HoverLeaveDebounce.h (pure, unit-tested).
    std::unordered_map<std::string, PendingLeave> m_pendingLeaves;
    QTimer*                                       m_hoverLeaveTimer { nullptr };
    void  flushPendingLeaves(); // fires cursorLeave for layers past their deadline
    float m_sceneOrthoW { 1920.0f };
    float m_sceneOrthoH { 1080.0f };
    // gates nativeAspectRatio: returns 0.0 until the parser fills the real ortho size
    bool  m_sceneOrthoLoaded { false };
    float m_cursorSceneX { 0.0f }; // scene-space cursor X, updated on hover/drag
    float m_cursorSceneY { 0.0f }; // scene-space cursor Y, updated on hover/drag
    // Widget-pixel cursor pair (top-down) — shares units with
    // engine.screenResolution (which fireResizeScreen sets to widget pixels at
    // every resize).  Read by input.cursorScreenPosition + event.screenPosition
    // so scripts doing (csp.x - screenResolution.x/2)/scale produce a correct
    // normalised offset on any resolution.  cursorWorldPosition stays in
    // scene-ortho units — "world" and "screen" are separate WE-Windows surfaces.
    float m_cursorScreenX { 0.0f };
    float m_cursorScreenY { 0.0f };
    float m_mouseNx { 0.5f }; // widget-normalized cursor X (0..1)
    float m_mouseNy { 0.5f }; // widget-normalized cursor Y (0..1, top-down)

    // Camera-parallax config, cached from SceneWallpaper::getParallaxInfo()
    // at load time + refreshed with live mouse coords on every hit-test
    // so hitTestLayerProxy can mirror the shader MVP offset.
    struct CursorParallaxCache {
        bool  enable { false };
        float amount { 0.5f };
        float mouseInfluence { 0.1f };
        float camX { 0.0f };
        float camY { 0.0f };
    };
    CursorParallaxCache m_parallaxCache {};
    void                refreshParallaxCache();

    // localStorage persistence — see Q_INVOKABLE ls* in the public section.
    // `m_lsSceneId` is resolved from m_source on first scene load; empty
    // means LOCATION_SCREEN reads/writes stay in-memory only (matches the
    // old behavior).  The flush timer coalesces rapid writes into one disk
    // write — solar's media script pokes localStorage 30Hz when debug is on.
    QJsonObject m_lsGlobal;
    QJsonObject m_lsScreen;
    QString     m_lsSceneId;
    bool        m_lsGlobalDirty { false };
    bool        m_lsScreenDirty { false };
    bool        m_lsLoaded { false };
    QTimer*     m_lsFlushTimer { nullptr };
    // Which keys this instance actually touched since the last successful
    // write.  Plasma runs one SceneObject per screen inside one plasmashell,
    // and they all share the global scope file, so a flush merges these into
    // whatever is on disk *now* rather than writing its own snapshot over the
    // top — otherwise the second instance to flush drops every key the first
    // one persisted.  `cleared` means localStorage.clear(): write the scope
    // verbatim, no merge.
    QSet<QString> m_lsGlobalPending;
    QSet<QString> m_lsScreenPending;
    QSet<QString> m_lsGlobalRemoved;
    QSet<QString> m_lsScreenRemoved;
    bool          m_lsGlobalCleared { false };
    bool          m_lsScreenCleared { false };
    // One-shot latch per scope so a read-only or full cache logs once instead
    // of once per 500 ms debounce tick; cleared as soon as a write lands.
    bool m_lsGlobalWriteErrorLogged { false };
    bool m_lsScreenWriteErrorLogged { false };
    // Per-scope quota accounting (caps + cached serialized-byte count); see
    // LocalStorageQuota.hpp.  lsSet/lsRemove/lsClear keep the count in step,
    // anything that swaps the scope wholesale invalidates it.
    wek::qml_helper::LocalStorageQuota m_lsGlobalQuota;
    wek::qml_helper::LocalStorageQuota m_lsScreenQuota;
    // One-shot quota-warning latch — matches the RL-PARTICLE1 pattern.
    // Cleared by cleanupTextScripts on every scene swap so a reloaded
    // wallpaper re-arms the LOG_INFO line.
    bool m_lsQuotaWarned { false };
    void ensureLocalStorageLoaded();
    void scheduleLocalStorageFlush();
    void flushLocalStorage();
    // Merges one scope's pending changes into the on-disk copy and writes the
    // result.  False means nothing landed and the caller must keep the scope
    // dirty so the next tick retries.
    bool    flushLocalStorageScope(bool global);
    QString localStoragePath(bool global) const;
    // Reads one scope file.  `rejected` reports a file that exists but is
    // unusable (oversized or not a JSON object) so the caller overwrites it
    // instead of merging into garbage.
    static QJsonObject readLocalStorageScope(const QString& path, bool* rejected);
    // Replaces the live scope file in one rename(2).  False on any failure,
    // with the previous file left intact.  `errorLogged` is the caller's
    // one-shot log latch.
    static bool writeLocalStorageScope(const QString& path, const QJsonObject& obj,
                                       bool& errorLogged);

protected:
    QSGNode* updatePaintNode(QSGNode*, UpdatePaintNodeData*) override;
};

} // namespace scenebackend
