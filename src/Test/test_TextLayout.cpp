#include <doctest.h>

#include <string>
#include <vector>

#include "TextLayout.hpp"
#include "WPTextRenderer.hpp"

using namespace wallpaper;

namespace
{
// 10 px per codepoint, so widths are readable in the assertions and the tests
// need no font on the host.
int fakeMeasure(const std::string& s) {
    int         n = 0;
    const char* p = s.data();
    const char* e = p + s.size();
    while (p < e) {
        WPTextRenderer::DecodeUtf8(p, e);
        ++n;
    }
    return n * 10;
}

std::vector<std::string> layout(const std::string& text, i32 wrapW, i32 maxRows = 0,
                                bool ellipsis = false) {
    return LayoutTextLines(text, wrapW, maxRows, ellipsis, fakeMeasure);
}

using Rows = std::vector<std::string>;
} // namespace

TEST_SUITE("Text limits") {
    TEST_CASE("a row cap without limitrows is ignored") {
        // Scenes write maxrows 1 on every text layer, limit on or not.
        auto l = MakeTextLimits(true, 1122.9f, false, 1, false);
        CHECK(l.maxRows == 0);
    }

    TEST_CASE("a row cap applies when limitrows is set") {
        auto l = MakeTextLimits(false, 0.0f, true, 1, true);
        CHECK(l.maxRows == 1);
        CHECK(l.useEllipsis);
    }

    TEST_CASE("an ellipsis without a row cap is dropped") {
        auto l = MakeTextLimits(true, 100.0f, false, 1, true);
        CHECK_FALSE(l.useEllipsis);
    }

    TEST_CASE("no width limit means no wrap width") {
        auto l = MakeTextLimits(false, 300.0f, false, 0, false);
        CHECK(TextWrapWidth(l) == 0);
    }

    TEST_CASE("the wrap width is maxwidth in layer units") {
        auto l = MakeTextLimits(true, 300.0f, false, 0, false);
        CHECK(TextWrapWidth(l) == 300);
    }

    // Nothing is subtracted for a canvas or an effect margin: maxwidth is the
    // width of the text.
    TEST_CASE("the wrap width is not clamped to any canvas") {
        auto l = MakeTextLimits(true, 1124.0f, false, 0, false);
        CHECK(TextWrapWidth(l) == 1124);
    }

    // The effect / bound-pointsize path draws into a canvas not planned from
    // maxwidth, so it must not wrap wider than the drawable area.
    TEST_CASE("a canvas wrap width is capped to the drawable canvas") {
        auto l = MakeTextLimits(true, 1500.0f, false, 0, false);
        CHECK(TextCanvasWrapWidth(l, 1244, 32) == 1180);
        auto l2 = MakeTextLimits(true, 1135.1f, true, 2, true);
        CHECK(TextCanvasWrapWidth(l2, 1000, 32) == 936);
    }

    TEST_CASE("a canvas wrap width keeps maxwidth when the canvas is wider") {
        auto l = MakeTextLimits(true, 1124.0f, false, 0, false);
        CHECK(TextCanvasWrapWidth(l, 1244, 32) == 1124);
    }

    TEST_CASE("a canvas wrap width is 0 without a width limit and at least 1 otherwise") {
        CHECK(TextCanvasWrapWidth(MakeTextLimits(false, 300.0f, false, 0, false), 1000, 0) == 0);
        CHECK(TextCanvasWrapWidth(MakeTextLimits(true, 500.0f, false, 0, false), 20, 32) == 1);
    }

    TEST_CASE("a width limit without maxwidth does not wrap") {
        auto l = MakeTextLimits(true, 0.0f, false, 0, false);
        CHECK(TextWrapWidth(l) == 0);
    }

    TEST_CASE("the wrap width is at least one unit") {
        auto l = MakeTextLimits(true, 0.5f, false, 0, false);
        CHECK(TextWrapWidth(l) == 1);
    }

    // An 842x142 layer with maxwidth 1135.1: rows break at 1135 units.
    TEST_CASE("a fractional maxwidth is floored") {
        auto l = MakeTextLimits(true, 1135.1f, true, 2, true);
        CHECK(TextWrapWidth(l) == 1135);
    }
}

