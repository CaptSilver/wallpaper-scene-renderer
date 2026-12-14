#pragma once
#include <optional>

namespace wallpaper
{

// What the user-property path should hand the render thread for a layer whose
// pointsize is bound to a property.  `lastPosted` is the last size this thread
// sent (or the size the layer was parsed with): the layer's own size is
// written by the render thread and is not safe to read from here.
inline std::optional<float> NextPointsizePost(float lastPosted, float requested) {
    if (! (requested > 0.0f) || requested == lastPosted) return std::nullopt;
    return requested;
}

} // namespace wallpaper
