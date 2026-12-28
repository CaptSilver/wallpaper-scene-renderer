#pragma once
#include <algorithm>
#include <cmath>
#include <optional>

#include "Scene/TextCanvasPlan.h"

namespace wallpaper
{

// Sanitize a runtime text pointsize request from user properties or the
// render-thread pointsize queue.  Rejects non-finite and non-positive values
// and clamps positive finite values to kMaxTextGrowUnits, matching parse-time
// clamping in WPTextObject::FromJson.
inline std::optional<float> SanitizeRuntimePointsize(float requested) {
    if (! std::isfinite(requested) || ! (requested > 0.0f)) return std::nullopt;
    return std::min(requested, static_cast<float>(kMaxTextGrowUnits));
}

// What the user-property path should hand the render thread for a layer whose
// pointsize is bound to a property.  `lastPosted` is the last size this thread
// sent (or the size the layer was parsed with): the layer's own size is
// written by the render thread and is not safe to read from here.
inline std::optional<float> NextPointsizePost(float lastPosted, float requested) {
    const auto sanitized = SanitizeRuntimePointsize(requested);
    if (! sanitized || *sanitized == lastPosted) return std::nullopt;
    return sanitized;
}

// Apply a runtime pointsize update on the render thread.  Returns true when
// `currentPointsize` moved past the threshold so the caller marks the layer
// dirty for re-rasterization.
inline bool ApplyRuntimePointsize(float& currentPointsize, float requested) {
    const auto sanitized = SanitizeRuntimePointsize(requested);
    if (! sanitized || std::abs(currentPointsize - *sanitized) <= 0.01f) return false;
    currentPointsize = *sanitized;
    return true;
}

} // namespace wallpaper
