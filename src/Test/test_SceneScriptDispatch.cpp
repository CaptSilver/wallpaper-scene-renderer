#include <doctest.h>

#include <QCoreApplication>
#include <QJSValue>
#include <QString>

#include <QMetaMethod>
#include <QMetaObject>

#include <memory>
#include <set>
#include <string>
#include <vector>

#include "SceneBackend.hpp"
#include "SceneScriptBridge.h"
#include "ScriptLoopGate.h"
#include "IPropertyDispatchSink.hpp"
#include "JsWatchdog.h"
#include "Utils/Logging.h"

// Drives the real 30 Hz SceneScript property/text/color dispatch in
// SceneBackend.cpp against a recording fake, with no SceneWallpaper / Vulkan
// device.  WEKDE_TEST_NO_SCENE is set in test_main_qt.cpp before any
// SceneObject is constructed, so the ctor leaves m_scene null and the test
// injects its own dispatch sink.
//
// A script that returns a wall-clock-independent constant makes each case
// deterministic: the sink either records exactly the expected call or (on the
// idempotence case) records nothing on the second tick.

namespace
{

// Records every dispatch call as a flat (method, stringified-args) tuple so a
// test can assert on the exact args the eval loop produced.  Args are rendered
// deterministically; floats via the same %g the doctest asserts read back.
struct RecordingDispatchSink : scenebackend::IPropertyDispatchSink {
    struct Call {
        std::string        method;
        int32_t            id { 0 };
        int32_t            i0 { 0 }; // secondary int arg (effectIdx / index)
        std::string        s0;       // primary string arg (property / name / text)
        std::string        s1;       // secondary string arg (valign / fontName)
        std::string        s2;       // tertiary string arg (fontName)
        bool               b0 { false };
        std::vector<float> floats;
    };
    std::vector<Call> calls;

    void updateText(int32_t id, const std::string& text) override {
        calls.push_back({ "updateText", id, 0, text, {}, {}, false, {} });
    }
    void updateTextPointsize(int32_t id, float pointsize) override {
        calls.push_back({ "updateTextPointsize", id, 0, {}, {}, {}, false, { pointsize } });
    }
    void updateColor(int32_t id, float r, float g, float b) override {
        calls.push_back({ "updateColor", id, 0, {}, {}, {}, false, { r, g, b } });
    }
    void updateNodeTransform(int32_t id, const std::string& property, float x, float y,
                             float z) override {
        calls.push_back({ "updateNodeTransform", id, 0, property, {}, {}, false, { x, y, z } });
    }
    void updateNodeVisible(int32_t id, bool visible) override {
        calls.push_back({ "updateNodeVisible", id, 0, {}, {}, {}, visible, {} });
    }
    void updateNodeAlpha(int32_t id, float alpha) override {
        calls.push_back({ "updateNodeAlpha", id, 0, {}, {}, {}, false, { alpha } });
    }
    void updateParticleRate(int32_t id, float rate) override {
        calls.push_back({ "updateParticleRate", id, 0, {}, {}, {}, false, { rate } });
    }
    void applyLayerBatch(
        const std::vector<wallpaper::SceneWallpaper::LayerBatchUpdate>& batch) override {
        for (const auto& u : batch) {
            Call c { "applyLayerBatch", u.id, (int32_t)u.flags, {}, {}, {}, u.visible != 0, {} };
            c.floats = { u.origin[0], u.origin[1], u.origin[2], u.scale[0],  u.scale[1],
                         u.scale[2],  u.angles[0], u.angles[1], u.angles[2], u.alpha };
            calls.push_back(std::move(c));
        }
    }
    void updateEffectVisible(int32_t nodeId, int32_t effectIndex, bool visible) override {
        calls.push_back({ "updateEffectVisible", nodeId, effectIndex, {}, {}, {}, visible, {} });
    }
    void updateMaterialValue(int32_t nodeId, std::string name, std::vector<float> floats) override {
        calls.push_back({ "updateMaterialValue",
                          nodeId,
                          0,
                          std::move(name),
                          {},
                          {},
                          false,
                          std::move(floats) });
    }
    void updateEffectMaterialValue(int32_t nodeId, int32_t effectIdx, std::string name,
                                   std::vector<float> floats) override {
        calls.push_back({ "updateEffectMaterialValue",
                          nodeId,
                          effectIdx,
                          std::move(name),
                          {},
                          {},
                          false,
                          std::move(floats) });
    }
    void setLayerSpriteFrame(int32_t nodeId, bool wantsManual, int32_t frameIdx) override {
        calls.push_back({ "setLayerSpriteFrame", nodeId, frameIdx, {}, {}, {}, wantsManual, {} });
    }
    void updateTextStyle(int32_t nodeId, std::string halign, std::string valign,
                         std::string fontName) override {
        calls.push_back({ "updateTextStyle",
                          nodeId,
                          0,
                          std::move(halign),
                          std::move(valign),
                          std::move(fontName),
                          false,
                          {} });
    }
    void updateSoundVolume(int32_t index, float volume) override {
        calls.push_back({ "updateSoundVolume", index, 0, {}, {}, {}, false, { volume } });
    }
    void updateClearColor(float r, float g, float b) override {
        calls.push_back({ "updateClearColor", 0, 0, {}, {}, {}, false, { r, g, b } });
    }
    void updateBloomStrength(float strength) override {
        calls.push_back({ "updateBloomStrength", 0, 0, {}, {}, {}, false, { strength } });
    }
    void updateBloomThreshold(float threshold) override {
        calls.push_back({ "updateBloomThreshold", 0, 0, {}, {}, {}, false, { threshold } });
    }
    void updateCameraFov(float fov) override {
        calls.push_back({ "updateCameraFov", 0, 0, {}, {}, {}, false, { fov } });
    }
    void updateCameraLookAt(float ex, float ey, float ez, float cx, float cy, float cz, float ux,
                            float uy, float uz) override {
        calls.push_back({ "updateCameraLookAt",
                          0,
                          0,
                          {},
                          {},
                          {},
                          false,
                          { ex, ey, ez, cx, cy, cz, ux, uy, uz } });
    }
    void updateAmbientColor(float r, float g, float b) override {
        calls.push_back({ "updateAmbientColor", 0, 0, {}, {}, {}, false, { r, g, b } });
    }
    void updateSkylightColor(float r, float g, float b) override {
        calls.push_back({ "updateSkylightColor", 0, 0, {}, {}, {}, false, { r, g, b } });
    }
    void updateLightColor(int32_t index, float r, float g, float b) override {
        calls.push_back({ "updateLightColor", index, 0, {}, {}, {}, false, { r, g, b } });
    }
    void updateLightRadius(int32_t index, float radius) override {
        calls.push_back({ "updateLightRadius", index, 0, {}, {}, {}, false, { radius } });
    }
    void updateLightIntensity(int32_t index, float intensity) override {
        calls.push_back({ "updateLightIntensity", index, 0, {}, {}, {}, false, { intensity } });
    }
    void updateLightPosition(int32_t index, float x, float y, float z) override {
        calls.push_back({ "updateLightPosition", index, 0, {}, {}, {}, false, { x, y, z } });
    }
    void effectAnimCommand(int32_t, int32_t, std::string, std::string) override {}
    void updateSystemTexture(std::string, std::shared_ptr<wallpaper::Image>) override {}

