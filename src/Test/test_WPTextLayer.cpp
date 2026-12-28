#include <doctest.h>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>
#include <regex>

#include "Fs/VFS.h"
#include "Scene/TextCanvasPlan.h"
#include "wpscene/WPTextObject.h"
#include "wpscene/WPAnimationJson.h"

// ===========================================================================
// NBSP normalization — mirrors stripESModuleSyntax's first step
// ===========================================================================

namespace
{

// Pure C++ version of the NBSP→space normalization used in SceneBackend.cpp
std::string normalizeNBSP(const std::string& src) {
    std::string result;
    result.reserve(src.size());
    for (size_t i = 0; i < src.size(); i++) {
        // UTF-8 for U+00A0 (NBSP) is 0xC2 0xA0
        if (i + 1 < src.size() && static_cast<unsigned char>(src[i]) == 0xC2 &&
            static_cast<unsigned char>(src[i + 1]) == 0xA0) {
            result += ' ';
            i++; // skip second byte
        } else {
            result += src[i];
        }
    }
    return result;
}

// Pure C++ version of the export stripping logic (post-NBSP normalization)
std::string stripExports(const std::string& src) {
    std::string result = src;
    // export function → function
    result = std::regex_replace(result, std::regex(R"(\bexport\s+function\b)"), "function");
    // export var → var
    result = std::regex_replace(result, std::regex(R"(\bexport\s+var\b)"), "var");
    // export let → let
    result = std::regex_replace(result, std::regex(R"(\bexport\s+let\b)"), "let");
    // export const → const
    result = std::regex_replace(result, std::regex(R"(\bexport\s+const\b)"), "const");
    // export class → class
    result = std::regex_replace(result, std::regex(R"(\bexport\s+class\b)"), "class");
    // export default (followed by content)
    result = std::regex_replace(result, std::regex(R"(\bexport\s+default\s+)"), "");
    return result;
}

} // anonymous namespace

// ===========================================================================
// NBSP normalization
// ===========================================================================

TEST_SUITE("NBSP normalization") {
    TEST_CASE("converts NBSP between export and var") {
        // "export\u00A0var" in UTF-8
        std::string in  = "export\xC2\xA0var x = 1;";
        std::string out = normalizeNBSP(in);
        CHECK(out == "export var x = 1;");
    }

    TEST_CASE("converts multiple NBSP in one line") {
        // "export\u00A0function\u00A0update\u00A0(value)"
        std::string in  = "export\xC2\xA0"
                          "function\xC2\xA0"
                          "update\xC2\xA0(value)";
        std::string out = normalizeNBSP(in);
        CHECK(out == "export function update (value)");
    }

    TEST_CASE("preserves regular spaces") {
        std::string in = "export function update(value)";
        CHECK(normalizeNBSP(in) == in);
    }

    TEST_CASE("preserves other UTF-8 sequences") {
        // Chinese characters are multi-byte but not 0xC2 0xA0
        std::string in = "// \xe4\xb8\xad\xe6\x96\x87 comment";
        CHECK(normalizeNBSP(in) == in);
    }

    TEST_CASE("empty string unchanged") { CHECK(normalizeNBSP("") == ""); }

    TEST_CASE("NBSP at start and end of string") {
        std::string in = "\xC2\xA0"
                         "hello\xC2\xA0";
        CHECK(normalizeNBSP(in) == " hello ");
    }

} // TEST_SUITE

// ===========================================================================
// Export stripping (post-NBSP normalization)
// ===========================================================================

