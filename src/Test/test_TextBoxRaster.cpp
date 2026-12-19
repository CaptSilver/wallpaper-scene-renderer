#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

#include <ft2build.h>
#include FT_FREETYPE_H

#include "Scene/TextCanvasPlan.h"
#include "WPTextRenderer.hpp"
#include "SystemFontFallback.hpp"
#include "test_data_root.hpp"

using namespace wallpaper;

namespace
{
// RobotoMono advances 0.6 em.  At 3 layer units per point, 10pt is 30 units
// per em and every glyph is exactly 18 units wide.
constexpr float  kPt  = 10.0f;
constexpr double kUpp = 3.0;
constexpr int    kAdv = 18;

std::string fixtureFont(const char* file) {
    std::ifstream in(test::test_data_root() / "fonts" / file, std::ios::binary);
    REQUIRE_MESSAGE(in.good(), "missing font fixture " << file);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

const std::string& robotoMono() {
    static const std::string bytes = fixtureFont("RobotoMono-Regular.ttf");
    return bytes;
}

struct Ink {
    int  left { 1 << 30 }, right { -1 }, top { 1 << 30 }, bottom { -1 };
    int  bands { 0 };
    bool any() const { return right >= 0; }
};

Ink inkOf(const std::shared_ptr<Image>& img) {
    const int      w    = img->header.width;
    const int      h    = img->header.height;
    const uint8_t* data = img->slots[0].mipmaps[0].data.get();
    Ink            ink;
    bool           inBand = false;
    for (int y = 0; y < h; ++y) {
        bool any = false;
        for (int x = 0; x < w; ++x) {
            if (data[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                      static_cast<std::size_t>(x)) *
                         4 +
                     3] == 0)
                continue;
            any        = true;
            ink.left   = std::min(ink.left, x);
            ink.right  = std::max(ink.right, x);
            ink.top    = std::min(ink.top, y);
            ink.bottom = std::max(ink.bottom, y);
        }
        if (any && ! inBand) ++ink.bands;
        inBand = any;
    }
    return ink;
}

// A canvas that holds `box` units each way plus the margin.
TextCanvasPlan planFor(const std::string& text, const TextLimits& limits) {
    const auto m = WPTextRenderer::MeasureTextBox(robotoMono(), kPt, kUpp, text, limits);
    return PlanTextCanvas(m.width, m.height, m.rowPitch, kPt * kUpp, limits);
}

std::shared_ptr<Image> draw(const std::string& text, const TextCanvasPlan& plan,
                            const char* halign = "left", const char* valign = "top",
                            const TextLimits& limits = {}, TextBoxFit* fit = nullptr) {
    auto img = WPTextRenderer::RenderTextBox(
        robotoMono(), kPt, kUpp, text, plan, halign, valign, limits, fit);
    REQUIRE(img != nullptr);
    return img;
}
} // namespace