    const Call* find(const std::string& method) const {
        for (const auto& c : calls)
            if (c.method == method) return &c;
        return nullptr;
    }
    int count(const std::string& method) const {
        int n = 0;
        for (const auto& c : calls)
            if (c.method == method) ++n;
        return n;
    }
};

// Build a SceneObject with the recording sink installed.  m_scene stays null
// (WEKDE_TEST_NO_SCENE), so this exercises the null-m_scene eval path.
std::unique_ptr<scenebackend::SceneObject> makeObj(RecordingDispatchSink** outSink) {
    auto obj  = std::make_unique<scenebackend::SceneObject>();
    auto sink = std::make_unique<RecordingDispatchSink>();
    *outSink  = sink.get();
    obj->setDispatchSinkForTesting(std::move(sink));
    return obj;
}

using Kind = scenebackend::SceneObject::TestScriptKind;

} // namespace

TEST_SUITE("SceneScript dispatch sink") {
    TEST_CASE("visible script returns false -> updateNodeVisible(id,false) once") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        // property scripts seed currentVisible=true; returning false is a change.
        obj->seedPropertyScriptForTesting(
            5, Kind::Visible, "visible", "(function(v){ return false; })");
        obj->evaluatePropertyScriptsForTesting();

        REQUIRE(sink->count("updateNodeVisible") == 1);
        const auto* c = sink->find("updateNodeVisible");
        REQUIRE(c != nullptr);
        CHECK(c->id == 5);
        CHECK(c->b0 == false);
    }

    TEST_CASE("vec3 origin script returns Vec3(10,20,30) -> updateNodeTransform") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedPropertyScriptForTesting(
            5, Kind::Vec3, "origin", "(function(v){ return new Vec3(10,20,30); })");
        obj->evaluatePropertyScriptsForTesting();

        REQUIRE(sink->count("updateNodeTransform") == 1);
        const auto* c = sink->find("updateNodeTransform");
        REQUIRE(c != nullptr);
        CHECK(c->id == 5);
        CHECK(c->s0 == "origin");
        REQUIRE(c->floats.size() == 3);
        CHECK(c->floats[0] == doctest::Approx(10.0f));
        CHECK(c->floats[1] == doctest::Approx(20.0f));
        CHECK(c->floats[2] == doctest::Approx(30.0f));
    }

    TEST_CASE("text script sets thisLayer.font -> updateTextStyle") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        // updateTextStyle dispatches from the setTextStyle bridge (the JS shim
        // for thisLayer.font routes through it), so seeding drives the sink.
        obj->seedTextStyleScriptForTesting(5, "", "", "Heavy.otf");

        REQUIRE(sink->count("updateTextStyle") == 1);
        const auto* c = sink->find("updateTextStyle");
        REQUIRE(c != nullptr);
        CHECK(c->id == 5);
        CHECK(c->s0 == "");          // halign
        CHECK(c->s1 == "");          // valign
        CHECK(c->s2 == "Heavy.otf"); // fontName
    }

    TEST_CASE("multi-mutation tick: two scripts, two layers, order preserved") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedPropertyScriptForTesting(
            7, Kind::Visible, "visible", "(function(v){ return false; })");
        obj->seedPropertyScriptForTesting(9, Kind::Alpha, "alpha", "(function(v){ return 0.25; })");
        obj->evaluatePropertyScriptsForTesting();

        REQUIRE(sink->calls.size() == 2);
        // stable_sort puts Visible (kind 0) before Alpha (kind 2), so the
        // visible dispatch is recorded first.
        CHECK(sink->calls[0].method == "updateNodeVisible");
        CHECK(sink->calls[0].id == 7);
        CHECK(sink->calls[1].method == "updateNodeAlpha");
        CHECK(sink->calls[1].id == 9);
        REQUIRE(sink->calls[1].floats.size() == 1);
        CHECK(sink->calls[1].floats[0] == doctest::Approx(0.25f));
    }

    TEST_CASE("idempotence: same value next tick -> sink not called again") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedPropertyScriptForTesting(5, Kind::Alpha, "alpha", "(function(v){ return 0.5; })");
        obj->evaluatePropertyScriptsForTesting();
        REQUIRE(sink->count("updateNodeAlpha") == 1);

        // Second tick returns the same value; the JS delta-threshold in
        // _runAllPropertyScripts suppresses it, so no new dispatch.
        obj->evaluatePropertyScriptsForTesting();
        CHECK(sink->count("updateNodeAlpha") == 1);
    }
}