TEST_SUITE("Export stripping") {
    TEST_CASE("strips export function") {
        CHECK(stripExports("export function update(v) {}") == "function update(v) {}");
    }

    TEST_CASE("strips export var") { CHECK(stripExports("export var x = 1;") == "var x = 1;"); }

    TEST_CASE("strips export let") {
        CHECK(stripExports("export let __id = '123';") == "let __id = '123';");
    }

    TEST_CASE("strips export const") {
        CHECK(stripExports("export const PI = 3.14;") == "const PI = 3.14;");
    }

    TEST_CASE("strips export class") {
        CHECK(stripExports("export class Foo {}") == "class Foo {}");
    }

    TEST_CASE("strips export default") {
        CHECK(stripExports("export default function foo() {}") == "function foo() {}");
    }

    TEST_CASE("strips multiple exports in multiline") {
        std::string in  = "export let id = '123';\n"
                          "export var props = {};\n"
                          "export function update(v) { return v; }\n";
        std::string out = stripExports(in);
        CHECK(out.find("export") == std::string::npos);
        CHECK(out.find("let id") != std::string::npos);
        CHECK(out.find("var props") != std::string::npos);
        CHECK(out.find("function update") != std::string::npos);
    }

    TEST_CASE("preserves exports inside strings") {
        // 'export' inside a string literal — regex won't have word boundary issues
        // since it's preceded by a quote, not a word char
        std::string in = "var s = 'do not export this';";
        CHECK(stripExports(in) == in);
    }

    TEST_CASE("NBSP + export stripping combined") {
        std::string in         = "export\xC2\xA0"
                                 "function\xC2\xA0"
                                 "update\xC2\xA0(v) {}";
        std::string normalized = normalizeNBSP(in);
        std::string stripped   = stripExports(normalized);
        CHECK(stripped == "function update (v) {}");
    }

    TEST_CASE("no exports leaves source unchanged") {
        std::string in = "function foo() { return 42; }";
        CHECK(stripExports(in) == in);
    }

} // TEST_SUITE

// ===========================================================================
// Text layer: pointsize user property binding detection
// ===========================================================================

TEST_SUITE("Text pointsize user property binding") {
    TEST_CASE("detects simple user property binding") {
        nlohmann::json json = { { "id", 369 },
                                { "pointsize", { { "user", "newproperty8" }, { "value", 16 } } } };
        // Simulate WPTextObject::FromJson binding detection logic
        std::string pointsizeUserProp;
        if (json.contains("pointsize") && json.at("pointsize").is_object() &&
            json.at("pointsize").contains("user")) {
            const auto& userField = json.at("pointsize")["user"];
            if (userField.is_string()) pointsizeUserProp = userField.get<std::string>();
        }
        CHECK(pointsizeUserProp == "newproperty8");
    }

    TEST_CASE("scalar pointsize has no binding") {
        nlohmann::json json = { { "id", 369 }, { "pointsize", 16.0 } };
        std::string    pointsizeUserProp;
        if (json.contains("pointsize") && json.at("pointsize").is_object() &&
            json.at("pointsize").contains("user")) {
            const auto& userField = json.at("pointsize")["user"];
            if (userField.is_string()) pointsizeUserProp = userField.get<std::string>();
        }
        CHECK(pointsizeUserProp.empty());
    }

    TEST_CASE("missing pointsize has no binding") {
        nlohmann::json json = { { "id", 369 } };
        std::string    pointsizeUserProp;
        if (json.contains("pointsize") && json.at("pointsize").is_object() &&
            json.at("pointsize").contains("user")) {
            const auto& userField = json.at("pointsize")["user"];
            if (userField.is_string()) pointsizeUserProp = userField.get<std::string>();
        }
        CHECK(pointsizeUserProp.empty());
    }

    TEST_CASE("object pointsize without user field has no binding") {
        nlohmann::json json = { { "pointsize", { { "value", 32 } } } };
        std::string    pointsizeUserProp;
        if (json.contains("pointsize") && json.at("pointsize").is_object() &&
            json.at("pointsize").contains("user")) {
            const auto& userField = json.at("pointsize")["user"];
            if (userField.is_string()) pointsizeUserProp = userField.get<std::string>();
        }
        CHECK(pointsizeUserProp.empty());
    }

    TEST_CASE("non-string user field ignored") {
        nlohmann::json json = { { "pointsize", { { "user", 123 }, { "value", 16 } } } };
        std::string    pointsizeUserProp;
        if (json.contains("pointsize") && json.at("pointsize").is_object() &&
            json.at("pointsize").contains("user")) {
            const auto& userField = json.at("pointsize")["user"];
            if (userField.is_string()) pointsizeUserProp = userField.get<std::string>();
        }
        CHECK(pointsizeUserProp.empty());
    }

} // TEST_SUITE

// ===========================================================================
// Text layer: scriptProperties extraction from text sub-object
// ===========================================================================

