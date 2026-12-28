#pragma once
#include <cmath>
#include "Core/Literals.hpp"

namespace wallpaper
{

// Whether a text layer's saved `size` is a stub rather than a real box.
//
// Wallpapers that fill text from SceneScript at runtime commonly declare a
// stub `size` in scene.json, usually a placeholder like [2, 2].  The canvas no
// longer follows `size` (see TextCanvasPlan.h), but the anchor field's origin
// shift is still gated on this answer.
//
// A box narrower than about three lines of this text cannot hold a useful
// string at the point size the author chose, so it is a stub: Game of Life
// (3453251764) declares an 18x18 box at 8pt for a tooltip whose runtime text
// is "Stamp".
//
// Measuring against the text's own line height rather than against `maxwidth`
// keeps this narrow.  A generous maxwidth is an ordinary wrap hint; Real-Time
// Earth (3557068717) sizes its clock 98x50 at 12pt with maxwidth 500, and the
// UTC line beside it, same widget and maxwidth but a wider box, has to resolve
// the same way.
inline bool IsAutosizeTextBox(float size_w, float size_h, float pointsize) {
    if (std::isnan(size_w) || std::isnan(size_h) || std::isnan(pointsize)) return true;

    // Compare in double using std::trunc rather than casting to i32 so absurd
    // authored sizes or pointsizes cannot trigger float-to-int overflow UB.
    constexpr double kPlaceholderThreshold = 8.0;
    const double     w                     = std::trunc(static_cast<double>(size_w));
    const double     h                     = std::trunc(static_cast<double>(size_h));
    if (w <= kPlaceholderThreshold || h <= kPlaceholderThreshold) return true;

    const double line_height = static_cast<double>(pointsize) * (96.0 / 72.0) * 1.4;
    const double min_width   = std::trunc(line_height * 3.0);
    return w < min_width;
}

} // namespace wallpaper