TEST_SUITE("WPTextRenderer::RenderTextBox" *
           doctest::skip(! wallpaper::test::font_fixtures_present())) {
    TEST_CASE("the image is the planned canvas") {
        const auto plan = planFor("Hello", {});
        auto       img  = draw("Hello", plan);
        CHECK(img->header.width == plan.texW);
        CHECK(img->header.height == plan.texH);
        CHECK(img->slots[0].mipmaps[0].width == plan.texW);
    }

    TEST_CASE("empty text is a blank canvas of the planned size") {
        const auto plan = planFor("x", {});
        auto       img  = draw("", plan);
        CHECK(img->header.width == plan.texW);
        CHECK(img->header.height == plan.texH);
        CHECK_FALSE(inkOf(img).any());
    }

    TEST_CASE("left-aligned text starts at the margin") {
        const auto plan = planFor("HH", {});
        const Ink  ink  = inkOf(draw("HH", plan, "left", "top"));
        CHECK(ink.left >= plan.marginXPx);
        CHECK(ink.left <= plan.marginXPx + kAdv / 2);
    }

    TEST_CASE("right-aligned text ends at the margin") {
        const auto plan = planFor("HH", {});
        const Ink  ink  = inkOf(draw("HH", plan, "right", "top"));
        CHECK(ink.right <= plan.texW - 1 - plan.marginXPx);
        CHECK(ink.right >= plan.texW - plan.marginXPx - kAdv);
    }

    TEST_CASE("centred text sits in the middle of the box") {
        const auto plan = planFor("HH", {});
        const Ink  ink  = inkOf(draw("HH", plan, "center", "center"));
        CHECK((ink.left + ink.right) / 2 == doctest::Approx(plan.texW / 2).epsilon(0.02));
        CHECK((ink.top + ink.bottom) / 2 == doctest::Approx(plan.texH / 2).epsilon(0.05));
    }

    TEST_CASE("top and bottom alignment keep the rows inside the margin") {
        TextLimits limits;
        limits.maxRows  = 2;
        const auto plan = planFor("H\nH", limits);
        const Ink  top  = inkOf(draw("H", plan, "left", "top"));
        const Ink  bot  = inkOf(draw("H", plan, "left", "bottom"));
        CHECK(top.top >= plan.marginYPx);
        CHECK(top.top <= plan.marginYPx + kAdv);
        CHECK(bot.bottom <= plan.texH - 1 - plan.marginYPx);
        CHECK(bot.bottom >= plan.texH - plan.marginYPx - kAdv * 2);
    }

    // A pen that advances by what the layout measured keeps the ink as wide as
    // the box the canvas was planned for; hinted or kerned advances would not.
    TEST_CASE("every glyph advances by its layout width") {
        const auto plan = planFor(std::string(12, 'H'), {});
        const Ink  one  = inkOf(draw("H", plan));
        const Ink  two  = inkOf(draw("HH", plan));
        const Ink  ten  = inkOf(draw(std::string(10, 'H'), plan));
        CHECK(two.right - one.right == kAdv);
        CHECK(ten.right - one.right == 9 * kAdv);
    }

    TEST_CASE("rows are one row pitch apart and none is cut") {
        TextLimits limits;
        limits.maxRows  = 3;
        const auto plan = planFor("H\nH\nH", limits);
        auto       img  = draw("H\nH\nH", plan, "left", "top", limits);
        CHECK(inkOf(img).bands == 3);
        const auto m   = WPTextRenderer::MeasureTextBox(robotoMono(), kPt, kUpp, "H", {});
        auto       one = draw("H", plan, "left", "top", limits);
        auto       a   = inkOf(one);
        auto       b   = inkOf(img);
        CHECK(b.bottom - a.bottom == 2 * m.rowPitch);
    }

    TEST_CASE("a width limit wraps at maxwidth and keeps the wrapped rows") {
        TextLimits limits;
        limits.limitWidth      = true;
        limits.maxWidth        = 5.0f * kAdv;
        const std::string text = "aaaa bbbb cccc dddd";
        const auto        plan = planFor(text, limits);
        auto              img  = draw(text, plan, "left", "top", limits);
        const Ink         ink  = inkOf(img);
        CHECK(ink.bands == 4);
        CHECK(ink.right - plan.marginXPx < 5 * kAdv);
    }

    TEST_CASE("a one-row cap with an ellipsis stays on one row inside maxwidth") {
        TextLimits limits;
        limits.limitWidth  = true;
        limits.maxWidth    = 8.0f * kAdv;
        limits.maxRows     = 1;
        limits.useEllipsis = true;
        const auto plan    = planFor("a long line of text", limits);
        const Ink  ink     = inkOf(draw("a long line of text", plan, "left", "top", limits));
        CHECK(ink.bands == 1);
        CHECK(ink.right - plan.marginXPx < 8 * kAdv);
    }

    TEST_CASE("text that fits reports no overflow") {
        const auto plan = planFor("Hello", {});
        TextBoxFit fit;
        draw("Hello", plan, "left", "top", {}, &fit);
        CHECK_FALSE(fit.overflow);
        CHECK(fit.neededW == 5 * kAdv);
    }

    TEST_CASE("text past the planned box reports the size it needed and is clipped") {
        const auto        plan = planFor("Hi", {});
        const std::string longText(60, 'H');
        TextBoxFit        fit;
        auto              img = draw(longText, plan, "left", "top", {}, &fit);
        CHECK(fit.overflow);
        CHECK(fit.neededW == 60 * kAdv);
        CHECK(fit.neededH > 0);
        CHECK(inkOf(img).right <= plan.texW - 1);
    }

    TEST_CASE("a capped canvas draws at the reduced scale") {
        TextCanvasPlan plan = planFor("HHHH", {});
        plan.pxPerUnit      = 0.5f;
        plan.texW           = (plan.texW + 1) / 2;
        plan.texH           = (plan.texH + 1) / 2;
        plan.marginXPx      = (plan.marginX + 1) / 2;
        plan.marginYPx      = (plan.marginY + 1) / 2;
        const Ink one       = inkOf(draw("H", plan));
        const Ink two       = inkOf(draw("HH", plan));
        CHECK(two.right - one.right == kAdv / 2);
    }
}

