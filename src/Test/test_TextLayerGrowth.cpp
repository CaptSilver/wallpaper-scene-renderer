#include <doctest.h>

#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>

#include "Scene/Scene.h"
#include "Scene/SceneMesh.h"
#include "Scene/SceneNode.h"
#include "SpecTexs.hpp"
#include "TextBoxLayout.hpp"
#include "TextLayerRaster.hpp"
#include "TextLayerResize.hpp"
#include "test_data_root.hpp"

using namespace wallpaper;

namespace
{
// RobotoMono advances 0.6 em; at 10pt and 3 units per point that is 18 units.
const std::string& robotoMono() {
    static const std::string bytes = [] {
        std::ifstream in(test::test_data_root() / "fonts" / "RobotoMono-Regular.ttf",
                         std::ios::binary);
        REQUIRE_MESSAGE(in.good(), "missing font fixture");
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }();
    return bytes;
}

struct Fixture {
    TextLayerInfo              tl;
    std::shared_ptr<SceneNode> node;

    explicit Fixture(const std::string& halign = "left", const TextLimits& limits = {}) {
        tl.id            = 7;
        tl.fontData      = robotoMono();
        tl.pointsize     = 10.0f;
        tl.unitsPerPoint = 3.0;
        tl.halign        = halign;
        tl.valign        = "top";
        tl.limits        = limits;
        tl.textureKey    = "_text_7";
        tl.currentText   = " ";
        const auto e     = WPTextRenderer::MeasureTextBox(
            tl.fontData, tl.pointsize, tl.unitsPerPoint, tl.currentText, tl.limits);
        tl.canvas = PlanTextCanvas(
            e.width, e.height, e.rowPitch, TextEmUnits(tl.pointsize, tl.unitsPerPoint), tl.limits);

        node      = std::make_shared<SceneNode>();
        auto mesh = std::make_shared<SceneMesh>();
        WriteTextCard(*mesh, TextCardOf(tl, tl.canvas));
        mesh->AddMaterial(SceneMaterial {});
        node->AddMesh(mesh);
        tl.node = node.get();
    }

    // x of vertex v's position, as the vertex array stores it.
    float posX(std::size_t v) const {
        const auto& va  = node->Mesh()->GetVertexArray(0);
        const auto  off = va.GetAttrOffsetMap().at(std::string(WE_IN_POSITION)).offset;
        return va.Data()[v * va.OneSize() + off / sizeof(float)];
    }
};

struct FakeRender {
    bool reuploadOk { true };
    bool replaceOk { true };
    bool refreshOk { true };
    int  reuploads { 0 }, replaces { 0 }, refreshes { 0 };
    int  lastW { 0 };

    bool reuploadTexture(const std::string&, Image&) {
        ++reuploads;
        return reuploadOk;
    }
    bool replaceTexture(const std::string&, Image& img) {
        ++replaces;
        lastW = img.header.width;
        return replaceOk;
    }
    bool rewriteNodeMesh(SceneNode*) {
        ++refreshes;
        return refreshOk;
    }
};
} // namespace

