#pragma once
#include <string>

#include "TextBoxLayout.hpp"

// Test-only conveniences over the measuring primitives in TextBoxLayout.hpp.
// They leave out the CJK fallback width the renderer applies by default
// (WPTextRenderer's MeasureTextBox), so they are not the production measure.
namespace wallpaper
{

inline i32 TextRowPitch(FT_Face face, float pointSize) {
    return TextRowPitch(face, TextEmUnits(pointSize));
}

inline i32 TextRowWidth(FT_Face face, const std::string& row, double emUnits) {
    const char* p   = row.data();
    const char* end = p + row.size();
    i32         w   = 0;
    while (p < end) w += TextGlyphAdvance(face, WPTextRenderer::DecodeUtf8(p, end), emUnits);
    return w;
}

// Lays text out from unhinted advances floored per glyph, no kerning, at
// unitsPerPoint layer units per point.
inline TextBoxLayout LayoutTextBox(FT_Face face, const std::string& text, float pointSize,
                                   const TextLimits& limits,
                                   double            unitsPerPoint = kWeUnitsPerPoint) {
    const double em = TextEmUnits(pointSize, unitsPerPoint);
    return LayoutTextBoxWith(text, limits, TextRowPitch(face, em), [&](const std::string& s) {
        return TextRowWidth(face, s, em);
    });
}

} // namespace wallpaper
