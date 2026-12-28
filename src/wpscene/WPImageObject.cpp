#include "WPImageObject.h"
#include "WPAnimationJson.h"
#include "WPUserProperties.hpp"
#include "Utils/Logging.h"
#include "Fs/VFS.h"

#include <sstream>

using namespace wallpaper::wpscene;

namespace
{
// An image's `visible` is re-resolved at runtime for a bound property, so the
// read is not a parse-time use.  Parsing still routes a layer that starts
// hidden to an offscreen target, which the runtime path never undoes; the
// property name is kept so the parser can count that as baked in.
void readVisible(const nlohmann::json& json, bool& visible, std::string& visibleUserProp) {
    GET_JSON_NAME_VALUE_LIVE_NOWARN(json, "visible", visible);
    if (json.contains("visible"))
        visibleUserProp = wallpaper::UserPropertyNameOf(json.at("visible"));
}

// Parse color field: may be a simple vec3 array or an object with {script, scriptproperties, value}
void ParseColorField(const nlohmann::json& json, std::array<float, 3>& color,
                     std::string& colorScript, std::string& colorScriptProperties, int32_t id) {
    if (json.contains("color") && json.at("color").is_object() &&
        json.at("color").contains("script")) {
        const auto& colorObj = json.at("color");
        if (colorObj.contains("script") && colorObj.at("script").is_string())
            colorScript = colorObj.at("script").get<std::string>();
        if (colorObj.contains("scriptproperties"))
            colorScriptProperties = colorObj.at("scriptproperties").dump();
        if (colorObj.contains("value") && colorObj.at("value").is_string()) {
            std::istringstream iss(colorObj.at("value").get<std::string>());
            iss >> color[0] >> color[1] >> color[2];
        }
        LOG_INFO("color script on id=%d (len=%zu)", id, colorScript.size());
    } else {
        GET_JSON_NAME_VALUE_NOWARN(json, "color", color);
    }
}
} // namespace

bool WPEffectCommand::FromJson(const nlohmann::json& json) {
    GET_JSON_NAME_VALUE(json, "command", command);
    GET_JSON_NAME_VALUE(json, "target", target);
    GET_JSON_NAME_VALUE(json, "source", source);
    return true;
}

bool WPEffectFbo::FromJson(const nlohmann::json& json) {
    GET_JSON_NAME_VALUE(json, "name", name);
    GET_JSON_NAME_VALUE(json, "format", format);

    GET_JSON_NAME_VALUE(json, "scale", scale);
    if (scale == 0) {
        LOG_ERROR("fbo scale can't be 0");
        scale = 1;
    }
    return true;
}

// Define and initialize the static property
const std::unordered_set<std::string> WPImageEffect::BLACKLISTED_WORKSHOP_EFFECTS = {
    // (empty) Mechanism retained for any effect that genuinely must be
    // suppressed.  "2799421411" (Audio Responsive Oscilloscope) was previously
    // listed for a Vulkan deadlock; re-enabled after the renderer's sync/
    // render-graph fixes — verified to render without deadlock (2992803622).
    // NOTE: blacklisting forces visible=false, which the effect loader skips
    // and *compacts* the loaded index, while shader-value scripts key on the
    // JSON effect index — so a blacklisted effect silently breaks the alpha/
    // uniform scripts of every effect after it on the same layer.
};

bool WPImageEffect::IsEffectBlacklisted(const std::string& filePath) {
    std::filesystem::path path(filePath);
    // Check if the path has a parent path
    if (path.has_parent_path()) {
        path = path.parent_path();
        if (path.has_parent_path()) {
            std::string effectId = path.parent_path().filename().string();
            return WPImageEffect::BLACKLISTED_WORKSHOP_EFFECTS.find(effectId) !=
                   WPImageEffect::BLACKLISTED_WORKSHOP_EFFECTS.end();
        }
    }
    return false;
}

