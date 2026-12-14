#include "WPAnimationJson.h"

#include "WPJson.hpp"
#include "Utils/Logging.h"

#include <array>

namespace wallpaper::wpscene
{

namespace
{
void LogPropertyAnimation(const PropertyAnimation& anim) {
    LOG_INFO("property anim parsed: prop=%s name='%s' mode=%d fps=%.2f len=%.2f paused=%d "
             "relative=%d wraploop=%d keys=%zu base=%.3f",
             anim.property.c_str(),
             anim.name.c_str(),
             (int)anim.mode,
             anim.fps,
             anim.length,
             (int)anim.startPaused,
             (int)anim.relative,
             (int)anim.wraploop,
             anim.keyframes.size(),
             anim.initialValue);
}
} // namespace

// WE keeps the options on `animation.options`, except `relative`, which sits
// on the animation object itself.  Scalar and vec3 tracks want the identical
// set, and while each parser spelled the block out by hand the scalar one
// quietly missed `wraploop`: every alpha animation held its last keyframe and
// snapped at the loop boundary.
void ParseAnimationOptions(const nlohmann::json& animJson, PropertyAnimation& out) {
    if (animJson.contains("options") && animJson.at("options").is_object()) {
        const auto& opts = animJson.at("options");
        GET_JSON_NAME_VALUE_NOWARN(opts, "name", out.name);
        GET_JSON_NAME_VALUE_NOWARN(opts, "fps", out.fps);
        GET_JSON_NAME_VALUE_NOWARN(opts, "length", out.length);
        std::string mode;
        GET_JSON_NAME_VALUE_NOWARN(opts, "mode", mode);
        out.mode = ParsePropertyAnimMode(mode);
        GET_JSON_NAME_VALUE_NOWARN(opts, "startpaused", out.startPaused);
        GET_JSON_NAME_VALUE_NOWARN(opts, "wraploop", out.wraploop);
    }
    GET_JSON_NAME_VALUE_NOWARN(animJson, "relative", out.relative);
}

// Try to extract a scalar property's embedded keyframe animation:
//   "<prop>": { "animation": { "c0":[…],
//                              "options":{name,fps,length,mode,startpaused,wraploop} },
//               "value": <fallback> }
// Returns true iff an animation was found and parsed.  Silently returns
// false for the common case where <prop> is a plain scalar.
bool TryParsePropertyAnimation(const nlohmann::json& fieldJson, std::string_view propertyName,
                               float fallbackInitial, PropertyAnimation& out) {
    if (! fieldJson.is_object()) return false;
    if (! fieldJson.contains("animation")) return false;
    const auto& animJson = fieldJson.at("animation");
    if (! animJson.is_object()) return false;

    out              = PropertyAnimation {};
    out.property     = std::string(propertyName);
    out.initialValue = fallbackInitial;
    if (fieldJson.contains("value") && fieldJson.at("value").is_number()) {
        out.initialValue = fieldJson.at("value").get<float>();
    }

    ParseAnimationOptions(animJson, out);

    // WE stores keyframes under "c0" for single-channel tracks, "c0"/"c1"/"c2"
    // for multi-channel.  We only handle scalar (c0) today; color vec3 support
    // would extend this.
    if (animJson.contains("c0") && animJson.at("c0").is_array()) {
        for (const auto& kfJson : animJson.at("c0")) {
            PropertyAnimKeyframe kf {};
            GET_JSON_NAME_VALUE_NOWARN(kfJson, "frame", kf.frame);
            GET_JSON_NAME_VALUE_NOWARN(kfJson, "value", kf.value);
            out.keyframes.push_back(kf);
        }
    }

    if (out.name.empty()) {
        // WE allows unnamed animations; scripts can't address them, but they
        // should still play if not startPaused.  Give a synthetic name derived
        // from the property for script lookup determinism.
        out.name = std::string(propertyName);
    }

    LogPropertyAnimation(out);
    return true;
}

// Vec3 property keyframe animation:
//   "<prop>": { "animation": { "c0":[…], "c1":[…], "c2":[…],
//                              "options":{name,fps,length,mode,startpaused,wraploop},
//                              "relative":<bool> },
//               "value": "x y z" }
// WE stores one curve per axis (c0=x, c1=y, c2=z) on the same animation.  We
// emit three PropertyAnimation entries — one per axis — with property names
// "<prop>.x" / "<prop>.y" / "<prop>.z" so tickPropertyAnimations can dispatch
// per component.  Each entry's initialValue carries the corresponding axis of
// the JSON `value` string so relative mode can compose deltas onto the base.
//
// Drove the Rella whale (3363252053 id=173) fish school stuck at static origin
// because origin.animation was silently dropped — alpha had its own parser
// path but origin/scale/angles fell through.
bool TryParseVec3PropertyAnimation(const nlohmann::json& fieldJson, std::string_view propertyName,
                                   const std::array<float, 3>&     fallbackBase,
                                   std::vector<PropertyAnimation>& out) {
    if (! fieldJson.is_object()) return false;
    if (! fieldJson.contains("animation")) return false;
    const auto& animJson = fieldJson.at("animation");
    if (! animJson.is_object()) return false;

    // The three axes share one set of options; parse it once into a template
    // the per-axis entries copy.
    PropertyAnimation shared {};
    ParseAnimationOptions(animJson, shared);

    constexpr std::array<const char*, 3> kChannelKeys { "c0", "c1", "c2" };
    constexpr std::array<const char*, 3> kAxisSuffix { ".x", ".y", ".z" };

    bool emittedAny = false;
    for (int axis = 0; axis < 3; ++axis) {
        if (! animJson.contains(kChannelKeys[axis])) continue;
        const auto& channelJson = animJson.at(kChannelKeys[axis]);
        if (! channelJson.is_array() || channelJson.empty()) continue;

        PropertyAnimation panim { shared };
        if (panim.name.empty()) panim.name = std::string(propertyName);
        panim.property     = std::string(propertyName) + kAxisSuffix[axis];
        panim.initialValue = fallbackBase[(std::size_t)axis];

        for (const auto& kfJson : channelJson) {
            PropertyAnimKeyframe kf {};
            GET_JSON_NAME_VALUE_NOWARN(kfJson, "frame", kf.frame);
            GET_JSON_NAME_VALUE_NOWARN(kfJson, "value", kf.value);
            panim.keyframes.push_back(kf);
        }

        LogPropertyAnimation(panim);
        out.push_back(std::move(panim));
        emittedAny = true;
    }
    return emittedAny;
}

void ParseTransformAnimations(const nlohmann::json& objectJson, const std::array<float, 3>& origin,
                              const std::array<float, 3>& scale, const std::array<float, 3>& angles,
                              std::vector<PropertyAnimation>& out) {
    if (const auto it = objectJson.find("origin"); it != objectJson.end())
        TryParseVec3PropertyAnimation(*it, "origin", origin, out);
    if (const auto it = objectJson.find("scale"); it != objectJson.end())
        TryParseVec3PropertyAnimation(*it, "scale", scale, out);
    if (const auto it = objectJson.find("angles"); it != objectJson.end())
        TryParseVec3PropertyAnimation(*it, "angles", angles, out);
}

void ParseAlphaAnimation(const nlohmann::json& objectJson, float alpha,
                         std::vector<PropertyAnimation>& out) {
    const auto it = objectJson.find("alpha");
    if (it == objectJson.end()) return;
    PropertyAnimation panim;
    if (TryParsePropertyAnimation(*it, "alpha", alpha, panim)) out.push_back(std::move(panim));
}

void ShiftOriginAnimations(std::vector<PropertyAnimation>& anims,
                           const std::array<float, 3>&     delta) {
    constexpr std::array<std::string_view, 3> kAxisProps { "origin.x", "origin.y", "origin.z" };
    for (auto& anim : anims) {
        for (usize axis = 0; axis < kAxisProps.size(); ++axis) {
            if (anim.property != kAxisProps[axis]) continue;
            anim.initialValue += delta[axis];
            if (anim.relative) break;
            for (auto& kf : anim.keyframes) kf.value += delta[axis];
            break;
        }
    }
}

std::optional<ConstantAnimation> ParseConstantAnimation(const nlohmann::json&     field,
                                                        const std::vector<float>& base) {
    if (! field.is_object() || ! field.contains("animation")) return std::nullopt;
    const auto& animJson = field.at("animation");
    if (! animJson.is_object()) return std::nullopt;

    PropertyAnimation shared {};
    ParseAnimationOptions(animJson, shared);
    shared.playing = ! shared.startPaused;

    constexpr std::array<const char*, 4> kChannelKeys { "c0", "c1", "c2", "c3" };
    ConstantAnimation                    out;
    out.value = base;
    for (usize ch = 0; ch < kChannelKeys.size(); ch++) {
        if (! animJson.contains(kChannelKeys[ch])) continue;
        const auto& keys = animJson.at(kChannelKeys[ch]);
        if (! keys.is_array() || keys.empty()) continue;
        PropertyAnimation track = shared;
        for (const auto& k : keys) {
            PropertyAnimKeyframe kf {};
            GET_JSON_NAME_VALUE_NOWARN(k, "frame", kf.frame);
            GET_JSON_NAME_VALUE_NOWARN(k, "value", kf.value);
            track.keyframes.push_back(kf);
        }
        if (out.value.size() <= ch) out.value.resize(ch + 1, 0.0f);
        track.initialValue = out.value[ch];
        out.tracks.emplace_back(ch, std::move(track));
    }
    if (out.tracks.empty()) return std::nullopt;
    return out;
}

} // namespace wallpaper::wpscene
