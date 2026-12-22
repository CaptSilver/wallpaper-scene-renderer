#include <doctest.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>

#include "TextBoxLayout.hpp"
#include "TextBoxLayoutTestHelpers.hpp"
#include "test_data_root.hpp"

using namespace wallpaper;

namespace
{
// One FreeType library and one parsed face per font file for the whole run.
// The fonts live in the parent repo's tests/fixtures/fonts, so the tests never
// depend on a Steam install.
struct Fonts {
    FT_Library                         lib { nullptr };
    std::map<std::string, std::string> bytes;
    std::map<std::string, FT_Face>     faces;

    Fonts() { FT_Init_FreeType(&lib); }
    ~Fonts() {
        for (auto& [_, f] : faces) FT_Done_Face(f);
        FT_Done_FreeType(lib);
    }

    FT_Face get(const std::string& file) {
        if (auto it = faces.find(file); it != faces.end()) return it->second;
        std::ifstream in(test::test_data_root() / "fonts" / file, std::ios::binary);
        REQUIRE_MESSAGE(in.good(), "missing font fixture " << file);
        auto& b = bytes[file];
        b.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        FT_Face face = nullptr;
        REQUIRE(FT_New_Memory_Face(lib,
                                   reinterpret_cast<const FT_Byte*>(b.data()),
                                   static_cast<FT_Long>(b.size()),
                                   0,
                                   &face) == 0);
        faces[file] = face;
        return face;
    }
};

Fonts& fonts() {
    static Fonts f;
    return f;
}

struct CorpusRow {
    const char* font;
    float       pointsize;
    const char* text;
    int         width;  // size.x from scene.json
    int         height; // size.y from scene.json
    const char* layer;  // wallpaper id / layer id
};
} // namespace