TEST_SUITE("TextLayerGrowth" * doctest::skip(! wallpaper::test::font_fixtures_present())) {
    TEST_CASE("text that fits rasters into the current plan without growing") {
        Fixture f;
        auto    out = RasterizeTextLayerGrowing(f.tl, "hello");
        REQUIRE(out.image);
        CHECK_FALSE(out.grew);
        CHECK(out.image->header.width == f.tl.canvas.texW);
        CHECK(out.image->header.height == f.tl.canvas.texH);
    }

    TEST_CASE("the outcome reports the laid-out box of the text, not the canvas") {
        Fixture f;
        auto    out = RasterizeTextLayerGrowing(f.tl, "hello");
        REQUIRE(out.image);
        const auto e = WPTextRenderer::MeasureTextBox(
            f.tl.fontData, f.tl.pointsize, f.tl.unitsPerPoint, "hello", f.tl.limits);
        CHECK(out.boxW == e.width);
        CHECK(out.boxH == e.height);
        CHECK(out.boxW < f.tl.canvas.boxW);
    }

    TEST_CASE("the laid-out box adds the padding on both sides of each axis") {
        Fixture f;
        f.tl.padding = { 10, 4 };
        auto out     = RasterizeTextLayerGrowing(f.tl, "hello");
        REQUIRE(out.image);
        const auto e = WPTextRenderer::MeasureTextBox(
            f.tl.fontData, f.tl.pointsize, f.tl.unitsPerPoint, "hello", f.tl.limits);
        CHECK(out.boxW == e.width + 20);
        CHECK(out.boxH == e.height + 8);
    }

    TEST_CASE("a layer that cannot grow still reports its laid-out box") {
        Fixture f;
        f.tl.growable = false;
        auto out      = RasterizeTextLayerGrowing(f.tl, "hello");
        REQUIRE(out.image);
        const auto e = WPTextRenderer::MeasureTextBox(
            f.tl.fontData, f.tl.pointsize, f.tl.unitsPerPoint, "hello", f.tl.limits);
        CHECK(out.boxW == e.width);
        CHECK(out.boxH == e.height);
    }

    TEST_CASE("the scene mirrors a layer's laid-out box for other threads") {
        Scene scene;
        i32   w = -1, h = -1;
        CHECK_FALSE(scene.GetTextLayerBox(7, w, h));
        scene.SetTextLayerBox(7, 120, 30);
        REQUIRE(scene.GetTextLayerBox(7, w, h));
        CHECK(w == 120);
        CHECK(h == 30);
        scene.SetTextLayerBox(7, 80, 30);
        REQUIRE(scene.GetTextLayerBox(7, w, h));
        CHECK(w == 80);
        CHECK_FALSE(scene.GetTextLayerBox(8, w, h));
    }

    TEST_CASE("text wider than the box grows the plan and rasters at the new extent") {
        Fixture   f;
        const int chars = 60; // 1080 units, box is 480
        auto      out   = RasterizeTextLayerGrowing(f.tl, std::string(chars, 'W'));
        REQUIRE(out.image);
        CHECK(out.grew);
        CHECK(out.plan.boxW >= chars * 18);
        CHECK(out.image->header.width == out.plan.texW);
        CHECK(out.image->header.height == out.plan.texH);
        // The layer's own plan is committed only after the GPU accepted it.
        CHECK(f.tl.canvas.boxW == 480);
    }

    TEST_CASE("text taller than the box grows only the height") {
        Fixture f;
        auto    out = RasterizeTextLayerGrowing(f.tl, "a\nb\nc\nd\ne\nf");
        REQUIRE(out.image);
        CHECK(out.grew);
        CHECK(out.plan.boxW == f.tl.canvas.boxW);
        CHECK(out.plan.boxH > f.tl.canvas.boxH);
    }

    TEST_CASE("a backed-off layer rasters clipped into the old plan") {
        Fixture           f;
        const std::string wide(60, 'W');
        const auto        e = WPTextRenderer::MeasureTextBox(
            f.tl.fontData, f.tl.pointsize, f.tl.unitsPerPoint, wide, f.tl.limits);
        (void)e;
        f.tl.growFailed          = true;
        f.tl.growFailedText      = wide;
        f.tl.growFailedPointsize = f.tl.pointsize;
        auto out                 = RasterizeTextLayerGrowing(f.tl, wide);
        REQUIRE(out.image);
        CHECK_FALSE(out.grew);
        CHECK(out.image->header.width == f.tl.canvas.texW);
        CHECK(f.tl.overflowLogged);
    }

    TEST_CASE("a backoff does not hold back changed text") {
        Fixture f;
        f.tl.growFailed          = true;
        f.tl.growFailedText      = std::string(60, 'W');
        f.tl.growFailedPointsize = f.tl.pointsize;
        // Same extent, different characters: still a change of text.
        auto out = RasterizeTextLayerGrowing(f.tl, std::string(60, 'M'));
        CHECK(out.grew);
    }

    // The pointsize path re-plans first; a refused replace must not make that
    // re-plan (and the failing replace) repeat every frame.
    TEST_CASE("a backed-off layer ignores a pending pointsize re-plan until its text changes") {
        Fixture f;
        f.tl.pointsize           = 20.0f;
        f.tl.pointsizeDirty      = true;
        f.tl.growFailed          = true;
        f.tl.growFailedText      = "hi";
        f.tl.growFailedPointsize = 20.0f;
        auto out                 = RasterizeTextLayerGrowing(f.tl, "hi");
        REQUIRE(out.image);
        CHECK_FALSE(out.grew);
        CHECK(out.plan.boxW == f.tl.canvas.boxW);
    }

    TEST_CASE("a refused replace after a pointsize change is not retried for the same size") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        r.replaceOk         = false;
        f.tl.pointsize      = 20.0f;
        f.tl.pointsizeDirty = true;
        auto first          = RasterizeTextLayerGrowing(f.tl, "hi");
        REQUIRE(first.grew);
        CHECK_FALSE(UploadTextLayerRaster(scene, f.tl, first, r));
        auto second = RasterizeTextLayerGrowing(f.tl, "hi");
        CHECK_FALSE(second.grew);
        CHECK(UploadTextLayerRaster(scene, f.tl, second, r));
        CHECK(r.replaces == 1);
    }

    TEST_CASE("a different pointsize after a refusal tries growing again") {
        Fixture f;
        f.tl.growFailed          = true;
        f.tl.growFailedText      = "hi";
        f.tl.growFailedPointsize = 20.0f;
        f.tl.pointsize           = 24.0f;
        f.tl.pointsizeDirty      = true;
        auto out                 = RasterizeTextLayerGrowing(f.tl, "hi");
        CHECK(out.grew);
    }

    TEST_CASE("a successful growth clears the backoff") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        f.tl.growFailed     = true;
        f.tl.growFailedText = "stale";
        auto out            = RasterizeTextLayerGrowing(f.tl, std::string(60, 'W'));
        REQUIRE(out.grew);
        REQUIRE(UploadTextLayerRaster(scene, f.tl, out, r));
        CHECK_FALSE(f.tl.growFailed);
    }

    TEST_CASE("growth stops at the layer's unit limit and clips") {
        Fixture f;
        f.tl.growLimitW = 600;
        auto out        = RasterizeTextLayerGrowing(f.tl, std::string(200, 'W'));
        REQUIRE(out.image);
        CHECK(out.plan.boxW == 600);
        CHECK(f.tl.overflowLogged);
    }

    TEST_CASE("a larger pointsize re-plans and grows the canvas") {
        Fixture f;
        f.tl.pointsize      = 20.0f;
        f.tl.pointsizeDirty = true;
        auto out            = RasterizeTextLayerGrowing(f.tl, "hi");
        REQUIRE(out.image);
        CHECK(out.grew);
        CHECK(out.plan.boxW >= 16 * 60);
    }

    TEST_CASE("a smaller pointsize keeps the extent") {
        Fixture f;
        f.tl.pointsize      = 5.0f;
        f.tl.pointsizeDirty = true;
        auto out            = RasterizeTextLayerGrowing(f.tl, "hi");
        REQUIRE(out.image);
        CHECK_FALSE(out.grew);
        CHECK(out.image->header.width == f.tl.canvas.texW);
    }

    TEST_CASE("a pointsize re-plan preserves authored padding smaller than the default margin") {
        Fixture f;
        f.tl.padding  = { 50, 10 };
        const auto e0 = WPTextRenderer::MeasureTextBox(
            f.tl.fontData, f.tl.pointsize, f.tl.unitsPerPoint, f.tl.currentText, f.tl.limits);
        f.tl.canvas = PlanTextCanvas(e0.width,
                                     e0.height,
                                     e0.rowPitch,
                                     TextEmUnits(f.tl.pointsize, f.tl.unitsPerPoint),
                                     f.tl.limits,
                                     f.tl.padding);
        REQUIRE(f.tl.canvas.marginX == 50);
        REQUIRE(f.tl.canvas.marginY == 10);

        f.tl.pointsize      = 20.0f;
        f.tl.pointsizeDirty = true;
        const auto e1       = WPTextRenderer::MeasureTextBox(
            f.tl.fontData, f.tl.pointsize, f.tl.unitsPerPoint, "hi", f.tl.limits);
        REQUIRE(TextCanvasMargin(e1.rowPitch) > 10);

        auto out = RasterizeTextLayerGrowing(f.tl, "hi");
        REQUIRE(out.image);
        CHECK(out.plan.marginX == 50);
        CHECK(out.plan.marginY == 10);
    }

    TEST_CASE("a pointsize re-plan grows a zero-padding axis while keeping an explicit axis") {
        Fixture f;
        f.tl.padding  = { 0, 10 };
        const auto e0 = WPTextRenderer::MeasureTextBox(
            f.tl.fontData, f.tl.pointsize, f.tl.unitsPerPoint, f.tl.currentText, f.tl.limits);
        f.tl.canvas = PlanTextCanvas(e0.width,
                                     e0.height,
                                     e0.rowPitch,
                                     TextEmUnits(f.tl.pointsize, f.tl.unitsPerPoint),
                                     f.tl.limits,
                                     f.tl.padding);
        REQUIRE(f.tl.canvas.marginY == 10);

        f.tl.pointsize      = 20.0f;
        f.tl.pointsizeDirty = true;
        const auto e1       = WPTextRenderer::MeasureTextBox(
            f.tl.fontData, f.tl.pointsize, f.tl.unitsPerPoint, "hi", f.tl.limits);
        const i32 expectedDefault = TextCanvasMargin(e1.rowPitch);
        REQUIRE(expectedDefault > 10);

        auto out = RasterizeTextLayerGrowing(f.tl, "hi");
        REQUIRE(out.image);
        CHECK(out.plan.marginX == expectedDefault);
        CHECK(out.plan.marginY == 10);
    }

    // A layer whose effect chain cuts its render targets from the parse-time
    // canvas cannot be replaced at runtime: it clips instead.
    TEST_CASE("a layer that is not growable keeps its canvas and clips") {
        Fixture f;
        f.tl.growable            = false;
        const auto        before = f.tl.canvas;
        const std::string longText(400, 'W');
        auto              out = RasterizeTextLayerGrowing(f.tl, longText);
        REQUIRE(out.image);
        CHECK_FALSE(out.grew);
        CHECK(out.plan.texW == before.texW);
        CHECK(out.image->header.width == before.texW);
        CHECK(out.image->header.height == before.texH);
        CHECK(f.tl.overflowLogged);
    }

    TEST_CASE("a layer that is not growable ignores a pending point size change") {
        Fixture f;
        f.tl.growable       = false;
        f.tl.pointsize      = 40.0f;
        f.tl.pointsizeDirty = true;
        const auto before   = f.tl.canvas;
        auto       out      = RasterizeTextLayerGrowing(f.tl, "hi");
        REQUIRE(out.image);
        CHECK_FALSE(out.grew);
        CHECK(out.plan.unitsW == before.unitsW);
        CHECK(out.plan.unitsH == before.unitsH);
        CHECK(out.image->header.width == before.texW);
    }

    // ---- committing ----

    TEST_CASE("an ungrown raster is re-uploaded in place") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        auto       out = RasterizeTextLayerGrowing(f.tl, "hi");
        CHECK(UploadTextLayerRaster(scene, f.tl, out, r));
        CHECK(r.reuploads == 1);
        CHECK(r.replaces == 0);
        CHECK(r.refreshes == 0);
    }

    TEST_CASE("a grown raster replaces the texture, rewrites the card and commits the plan") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        auto       out = RasterizeTextLayerGrowing(f.tl, std::string(60, 'W'));
        REQUIRE(out.grew);
        const float oldRight = f.posX(2);
        CHECK(UploadTextLayerRaster(scene, f.tl, out, r));
        CHECK(r.replaces == 1);
        CHECK(r.reuploads == 0);
        CHECK(r.refreshes == 1);
        CHECK(f.tl.canvas.boxW == out.plan.boxW);
        CHECK(f.tl.canvas.texW == out.plan.texW);
        CHECK(f.tl.canvas.texH == out.plan.texH);
        // halign left: the ink edge stays at the origin, the card gets wider.
        CHECK(f.posX(0) == doctest::Approx(-static_cast<float>(out.plan.marginX)));
        CHECK(f.posX(2) > oldRight);
    }

    TEST_CASE("a refused replace leaves the plan and card alone and records a backoff") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        r.replaceOk = false;
        auto out    = RasterizeTextLayerGrowing(f.tl, std::string(60, 'W'));
        REQUIRE(out.grew);
        const float oldRight = f.posX(2);
        CHECK_FALSE(UploadTextLayerRaster(scene, f.tl, out, r));
        CHECK(f.tl.canvas.boxW == 480);
        CHECK(f.posX(2) == oldRight);
        CHECK(r.refreshes == 0);
        CHECK(f.tl.growFailed);
        CHECK(f.tl.growFailedText == std::string(60, 'W'));
    }

    TEST_CASE("after a refused replace the next attempt clips instead of retrying growth") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        r.replaceOk = false;
        const std::string wide(60, 'W');
        auto              first = RasterizeTextLayerGrowing(f.tl, wide);
        CHECK_FALSE(UploadTextLayerRaster(scene, f.tl, first, r));
        auto second = RasterizeTextLayerGrowing(f.tl, wide);
        CHECK_FALSE(second.grew);
        CHECK(UploadTextLayerRaster(scene, f.tl, second, r));
        CHECK(r.reuploads == 1);
    }

    TEST_CASE("a failed re-upload reports failure so the caller keeps the change queued") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        r.reuploadOk = false;
        auto out     = RasterizeTextLayerGrowing(f.tl, "hi");
        CHECK_FALSE(UploadTextLayerRaster(scene, f.tl, out, r));
    }

    TEST_CASE("an in-place re-upload publishes the laid-out box to the layer and the scene") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        auto       out = RasterizeTextLayerGrowing(f.tl, "hi");
        REQUIRE_FALSE(out.grew);
        REQUIRE(UploadTextLayerRaster(scene, f.tl, out, r));
        i32 w = -1, h = -1;
        REQUIRE(scene.GetTextLayerBox(f.tl.id, w, h));
        CHECK(w == out.boxW);
        CHECK(h == out.boxH);
        CHECK(f.tl.layoutW == out.boxW);
        CHECK(f.tl.layoutH == out.boxH);
    }

    TEST_CASE("a grown replace publishes the laid-out box to the layer and the scene") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        auto       out = RasterizeTextLayerGrowing(f.tl, std::string(60, 'W'));
        REQUIRE(out.grew);
        REQUIRE(UploadTextLayerRaster(scene, f.tl, out, r));
        i32 w = -1, h = -1;
        REQUIRE(scene.GetTextLayerBox(f.tl.id, w, h));
        CHECK(w == out.boxW);
        CHECK(h == out.boxH);
        CHECK(f.tl.layoutW == out.boxW);
        CHECK(f.tl.layoutH == out.boxH);
    }

    TEST_CASE("a refused re-upload keeps the previously published box") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        scene.SetTextLayerBox(f.tl.id, 11, 22);
        f.tl.layoutW = 11;
        f.tl.layoutH = 22;
        r.reuploadOk = false;
        auto out     = RasterizeTextLayerGrowing(f.tl, "hi");
        REQUIRE_FALSE(UploadTextLayerRaster(scene, f.tl, out, r));
        i32 w = -1, h = -1;
        REQUIRE(scene.GetTextLayerBox(f.tl.id, w, h));
        CHECK(w == 11);
        CHECK(h == 22);
        CHECK(f.tl.layoutW == 11);
        CHECK(f.tl.layoutH == 22);
    }

    TEST_CASE("a refused replace keeps the previously published box") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        scene.SetTextLayerBox(f.tl.id, 11, 22);
        f.tl.layoutW = 11;
        f.tl.layoutH = 22;
        r.replaceOk  = false;
        auto out     = RasterizeTextLayerGrowing(f.tl, std::string(60, 'W'));
        REQUIRE(out.grew);
        REQUIRE_FALSE(UploadTextLayerRaster(scene, f.tl, out, r));
        i32 w = -1, h = -1;
        REQUIRE(scene.GetTextLayerBox(f.tl.id, w, h));
        CHECK(w == 11);
        CHECK(h == 22);
        CHECK(f.tl.layoutW == 11);
        CHECK(f.tl.layoutH == 22);
    }

    TEST_CASE("a missing image is never uploaded") {
        Fixture           f;
        Scene             scene;
        FakeRender        r;
        TextRasterOutcome out;
        CHECK_FALSE(UploadTextLayerRaster(scene, f.tl, out, r));
        CHECK(r.reuploads == 0);
        CHECK(r.replaces == 0);
    }

    TEST_CASE("the card follows the layer's current alignment when it is rewritten") {
        Fixture f("right");
        // right: the card's right edge is the origin plus the margin.
        CHECK(f.posX(2) == doctest::Approx(static_cast<float>(f.tl.canvas.marginX)));
        Scene      scene;
        FakeRender r;
        auto       out = RasterizeTextLayerGrowing(f.tl, std::string(60, 'W'));
        REQUIRE(UploadTextLayerRaster(scene, f.tl, out, r));
        CHECK(f.posX(2) == doctest::Approx(static_cast<float>(f.tl.canvas.marginX)));
        CHECK(f.posX(0) == doctest::Approx(static_cast<float>(f.tl.canvas.marginX) -
                                           static_cast<float>(f.tl.canvas.unitsW)));
    }

    TEST_CASE("the base material's texture resolution follows the new extent") {
        Fixture    f;
        Scene      scene;
        FakeRender r;
        auto       out = RasterizeTextLayerGrowing(f.tl, std::string(60, 'W'));
        REQUIRE(UploadTextLayerRaster(scene, f.tl, out, r));
        auto& cs = f.node->Mesh()->Material()->customShader;
        CHECK(cs.constValuesDirty);
        const auto& v = cs.constValues.at("g_Texture0Resolution");
        CHECK(v.size() >= 2);
        CHECK(v[0] == doctest::Approx(static_cast<float>(f.tl.canvas.texW)));
        CHECK(v[1] == doctest::Approx(static_cast<float>(f.tl.canvas.texH)));
    }
}