bool WPImageEffect::FromJson(const nlohmann::json& json, fs::VFS& vfs) {
    std::string filePath;
    GET_JSON_NAME_VALUE(json, "file", filePath);
    GET_JSON_NAME_VALUE_LIVE_NOWARN(json, "visible", visible);
    if (this->IsEffectBlacklisted(filePath)) {
        // hide blacklisted effects
        visible = false;
    } else if (json.contains("visible") && json.at("visible").is_object()) {
        const auto& vis = json.at("visible");
        if (vis.contains("user")) {
            userVisibleRawJson = vis.dump();
        } else if (vis.contains("script") && vis.at("script").is_string()) {
            visibleScript = vis.at("script").get<std::string>();
            if (vis.contains("scriptproperties"))
                visibleScriptProperties = vis.at("scriptproperties").dump();
        }
    }
    nlohmann::json jEffect;
    if (! PARSE_JSON(fs::GetFileContentBounded(vfs, "/assets/" + filePath, kMaxJsonBytes), jEffect))
        return false;
    if (! FromFileJson(jEffect, vfs)) return false;

    // Preserve an editor-assigned effect name from scene.json over the
    // localization key in effect.json (e.g. "Shake_Glitch_3" over
    // "ui_editor_effect_shake_title"); empty/missing keeps the file name.
    std::string sceneName;
    GET_JSON_NAME_VALUE_NOWARN(json, "name", sceneName);
    if (! sceneName.empty()) {
        name = std::move(sceneName);
    }

    if (json.contains("passes")) {
        const auto& jPasses = json.at("passes");
        if (jPasses.size() > passes.size()) {
            LOG_ERROR("passes is not injective");
            return false;
        }
        int32_t i = 0;
        for (const auto& jP : jPasses) {
            WPMaterialPass pass;
            pass.FromJson(jP);
            passes[i++].Update(pass);
        }
    }
    return true;
}

void WPImageEffect::MarkLoadFailed() {
    loadFailed = true;
    visible    = false;
    userVisibleRawJson.clear();
    visibleScript.clear();
    visibleScriptProperties.clear();
    materials.clear();
    passes.clear();
    commands.clear();
    fbos.clear();
}

void wallpaper::wpscene::AppendParsedEffects(const nlohmann::json&       effectsArray,
                                             wallpaper::fs::VFS&         vfs,
                                             std::vector<WPImageEffect>& out, int32_t objId) {
    for (const auto& jE : effectsArray) {
        WPImageEffect eff;
        if (! eff.FromJson(jE, vfs)) {
            std::string file;
            GET_JSON_NAME_VALUE_NOWARN(jE, "file", file);
            LOG_ERROR("object %d: effect '%s' failed to load, drawing the layer without it",
                      objId,
                      file.c_str());
            eff.MarkLoadFailed();
        }
        out.push_back(std::move(eff));
    }
}

bool WPImageEffect::FromFileJson(const nlohmann::json& json, fs::VFS& vfs) {
    GET_JSON_NAME_VALUE(json, "name", name);
    if (json.contains("fbos")) {
        for (auto& jF : json.at("fbos")) {
            WPEffectFbo fbo;
            fbo.FromJson(jF);
            fbos.push_back(std::move(fbo));
        }
    }
    if (json.contains("passes")) {
        const auto& jEPasses = json.at("passes");
        bool        compose { false };
        for (const auto& jP : jEPasses) {
            if (! jP.contains("material")) {
                if (jP.contains("command")) {
                    WPEffectCommand cmd;
                    cmd.FromJson(jP);
                    cmd.afterpos = passes.size();
                    commands.push_back(cmd);
                    continue;
                }
                LOG_ERROR("no material in effect pass");
                return false;
            }
            std::string matPath;
            GET_JSON_NAME_VALUE(jP, "material", matPath);
            nlohmann::json jMat;
            if (! PARSE_JSON(fs::GetFileContentBounded(vfs, "/assets/" + matPath, kMaxJsonBytes),
                             jMat))
                return false;
            WPMaterial material;
            material.FromJson(jMat);
            materials.push_back(std::move(material));
            WPMaterialPass pass;
            pass.FromJson(jP);
            passes.push_back(std::move(pass));
            if (jP.contains("compose")) GET_JSON_NAME_VALUE(jP, "compose", compose);
        }
        if (compose) {
            if (passes.size() != 2) {
                LOG_ERROR("effect compose option error");
                return false;
            }
            WPEffectFbo fbo;
            {
                fbo.name  = "_rt_FullCompoBuffer1";
                fbo.scale = 1;
            }
            fbos.push_back(fbo);
            passes.at(0).bind.push_back({ "previous", 0 });
            passes.at(0).target = "_rt_FullCompoBuffer1";
            passes.at(1).bind.push_back({ "_rt_FullCompoBuffer1", 0 });
        }
    } else {
        LOG_ERROR("no passes in effect file");
        return false;
    }
    return true;
}