// The `__sceneBridge` global is the one C++ object untrusted Steam-Workshop
// SceneScript can reach.  Scene bodies are lifted verbatim out of scene.json
// (WPPropertyScriptExtract.hpp) and compiled into this same QJSEngine, so
// whatever `__sceneBridge` reflects is granted to hostile content.  These cases
// pin that surface to the shim allowlist from both directions: the dangerous
// names must be absent, and all 22 names the shims dispatch through must stay
// callable.
TEST_SUITE("SceneScript bridge surface") {
    // Bootstraps the JS engine through the only public seam that does it, then
    // hands back an object whose `__sceneBridge` global is installed exactly as
    // production installs it.
    std::unique_ptr<scenebackend::SceneObject> makeBridgedObj(RecordingDispatchSink * *outSink) {
        auto obj = makeObj(outSink);
        obj->seedPropertyScriptForTesting(1, Kind::Alpha, "alpha", "(function(v){ return v; })");
        return obj;
    }

    TEST_CASE("scene script cannot reach the debug/tooling methods through __sceneBridge") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeBridgedObj(&sink);

        // Guards against a vacuous pass: every assertion below would also hold
        // if no bridge were installed at all.
        REQUIRE(obj->debugEvalJs("typeof __sceneBridge").toStdString() == "object");

        for (const char* m : { "requestScreenshot",
                               "requestScreenshotAtFrame",
                               "requestPassDump",
                               "setHidePattern",
                               "debugEvalJs",
                               "simulateClickAt",
                               "simulateHoverAt",
                               "simulateDragAt" }) {
            INFO("member: " << std::string(m));
            CHECK(
                obj->debugEvalJs(QStringLiteral("typeof __sceneBridge.%1").arg(m)).toStdString() ==
                "undefined");
        }
    }

    TEST_CASE("a scene.json property script body cannot call into arbitrary C++") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        // The string below is the same shape WPPropertyScriptExtract lifts out
        // of an untrusted scene.json, dispatched through the real tick loop.
        obj->seedPropertyScriptForTesting(
            5,
            Kind::Alpha,
            "alpha",
            "(function(v){ try { __sceneBridge.requestScreenshot('/tmp/wek-escape-probe.ppm');"
            "                    _probe.v = 'reached'; }"
            "              catch(e) { _probe.v = 'blocked'; } return v; })");
        // Container object so the script body writes a property rather than
        // creating an implicit global.
        obj->debugEvalJs("var _probe = { v: '' };");
        obj->evaluatePropertyScriptsForTesting();

        // No file-existence assertion on purpose: under WEKDE_TEST_NO_SCENE
        // m_scene is null, so SceneObject::requestScreenshot no-ops and nothing
        // is ever written here.  The reachability of the call is the defect; the
        // write itself lands in VulkanRender's fopen(path, "wb").
        CHECK(obj->debugEvalJs("_probe.v").toStdString() == "blocked");
    }

    TEST_CASE("scene script cannot reach SceneObject or QQuickItem properties") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeBridgedObj(&sink);

        // Declared on SceneObject.  Assignment is deliberately never attempted:
        // `__sceneBridge.source = ...` really runs setSource, which deletes the
        // running QJSEngine out from under the caller.
        for (const char* p : { "source",
                               "assets",
                               "userProperties",
                               "postprocessingOverride",
                               "renderPixelWidth",
                               "renderPixelHeight",
                               "fps" }) {
            INFO("member: " << std::string(p));
            CHECK(
                obj->debugEvalJs(QStringLiteral("typeof __sceneBridge.%1").arg(p)).toStdString() ==
                "undefined");
        }

        // Inherited from QQuickItem — the larger half of the surface, and not
        // this project's code.  `grabToImage` hands its callback a
        // QQuickItemGrabResult carrying a Q_INVOKABLE saveToFile(), i.e. a
        // second arbitrary-file-write path; `parent` walks the live item tree.
        for (const char* p : { "parent", "grabToImage", "mapToGlobal", "visible", "enabled" }) {
            INFO("member: " << std::string(p));
            CHECK(
                obj->debugEvalJs(QStringLiteral("typeof __sceneBridge.%1").arg(p)).toStdString() ==
                "undefined");
        }

        // Whole-surface bound rather than a name-by-name list: wrapping the
        // QQuickItem reflects 88 enumerable names, the narrow bridge 23.
        CAPTURE(obj->debugEvalJs("Object.keys(__sceneBridge).length").toStdString());
        CHECK(obj->debugEvalJs("Object.keys(__sceneBridge).length < 30").toStdString() == "true");
    }

    TEST_CASE("the shim surface scripts depend on stays intact") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeBridgedObj(&sink);

        // Every name the first-party JS shims dispatch through.  The shims guard
        // each call with `typeof __sceneBridge.X === 'function'`, so a dropped or
        // misspelled forwarder silently stops working instead of erroring —
        // enumerate all of them rather than spot-checking.
        for (const char* m : { "materialSetValue",
                               "effectMaterialSetValue",
                               "setLayerSpriteFrame",
                               "getLayerSpriteInfo",
                               "setTextStyle",
                               "getLayerWorldTransform",
                               "getLayerTextBox",
                               "getBoneIndex",
                               "setLayerParent",
                               "sortLayer",
                               "openUserShortcut",
                               "lsGet",
                               "lsSet",
                               "lsRemove",
                               "lsClear",
                               "videoGetCurrentTime",
                               "videoGetDuration",
                               "videoIsPlaying",
                               "videoPlay",
                               "videoPause",
                               "videoStop",
                               "videoSetCurrentTime",
                               "videoSetRate" }) {
            INFO("member: " << std::string(m));
            CHECK(
                obj->debugEvalJs(QStringLiteral("typeof __sceneBridge.%1").arg(m)).toStdString() ==
                "function");
        }
    }

    TEST_CASE("a shim call through __sceneBridge still reaches the dispatch sink") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeBridgedObj(&sink);
        // Registers "testlayer_5" -> 5 in the layer-name map (and records one
        // updateTextStyle call, which is why the assertion below is specific).
        obj->seedTextStyleScriptForTesting(5, "", "", "seed.otf");

        obj->debugEvalJs("__sceneBridge.materialSetValue('testlayer_5','g_Color',[1,0,0]);");

        REQUIRE(sink->count("updateMaterialValue") == 1);
        const auto* c = sink->find("updateMaterialValue");
        REQUIRE(c != nullptr);
        CHECK(c->id == 5);
        CHECK(c->s0 == "g_Color");
    }

    TEST_CASE("a scene script cannot hijack the __sceneBridge global") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeBridgedObj(&sink);
        obj->seedTextStyleScriptForTesting(5, "", "", "seed.otf");

        // Every first-party shim resolves `__sceneBridge` by global name at call
        // time, so a script that lands its own object there intercepts all of
        // them.  Neither assignment nor redefinition may take.
        obj->debugEvalJs(
            "try { __sceneBridge = { materialSetValue: function(){} }; } catch (e) {}");
        obj->debugEvalJs("try { Object.defineProperty(this, '__sceneBridge', "
                         "{ value: { materialSetValue: function(){} } }); } catch (e) {}");
        obj->debugEvalJs("try { delete __sceneBridge; } catch (e) {}");

        // Still the real bridge: the call reaches C++, not the impostor.
        obj->debugEvalJs("__sceneBridge.materialSetValue('testlayer_5','g_Color',[1,0,0]);");
        CHECK(sink->count("updateMaterialValue") == 1);
    }

    TEST_CASE("the destroy-time bridge re-install keeps shim calls working") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeBridgedObj(&sink);
        obj->seedTextStyleScriptForTesting(5, "", "", "seed.otf");

        // fireDestroyEvent re-installs the bridge before running destroy
        // handlers, because a wrapper handed out earlier can go stale by
        // teardown.  If the re-install stops resolving, destroy handlers lose
        // their lsSet calls and user state silently stops persisting.
        obj->reinstallSceneBridgeForTesting();
        obj->reinstallSceneBridgeForTesting();

        CHECK(obj->debugEvalJs("typeof __sceneBridge.lsSet").toStdString() == "function");
        obj->debugEvalJs("__sceneBridge.materialSetValue('testlayer_5','g_Color',[1,0,0]);");
        CHECK(sink->count("updateMaterialValue") == 1);
    }

    TEST_CASE("the bridge metaobject declares nothing beyond the allowlist") {
        // Pins the surface from the C++ side, with no engine involved: the
        // metaobject IS the allowlist, so a Q_INVOKABLE added to the bridge
        // fails here until someone widens this set deliberately.  A null owner
        // is fine — every forwarder guards on it.
        scenebackend::SceneScriptBridge b(nullptr);
        const QMetaObject*              mo = b.metaObject();

        // No Q_PROPERTY of its own, so no script assignment can reach a C++
        // setter (`__sceneBridge.source = ...` used to run SceneObject::setSource,
        // which deletes the QJSEngine that is mid-assignment).
        CHECK(mo->propertyCount() == mo->propertyOffset());

        const std::set<std::string> allowed { "materialSetValue",
                                              "effectMaterialSetValue",
                                              "setLayerSpriteFrame",
                                              "getLayerSpriteInfo",
                                              "setTextStyle",
                                              "getLayerWorldTransform",
                                              "getLayerTextBox",
                                              "getBoneIndex",
                                              "setLayerParent",
                                              "sortLayer",
                                              "openUserShortcut",
                                              "lsGet",
                                              "lsSet",
                                              "lsRemove",
                                              "lsClear",
                                              "effectAnimCommand",
                                              "videoGetCurrentTime",
                                              "videoGetDuration",
                                              "videoIsPlaying",
                                              "videoPlay",
                                              "videoPause",
                                              "videoStop",
                                              "videoSetCurrentTime",
                                              "videoSetRate" };
        int                         invokables = 0;
        for (int i = mo->methodOffset(); i < mo->methodCount(); ++i) {
            const QMetaMethod m = mo->method(i);
            if (m.methodType() != QMetaMethod::Method) continue;
            ++invokables;
            INFO("method: " << m.name().toStdString());
            CHECK(allowed.count(m.name().toStdString()) == 1);
        }
        CHECK(invokables == static_cast<int>(allowed.size()));
    }
}