TEST_SUITE("TextBoxLayout" * doctest::skip(! wallpaper::test::font_fixtures_present())) {
    TEST_CASE("RobotoMono 6pt placeholders measure what the editor saved") {
        FT_Face face = fonts().get("RobotoMono-Regular.ttf");
        // 3085606089 layers 126 and 120 (Stray Feline): size 150x33 and 165x33.
        auto title = LayoutTextBox(face, "Song Title", 6.0f, TextLimits {});
        CHECK(title.contentWidth == 150);
        CHECK(title.contentHeight == 33);
        CHECK(title.rows.size() == 1);

        auto artist = LayoutTextBox(face, "Artist Name", 6.0f, TextLimits {});
        CHECK(artist.contentWidth == 165);
        CHECK(artist.contentHeight == 33);
    }

    TEST_CASE("a long title wraps at maxwidth with no padding taken off") {
        FT_Face face = fonts().get("RobotoMono-Regular.ttf");
        // 59 characters at 15 units each: 600 fits exactly 40 of them.
        const std::string title = "Instant Crush (feat. Julian Casablancas) and some more text";
        REQUIRE(title.size() == 59);
        TextLimits limits;
        limits.limitWidth = true;
        limits.maxWidth   = 600.0f;
        auto l            = LayoutTextBox(face, title, 6.0f, limits);
        REQUIRE(l.rows.size() == 2);
        CHECK(l.rows[0].size() <= 40);
        CHECK(l.rows[1].size() <= 40);
        CHECK(l.contentWidth <= 600);
        CHECK(l.contentHeight == 2 * 33);
    }

    TEST_CASE("maxwidth is ignored without limitwidth") {
        FT_Face           face = fonts().get("RobotoMono-Regular.ttf");
        const std::string title(59, 'x');
        TextLimits        limits;
        limits.maxWidth = 600.0f;
        auto l          = LayoutTextBox(face, title, 6.0f, limits);
        CHECK(l.rows.size() == 1);
        CHECK(l.contentWidth == 59 * 15);
    }

    TEST_CASE("newlines break rows and the box is as wide as the widest") {
        FT_Face face = fonts().get("RobotoMono-Regular.ttf");
        auto    l    = LayoutTextBox(face, "ab\nabcd\nabc", 6.0f, TextLimits {});
        REQUIRE(l.rows.size() == 3);
        CHECK(l.contentWidth == 4 * 15);
        CHECK(l.contentHeight == 3 * 33);
    }

    TEST_CASE("a row cap with an ellipsis keeps the cut row inside maxwidth") {
        FT_Face    face = fonts().get("RobotoMono-Regular.ttf");
        TextLimits limits;
        limits.limitWidth  = true;
        limits.maxWidth    = 300.0f; // 20 characters
        limits.maxRows     = 1;
        limits.useEllipsis = true;
        auto l = LayoutTextBox(face, "this text is far too long for one row", 6.0f, limits);
        REQUIRE(l.rows.size() == 1);
        // 17 characters fit beside the 3-character ellipsis; the trailing
        // space of "this text is far " is trimmed before the dots.
        CHECK(l.rows[0] == "this text is far...");
        CHECK(l.contentWidth <= 300);
    }

    // Static or placeholder-text layers without effects or opaque background,
    // one line, in fonts whose licence lets the file sit in tests/fixtures.
    // size in scene.json is the editor's measurement of text.value, so for
    // script-driven layers it is the measurement of the placeholder stored in
    // the scene.  Wallpaper id / layer id are in the row comments.
    TEST_CASE("corpus single-line layers reproduce their saved size") {
        static const CorpusRow rows[] = {
            { "RobotoMono-Regular.ttf", 6.0f, "Song Title", 150, 33, "3085606089/126" },
            { "RobotoMono-Regular.ttf", 6.0f, "Artist Name", 165, 33, "3085606089/120" },
            { "RobotoMono-Regular.ttf", 32.0f, "12:34", 400, 176, "2936201238/142" },
            { "RobotoMono-Regular.ttf", 30.0f, "12:34", 375, 165, "2994703992/69" },
            { "RobotoMono-Regular.ttf", 28.0f, "Text Layer", 700, 154, "3557068717/260" },
            { "8bitOperatorPlus8-Regular.ttf", 50.0f, "clock", 594, 240, "1315534440/692" },
            { "8bitOperatorPlus8-Regular.ttf", 26.0f, "12:55", 270, 125, "2807668330/2259" },
            { "8bitOperatorPlus8-Regular.ttf", 55.0f, "12:34", 575, 264, "3030867951/91" },
            { "Jura-Medium.ttf", 30.0f, "0\xC2\xB0", 114, 148, "3662790108/1023" },
            { "Jura-Medium.ttf", 30.0f, "0\xC2\xB0", 114, 148, "3662790108/1027" },
            { "Jura-Medium.ttf", 9.0f, "Oct 10", 107, 44, "3662790108/1794" },
            { "SairaCondensed-Thin.ttf", 32.0f, "04:47", 262, 210, "3662790108/1792" },
            { "chathura-regular.ttf", 32.0f, "0", 41, 216, "3662790108/1218" },
            { "chathura-regular.ttf", 32.0f, "04:47", 166, 216, "3662790108/1800" },
            { "chathura-regular.ttf", 32.0f, "Oct 10 / Fri", 331, 216, "3662790108/1802" },
        };
        for (const auto& r : rows) {
            CAPTURE(r.layer);
            CAPTURE(r.text);
            auto l = LayoutTextBox(fonts().get(r.font), r.text, r.pointsize, TextLimits {});
            CHECK(std::abs(l.contentWidth - r.width) <= 2);
            CHECK(std::abs(l.contentHeight - r.height) <= 2);
        }
    }

    // The row pitch is FreeType's line height for a face sized at the exact
    // (fractional) em, not at the em rounded down: the two differ by a unit or
    // more on some fonts, and the saved heights follow the fractional one.
    TEST_CASE("row pitch matches a face sized at the fractional em") {
        for (const char* file : { "RobotoMono-Regular.ttf",
                                  "Jura-Medium.ttf",
                                  "SairaCondensed-Thin.ttf",
                                  "chathura-regular.ttf",
                                  "8bitOperatorPlus8-Regular.ttf" }) {
            FT_Face face = fonts().get(file);
            for (float pt : { 5.5f, 7.0f, 9.0f, 11.25f, 13.75f, 17.0f, 22.875f, 31.5f, 47.125f }) {
                CAPTURE(file);
                CAPTURE(pt);
                REQUIRE(FT_Set_Char_Size(face, 0, static_cast<FT_F26Dot6>(pt * 64.0f), 300, 300) ==
                        0);
                const int expected = static_cast<int>(face->size->metrics.height >> 6);
                CHECK(TextRowPitch(face, pt) == expected);
            }
        }
    }

    // Layout is parameterised by how many layer units one point is, so a
    // caller can lay out at the raster scale it actually draws at.
    TEST_CASE("the units per point scales every advance and the row pitch") {
        FT_Face face = fonts().get("RobotoMono-Regular.ttf");
        // RobotoMono advances 0.6 em.  At 3 units per point, 10pt is 30 units
        // per em, so 18 per glyph.
        auto l = LayoutTextBox(face, "abcd", 10.0f, TextLimits {}, 3.0);
        CHECK(l.contentWidth == 4 * 18);
        CHECK(l.rowPitch == TextRowPitch(face, 30.0));
    }

    TEST_CASE("the default units per point is the 300 dpi scale") {
        FT_Face face = fonts().get("RobotoMono-Regular.ttf");
        auto    a    = LayoutTextBox(face, "Song Title", 6.0f, TextLimits {});
        auto    b    = LayoutTextBox(face, "Song Title", 6.0f, TextLimits {}, 300.0 / 72.0);
        CHECK(a.contentWidth == b.contentWidth);
        CHECK(a.rowPitch == b.rowPitch);
    }
}

// The wrapping and row rules, independent of any font.
namespace
{
int tenPerCodepoint(const std::string& s) {
    int         n = 0;
    const char* p = s.data();
    const char* e = p + s.size();
    while (p < e) {
        WPTextRenderer::DecodeUtf8(p, e);
        ++n;
    }
    return n * 10;
}
} // namespace

