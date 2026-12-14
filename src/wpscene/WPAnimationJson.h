#pragma once
// Reading WE's keyframe animation blocks out of scene JSON:
//   "<prop>": { "animation": { "c0":[{frame,value,…}], …, "options":{…} }, "value": <base> }

#include "WPPropertyAnimation.h"

#include <nlohmann/json.hpp>

#include <array>
#include <optional>
#include <string_view>
#include <vector>

namespace wallpaper::wpscene
{

// Reads the playback options every keyframe animation shares into `out`.
void ParseAnimationOptions(const nlohmann::json& animJson, PropertyAnimation& out);

// A scalar property's keyframe animation (alpha).  `fallbackInitial` is the base
// when the block carries no numeric `value`.  False, with `out` untouched, when
// the field is a plain value.
bool TryParsePropertyAnimation(const nlohmann::json& fieldJson, std::string_view propertyName,
                               float fallbackInitial, PropertyAnimation& out);

// A vec3 property's animation as one entry per animated axis, named
// "<prop>.x" / ".y" / ".z".  `fallbackBase` supplies each axis's initialValue.
bool TryParseVec3PropertyAnimation(const nlohmann::json& fieldJson, std::string_view propertyName,
                                   const std::array<float, 3>&     fallbackBase,
                                   std::vector<PropertyAnimation>& out);

// origin / scale / angles tracks of a layer, one entry per animated axis; the
// bases come from the already-parsed static values.
void ParseTransformAnimations(const nlohmann::json& objectJson, const std::array<float, 3>& origin,
                              const std::array<float, 3>& scale, const std::array<float, 3>& angles,
                              std::vector<PropertyAnimation>& out);

// A layer's alpha track, appended to `out` when `alpha` is animated.
void ParseAlphaAnimation(const nlohmann::json& objectJson, float alpha,
                         std::vector<PropertyAnimation>& out);

// Moves every "origin.*" track by `delta`.  A layer built at a shifted origin
// has keyframes authored against the unshifted one; absolute keyframes move
// with the base, relative ones (deltas) only the base.
void ShiftOriginAnimations(std::vector<PropertyAnimation>& anims,
                           const std::array<float, 3>&     delta);

// An effect constant written as an animation block: one track per authored
// channel (c0..c3), each starting from the matching component of `base`, the
// constant's already-parsed `value`. nullopt when `field` carries no animation
// or none of its channels has keyframes.
std::optional<ConstantAnimation> ParseConstantAnimation(const nlohmann::json&     field,
                                                        const std::vector<float>& base);

} // namespace wallpaper::wpscene
