#pragma once
#include <ft2build.h>
#include FT_FREETYPE_H

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "Scene/TextLimits.h"
#include "TextLayout.hpp"
#include "WPTextRenderer.hpp"

namespace wallpaper
{

// What the editor stores as a text layer's `size`: the measured bounds of the
// laid-out text, in layer units.  Nothing here depends on the canvas, the
// padding or the raster scale.
struct TextBoxLayout {
    std::vector<std::string> rows;
    i32                      contentWidth { 0 };  // widest row
    i32                      contentHeight { 0 }; // rows.size() * rowPitch
    i32                      rowPitch { 0 };
};

// Layer units per point.  Wallpaper Engine sets a font's pointsize against a
// 300 dpi canvas: 6pt is 25 units, not the 16 a 96 dpi screen would give.
inline constexpr double kWeUnitsPerPoint = 300.0 / 72.0;

inline double TextEmUnits(float pointSize, double unitsPerPoint = kWeUnitsPerPoint) {
    return static_cast<double>(pointSize) * unitsPerPoint;
}

// Row pitch: the face's own line height at the exact em, rounded to a whole
// unit the way FreeType rounds a sized face's height.  Deliberately not
// ascender - descender, which is shorter, and not the em rounded down first:
// the saved heights follow the fractional em.  Computed from the face's
// scalable metrics so the caller's pixel-size state is left alone.
inline i32 TextRowPitch(FT_Face face, double emUnits) {
    const FT_Long  em26  = static_cast<FT_Long>(std::llround(emUnits * 64.0));
    const FT_Fixed scale = FT_DivFix(em26, face->units_per_EM);
    const FT_Long  h     = (FT_MulFix(face->height, scale) + 32) & ~static_cast<FT_Long>(63);
    return static_cast<i32>(h >> 6);
}

inline i32 TextRowPitch(FT_Face face, float pointSize) {
    return TextRowPitch(face, TextEmUnits(pointSize));
}

// The Unicode space and zero-width codepoints most fonts leave out: how wide
// each is, as a fraction of the em.  Returns false for any other codepoint.
// A face lacking one of these must not draw its .notdef box between letters
// (scripts put U+200A between digits for spacing), so it is advance-only.
inline bool AdvanceOnlyEm(uint32_t cp, double& em) {
    switch (cp) {
    case 0x2000: em = 0.5; return true;
    case 0x2001: em = 1.0; return true;
    case 0x2002: em = 0.5; return true;
    case 0x2003: em = 1.0; return true;
    case 0x2004: em = 1.0 / 3.0; return true;
    case 0x2005: em = 0.25; return true;
    case 0x2006: em = 1.0 / 6.0; return true;
    case 0x2007: em = 0.5; return true;
    case 0x2008: em = 0.25; return true;
    case 0x2009: em = 0.2; return true;
    case 0x200A: em = 0.1; return true;
    case 0x202F: em = 0.2; return true;
    case 0x205F: em = 4.0 / 18.0; return true;
    case 0x200B:
    case 0x200C:
    case 0x200D:
    case 0x2060:
    case 0xFEFF: em = 0.0; return true;
    default: return false;
    }
}

// Width of one glyph: the unhinted advance at the fractional em, floored to a
// whole layer unit.  Whole-unit floors per glyph (not one floor over the row)
// is what the saved sizes fit, and there is no kerning.  A codepoint the face
// lacks measures as .notdef, except the advance-only spaces above, which take
// their nominal width.
inline i32 TextGlyphAdvance(FT_Face face, uint32_t cp, double emUnits) {
    const FT_UInt gi   = FT_Get_Char_Index(face, cp);
    double        frac = 0.0;
    if (gi == 0 && AdvanceOnlyEm(cp, frac))
        return static_cast<i32>(std::floor(frac * emUnits + 1e-6));
    if (FT_Load_Glyph(face, gi, FT_LOAD_NO_SCALE | FT_LOAD_NO_BITMAP) != 0) return 0;
    const double adv = static_cast<double>(face->glyph->metrics.horiAdvance) * emUnits /
                       static_cast<double>(face->units_per_EM);
    // The 1e-6 keeps an advance that is a whole number in exact arithmetic
    // (a 0.6 em monospace at 25 units) from flooring to one less.
    return static_cast<i32>(std::floor(adv + 1e-6));
}

inline i32 TextRowWidth(FT_Face face, const std::string& row, double emUnits) {
    const char* p   = row.data();
    const char* end = p + row.size();
    i32         w   = 0;
    while (p < end) w += TextGlyphAdvance(face, WPTextRenderer::DecodeUtf8(p, end), emUnits);
    return w;
}

// The wrapping and row rules over any width measure: rows wrap at maxwidth
// only with limitwidth, with no padding taken off and no canvas clamp; a row
// cap keeps the first rows and ends the last in dots when asked.
inline TextBoxLayout LayoutTextBoxWith(const std::string& text, const TextLimits& limits,
                                       i32 rowPitch, const textlayout_detail::Measure& measure) {
    TextBoxLayout out;
    out.rows =
        LayoutTextLines(text, TextWrapWidth(limits), limits.maxRows, limits.useEllipsis, measure);
    for (const auto& r : out.rows) out.contentWidth = std::max(out.contentWidth, measure(r));
    out.rowPitch      = rowPitch;
    out.contentHeight = rowPitch * static_cast<i32>(out.rows.size());
    return out;
}

// Lays text out as Wallpaper Engine measures it: unhinted advances floored per
// glyph, no kerning, at unitsPerPoint layer units per point.
inline TextBoxLayout LayoutTextBox(FT_Face face, const std::string& text, float pointSize,
                                   const TextLimits& limits,
                                   double            unitsPerPoint = kWeUnitsPerPoint) {
    const double em = TextEmUnits(pointSize, unitsPerPoint);
    return LayoutTextBoxWith(text, limits, TextRowPitch(face, em), [&](const std::string& s) {
        return TextRowWidth(face, s, em);
    });
}

} // namespace wallpaper