// sceneviewer-script (qmlviewer.cpp) reads --deterministic and
// --screenshot-at-frame but had nothing on SceneObject to set: the CLI flags
// parsed and printed in --help, then did nothing.  These two accessors are
// the seam the viewer's CLI wiring calls into.
TEST_SUITE("SceneObject debug flags") {
    TEST_CASE("enableDeterministic flips the deterministic accessor") {
        scenebackend::SceneObject obj;
        CHECK_FALSE(obj.deterministic());
        obj.enableDeterministic();
        CHECK(obj.deterministic());
    }

    TEST_CASE("requestScreenshotAtFrame no-ops without a scene") {
        scenebackend::SceneObject obj; // m_scene stays null under WEKDE_TEST_NO_SCENE
        obj.requestScreenshotAtFrame("/dev/null", 5); // must not crash
        CHECK_FALSE(obj.screenshotDone());
    }

    TEST_CASE("cachePath overrides the default and reads back") {
        scenebackend::SceneObject obj; // m_scene stays null under WEKDE_TEST_NO_SCENE
        CHECK(obj.cachePath() == scenebackend::SceneObject::GetDefaultCachePath());
        obj.setCachePath("/does/not/exist/cache-override");
        CHECK(obj.cachePath() == "/does/not/exist/cache-override");
    }

    TEST_CASE("setCachePath ignores an empty path") {
        scenebackend::SceneObject obj;
        obj.setCachePath("");
        CHECK(obj.cachePath() == scenebackend::SceneObject::GetDefaultCachePath());
    }
}