TEST_SUITE("Text scriptProperties extraction") {
    TEST_CASE("extracts scriptproperties from text sub-object") {
        nlohmann::json scriptProps = { { "use24hFormat", { { "value", true } } },
                                       { "displayDate", { { "value", false } } } };
        nlohmann::json json        = { { "text",
                                         { { "value", "12:34:56" },
                                           { "script", "export function update(v) { return v; }" },
                                           { "scriptproperties", scriptProps } } } };
        // Simulate WPTextObject extraction logic
        std::string textScriptProperties;
        if (json.contains("text") && json.at("text").is_object()) {
            const auto& jText = json.at("text");
            if (jText.contains("scriptproperties"))
                textScriptProperties = jText.at("scriptproperties").dump();
        }
        CHECK(! textScriptProperties.empty());
        // Verify round-trip: parse back and check keys
        auto parsed = nlohmann::json::parse(textScriptProperties);
        CHECK(parsed.contains("use24hFormat"));
        CHECK(parsed.contains("displayDate"));
    }

    TEST_CASE("text as plain string has no scriptProperties") {
        nlohmann::json json = { { "text", "Hello World" } };
        std::string    textScriptProperties;
        if (json.contains("text") && json.at("text").is_object()) {
            const auto& jText = json.at("text");
            if (jText.contains("scriptproperties"))
                textScriptProperties = jText.at("scriptproperties").dump();
        }
        CHECK(textScriptProperties.empty());
    }

    TEST_CASE("text object without scriptproperties") {
        nlohmann::json json = {
            { "text", { { "value", "12:00" }, { "script", "function update(v) {}" } } }
        };
        std::string textScriptProperties;
        if (json.contains("text") && json.at("text").is_object()) {
            const auto& jText = json.at("text");
            if (jText.contains("scriptproperties"))
                textScriptProperties = jText.at("scriptproperties").dump();
        }
        CHECK(textScriptProperties.empty());
    }

    TEST_CASE("missing text field") {
        nlohmann::json json = { { "id", 100 } };
        std::string    textScriptProperties;
        if (json.contains("text") && json.at("text").is_object()) {
            const auto& jText = json.at("text");
            if (jText.contains("scriptproperties"))
                textScriptProperties = jText.at("scriptproperties").dump();
        }
        CHECK(textScriptProperties.empty());
    }

} // TEST_SUITE

// ===========================================================================
// originIsScripted — drives whether a text-effect layer inherits its parent's
// transform.  A static origin (a plain "x y z" string / array) is authored
// relative to the parent, so the effect composite must re-apply the parent
// chain (3122339805's world clock).  A scripted origin already yields absolute
// scene coords, so it must NOT (3363252053's clock layers).
// ===========================================================================
TEST_SUITE("WPTextObject.originIsScripted") {
    using namespace wallpaper;

    TEST_CASE("static string origin is not flagged as scripted") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = { { "id", 1 }, { "origin", "-160 12 0" } };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK_FALSE(obj.originIsScripted);
    }

    TEST_CASE("scripted origin object is flagged as scripted") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = {
            { "id", 2 },
            { "origin",
              { { "script",
                  "export function update(v){ v.x = 0.5 * engine.canvasSize.x; return v; }" },
                { "value", "-488 108 0" } } }
        };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK(obj.originIsScripted);
    }

    TEST_CASE("origin object WITHOUT a script is not flagged") {
        // An origin object that only carries an animation/value (no script)
        // still positions relative to the parent, so it must not be treated
        // as absolute.
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = { { "id", 3 }, { "origin", { { "value", "0 0 0" } } } };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK_FALSE(obj.originIsScripted);
    }

    TEST_CASE("missing origin field is not flagged") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = { { "id", 4 } };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK_FALSE(obj.originIsScripted);
    }
}

// ===========================================================================
// Text stub-size rule
// ===========================================================================

#include "TextCanvasSize.hpp"