bool WPImageObject::FromJson(const nlohmann::json& json, fs::VFS& vfs) {
    return FromJson(json, vfs, nullptr);
}

bool WPImageObject::LoadModelJson(const std::string& imagePath, fs::VFS& vfs, ModelJson& out) {
    // Font-extension files (.ttf / .otf) referenced via the `image` slot
    // are an author-side schema bug — fonts should be referenced as text-
    // layer attributes, not image-object materials.  Driver: Uncle Panda
    // (3544533690) ships 20+ such mis-references.  Skip silently before
    // PARSE_JSON so its own ERROR log doesn't fire either; the wallpaper
    // stays renderable for everything that ISN'T a stray font object.
    {
        auto is_font_path = [](const std::string& p) {
            for (const char* ext : { ".ttf", ".otf", ".TTF", ".OTF" })
                if (p.size() >= 4 && p.compare(p.size() - 4, 4, ext) == 0) return true;
            return false;
        };
        if (is_font_path(imagePath)) {
            LOG_INFO("skipping font-as-image reference: %s (author schema bug)", imagePath.c_str());
            return false;
        }
    }
    if (! PARSE_JSON(fs::GetFileContentBounded(vfs, "/assets/" + imagePath, kMaxJsonBytes),
                     out.image)) {
        LOG_ERROR("Can't load image json: %s", imagePath.c_str());
        return false;
    }
    if (! out.image.contains("material")) {
        LOG_INFO("image object no material");
        return false;
    }
    std::string matPath;
    GET_JSON_NAME_VALUE(out.image, "material", matPath);
    if (! PARSE_JSON(fs::GetFileContentBounded(vfs, "/assets/" + matPath, kMaxJsonBytes),
                     out.material)) {
        LOG_ERROR("Can't load material json: %s", matPath.c_str());
        return false;
    }
    return true;
}

