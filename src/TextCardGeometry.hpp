#pragma once
#include <string_view>

namespace wallpaper
{

// Where a text card sits relative to the layer origin, and which part of the
// canvas it samples.  The card is in local space (Y up); u0/v0 belong to the
// left/top corner, as in CardStrip.
struct TextCardGeometry {
    float left, right, bottom, top;
    float u0, u1, v0, v1;
};

// Halign/valign pick which edge of the text box sits at the layer origin:
// left puts the origin on the box's left edge, right on its right edge, top
// on its top edge, bottom on its bottom edge, anything else centres on it.
//
// The card is the whole canvas (w by h layer units).  insetX/insetY are the
// margins the canvas keeps around the text box so glyph ink that overhangs the
// layout box still has pixels to land in: the anchored edge is that far inside
// the card's edge on its axis, and a centred axis ignores it.  With no inset
// the box is the card.
inline TextCardGeometry ComputeTextCardGeometry(std::string_view halign, std::string_view valign,
                                                float w, float h, float insetX = 0.0f,
                                                float insetY = 0.0f) {
    float left = -w / 2.0f;
    if (halign == "left")
        left = -insetX;
    else if (halign == "right")
        left = insetX - w;

    float top = h / 2.0f;
    if (valign == "top")
        top = insetY;
    else if (valign == "bottom")
        top = h - insetY;

    return { left, left + w, top - h, top, 0.0f, 1.0f, 0.0f, 1.0f };
}

} // namespace wallpaper