TEST_SUITE("Text stub size rule") {
    // A box too narrow to hold a useful string at its own point size is a stub
    // the author expects to grow.  Game of Life (3453251764) declares an 18x18
    // box at 8pt for a tooltip whose runtime text is "Stamp".
    TEST_CASE("a box too narrow for its point size is a stub") {
        CHECK(wallpaper::IsAutosizeTextBox(18.0f, 18.0f, 8.0f));
    }

    // A real box is not a stub whatever maxwidth says: Real-Time Earth
    // (3557068717) sizes its clock 98x50 at 12pt.
    TEST_CASE("a real box is not a stub") {
        CHECK_FALSE(wallpaper::IsAutosizeTextBox(98.0f, 50.0f, 12.0f));
    }

    TEST_CASE("the two lines of one clock widget resolve the same way") {
        CHECK(wallpaper::IsAutosizeTextBox(98.0f, 50.0f, 12.0f) ==
              wallpaper::IsAutosizeTextBox(267.0f, 33.0f, 8.0f));
    }

    TEST_CASE("a placeholder box is a stub") {
        CHECK(wallpaper::IsAutosizeTextBox(2.0f, 2.0f, 14.0f));
    }

    TEST_CASE("a box at or under the placeholder threshold is a stub on either axis") {
        CHECK(wallpaper::IsAutosizeTextBox(8.0f, 400.0f, 1.0f));
        CHECK(wallpaper::IsAutosizeTextBox(400.0f, 8.0f, 1.0f));
        CHECK_FALSE(wallpaper::IsAutosizeTextBox(400.0f, 9.0f, 1.0f));
    }

    TEST_CASE("absurdly large size, pointsize, and non-finite inputs resolve deterministically") {
        const float inf = std::numeric_limits<float>::infinity();
        const float nan = std::numeric_limits<float>::quiet_NaN();

        CHECK_FALSE(wallpaper::IsAutosizeTextBox(1e10f, 1e10f, 12.0f));
        CHECK(wallpaper::IsAutosizeTextBox(100.0f, 100.0f, 1e10f));
        CHECK_FALSE(wallpaper::IsAutosizeTextBox(inf, inf, 12.0f));
        CHECK(wallpaper::IsAutosizeTextBox(100.0f, 100.0f, inf));
        CHECK(wallpaper::IsAutosizeTextBox(nan, 100.0f, 12.0f));
        CHECK(wallpaper::IsAutosizeTextBox(100.0f, nan, 12.0f));
        CHECK(wallpaper::IsAutosizeTextBox(100.0f, 100.0f, nan));
        CHECK(wallpaper::IsAutosizeTextBox(-1e10f, 100.0f, 12.0f));
    }
}

TEST_SUITE("Text width and row limits parse") {
    using namespace wallpaper;

    TEST_CASE("limitwidth, limitrows and limituseellipsis are read") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = { { "id", 1 },
                                    { "limitwidth", true },
                                    { "limitrows", true },
                                    { "limituseellipsis", true },
                                    { "maxwidth", 300.0f },
                                    { "maxrows", 2 } };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK(obj.limitwidth);
        CHECK(obj.limitrows);
        CHECK(obj.limituseellipsis);
    }

    TEST_CASE("absent keys leave every limit off") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = { { "id", 2 }, { "maxwidth", 300.0f }, { "maxrows", 1 } };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK_FALSE(obj.limitwidth);
        CHECK_FALSE(obj.limitrows);
        CHECK_FALSE(obj.limituseellipsis);
    }

    // Scenes carry padding as a bare number on some layers and as an "x y"
    // string on others.
    TEST_CASE("a vector padding string is read per axis") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = { { "id", 3 }, { "padding", "32.00000 32.00000" } };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK(obj.padding[0] == doctest::Approx(32.0f));
        CHECK(obj.padding[1] == doctest::Approx(32.0f));
    }

    TEST_CASE("a bare padding number applies to both axes") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = { { "id", 3 }, { "padding", 32 } };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK(obj.padding[0] == doctest::Approx(32.0f));
        CHECK(obj.padding[1] == doctest::Approx(32.0f));
    }

    TEST_CASE("a padding string with different axes keeps them apart") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = { { "id", 3 }, { "padding", "30.00000 8.00000" } };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK(obj.padding[0] == doctest::Approx(30.0f));
        CHECK(obj.padding[1] == doctest::Approx(8.0f));
    }

    TEST_CASE("zero padding and an absent key both read as zero") {
        wpscene::WPTextObject zero;
        wpscene::WPTextObject absent;
        fs::VFS               vfs;
        REQUIRE(zero.FromJson(nlohmann::json { { "id", 3 }, { "padding", 0 } }, vfs));
        REQUIRE(absent.FromJson(nlohmann::json { { "id", 4 } }, vfs));
        CHECK(zero.padding[0] == 0.0f);
        CHECK(zero.padding[1] == 0.0f);
        CHECK(absent.padding[0] == 0.0f);
        CHECK(absent.padding[1] == 0.0f);
    }

    TEST_CASE("a padding string with one number applies to both axes") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = { { "id", 3 }, { "padding", "12" } };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK(obj.padding[0] == doctest::Approx(12.0f));
        CHECK(obj.padding[1] == doctest::Approx(12.0f));
    }

    TEST_CASE("absurd padding, size, and pointsize are clamped on FromJson") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        nlohmann::json        j = {
            { "id", 4 }, { "padding", 1.5e9 }, { "size", "1e10 1e10" }, { "pointsize", 1e9 }
        };
        REQUIRE(obj.FromJson(j, vfs));
        CHECK(obj.padding[0] == doctest::Approx(static_cast<float>(kMaxTextGrowUnits)));
        CHECK(obj.padding[1] == doctest::Approx(static_cast<float>(kMaxTextGrowUnits)));
        CHECK(obj.size[0] >= 0.0f);
        CHECK(obj.size[0] <= 1e6f);
        CHECK(obj.size[1] >= 0.0f);
        CHECK(obj.size[1] <= 1e6f);
        CHECK(obj.pointsize >= 0.0f);
        CHECK(obj.pointsize <= static_cast<float>(kMaxTextGrowUnits));

        wpscene::WPTextObject neg;
        nlohmann::json        jNeg = {
            { "id", 5 }, { "padding", "-50 2000000000" }, { "size", "-10 -20" }, { "pointsize", -5 }
        };
        REQUIRE(neg.FromJson(jNeg, vfs));
        CHECK(neg.padding[0] == doctest::Approx(0.0f));
        CHECK(neg.padding[1] == doctest::Approx(static_cast<float>(kMaxTextGrowUnits)));
        CHECK(neg.size[0] == doctest::Approx(0.0f));
        CHECK(neg.size[1] == doctest::Approx(0.0f));
        CHECK(neg.pointsize == doctest::Approx(0.0f));
    }
}