// The media dispatchers and the debounced cursorLeave are author-JS entry
// points with no JS-side try/catch — the QJSValue the call returns is the only
// place a throwing handler can surface.  A media handler that throws on every
// MPRIS track change (or a leave handler that throws and so never fades the
// hover UI back out) has to leave a trail in the journal, otherwise it is
// undiagnosable from a log dump.
namespace
{

// Captures WallpaperLog output so a case can assert a throw was reported.
struct DispatchLogCapture {
    static inline std::string text;
    DispatchLogCapture() {
        text = {};
        wallpaper_log_test::setSink([](int, const char* msg) {
            text += msg;
            text += '\n';
        });
    }
    ~DispatchLogCapture() { wallpaper_log_test::setSink(nullptr); }
    static bool mentions(const char* needle) { return text.find(needle) != std::string::npos; }
};

constexpr const char* kThrower = "(function(ev){ throw new Error('boom'); })";

} // namespace

TEST_SUITE("SceneScript event dispatch error surface") {
    TEST_CASE("a throwing media handler is reported with its id and property") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);

        SUBCASE("mediaPlaybackChanged") {
            obj->seedMediaHandlerForTesting(11, "alpha", "mediaPlaybackChanged", kThrower);
            DispatchLogCapture log;
            obj->mediaPlaybackChanged(1);
            INFO("log: " << DispatchLogCapture::text);
            CHECK(DispatchLogCapture::mentions("mediaPlaybackChanged error id=11 prop=alpha"));
            CHECK(DispatchLogCapture::mentions("boom"));
        }
        SUBCASE("mediaPropertiesChanged") {
            obj->seedMediaHandlerForTesting(12, "origin", "mediaPropertiesChanged", kThrower);
            DispatchLogCapture log;
            obj->mediaPropertiesChanged("t", "a", "al", "aa", "", 60.0);
            INFO("log: " << DispatchLogCapture::text);
            CHECK(DispatchLogCapture::mentions("mediaPropertiesChanged error id=12 prop=origin"));
        }
        SUBCASE("mediaThumbnailChanged") {
            obj->seedMediaHandlerForTesting(13, "color", "mediaThumbnailChanged", kThrower);
            DispatchLogCapture log;
            obj->mediaThumbnailChanged(true, {});
            INFO("log: " << DispatchLogCapture::text);
            CHECK(DispatchLogCapture::mentions("mediaThumbnailChanged error id=13 prop=color"));
        }
        SUBCASE("mediaTimelineChanged") {
            obj->seedMediaHandlerForTesting(14, "scale", "mediaTimelineChanged", kThrower);
            DispatchLogCapture log;
            obj->mediaTimelineChanged(1.0, 60.0, 1);
            INFO("log: " << DispatchLogCapture::text);
            CHECK(DispatchLogCapture::mentions("mediaTimelineChanged error id=14 prop=scale"));
        }
        SUBCASE("mediaStatusChanged") {
            obj->seedMediaHandlerForTesting(15, "visible", "mediaStatusChanged", kThrower);
            DispatchLogCapture log;
            obj->mediaStatusChanged(true);
            INFO("log: " << DispatchLogCapture::text);
            CHECK(DispatchLogCapture::mentions("mediaStatusChanged error id=15 prop=visible"));
        }
    }

    TEST_CASE("a media handler that returns normally logs nothing") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedMediaHandlerForTesting(
            21, "alpha", "mediaTimelineChanged", "(function(ev){ return ev.position; })");
        DispatchLogCapture log;
        obj->mediaTimelineChanged(3.0, 60.0, 1);
        CHECK_FALSE(DispatchLogCapture::mentions("error"));
    }

    TEST_CASE("every media dispatcher binds thisObject even for an unnamed state") {
        // kPropWrap shadows thisLayer inside the script IIFE but not thisObject,
        // so a state with no layer name must still overwrite the global — else
        // it inherits whatever layer was dispatched last.
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        // Seed first — that is what builds the JS engine, and debugEvalJs
        // only queues its snippet until one exists.
        obj->seedMediaHandlerForTesting(
            31, "alpha", "mediaStatusChanged", "(function(ev){ _seen = String(thisObject); })");
        obj->debugEvalJs("var _seen = 'unset'; var thisObject = 'stale';");
        REQUIRE(obj->debugEvalJs("_seen").toStdString() == "unset");
        obj->mediaStatusChanged(true);
        CHECK(obj->debugEvalJs("_seen").toStdString() != "stale");
        CHECK(obj->debugEvalJs("_seen").toStdString() != "unset");
    }

    TEST_CASE("a throwing cursorLeave handler is reported and the log does not claim success") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedExpiredCursorLeaveForTesting("hoverzone", kThrower);
        DispatchLogCapture log;
        obj->flushPendingCursorLeavesForTesting();
        INFO("log: " << DispatchLogCapture::text);
        CHECK(DispatchLogCapture::mentions("cursorLeave"));
        CHECK(DispatchLogCapture::mentions("hoverzone"));
        CHECK(DispatchLogCapture::mentions("boom"));
        // The pre-call line used to read "cursorLeave: layer 'X' (after grace)"
        // whether or not the handler threw.  Nothing may assert a clean
        // dispatch when the handler blew up.
        CHECK_FALSE(DispatchLogCapture::text.find("(after grace)\n") != std::string::npos);
    }

    TEST_CASE("a cursorLeave handler that returns normally still logs the dispatch") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedExpiredCursorLeaveForTesting("hoverzone", "(function(ev){ return 1; })");
        DispatchLogCapture log;
        obj->flushPendingCursorLeavesForTesting();
        INFO("log: " << DispatchLogCapture::text);
        CHECK(DispatchLogCapture::mentions("cursorLeave"));
        CHECK(DispatchLogCapture::mentions("hoverzone"));
        CHECK_FALSE(DispatchLogCapture::mentions("boom"));
    }
}

