#pragma once
#include "Core/Literals.hpp"

namespace wallpaper
{

// Authored width/row limits of a text layer, already resolved from the
// scene.json flags (see MakeTextLimits in TextLayout.hpp).
struct TextLimits {
    bool  limitWidth { false };
    float maxWidth { 0.0f }; // layer-local units (one per canvas pixel of the drawn card)
    i32   maxRows { 0 };     // 0 = unlimited
    bool  useEllipsis { false };
};

} // namespace wallpaper