// The scale the editor saves sizes at: one canvas pixel per layer unit, 300
// dpi.  RobotoMono at 6pt is 25 pixels to the em, 15 per glyph.
TEST_SUITE("WPTextRenderer::RenderTextBox at the editor scale" *
           doctest::skip(! wallpaper::test::font_fixtures_present())) {
    TEST_CASE("glyphs are drawn at pointsize x 300/72 pixels to the em") {
        const double upp  = 300.0 / 72.0;
        const auto   m    = WPTextRenderer::MeasureTextBox(robotoMono(), 6.0f, upp, "H", {});
        const auto   plan = PlanTextCanvas(m.width, m.height, m.rowPitch, 6.0 * upp, {});
        auto         img  = WPTextRenderer::RenderTextBox(
            robotoMono(), 6.0f, upp, "HH", plan, "left", "top", {}, nullptr);
        auto one = WPTextRenderer::RenderTextBox(
            robotoMono(), 6.0f, upp, "H", plan, "left", "top", {}, nullptr);
        REQUIRE(img != nullptr);
        REQUIRE(one != nullptr);
        CHECK(inkOf(img).right - inkOf(one).right == 15);
        // A capital H stands 0.71 em tall: about 18 pixels at 25 to the em.
        const Ink h = inkOf(one);
        CHECK(h.bottom - h.top + 1 >= 16);
        CHECK(h.bottom - h.top + 1 <= 20);
    }
}

// A glyph whose ink starts left of its pen position (Jura's j) must keep that
// ink: the canvas margin is there for it, and the card puts the box edge, not
// the canvas edge, on the origin.
TEST_SUITE("WPTextRenderer::RenderTextBox overhang" *
           doctest::skip(! wallpaper::test::font_fixtures_present())) {
    TEST_CASE("ink left of the box edge lands in the margin") {
        const std::string jura = fixtureFont("Jura-Medium.ttf");
        const double      upp  = 300.0 / 72.0;
        const auto        m    = WPTextRenderer::MeasureTextBox(jura, 30.0f, upp, "j", {});
        const auto        plan = PlanTextCanvas(m.width, m.height, m.rowPitch, 30.0 * upp, {});
        auto              img =
            WPTextRenderer::RenderTextBox(jura, 30.0f, upp, "j", plan, "left", "top", {}, nullptr);
        REQUIRE(img != nullptr);
        const Ink ink = inkOf(img);
        CHECK(ink.left < plan.marginXPx);
        CHECK(ink.left >= 1);
    }
}

TEST_SUITE("WPTextRenderer::RenderTextBox per-axis margins" *
           doctest::skip(! wallpaper::test::font_fixtures_present())) {
    // A padded effect layer reserves a different margin on each axis; the text
    // has to start at the matching one.
    TEST_CASE("left/top text starts at the x margin across and the y margin down") {
        const auto m    = WPTextRenderer::MeasureTextBox(robotoMono(), kPt, kUpp, "HH", {});
        const auto plan = PlanTextCanvas(m.width, m.height, m.rowPitch, kPt * kUpp, {}, { 60, 12 });
        REQUIRE(plan.marginXPx == 60);
        REQUIRE(plan.marginYPx == 12);
        const Ink ink = inkOf(draw("HH", plan));
        CHECK(ink.left >= 60);
        CHECK(ink.left <= 60 + kAdv / 2);
        CHECK(ink.top >= 12);
        CHECK(ink.top <= 12 + kAdv);
    }

    TEST_CASE("right/bottom text ends at the x margin across and the y margin up") {
        const auto m    = WPTextRenderer::MeasureTextBox(robotoMono(), kPt, kUpp, "HH", {});
        const auto plan = PlanTextCanvas(m.width, m.height, m.rowPitch, kPt * kUpp, {}, { 60, 12 });
        const Ink  ink  = inkOf(draw("HH", plan, "right", "bottom"));
        CHECK(ink.right <= plan.texW - 1 - 60);
        CHECK(ink.right >= plan.texW - 60 - kAdv);
        CHECK(ink.bottom <= plan.texH - 1 - 12);
        CHECK(ink.bottom >= plan.texH - 12 - kAdv * 2);
    }
}