// ===========================================================================
// Text card geometry: where the card sits relative to the layer origin
// ===========================================================================

#include "TextCardGeometry.hpp"

TEST_SUITE("TextCardGeometry") {
    using wallpaper::ComputeTextCardGeometry;
    using wallpaper::TextCardGeometry;

    // Hand-derived for a 512x128 canvas: the anchored edge sits on the origin.
    TEST_CASE("centre anchors centre the card on the origin") {
        auto g = ComputeTextCardGeometry("center", "center", 512, 128);
        CHECK(g.left == doctest::Approx(-256.0f));
        CHECK(g.right == doctest::Approx(256.0f));
        CHECK(g.bottom == doctest::Approx(-64.0f));
        CHECK(g.top == doctest::Approx(64.0f));
        CHECK(g.u0 == 0.0f);
        CHECK(g.u1 == 1.0f);
        CHECK(g.v0 == 0.0f);
        CHECK(g.v1 == 1.0f);
    }

    // The text wrap width relies on this: an uncropped card is exactly as many
    // layer units as its canvas has pixels, the 2x raster scale included.  An
    // 842x142 box rasterizes into 1684x284.
    TEST_CASE("an uncropped card spans one layer unit per canvas pixel") {
        auto g = ComputeTextCardGeometry("center", "center", 1684, 284);
        CHECK(g.right - g.left == doctest::Approx(1684.0f));
        CHECK(g.top - g.bottom == doctest::Approx(284.0f));
        CHECK(g.left == doctest::Approx(-842.0f));
        CHECK(g.u0 == 0.0f);
        CHECK(g.u1 == 1.0f);
    }

    TEST_CASE("unknown alignment strings fall back to centre") {
        auto g = ComputeTextCardGeometry("", "", 512, 128);
        CHECK(g.left == doctest::Approx(-256.0f));
        CHECK(g.top == doctest::Approx(64.0f));
    }

    TEST_CASE("left puts the card's left edge on the origin") {
        auto g = ComputeTextCardGeometry("left", "center", 512, 128);
        CHECK(g.left == doctest::Approx(0.0f));
        CHECK(g.right == doctest::Approx(512.0f));
        CHECK(g.bottom == doctest::Approx(-64.0f));
        CHECK(g.top == doctest::Approx(64.0f));
    }

    TEST_CASE("right puts the card's right edge on the origin") {
        auto g = ComputeTextCardGeometry("right", "center", 512, 128);
        CHECK(g.left == doctest::Approx(-512.0f));
        CHECK(g.right == doctest::Approx(0.0f));
    }

    TEST_CASE("top puts the card's top edge on the origin") {
        auto g = ComputeTextCardGeometry("center", "top", 512, 128);
        CHECK(g.bottom == doctest::Approx(-128.0f));
        CHECK(g.top == doctest::Approx(0.0f));
        CHECK(g.left == doctest::Approx(-256.0f));
    }

    TEST_CASE("bottom puts the card's bottom edge on the origin") {
        auto g = ComputeTextCardGeometry("center", "bottom", 512, 128);
        CHECK(g.bottom == doctest::Approx(0.0f));
        CHECK(g.top == doctest::Approx(128.0f));
    }

    // The canvas keeps a margin around the text box for ink that overhangs it.
    // The box edge, not the canvas edge, is what sits on the origin.
    TEST_CASE("an inset puts the box edge on the origin, not the canvas edge, per axis") {
        auto l = ComputeTextCardGeometry("left", "top", 512, 128, 10, 6);
        CHECK(l.left == doctest::Approx(-10.0f));
        CHECK(l.right == doctest::Approx(502.0f));
        CHECK(l.top == doctest::Approx(6.0f));
        CHECK(l.bottom == doctest::Approx(-122.0f));

        auto r = ComputeTextCardGeometry("right", "bottom", 512, 128, 10, 6);
        CHECK(r.right == doctest::Approx(10.0f));
        CHECK(r.left == doctest::Approx(-502.0f));
        CHECK(r.bottom == doctest::Approx(-6.0f));
        CHECK(r.top == doctest::Approx(122.0f));
    }

    TEST_CASE("a centred axis ignores the inset") {
        auto g = ComputeTextCardGeometry("center", "center", 512, 128, 10, 6);
        CHECK(g.left == doctest::Approx(-256.0f));
        CHECK(g.right == doctest::Approx(256.0f));
        CHECK(g.bottom == doctest::Approx(-64.0f));
        CHECK(g.top == doctest::Approx(64.0f));
    }

    TEST_CASE("the card always samples the whole canvas") {
        auto g = ComputeTextCardGeometry("left", "top", 512, 128, 10, 10);
        CHECK(g.u0 == 0.0f);
        CHECK(g.u1 == 1.0f);
        CHECK(g.v0 == 0.0f);
        CHECK(g.v1 == 1.0f);
    }

    // Text grows away from the anchored edge: widening the canvas moves the far
    // edge only.
    TEST_CASE("growing the canvas keeps the anchored edge on the origin") {
        auto small = ComputeTextCardGeometry("left", "top", 512, 128, 10, 10);
        auto big   = ComputeTextCardGeometry("left", "top", 1024, 256, 10, 10);
        CHECK(big.left == doctest::Approx(small.left));
        CHECK(big.top == doctest::Approx(small.top));
        auto rsmall = ComputeTextCardGeometry("right", "bottom", 512, 128, 10, 10);
        auto rbig   = ComputeTextCardGeometry("right", "bottom", 1024, 256, 10, 10);
        CHECK(rbig.right == doctest::Approx(rsmall.right));
        CHECK(rbig.bottom == doctest::Approx(rsmall.bottom));
    }
}

