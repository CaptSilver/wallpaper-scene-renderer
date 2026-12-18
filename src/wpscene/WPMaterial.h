#pragma once
#include "WPPropertyAnimation.h"
#include "WPJson.hpp"
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
#include <cstdint>

namespace wallpaper
{
namespace wpscene
{

class WPMaterialPassBindItem {
public:
    bool        FromJson(const nlohmann::json&);
    std::string name;
    int32_t     index { -1 };
};

// One slot of a pass's `usertextures` array, index-aligned with `textures`.
// Shipped scenes use two shapes for a non-null entry: a bare string
// reference (e.g. "usertexture2", an app-launcher's custom-icon slot — `type`
// stays empty) and a `{"name":..., "type":...}` object (e.g.
// {"name":"$mediaThumbnail","type":"system"}, the now-playing album-art
// slot). A null entry (or the type default-constructed) parses to an empty
// `name`, matching how a null `textures` entry becomes an empty string:
// "no override for this slot".
class WPMaterialPassUserTexture {
public:
    bool        FromJson(const nlohmann::json&);
    std::string name;
    std::string type;
};

class WPMaterialPass {
public:
    bool                                                FromJson(const nlohmann::json&);
    void                                                Update(const WPMaterialPass&);
    std::vector<std::string>                            textures;
    std::vector<WPMaterialPassUserTexture>              usertextures;
    std::unordered_map<std::string, int32_t>            combos;
    std::unordered_map<std::string, std::vector<float>> constantshadervalues;
    // Keyframed constants, by the same name as their constantshadervalues entry.
    std::unordered_map<std::string, ConstantAnimation> constantAnimations;
    // Shader constant name → user property that drives it (inline {"user": ...} values).
    std::unordered_map<std::string, std::string> userShaderBindings;
    std::string                                  target;
    std::vector<WPMaterialPassBindItem>          bind;
};

class WPMaterial {
public:
    bool                                                FromJson(const nlohmann::json&);
    void                                                MergePass(const WPMaterialPass&);
    std::string                                         blending { "translucent" };
    std::string                                         cullmode { "nocull" };
    std::string                                         shader;
    std::string                                         depthtest { "disabled" };
    std::string                                         depthwrite { "disabled" };
    std::vector<std::string>                            textures;
    std::vector<WPMaterialPassUserTexture>              usertextures;
    std::unordered_map<std::string, int32_t>            combos;
    std::unordered_map<std::string, std::vector<float>> constantshadervalues;
    std::unordered_map<std::string, ConstantAnimation>  constantAnimations;

    // Maps shader constant name → user property name (from usershadervalues and inline
    // {"user": ...} constants). Keyed by constant because one property may drive several.
    std::unordered_map<std::string, std::string> userShaderBindings;

    bool use_puppet { false };
};

} // namespace wpscene
} // namespace wallpaper