TEST_SUITE("WPTextRenderer::MeasureTextBox" *
           doctest::skip(! wallpaper::test::font_fixtures_present())) {
    TEST_CASE("measures the layout box in layer units") {
        // 10 characters at 18 units, one row of the face's pitch at 30 units/em.
        auto m = WPTextRenderer::MeasureTextBox(robotoMono(), kPt, kUpp, "HHHHHHHHHH", {});
        CHECK(m.width == 10 * kAdv);
        CHECK(m.rowPitch > 30);
        CHECK(m.height == m.rowPitch);
    }

    TEST_CASE("agrees with the editor's saved size at 6pt on the 300 dpi scale") {
        auto m = WPTextRenderer::MeasureTextBox(robotoMono(), 6.0f, 300.0 / 72.0, "Song Title", {});
        CHECK(m.width == 150);
        CHECK(m.height == 33);
    }

    TEST_CASE("wraps at maxwidth like the raster does") {
        TextLimits limits;
        limits.limitWidth = true;
        limits.maxWidth   = 5.0f * kAdv;
        auto m = WPTextRenderer::MeasureTextBox(robotoMono(), kPt, kUpp, "aaaa bbbb cccc", limits);
        CHECK(m.height == 3 * m.rowPitch);
        CHECK(m.width <= 5 * kAdv);
    }
}

#include "TextLayerRaster.hpp"

TEST_SUITE("RasterizeTextLayer" * doctest::skip(! wallpaper::test::font_fixtures_present())) {
    TextLayerInfo boxLayer() {
        TextLayerInfo tl;
        tl.id            = 7;
        tl.fontData      = robotoMono();
        tl.pointsize     = kPt;
        tl.unitsPerPoint = kUpp;
        tl.halign        = "left";
        tl.valign        = "top";
        tl.canvas        = planFor("Hello", {});
        tl.texWidth      = tl.canvas.texW;
        tl.texHeight     = tl.canvas.texH;
        return tl;
    }

    TEST_CASE("a box layer draws into its planned canvas") {
        auto tl  = boxLayer();
        auto img = RasterizeTextLayer(tl, "Hi");
        REQUIRE(img != nullptr);
        CHECK(img->header.width == tl.canvas.texW);
        CHECK(img->header.height == tl.canvas.texH);
        CHECK(inkOf(img).any());
    }

    // The re-upload path needs the extent to stay put however the text grows.
    TEST_CASE("the extent does not change as the text does") {
        auto tl = boxLayer();
        for (const char* t : { "", "a", "Hello world", "a much longer line of text indeed" }) {
            auto img = RasterizeTextLayer(tl, t);
            REQUIRE(img != nullptr);
            CHECK(img->header.width == tl.canvas.texW);
            CHECK(img->header.height == tl.canvas.texH);
        }
    }

    TEST_CASE("an overflow is noted once per layer") {
        TextLayerInfo tl;
        TextBoxFit    fit;
        fit.overflow = true;
        CHECK(NoteTextOverflow(tl, fit));
        CHECK_FALSE(NoteTextOverflow(tl, fit));
    }

    TEST_CASE("text that fits is never noted") {
        TextLayerInfo tl;
        TextBoxFit    fit;
        CHECK_FALSE(NoteTextOverflow(tl, fit));
        CHECK_FALSE(tl.overflowLogged);
    }

    TEST_CASE("rastering overflowing text marks the layer") {
        auto tl = boxLayer();
        RasterizeTextLayer(tl, std::string(80, 'H'));
        CHECK(tl.overflowLogged);
    }
}