TEST_SUITE("Text line layout") {
    TEST_CASE("text without a wrap width stays on one line") {
        CHECK(layout("aaa bbb ccc", 0) == Rows { "aaa bbb ccc" });
    }

    TEST_CASE("a long line breaks at spaces to fit the width") {
        CHECK(layout("aaa bbb ccc", 70) == Rows { "aaa bbb", "ccc" });
    }

    TEST_CASE("a row exactly as wide as the limit is kept whole") {
        CHECK(layout("aaaaaaa", 70) == Rows { "aaaaaaa" });
        CHECK(layout("aaa bbb", 70) == Rows { "aaa bbb" });
    }

    TEST_CASE("authored newlines are kept as hard breaks") {
        CHECK(layout("aaa\nbbb ccc ddd", 70) == Rows { "aaa", "bbb ccc", "ddd" });
        CHECK(layout("a\n\nb", 70) == Rows { "a", "", "b" });
    }

    TEST_CASE("a word wider than the line breaks between codepoints") {
        CHECK(layout("abcdefghij", 40) == Rows { "abcd", "efgh", "ij" });
    }

    TEST_CASE("a long word after a short one starts on its own row") {
        CHECK(layout("ab cdefghij", 40) == Rows { "ab", "cdef", "ghij" });
    }

    TEST_CASE("a multi-byte word never splits inside a codepoint") {
        const std::string han =
            "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD";
        auto rows = layout(han, 20);
        REQUIRE(rows.size() == 3);
        for (const auto& r : rows) CHECK(r.size() == 6);
    }

    TEST_CASE("a width narrower than one glyph still makes progress") {
        CHECK(layout("abc", 5) == Rows { "a", "b", "c" });
    }

    TEST_CASE("rows past the cap are dropped") {
        auto rows = layout("aaa bbb ccc ddd", 70, 1, false);
        REQUIRE(rows.size() == 1);
        CHECK(rows[0] == "aaa bbb");
        CHECK(fakeMeasure(rows[0]) <= 70);
    }

    TEST_CASE("a cut last row ends in an ellipsis that fits") {
        auto rows = layout("Instant Crush (feat. X)", 190, 1, true);
        REQUIRE(rows.size() == 1);
        CHECK(rows[0] == "Instant Crush (f...");
        CHECK(fakeMeasure(rows[0]) <= 190);
    }

    TEST_CASE("text that fits gets no ellipsis") {
        CHECK(layout("short", 190, 1, true) == Rows { "short" });
    }

    TEST_CASE("no trailing space before the ellipsis") {
        // Width 90 holds 6 codepoints plus the ellipsis; the 6th is a space.
        auto rows = layout("abcde fghij", 90, 1, true);
        REQUIRE(rows.size() == 1);
        CHECK(rows[0] == "abcde...");
    }

    TEST_CASE("a cap with several rows keeps the earlier rows whole") {
        auto rows = layout("aaa bbb ccc ddd eee", 70, 2, true);
        REQUIRE(rows.size() == 2);
        CHECK(rows[0] == "aaa bbb");
        CHECK(rows[1] == "ccc...");
        CHECK(fakeMeasure(rows[1]) <= 70);
    }

    TEST_CASE("rows dropped after a hard break still earn an ellipsis") {
        auto rows = layout("one\ntwo", 100, 1, true);
        REQUIRE(rows.size() == 1);
        CHECK(rows[0] == "one...");
    }

    TEST_CASE("a row cap without a wrap width drops later rows") {
        CHECK(layout("one\ntwo\nthree", 0, 2, false) == Rows { "one", "two" });
    }

    TEST_CASE("an ellipsis that cannot fit still leaves one glyph") {
        auto rows = layout("abcdef", 20, 1, true);
        REQUIRE(rows.size() == 1);
        CHECK(rows[0] == "a...");
    }
}