bool WPImageObject::FromJson(const nlohmann::json& json, fs::VFS& vfs, const ModelJson* model) {
    // Shape-quad objects: procedural effect quads with no image file
    if (json.contains("shape") && ! json.contains("image")) {
        std::string shape;
        GET_JSON_NAME_VALUE(json, "shape", shape);
        if (shape != "quad") {
            LOG_ERROR("unsupported shape type: %s", shape.c_str());
            return false;
        }

        GET_JSON_NAME_VALUE_NOWARN(json, "id", id);
        GET_JSON_NAME_VALUE_NOWARN(json, "name", name);
        readVisible(json, visible, visibleUserProp);
        GET_JSON_NAME_VALUE_NOWARN(json, "disablepropagation", disablepropagation);
        // Combo condition-based visibility: {"user": {"condition": "X", "name": "prop"}}
        // These are mutually exclusive character selectors that must stay in the
        // main render graph (not offscreen) so they can be toggled at runtime.
        if (json.contains("visible") && json.at("visible").is_object() &&
            json.at("visible").contains("user") && json.at("visible").at("user").is_object() &&
            json.at("visible").at("user").contains("condition"))
            visibleIsComboSelector = true;
        GET_JSON_NAME_VALUE_NOWARN(json, "perspective", perspective);
        GET_JSON_NAME_VALUE_NOWARN(json, "parent", parent_id);
        GET_JSON_NAME_VALUE_NOWARN(json, "origin", origin);
        GET_JSON_NAME_VALUE_NOWARN(json, "scale", scale);
        GET_JSON_NAME_VALUE_NOWARN(json, "angles", angles);
        GET_JSON_NAME_VALUE_NOWARN(json, "parallaxDepth", parallaxDepth);
        ParseColorField(json, color, colorScript, colorScriptProperties, id);
        GET_JSON_NAME_VALUE_NOWARN(json, "alpha", alpha);
        GET_JSON_NAME_VALUE_NOWARN(json, "brightness", brightness);
        GET_JSON_NAME_VALUE_NOWARN(json, "colorBlendMode", colorBlendMode);

        if (json.contains("size")) {
            GET_JSON_NAME_VALUE(json, "size", size);
        }
        // else keep default (2,2) — ParseImageObj will override with ortho size

        // Synthetic material: genericimage2, translucent blend.
        material.shader = "genericimage2";

        LOG_INFO("shape-quad object id=%d name='%s'", id, name.c_str());

        if (json.contains("effects")) {
            AppendParsedEffects(json.at("effects"), vfs, effects, id);
        }
        // Shape-quad effects with DIRECTDRAW=1 (e.g. effects/lightshafts in
        // 3287715210) have shaders that already premultiply the output RGB
        // by the mask/alpha and the inner ApplyBlending often resolves to
        // additive math (BLENDMODE=31 → `A + B*opacity`).  The straight-
        // alpha Translucent blend then re-multiplies by alpha producing
        // `fx² * fxColor` AND darkens the background by `(1-fx)` — rays
        // appear as dim/dark stripes instead of the authored bright beams.
        // Switch the synthetic material to additive so the final composite
        // uses `src + dst` and preserves both the authored ray brightness
        // and the background.  The lightshafts/lensflare/motionblur effect
        // family all share this DIRECTDRAW + procedural shape-quad pattern.
        for (const auto& eff : effects) {
            bool eff_uses_directdraw = false;
            for (const auto& pass : eff.passes) {
                auto it = pass.combos.find("DIRECTDRAW");
                if (it != pass.combos.end() && it->second != 0) {
                    eff_uses_directdraw = true;
                    break;
                }
            }
            if (eff_uses_directdraw) {
                // Only override the default translucent blend.  WPMaterial
                // defaults `blending` to "translucent" and the shape-quad
                // branch above doesn't touch it, so this guard is a no-op
                // today — but it keeps a future shape-quad path that pre-sets
                // a non-default blend (e.g. "normal" for a custom effect)
                // from being silently clobbered.
                if (material.blending == "translucent") {
                    material.blending = "additive";
                }
                break;
            }
        }
        if (json.contains("config")) {
            const auto& jConf = json.at("config");
            GET_JSON_NAME_VALUE_NOWARN(jConf, "passthrough", config.passthrough);
        }
        if (json.contains("dependencies") && json.at("dependencies").is_array()) {
            for (const auto& jD : json.at("dependencies")) {
                if (jD.is_number_integer()) dependencies.push_back(jD.get<int32_t>());
            }
        }
        return true;
    }

    GET_JSON_NAME_VALUE(json, "image", image);
    readVisible(json, visible, visibleUserProp);
    GET_JSON_NAME_VALUE_NOWARN(json, "disablepropagation", disablepropagation);
    if (json.contains("visible") && json.at("visible").is_object() &&
        json.at("visible").contains("user") && json.at("visible").at("user").is_object() &&
        json.at("visible").at("user").contains("condition"))
        visibleIsComboSelector = true;
    GET_JSON_NAME_VALUE_NOWARN(json, "perspective", perspective);
    GET_JSON_NAME_VALUE_NOWARN(json, "alignment", alignment);
    GET_JSON_NAME_VALUE_NOWARN(json, "attachment", attachment);
    ModelJson localModel;
    if (model == nullptr) {
        if (! LoadModelJson(image, vfs, localModel)) return false;
        model = &localModel;
    }
    const nlohmann::json& jImage = model->image;
    GET_JSON_NAME_VALUE_NOWARN(jImage, "fullscreen", fullscreen);
    GET_JSON_NAME_VALUE_NOWARN(jImage, "projectlayer", projectlayer);
    GET_JSON_NAME_VALUE_NOWARN(jImage, "autosize", autosize);
    GET_JSON_NAME_VALUE_NOWARN(jImage, "solidlayer", solidlayer);
    // 360° skybox flag — both the model JSON and the scene-level object can
    // tag a layer.  The scene-level flag wins if both are set so authors can
    // opt in without re-publishing the model.
    GET_JSON_NAME_VALUE_NOWARN(jImage, "is_skybox", is_skybox);
    GET_JSON_NAME_VALUE_NOWARN(json, "is_skybox", is_skybox);
    GET_JSON_NAME_VALUE_NOWARN(json, "name", name);
    GET_JSON_NAME_VALUE_NOWARN(json, "id", id);
    GET_JSON_NAME_VALUE_NOWARN(json, "parent", parent_id);
    GET_JSON_NAME_VALUE_NOWARN(json, "colorBlendMode", colorBlendMode);
    GET_JSON_NAME_VALUE_NOWARN(json, "copybackground", copybackground);
    if (! fullscreen) {
        GET_JSON_NAME_VALUE(json, "origin", origin);
        GET_JSON_NAME_VALUE(json, "angles", angles);
        GET_JSON_NAME_VALUE(json, "scale", scale);
        GET_JSON_NAME_VALUE_NOWARN(json, "parallaxDepth", parallaxDepth);
        // GET_JSON_NAME_VALUE keeps only the static `value` of an object-wrapped
        // origin/scale/angles; the c0/c1/c2 keyframe tracks are parsed here so
        // tickPropertyAnimations can drive the node transform.
        ParseTransformAnimations(json, origin, scale, angles, propertyAnimations);
        if (jImage.contains("width")) {
            int32_t w, h;
            GET_JSON_NAME_VALUE(jImage, "width", w);
            GET_JSON_NAME_VALUE(jImage, "height", h);
            size     = { (float)w, (float)h };
            autosize = false; // explicit dimensions win
        } else if (json.contains("size")) {
            GET_JSON_NAME_VALUE(json, "size", size);
            autosize = false; // scene-level size wins
        } else if (autosize) {
            // Leave size at default (2,2); ParseImageObj resolves from the
            // first texture's sprite frame dimensions.
        } else {
            size = { origin.at(0) * 2, origin.at(1) * 2 };
        }
    }
    GET_JSON_NAME_VALUE_NOWARN(jImage, "nopadding", nopadding);
    ParseColorField(json, color, colorScript, colorScriptProperties, id);
    GET_JSON_NAME_VALUE_NOWARN(json, "alpha", alpha);
    ParseAlphaAnimation(json, alpha, propertyAnimations);
    GET_JSON_NAME_VALUE_NOWARN(json, "brightness", brightness);

    GET_JSON_NAME_VALUE_NOWARN(jImage, "puppet", puppet);
    material.FromJson(model->material);
    // Per-object "instance" override: 24 app-launcher icons in a single
    // wallpaper all point at the same model file and differ ONLY through
    // this block (each names its own icon via usertextures) -- without it
    // every launcher renders the model's shared default icon. It carries
    // the identical {combos, textures, usertextures} shape a pass override
    // already does, so parse it as one and reuse WPMaterial::MergePass
    // rather than hand-rolling a second overlay rule.
    if (json.contains("instance") && json.at("instance").is_object()) {
        WPMaterialPass instanceOverride;
        instanceOverride.FromJson(json.at("instance"));
        material.MergePass(instanceOverride);
    }
    if (json.contains("effects")) {
        AppendParsedEffects(json.at("effects"), vfs, effects, id);
    }
    if (json.contains("animationlayers")) {
        for (const auto& jLayer : json.at("animationlayers")) {
            WPPuppetLayer::AnimationLayer layer;
            GET_JSON_NAME_VALUE(jLayer, "animation", layer.id);
            GET_JSON_NAME_VALUE(jLayer, "blend", layer.blend);
            GET_JSON_NAME_VALUE(jLayer, "rate", layer.rate);
            GET_JSON_NAME_VALUE_NOWARN(jLayer, "visible", layer.visible);
            GET_JSON_NAME_VALUE_NOWARN(jLayer, "additive", layer.additive);
            puppet_layers.push_back(layer);
        }
    }
    if (json.contains("config")) {
        const auto& jConf = json.at("config");
        GET_JSON_NAME_VALUE_NOWARN(jConf, "passthrough", config.passthrough);
    }
    if (json.contains("dependencies") && json.at("dependencies").is_array()) {
        for (const auto& jD : json.at("dependencies")) {
            if (jD.is_number_integer()) dependencies.push_back(jD.get<int32_t>());
        }
    }
    return true;
}