// The effect / bound-pointsize path draws into a canvas that was not planned
// from maxwidth, so a large maxwidth must not push rows past the texture.
TEST_SUITE("WPTextRenderer::RenderText on a narrow canvas" *
           doctest::skip(! wallpaper::test::font_fixtures_present())) {
    TEST_CASE("a maxwidth wider than the canvas wraps inside the padding") {
        constexpr int kW = 300, kH = 400, kPad = 20;
        TextLimits    limits;
        limits.limitWidth = true;
        limits.maxWidth   = 2000.0f;
        auto img          = WPTextRenderer::RenderText(robotoMono(),
                                                       kPt,
                                                       "HHHH HHHH HHHH HHHH HHHH HHHH",
                                                       kW,
                                                       kH,
                                                       "left",
                                                       "top",
                                                       kPad,
                                                       limits);
        REQUIRE(img);
        const Ink ink = inkOf(img);
        REQUIRE(ink.any());
        CHECK(ink.bands > 1);
        CHECK(ink.right < kW - kPad);
    }

    TEST_CASE("the ellipsis of a one-row cap stays inside the padding") {
        constexpr int kW = 300, kH = 100, kPad = 20;
        TextLimits    limits;
        limits.limitWidth  = true;
        limits.maxWidth    = 2000.0f;
        limits.maxRows     = 1;
        limits.useEllipsis = true;
        auto img           = WPTextRenderer::RenderText(
            robotoMono(), kPt, std::string(60, 'H'), kW, kH, "left", "top", kPad, limits);
        REQUIRE(img);
        const Ink ink = inkOf(img);
        REQUIRE(ink.any());
        CHECK(ink.right < kW - kPad);
        CHECK(ink.right > kW - kPad - 3 * kAdv * 2); // the dots reach the edge area
    }
}

// Spaces a face lacks (a script puts U+200A between digits) are gaps, not
// .notdef boxes, and the raster pen moves by what the measure counted.
TEST_SUITE("WPTextRenderer::RenderTextBox advance-only spaces" *
           doctest::skip(! wallpaper::test::font_fixtures_present())) {
    TEST_CASE("a hair space is a gap in measure and raster alike") {
        const std::string jura   = fixtureFont("Jura-Medium.ttf");
        const double      upp    = 300.0 / 72.0;
        const std::string spaced = "1\xE2\x80\x8A"
                                   "3";
        const auto        plain  = WPTextRenderer::MeasureTextBox(jura, 30.0f, upp, "13", {});
        const auto        wide   = WPTextRenderer::MeasureTextBox(jura, 30.0f, upp, spaced, {});
        CHECK(wide.width == plain.width + 12);

        const auto plan = PlanTextCanvas(wide.width, wide.height, wide.rowPitch, 30.0 * upp, {});
        WPTextRenderer::TEST_resetMissingGlyphLogCounter();
        auto a =
            WPTextRenderer::RenderTextBox(jura, 30.0f, upp, "13", plan, "left", "top", {}, nullptr);
        auto b = WPTextRenderer::RenderTextBox(
            jura, 30.0f, upp, spaced, plan, "left", "top", {}, nullptr);
        REQUIRE(a != nullptr);
        REQUIRE(b != nullptr);
        // The 3 lands exactly one hair space further right, and no box was drawn.
        CHECK(inkOf(b).right - inkOf(a).right == 12);
        CHECK(WPTextRenderer::TEST_getMissingGlyphLogCount() == 0);
    }
}