// ===========================================================================
// Keyframe animation blocks on text layers
// ===========================================================================
TEST_SUITE("WPTextObject.propertyAnimations") {
    using namespace wallpaper;

    static const char* kAlphaTrack = R"JSON(
      { "id": 5, "alpha": { "value": 0.8, "animation": {
          "c0": [ { "frame": 0, "value": 0 }, { "frame": 10, "value": 1 } ],
          "options": { "fps": 10, "length": 10, "mode": "single", "name": "fade" } } } })JSON";

    TEST_CASE("a plain alpha has no animation") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        REQUIRE(obj.FromJson(nlohmann::json::parse(R"({"id":5,"alpha":0.5})"), vfs));
        CHECK(obj.propertyAnimations.empty());
        CHECK(obj.alpha == doctest::Approx(0.5f));
    }

    TEST_CASE("an alpha track keeps its base value and options") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        REQUIRE(obj.FromJson(nlohmann::json::parse(kAlphaTrack), vfs));
        REQUIRE(obj.propertyAnimations.size() == 1u);
        const auto& a = obj.propertyAnimations[0];
        CHECK(a.property == "alpha");
        CHECK(a.name == "fade");
        CHECK(a.initialValue == doctest::Approx(0.8f));
        CHECK(a.keyframes.size() == 2u);
        CHECK(a.mode == PropertyAnimMode::Single);
    }

    TEST_CASE("origin, scale and angles tracks give one entry per animated axis") {
        wpscene::WPTextObject obj;
        fs::VFS               vfs;
        auto                  j = nlohmann::json::parse(R"JSON(
          { "id": 6, "origin": { "value": "10 20 0", "animation": {
                "c0": [ { "frame": 0, "value": 10 }, { "frame": 5, "value": 30 } ],
                "c1": [ { "frame": 0, "value": 20 }, { "frame": 5, "value": 20 } ] } },
            "scale": { "value": "1 1 1", "relative": true, "animation": {
                "c2": [ { "frame": 0, "value": 0.5 } ], "relative": true } },
            "angles": { "value": "0 0 90", "animation": {
                "c2": [ { "frame": 0, "value": 90 }, { "frame": 5, "value": 0 } ] } } })JSON");
        REQUIRE(obj.FromJson(j, vfs));
        std::vector<std::string> props;
        for (const auto& a : obj.propertyAnimations) props.push_back(a.property);
        CHECK(props == std::vector<std::string> { "origin.x", "origin.y", "scale.z", "angles.z" });
        CHECK(obj.propertyAnimations[0].initialValue == doctest::Approx(10.0f));
        CHECK(obj.propertyAnimations[2].relative);
    }
}