#include "TextPointsizePost.hpp"

TEST_SUITE("TextPointsizePost") {
    TEST_CASE("a changed size is posted") {
        const auto p = NextPointsizePost(10.0f, 14.0f);
        REQUIRE(p.has_value());
        CHECK(*p == doctest::Approx(14.0f));
    }

    TEST_CASE("the size already posted is not posted again") {
        CHECK_FALSE(NextPointsizePost(14.0f, 14.0f).has_value());
    }

    TEST_CASE("a non-positive size is never posted") {
        CHECK_FALSE(NextPointsizePost(10.0f, 0.0f).has_value());
        CHECK_FALSE(NextPointsizePost(10.0f, -3.0f).has_value());
    }

    TEST_CASE("a size that is not a number is never posted") {
        CHECK_FALSE(NextPointsizePost(10.0f, std::nanf("")).has_value());
    }

    TEST_CASE("infinite sizes are never posted") {
        const float inf = std::numeric_limits<float>::infinity();
        CHECK_FALSE(NextPointsizePost(10.0f, inf).has_value());
        CHECK_FALSE(NextPointsizePost(10.0f, -inf).has_value());
    }

    TEST_CASE("oversized finite sizes clamp to the growth limit and deduplicate") {
        const auto first = NextPointsizePost(10.0f, 1e9f);
        REQUIRE(first.has_value());
        CHECK(*first == doctest::Approx(static_cast<float>(kMaxTextGrowUnits)));
        CHECK_FALSE(NextPointsizePost(*first, 2e9f).has_value());
    }

    TEST_CASE("SanitizeRuntimePointsize rejects non-finite and non-positive values and clamps") {
        const float inf = std::numeric_limits<float>::infinity();
        CHECK_FALSE(SanitizeRuntimePointsize(0.0f).has_value());
        CHECK_FALSE(SanitizeRuntimePointsize(-1.0f).has_value());
        CHECK_FALSE(SanitizeRuntimePointsize(inf).has_value());
        CHECK_FALSE(SanitizeRuntimePointsize(-inf).has_value());
        CHECK_FALSE(SanitizeRuntimePointsize(std::nanf("")).has_value());

        const auto ok = SanitizeRuntimePointsize(24.5f);
        REQUIRE(ok.has_value());
        CHECK(*ok == doctest::Approx(24.5f));

        const auto clamped = SanitizeRuntimePointsize(1e9f);
        REQUIRE(clamped.has_value());
        CHECK(*clamped == doctest::Approx(static_cast<float>(kMaxTextGrowUnits)));
    }

    TEST_CASE(
        "ApplyRuntimePointsize ignores invalid sizes, clamps huge ones, and tracks threshold") {
        const float inf = std::numeric_limits<float>::infinity();
        float       cur = 10.0f;

        CHECK_FALSE(ApplyRuntimePointsize(cur, inf));
        CHECK_FALSE(ApplyRuntimePointsize(cur, -inf));
        CHECK_FALSE(ApplyRuntimePointsize(cur, std::nanf("")));
        CHECK_FALSE(ApplyRuntimePointsize(cur, 0.0f));
        CHECK_FALSE(ApplyRuntimePointsize(cur, -5.0f));
        CHECK_FALSE(ApplyRuntimePointsize(cur, 10.005f));
        CHECK(cur == doctest::Approx(10.0f));

        CHECK(ApplyRuntimePointsize(cur, 18.0f));
        CHECK(cur == doctest::Approx(18.0f));

        CHECK(ApplyRuntimePointsize(cur, 1e9f));
        CHECK(cur == doctest::Approx(static_cast<float>(kMaxTextGrowUnits)));
        CHECK_FALSE(ApplyRuntimePointsize(cur, 2e9f));
        CHECK(cur == doctest::Approx(static_cast<float>(kMaxTextGrowUnits)));
    }
}