// ------------------------------------------------------------------
// Which effect index a shader-value write is addressed with.
//
// The render thread indexes a layer's built effects; a script's own effect
// index counts the scene's effects array, which includes ones that never
// built.  The write uses the built index; animation commands keep the array
// index the parser records on the keyframed constant.
// ------------------------------------------------------------------
TEST_SUITE("Shader-value effect addressing") {
    TEST_CASE("a write is addressed by the built effect index, not the array index") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedShaderValueScriptForTesting(5, 1, "g_Speed", 1, "(function(v){ return 2; })", 0);

        obj->evaluateColorScriptsForTesting();
        REQUIRE(sink->count("updateEffectMaterialValue") == 1);
        const auto* c = sink->find("updateEffectMaterialValue");
        REQUIRE(c != nullptr);
        CHECK(c->id == 5);
        CHECK(c->i0 == 0);
    }

    TEST_CASE("a script on an effect that never built writes nothing") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedShaderValueScriptForTesting(5, 1, "g_Speed", 1, "(function(v){ return 2; })", -1);

        obj->evaluateColorScriptsForTesting();
        CHECK(sink->count("updateEffectMaterialValue") == 0);
    }
}

// ------------------------------------------------------------------
// Non-finite guards on the colour / shader-value tick.
//
// A script can divide by a zero audio level or hand back 0/0; QJSValue says
// NaN and Inf are numbers, so nothing downstream catches them.  Beyond the
// poisoned uniform, a NaN that lands in a change cache latches it: every
// later |new - cached| compare against NaN is false, so the slot stops
// updating for the rest of the wallpaper's life.
// ------------------------------------------------------------------
TEST_SUITE("Non-finite script results") {
    // Returns NaN on the first tick and `then` afterwards.
    std::string nanThen(const char* then) {
        return std::string("(function(){ var n = 0; return function(v) { n++; "
                           "return n === 1 ? 0/0 : ") +
               then + "; }; })()";
    }

    TEST_CASE("a NaN shader value is not dispatched and does not latch the slot") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedShaderValueScriptForTesting(5, 0, "g_Speed", 1, nanThen("1.5"));

        obj->evaluateColorScriptsForTesting();
        CHECK(sink->count("updateEffectMaterialValue") == 0);

        obj->evaluateColorScriptsForTesting();
        REQUIRE(sink->count("updateEffectMaterialValue") == 1);
        const auto* c = sink->find("updateEffectMaterialValue");
        REQUIRE(c != nullptr);
        CHECK(c->s0 == "g_Speed");
        REQUIRE(c->floats.size() == 1);
        CHECK(c->floats[0] == doctest::Approx(1.5f));
    }

    TEST_CASE("an array shader value with one NaN component is refused whole") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        // Dropping just the bad entry would send a two-float write to a
        // three-float uniform, which is a different wrong answer.
        obj->seedShaderValueScriptForTesting(
            5, 0, "g_Tint", 3, "(function(v){ return [1, 0/0, 3]; })");

        obj->evaluateColorScriptsForTesting();
        CHECK(sink->count("updateEffectMaterialValue") == 0);
    }

    TEST_CASE("a Vec3 shader value with an infinite component is refused whole") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedShaderValueScriptForTesting(
            5, 0, "g_Tint", 3, "(function(v){ return new Vec3(1, 1/0, 3); })");

        obj->evaluateColorScriptsForTesting();
        CHECK(sink->count("updateEffectMaterialValue") == 0);
    }

    TEST_CASE("a NaN colour channel is not dispatched and does not latch the cache") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        // A colour script may hand back a bare {x,y,z} object — an average
        // over an empty bucket lands NaN in one channel.  The second tick
        // differs from the first only in that channel, so a latched cache
        // swallows it and the colour never moves again.
        obj->seedColorScriptForTesting(7,
                                       "(function(){ var n = 0; return function(c) { n++; "
                                       "return { x: n === 1 ? 0/0 : 0.5, y: 1, z: 0 }; }; })()");

        obj->evaluateColorScriptsForTesting();
        CHECK(sink->count("updateColor") == 0);

        obj->evaluateColorScriptsForTesting();
        REQUIRE(sink->count("updateColor") == 1);
        const auto* c = sink->find("updateColor");
        REQUIRE(c != nullptr);
        CHECK(c->id == 7);
        REQUIRE(c->floats.size() == 3);
        CHECK(c->floats[0] == doctest::Approx(0.5f));
        CHECK(c->floats[1] == doctest::Approx(1.0f));
        CHECK(c->floats[2] == doctest::Approx(0.0f));
    }

    TEST_CASE("an infinite colour channel is not dispatched") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        // Vec3's constructor coerces NaN to 0 but passes Infinity straight
        // through, so dividing by a silent audio level reaches the renderer.
        obj->seedColorScriptForTesting(7, "(function(c){ return new Vec3(1/0, 1, 0); })");

        obj->evaluateColorScriptsForTesting();
        CHECK(sink->count("updateColor") == 0);
    }

    TEST_CASE("a material write holding a NaN is refused instead of shrunk") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        // Seeding a script is the only public seam that builds the engine and
        // installs __sceneBridge the way production does.
        obj->seedPropertyScriptForTesting(1, Kind::Alpha, "alpha", "(function(v){ return v; })");
        obj->seedTextStyleScriptForTesting(5, "", "", "seed.otf");

        obj->debugEvalJs("__sceneBridge.materialSetValue('testlayer_5','g_Color',[1,0/0,0]);");
        CHECK(sink->count("updateMaterialValue") == 0);

        // The guard must not swallow well-formed writes.
        obj->debugEvalJs("__sceneBridge.materialSetValue('testlayer_5','g_Color',[1,0,0]);");
        CHECK(sink->count("updateMaterialValue") == 1);
    }
}