TEST_SUITE("TextBoxLayout rules") {
    TEST_CASE("wraps at maxwidth only with limitwidth") {
        TextLimits limited;
        limited.limitWidth = true;
        limited.maxWidth   = 50.0f;
        auto a             = LayoutTextBoxWith("aaa bbb ccc", limited, 7, tenPerCodepoint);
        CHECK(a.rows == std::vector<std::string> { "aaa", "bbb", "ccc" });

        TextLimits unlimited;
        unlimited.maxWidth = 50.0f;
        auto b             = LayoutTextBoxWith("aaa bbb ccc", unlimited, 7, tenPerCodepoint);
        CHECK(b.rows == std::vector<std::string> { "aaa bbb ccc" });
    }

    TEST_CASE("the box is the widest row by rows times the pitch") {
        auto l = LayoutTextBoxWith("ab\nabcd\nabc", TextLimits {}, 7, tenPerCodepoint);
        CHECK(l.contentWidth == 40);
        CHECK(l.rowPitch == 7);
        CHECK(l.contentHeight == 21);
    }

    TEST_CASE("a row cap with an ellipsis ends the last row in dots inside maxwidth") {
        TextLimits limits;
        limits.limitWidth  = true;
        limits.maxWidth    = 100.0f;
        limits.maxRows     = 1;
        limits.useEllipsis = true;
        auto l = LayoutTextBoxWith("abcdefghijklmnopqrstuvwxyz", limits, 7, tenPerCodepoint);
        REQUIRE(l.rows.size() == 1);
        CHECK(l.rows[0] == "abcdefg...");
        CHECK(l.contentWidth <= 100);
    }

    TEST_CASE("empty text is one empty row of full height") {
        auto l = LayoutTextBoxWith("", TextLimits {}, 7, tenPerCodepoint);
        CHECK(l.rows.size() == 1);
        CHECK(l.contentWidth == 0);
        CHECK(l.contentHeight == 7);
    }
}

TEST_SUITE("TextBoxLayout advance-only spaces" *
           doctest::skip(! wallpaper::test::font_fixtures_present())) {
    // Jura has none of the Unicode spaces; at 30pt the em is 125 units.
    TEST_CASE("a hair space the face lacks takes a tenth of an em, not a .notdef box") {
        FT_Face jura = fonts().get("Jura-Medium.ttf");
        REQUIRE(FT_Get_Char_Index(jura, 0x200A) == 0);
        CHECK(TextGlyphAdvance(jura, 0x200A, 125.0) == 12);
    }

    TEST_CASE("the other missing Unicode spaces take their nominal width") {
        FT_Face jura = fonts().get("Jura-Medium.ttf");
        CHECK(TextGlyphAdvance(jura, 0x2000, 120.0) == 60);
        CHECK(TextGlyphAdvance(jura, 0x2003, 120.0) == 120);
        CHECK(TextGlyphAdvance(jura, 0x2004, 120.0) == 40);
        CHECK(TextGlyphAdvance(jura, 0x2009, 120.0) == 24);
        CHECK(TextGlyphAdvance(jura, 0x202F, 120.0) == 24);
        CHECK(TextGlyphAdvance(jura, 0x205F, 180.0) == 40);
    }

    TEST_CASE("zero-width codepoints the face lacks take no width") {
        FT_Face jura = fonts().get("Jura-Medium.ttf");
        for (uint32_t cp : { 0x200Bu, 0x200Cu, 0x200Du, 0x2060u, 0xFEFFu }) {
            REQUIRE(FT_Get_Char_Index(jura, cp) == 0);
            CHECK(TextGlyphAdvance(jura, cp, 125.0) == 0);
        }
    }

    TEST_CASE("a font that has the space uses its own advance") {
        FT_Face roboto = fonts().get("RobotoMono-Regular.ttf");
        REQUIRE(FT_Get_Char_Index(roboto, 0x2003) != 0);
        // RobotoMono is 0.6 em wide throughout: 75 units at a 125 unit em.
        CHECK(TextGlyphAdvance(roboto, 0x2003, 125.0) == 75);
    }

    TEST_CASE("AdvanceOnlyEm leaves ordinary codepoints alone") {
        double em = -1.0;
        CHECK_FALSE(AdvanceOnlyEm('a', em));
        CHECK_FALSE(AdvanceOnlyEm(0x4E2D, em));
        CHECK_FALSE(AdvanceOnlyEm(0x2010, em));
        CHECK(AdvanceOnlyEm(0x200A, em));
        CHECK(em == doctest::Approx(0.1));
    }

    TEST_CASE("hair spaces between digits widen the row by their advances") {
        FT_Face   jura  = fonts().get("Jura-Medium.ttf");
        const i32 plain = TextRowWidth(jura, "13", 125.0);
        CHECK(TextRowWidth(jura,
                           "1\xE2\x80\x8A"
                           "3",
                           125.0) == plain + 12);
        CHECK(TextRowWidth(jura,
                           "1\xE2\x80\x8B"
                           "3",
                           125.0) == plain);
    }
}
