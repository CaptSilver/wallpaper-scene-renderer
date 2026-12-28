#include "WPTextObject.h"
#include "WPAnimationJson.h"
#include "Scene/TextCanvasPlan.h"
#include "Utils/Logging.h"
#include "Fs/VFS.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <sstream>

using namespace wallpaper::wpscene;

namespace
{
constexpr float kMaxAuthoredTextSize = 1e6f;

float clampFinite(float v, float lo, float hi, float fallback) {
    if (! std::isfinite(v)) return fallback;
    return std::clamp(v, lo, hi);
}

// A bare number pads both axes; "x" does too; "x y" sets each.  Anything else
// leaves the default.  Clamp to [0, kMaxTextGrowUnits] and drop non-finite
// values at parse time so downstream padding math stays bounded.
std::array<float, 2> readPadding(const nlohmann::json& json, std::array<float, 2> fallback) {
    constexpr float               kMaxPad = static_cast<float>(wallpaper::kMaxTextGrowUnits);
    std::optional<nlohmann::json> storage;
    const nlohmann::json&         v =
        wallpaper::ResolveUserPropertyRef(json.at("padding"), storage, "padding");
    if (v.is_number()) {
        const float n = v.get<float>();
        if (! std::isfinite(n)) return fallback;
        const float c = std::clamp(n, 0.0f, kMaxPad);
        return { c, c };
    }
    if (v.is_string()) {
        std::istringstream in(v.get<std::string>());
        float              x = 0.0f, y = 0.0f;
        if (! (in >> x) || ! std::isfinite(x)) return fallback;
        if (! (in >> y))
            y = x;
        else if (! std::isfinite(y))
            return fallback;
        return { std::clamp(x, 0.0f, kMaxPad), std::clamp(y, 0.0f, kMaxPad) };
    }
    return fallback;
}
} // namespace

bool WPTextObject::FromJson(const nlohmann::json& json, fs::VFS& vfs) {
    GET_JSON_NAME_VALUE_NOWARN(json, "id", id);
    GET_JSON_NAME_VALUE_NOWARN(json, "name", name);
    GET_JSON_NAME_VALUE_NOWARN(json, "parent", parent_id);
    GET_JSON_NAME_VALUE_LIVE_NOWARN(json, "visible", visible);
    GET_JSON_NAME_VALUE_NOWARN(json, "origin", origin);
    // A scripted origin ({script, scriptproperties, value}) drives the node's
    // position at runtime — usually with absolute scene coords — so the effect
    // composite must not also apply the parent transform.  See the field doc.
    if (json.contains("origin") && json.at("origin").is_object() &&
        json.at("origin").contains("script")) {
        originIsScripted = true;
    }
    GET_JSON_NAME_VALUE_NOWARN(json, "scale", scale);
    GET_JSON_NAME_VALUE_NOWARN(json, "angles", angles);
    GET_JSON_NAME_VALUE_NOWARN(json, "size", size);
    size[0] = clampFinite(size[0], 0.0f, kMaxAuthoredTextSize, 0.0f);
    size[1] = clampFinite(size[1], 0.0f, kMaxAuthoredTextSize, 0.0f);
    GET_JSON_NAME_VALUE_NOWARN(json, "color", color);
    GET_JSON_NAME_VALUE_NOWARN(json, "alpha", alpha);
    // GET_JSON_NAME_VALUE_NOWARN keeps only the static `value` of an animated
    // field; the keyframe tracks are read here.
    ParseTransformAnimations(json, origin, scale, angles, propertyAnimations);
    ParseAlphaAnimation(json, alpha, propertyAnimations);
    GET_JSON_NAME_VALUE_NOWARN(json, "brightness", brightness);
    GET_JSON_NAME_VALUE_NOWARN(json, "colorBlendMode", colorBlendMode);
    GET_JSON_NAME_VALUE_NOWARN(json, "opaquebackground", opaquebackground);
    GET_JSON_NAME_VALUE_NOWARN(json, "font", font);
    // Record user property binding for runtime pointsize updates.  Only the
    // by-name form is re-resolved live; a conditional one stays a parse-time
    // read, so it is left visible to the use recorder.
    if (json.contains("pointsize") && json.at("pointsize").is_object() &&
        json.at("pointsize").contains("user")) {
        const auto& userField = json.at("pointsize")["user"];
        if (userField.is_string()) pointsizeUserProp = userField.get<std::string>();
    }
    {
        std::optional<wallpaper::LiveBoundReadScope> live;
        if (! pointsizeUserProp.empty()) live.emplace();
        GET_JSON_NAME_VALUE_NOWARN(json, "pointsize", pointsize);
    }
    pointsize =
        clampFinite(pointsize, 0.0f, static_cast<float>(wallpaper::kMaxTextGrowUnits), 32.0f);
    GET_JSON_NAME_VALUE_NOWARN(json, "horizontalalign", horizontalalign);
    GET_JSON_NAME_VALUE_NOWARN(json, "verticalalign", verticalalign);
    GET_JSON_NAME_VALUE_NOWARN(json, "anchor", anchor);
    if (json.contains("padding")) padding = readPadding(json, padding);
    GET_JSON_NAME_VALUE_NOWARN(json, "maxwidth", maxwidth);
    GET_JSON_NAME_VALUE_NOWARN(json, "maxrows", maxrows);
    GET_JSON_NAME_VALUE_NOWARN(json, "limitwidth", limitwidth);
    GET_JSON_NAME_VALUE_NOWARN(json, "limitrows", limitrows);
    GET_JSON_NAME_VALUE_NOWARN(json, "limituseellipsis", limituseellipsis);

    // Extract text.value and text.script from the "text" sub-object
    if (json.contains("text") && ! json.at("text").is_null()) {
        const auto& jText = json.at("text");
        if (jText.is_object()) {
            GET_JSON_NAME_VALUE_NOWARN(jText, "value", textValue);
            GET_JSON_NAME_VALUE_NOWARN(jText, "script", textScript);
            if (jText.contains("scriptproperties"))
                textScriptProperties = jText.at("scriptproperties").dump();
        } else if (jText.is_string()) {
            textValue = jText.get<std::string>();
        }
    }

    if (json.contains("effects")) {
        AppendParsedEffects(json.at("effects"), vfs, effects, id);
    }

    LOG_INFO("WPTextObject: id=%d name='%s' font='%s' pointsize=%.1f text='%s'",
             id,
             name.c_str(),
             font.c_str(),
             pointsize,
             textValue.c_str());
    return true;
}