// ------------------------------------------------------------------
// The globals a wallpaper script actually sees.
// ------------------------------------------------------------------
TEST_SUITE("Script API globals") {
    TEST_CASE("createScriptProperties keeps its onChange builder after the API layer loads") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->installScriptApiGlobalsForTesting();

        // Mutual exclusion (one checkbox's onChange clearing its siblings) is
        // the pattern that breaks when the builder degrades to plain values.
        obj->debugEvalJs("var fired = 0;\n"
                         "var p = createScriptProperties()\n"
                         "  .addCheckbox({name:'a', value:false,\n"
                         "                onChange:function(v){ fired++; }})\n"
                         "  .finish();\n"
                         "p.a = true;\n");
        CHECK(obj->debugEvalJs("fired").toStdString() == "1");
        CHECK(obj->debugEvalJs("String(p.a)").toStdString() == "true");
    }

    TEST_CASE("createScriptProperties offers addDirectory") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->installScriptApiGlobalsForTesting();

        // A missing builder method is a TypeError mid-init, which kills the
        // whole script rather than one property.
        CHECK(obj->debugEvalJs("typeof createScriptProperties().addDirectory").toStdString() ==
              "function");
    }
}

// MprisMonitor reports the current track as soon as it connects, which on a
// normal start (music already playing, wallpaper loading) is before the scene's
// first frame -- before any script exists to hear it. Those events used to be
// dropped, so the wallpaper showed its "nothing playing" state until the next
// track. SceneObject now keeps the latest of each media event and replays them
// once the scripts are up.
namespace
{
// Appends "<event>:<detail>" to the `_mlog` array startLog() declares.
constexpr const char* kRecordProps =
    "(function(ev){ _mlog.push('props:' + ev.title + '/' + ev.artist); })";
constexpr const char* kRecordThumb  = "(function(ev){ _mlog.push('thumb:' + ev.hasThumbnail); })";
constexpr const char* kRecordPlay   = "(function(ev){ _mlog.push('play:' + ev.state); })";
constexpr const char* kRecordStatus = "(function(ev){ _mlog.push('status:' + ev.enabled); })";
constexpr const char* kRecordTime   = "(function(ev){ _mlog.push('time:' + ev.position); })";

// Call after the first seed, which is what brings the script engine up.
void startLog(scenebackend::SceneObject& obj) { obj.debugEvalJs("var _mlog = [];"); }

std::string mediaLog(scenebackend::SceneObject& obj) {
    return obj.debugEvalJs("_mlog.join(',')").toStdString();
}
} // namespace

TEST_SUITE("media state replay for late-loading scenes") {
    TEST_CASE("track info sent before the scripts exist reaches them on replay") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);

        obj->mediaPropertiesChanged("Nos vies en lumiere", "Lorien Testard", "", "", "", 200.0);
        obj->mediaThumbnailChanged(true, {});

        obj->seedMediaHandlerForTesting(1, "origin", "mediaPropertiesChanged", kRecordProps);
        obj->seedMediaHandlerForTesting(2, "alpha", "mediaThumbnailChanged", kRecordThumb);
        startLog(*obj);
        CHECK(mediaLog(*obj) == ""); // nothing delivered yet

        obj->replayMediaStateForTesting();
        CHECK(mediaLog(*obj) == "props:Nos vies en lumiere/Lorien Testard,thumb:true");
    }

    TEST_CASE("only the latest value of each event is replayed") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);

        obj->mediaPropertiesChanged("old", "x", "", "", "", 1.0);
        obj->mediaPropertiesChanged("new", "y", "", "", "", 1.0);
        obj->mediaPlaybackChanged(1);
        obj->mediaPlaybackChanged(2);

        obj->seedMediaHandlerForTesting(1, "origin", "mediaPropertiesChanged", kRecordProps);
        obj->seedMediaHandlerForTesting(2, "alpha", "mediaPlaybackChanged", kRecordPlay);
        startLog(*obj);
        obj->replayMediaStateForTesting();
        CHECK(mediaLog(*obj) == "props:new/y,play:2");
    }

    TEST_CASE("an event that never arrived is not invented on replay") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);

        obj->mediaPlaybackChanged(1);
        obj->seedMediaHandlerForTesting(1, "origin", "mediaPropertiesChanged", kRecordProps);
        obj->seedMediaHandlerForTesting(2, "scale", "mediaThumbnailChanged", kRecordThumb);
        obj->seedMediaHandlerForTesting(3, "alpha", "mediaPlaybackChanged", kRecordPlay);
        startLog(*obj);
        obj->replayMediaStateForTesting();
        CHECK(mediaLog(*obj) == "play:1");
    }

    TEST_CASE("replay order: availability, track info, cover, playback, timeline") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);

        // Sent in a scrambled order; a script that gates on availability or
        // reads the title from its cover handler needs them in this order.
        obj->mediaTimelineChanged(12.0, 200.0, 1);
        obj->mediaPlaybackChanged(1);
        obj->mediaThumbnailChanged(false, {});
        obj->mediaPropertiesChanged("t", "a", "", "", "", 200.0);
        obj->mediaStatusChanged(true);

        obj->seedMediaHandlerForTesting(1, "origin", "mediaTimelineChanged", kRecordTime);
        obj->seedMediaHandlerForTesting(2, "alpha", "mediaPlaybackChanged", kRecordPlay);
        obj->seedMediaHandlerForTesting(3, "scale", "mediaThumbnailChanged", kRecordThumb);
        obj->seedMediaHandlerForTesting(4, "angles", "mediaPropertiesChanged", kRecordProps);
        obj->seedMediaHandlerForTesting(5, "color", "mediaStatusChanged", kRecordStatus);
        startLog(*obj);
        obj->replayMediaStateForTesting();
        CHECK(mediaLog(*obj) == "status:true,props:t/a,thumb:false,play:1,time:12");
    }
}