// Full-width punctuation (U+FF00..FFEF) reaches the CJK fallback like any
// other Han-script codepoint, so measure and raster use the fallback's glyph.
TEST_SUITE("WPTextRenderer CJK fallback for full-width forms" *
           doctest::skip(! wallpaper::test::font_fixtures_present())) {
    static std::string hostCjk() { return wallpaper::ResolveCJKHanFallback(); }

    TEST_CASE("a full-width comma measures as the fallback's one-em glyph") {
        if (hostCjk().empty()) {
            MESSAGE("no CJK font on this host; skipping");
            return;
        }
        ::unsetenv("WEKDE_TEXT_CJK_FALLBACK");
        WPTextRenderer::Shutdown();
        WPTextRenderer::Init();
        WPTextRenderer::TEST_setCJKFallbackResolver(&hostCjk);

        const std::string jura  = fixtureFont("Jura-Medium.ttf");
        const double      upp   = 300.0 / 72.0;
        const std::string comma = "\xEF\xBC\x8C"; // U+FF0C
        const auto        m     = WPTextRenderer::MeasureTextBox(jura, 32.0f, upp, comma, {});
        CHECK(m.width == static_cast<int>(32.0 * upp)); // one em, floored

        const auto plan = PlanTextCanvas(m.width, m.height, m.rowPitch, 32.0 * upp, {});
        WPTextRenderer::TEST_resetMissingGlyphLogCounter();
        auto img = WPTextRenderer::RenderTextBox(
            jura, 32.0f, upp, comma, plan, "left", "top", {}, nullptr);
        REQUIRE(img != nullptr);
        CHECK(inkOf(img).any());
        CHECK(WPTextRenderer::TEST_getMissingGlyphLogCount() == 0);
        CHECK(WPTextRenderer::TEST_getFallbackGlyphLogCount() >= 1);

        WPTextRenderer::TEST_setCJKFallbackResolver(nullptr);
        WPTextRenderer::Shutdown();
        WPTextRenderer::Init();
    }
    // The primary face has no Han glyphs, so the width must be the fallback
    // face's unhinted advance at the fractional em, like a primary glyph, not
    // the hinted integer advance at the rounded pixel size.
    TEST_CASE("a fallback Han glyph measures at its unhinted advance") {
        const std::string cjkPath = hostCjk();
        if (cjkPath.empty()) {
            MESSAGE("no CJK font on this host; skipping");
            return;
        }
        ::unsetenv("WEKDE_TEXT_CJK_FALLBACK");
        WPTextRenderer::Shutdown();
        WPTextRenderer::Init();
        WPTextRenderer::TEST_setCJKFallbackResolver(&hostCjk);

        // Releases FreeType and the resolver even when a REQUIRE bails out.
        struct Cleanup {
            FT_Library lib  = nullptr;
            FT_Face    face = nullptr;
            ~Cleanup() {
                if (face) FT_Done_Face(face);
                if (lib) FT_Done_FreeType(lib);
                WPTextRenderer::TEST_setCJKFallbackResolver(nullptr);
                WPTextRenderer::Shutdown();
                WPTextRenderer::Init();
            }
        } c;
        REQUIRE(FT_Init_FreeType(&c.lib) == 0);
        REQUIRE(FT_New_Face(c.lib, cjkPath.c_str(), 0, &c.face) == 0);

        const std::string jura = fixtureFont("Jura-Medium.ttf");
        const double      upp  = 300.0 / 72.0;
        const uint32_t    cp   = 0x4E2D;
        const std::string han  = "\xE4\xB8\xAD";
        const FT_UInt     gi   = FT_Get_Char_Index(c.face, cp);
        REQUIRE(gi != 0);
        REQUIRE(FT_Load_Glyph(c.face, gi, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP) == 0);
        const double units = static_cast<double>(c.face->glyph->metrics.horiAdvance);
        const double upem  = static_cast<double>(c.face->units_per_EM);

        // The unhinted width at this point size, and the hinted integer
        // advance the old measure used, so the loop proves it reaches sizes
        // where the two differ.
        auto unhinted = [&](float pt) {
            return static_cast<int>(std::floor(units * pt * upp / upem + 1e-6));
        };
        auto hinted = [&](float pt) {
            return static_cast<int>(std::lround(pt * upp));
        };

        int differing = 0;
        for (float pt = 20.0f; pt < 40.0f; pt += 0.37f) {
            const int expected = unhinted(pt);
            if (hinted(pt) != expected) ++differing;
            const auto m = WPTextRenderer::MeasureTextBox(jura, pt, upp, han, {});
            CHECK_MESSAGE(m.width == expected, "pointsize ", pt);
        }
        CHECK(differing > 0);

        // RenderTextBox measures through the same row measure, with the
        // layout scaled by a render ratio below one once the canvas cap bites.
        const float pt   = 30.0f;
        const auto  plan = PlanTextCanvas(20000, 40, 40, pt * upp, {});
        REQUIRE(plan.pxPerUnit < 1.0f);
        TextBoxFit fit;
        auto img = WPTextRenderer::RenderTextBox(jura, pt, upp, han, plan, "left", "top", {}, &fit);
        REQUIRE(img != nullptr);
        CHECK(fit.neededW == unhinted(pt));
    }
}