TEST_SUITE("WPAnimationJson property tracks") {
    using namespace wallpaper;

    TEST_CASE("TryParsePropertyAnimation rejects a plain scalar") {
        PropertyAnimation out;
        CHECK_FALSE(wpscene::TryParsePropertyAnimation(nlohmann::json(1.0f), "alpha", 1.0f, out));
        CHECK_FALSE(wpscene::TryParsePropertyAnimation(
            nlohmann::json::parse(R"({"value":1})"), "alpha", 1.0f, out));
    }

    TEST_CASE("TryParsePropertyAnimation names an unnamed track after its property") {
        PropertyAnimation out;
        auto              j =
            nlohmann::json::parse(R"({"value":0.4,"animation":{"c0":[{"frame":0,"value":1}]}})");
        REQUIRE(wpscene::TryParsePropertyAnimation(j, "alpha", 1.0f, out));
        CHECK(out.name == "alpha");
        CHECK(out.initialValue == doctest::Approx(0.4f));
    }

    TEST_CASE("TryParseVec3PropertyAnimation skips channels without keyframes") {
        std::vector<PropertyAnimation> out;
        auto j = nlohmann::json::parse(R"({"animation":{"c0":[],"c1":[{"frame":0,"value":2}]}})");
        REQUIRE(wpscene::TryParseVec3PropertyAnimation(j, "scale", { 1, 3, 1 }, out));
        REQUIRE(out.size() == 1u);
        CHECK(out[0].property == "scale.y");
        CHECK(out[0].initialValue == doctest::Approx(3.0f));
    }

    TEST_CASE(
        "ShiftOriginAnimations moves absolute keyframes and the base, relative only the base") {
        PropertyAnimation abs {};
        abs.property            = "origin.x";
        abs.initialValue        = 10.0f;
        abs.keyframes           = { { 0.0f, 10.0f }, { 5.0f, 30.0f } };
        PropertyAnimation rel   = abs;
        rel.property            = "origin.y";
        rel.relative            = true;
        rel.keyframes           = { { 0.0f, 0.0f }, { 5.0f, 8.0f } };
        PropertyAnimation other = abs;
        other.property          = "alpha";
        std::vector<PropertyAnimation> v { abs, rel, other };

        wpscene::ShiftOriginAnimations(v, { 100.0f, 7.0f, 0.0f });
        CHECK(v[0].initialValue == doctest::Approx(110.0f));
        CHECK(v[0].keyframes[1].value == doctest::Approx(130.0f));
        CHECK(v[1].initialValue == doctest::Approx(17.0f));
        CHECK(v[1].keyframes[1].value == doctest::Approx(8.0f));
        // Only origin tracks move.
        CHECK(v[2].initialValue == doctest::Approx(10.0f));
        CHECK(v[2].keyframes[1].value == doctest::Approx(30.0f));
    }
}