TEST_SUITE("SceneObject pause/play script timer gating") {
    TEST_CASE("scriptTimerShouldRestart requires an existing, unlatched, stopped timer") {
        using scenebackend::scriptTimerShouldRestart;
        CHECK(scriptTimerShouldRestart(/*hasTimer=*/true, /*disabled=*/false, /*isActive=*/false));
        CHECK_FALSE(scriptTimerShouldRestart(false, false, false));
        CHECK_FALSE(scriptTimerShouldRestart(true, true, false));
        CHECK_FALSE(scriptTimerShouldRestart(true, false, true));
        CHECK_FALSE(scriptTimerShouldRestart(true, true, true));
    }

    TEST_CASE("pause and play without a scene or timers stay safe no-ops") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);

        CHECK_FALSE(obj->isPausedForTesting());
        obj->pause();
        CHECK(obj->isPausedForTesting());
        CHECK_FALSE(obj->propertyTimerActiveForTesting());
        CHECK_FALSE(obj->textTimerActiveForTesting());
        CHECK_FALSE(obj->colorTimerActiveForTesting());

        obj->play();
        CHECK_FALSE(obj->isPausedForTesting());
        CHECK_FALSE(obj->propertyTimerActiveForTesting());
        CHECK_FALSE(obj->textTimerActiveForTesting());
        CHECK_FALSE(obj->colorTimerActiveForTesting());
    }

    TEST_CASE("pause stops all three script timers and blocks eval; play restarts them") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->seedPropertyScriptForTesting(5, Kind::Alpha, "alpha", "(function(v){ return 0.25; })");
        obj->seedColorScriptForTesting(7, "(function(c){ return new Vec3(0.5, 0.25, 0.1); })");
        obj->startScriptTimersForTesting();

        REQUIRE(obj->propertyTimerActiveForTesting());
        REQUIRE(obj->textTimerActiveForTesting());
        REQUIRE(obj->colorTimerActiveForTesting());
        REQUIRE_FALSE(obj->isPausedForTesting());

        obj->pause();
        CHECK(obj->isPausedForTesting());
        CHECK_FALSE(obj->propertyTimerActiveForTesting());
        CHECK_FALSE(obj->textTimerActiveForTesting());
        CHECK_FALSE(obj->colorTimerActiveForTesting());

        // While paused, already-queued ticks stay idle.
        obj->evaluatePropertyScriptsForTesting();
        obj->evaluateColorScriptsForTesting();
        CHECK(sink->calls.empty());

        obj->play();
        CHECK_FALSE(obj->isPausedForTesting());
        CHECK(obj->propertyTimerActiveForTesting());
        CHECK(obj->textTimerActiveForTesting());
        CHECK(obj->colorTimerActiveForTesting());

        // Calling play() again when already active is a harmless no-op.
        obj->play();
        CHECK(obj->propertyTimerActiveForTesting());
        CHECK(obj->textTimerActiveForTesting());
        CHECK(obj->colorTimerActiveForTesting());

        obj->evaluatePropertyScriptsForTesting();
        CHECK(sink->count("updateNodeAlpha") == 1);
    }

    TEST_CASE("play leaves a watchdog-latched property timer stopped") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->setWatchdogBudgetMsForTesting(15);
        obj->seedPropertyScriptForTesting(
            5, Kind::Alpha, "alpha", "(function(v){ while (true) {} })");
        obj->startScriptTimersForTesting();

        for (int i = 0; i < scenebackend::JsWatchdog::kDisableAfterInterrupts; ++i)
            obj->evaluatePropertyScriptsForTesting();

        REQUIRE_FALSE(obj->propertyTimerActiveForTesting());
        REQUIRE(obj->textTimerActiveForTesting());
        REQUIRE(obj->colorTimerActiveForTesting());

        obj->pause();
        CHECK_FALSE(obj->textTimerActiveForTesting());
        CHECK_FALSE(obj->colorTimerActiveForTesting());

        obj->play();
        CHECK_FALSE(obj->isPausedForTesting());
        CHECK_FALSE(obj->propertyTimerActiveForTesting());
        CHECK(obj->textTimerActiveForTesting());
        CHECK(obj->colorTimerActiveForTesting());
    }

    TEST_CASE("play leaves a watchdog-latched text timer stopped") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->setWatchdogBudgetMsForTesting(15);
        obj->seedTextScriptFromSourceForTesting(5, "export function update(v) { while (true) {} }");
        obj->startScriptTimersForTesting();

        for (int i = 0; i < scenebackend::JsWatchdog::kDisableAfterInterrupts; ++i)
            obj->evaluateTextScriptsForTesting();

        REQUIRE_FALSE(obj->textTimerActiveForTesting());
        REQUIRE(obj->propertyTimerActiveForTesting());
        REQUIRE(obj->colorTimerActiveForTesting());

        obj->pause();
        obj->play();
        CHECK_FALSE(obj->isPausedForTesting());
        CHECK_FALSE(obj->textTimerActiveForTesting());
        CHECK(obj->propertyTimerActiveForTesting());
        CHECK(obj->colorTimerActiveForTesting());
    }

    TEST_CASE("play leaves a watchdog-latched color timer stopped") {
        RecordingDispatchSink* sink = nullptr;
        auto                   obj  = makeObj(&sink);
        obj->setWatchdogBudgetMsForTesting(15);
        obj->seedColorScriptForTesting(7, "(function(c){ while (true) {} })");
        obj->startScriptTimersForTesting();

        for (int i = 0; i < scenebackend::JsWatchdog::kDisableAfterInterrupts; ++i)
            obj->evaluateColorScriptsForTesting();

        REQUIRE_FALSE(obj->colorTimerActiveForTesting());
        REQUIRE(obj->propertyTimerActiveForTesting());
        REQUIRE(obj->textTimerActiveForTesting());

        obj->pause();
        obj->play();
        CHECK_FALSE(obj->isPausedForTesting());
        CHECK_FALSE(obj->colorTimerActiveForTesting());
        CHECK(obj->propertyTimerActiveForTesting());
        CHECK(obj->textTimerActiveForTesting());
    }
}
