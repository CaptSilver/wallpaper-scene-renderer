#pragma once

// Locate a SceneImageEffect by pointer identity inside a layer's live
// (post-compaction) effect list.  Shared by the script-bound and
// user-property-bound effect visibility resolvers so both apply identical
// lookup and missing/dropped-effect rules.

#include "Scene/SceneImageEffectLayer.h"
#include "Type.hpp"

#include <cstddef>
#include <optional>
#include <unordered_map>

namespace wek
{

inline std::optional<std::size_t> findEffectIndex(
    const std::unordered_map<wallpaper::i32, wallpaper::SceneImageEffectLayer*>& nodeEffectLayerMap,
    wallpaper::i32 nodeId, const wallpaper::SceneImageEffect* effect) {
    if (! effect) return std::nullopt;
    auto it = nodeEffectLayerMap.find(nodeId);
    if (it == nodeEffectLayerMap.end() || ! it->second) return std::nullopt;
    auto* layer = it->second;
    for (std::size_t i = 0; i < layer->EffectCount(); i++) {
        if (layer->GetEffect(i).get() == effect) return i;
    }
    return std::nullopt;
}

} // namespace wek
