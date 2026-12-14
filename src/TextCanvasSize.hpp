#pragma once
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
    const i32 texW                  = static_cast<i32>(size_w);
    const i32 texH                  = static_cast<i32>(size_h);
    const i32 placeholder_threshold = 8;

    const float line_height    = pointsize * (96.0f / 72.0f) * 1.4f;
    const bool  box_too_narrow = (texW < static_cast<i32>(line_height * 3.0f));

    return texW <= placeholder_threshold || texH <= placeholder_threshold || box_too_narrow;
}

} // namespace wallpaper
