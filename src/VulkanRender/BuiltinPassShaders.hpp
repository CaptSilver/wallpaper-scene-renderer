#pragma once

#include "Vulkan/ShaderComp.hpp"
#include "Utils/Logging.h"

#include <array>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace wallpaper
{
namespace vulkan
{

inline constexpr std::string_view kFinPassVertCode = R"(#version 320 es
layout(location = 0) in vec3 Position;
layout(location = 1) in vec2 Texcoord;
layout(location = 0) out vec2 v_Texcoord;

void main()
{
	v_Texcoord = Texcoord;
	gl_Position = vec4(Position, 1.0);
}
)";

inline constexpr std::string_view kFinPassFragSdrCode = R"(#version 320 es
precision highp float;
layout(location = 0) in vec2 v_Texcoord;
layout(location = 0) out vec4 out_FragColor;

// 0 is global ublock
layout(binding = 1) uniform sampler2D u_Texture;

// IEC 61966-2-1 sRGB encode (linear → display-encoded).  Matches the curve
// the swapchain colorspace tag (SRGB_NONLINEAR_KHR / Qt SceneGraph) expects:
// without this, linear RT data is interpreted by the compositor as already-
// encoded sRGB and displays ~38% darker in midtones.
vec3 srgb_encode(vec3 v)
{
	v = max(v, vec3(0.0));
	vec3 lo = v * 12.92;
	vec3 hi = 1.055 * pow(v, vec3(1.0/2.4)) - 0.055;
	return mix(lo, hi, step(vec3(0.0031308), v));
}

void main()
{
	vec3 hdr = texture(u_Texture, v_Texcoord).rgb;
	// Compose pass (combine_hdr) clamps to [0,1] linear when bloom is active;
	// for non-bloom HDR scenes the data is unbounded linear, so saturate
	// caps the upper end (hard clip — A2's full mip-chain bloom will absorb
	// the energy properly).  Then sRGB-encode for display.
	out_FragColor = vec4(srgb_encode(clamp(hdr, vec3(0.0), vec3(1.0))), 1.0);
}
)";

inline constexpr std::string_view kFinPassFragHdrCode = R"(#version 320 es
precision mediump float;
layout(location = 0) in vec2 v_Texcoord;
layout(location = 0) out vec4 out_FragColor;

// 0 is global ublock
layout(binding = 1) uniform sampler2D u_Texture;

void main()
{
	out_FragColor = vec4(texture(u_Texture, v_Texcoord).rgb, 1.0);
}
)";

// Fullscreen quad.  Position is clip-space NDC; the vertex shader reconstructs a
// world-space view direction from it via invViewProj.  Texcoord carries the raw
// NDC so the reconstruction has the [-1,1] range regardless of the y-flip the
// viewport applies.
inline constexpr std::string_view kSkyboxVertCode = R"(#version 320 es
layout(location = 0) in vec3 Position;
layout(location = 1) in vec2 Texcoord;
layout(location = 0) out vec3 v_WorldDir;

layout(binding = 0) uniform UBO {
    mat4 invViewProj;
    float yawRad;
    float _pad0;
    float _pad1;
    float _pad2;
} ubo;

void main()
{
    gl_Position = vec4(Position, 1.0);

    // Reconstruct a world direction from the NDC position on the far plane.
    // For Increment A invViewProj is identity, so this is a static background;
    // a later increment feeds the scene camera's inverse view-projection.
    vec4 farPoint = ubo.invViewProj * vec4(Position.xy, 1.0, 1.0);
    vec3 dir = farPoint.xyz / farPoint.w;

    // Constant yaw spin about the world up axis (yawRad = 0 in Increment A).
    float s = sin(ubo.yawRad);
    float c = cos(ubo.yawRad);
    mat3 yaw = mat3(c, 0.0, -s,
                    0.0, 1.0, 0.0,
                    s, 0.0, c);
    v_WorldDir = yaw * dir;
}
)";

// Equirectangular sampling: mirror of SkyboxMath.hpp equirectUV so the
// device-free unit tests pin the exact math the GPU runs.
//   u = atan(dir.x, dir.z) / (2π) + 0.5
//   v = acos(clamp(dir.y, -1, 1)) / π
inline constexpr std::string_view kSkyboxFragCode = R"(#version 320 es
precision highp float;
layout(location = 0) in vec3 v_WorldDir;
layout(location = 0) out vec4 out_FragColor;

layout(binding = 1) uniform sampler2D u_Pano;

const float PI = 3.14159265358979323846;

void main()
{
    vec3 dir = normalize(v_WorldDir);
    float u = atan(dir.x, dir.z) * (1.0 / (2.0 * PI)) + 0.5;
    float v = acos(clamp(dir.y, -1.0, 1.0)) * (1.0 / PI);
    out_FragColor = vec4(texture(u_Pano, vec2(u, v)).rgb, 1.0);
}
)";

inline ShaderCompOpt BuiltinPassShaderCompOpt() {
    ShaderCompOpt opt;
    opt.client_ver             = glslang::EShTargetVulkan_1_1;
    opt.relaxed_errors_glsl    = true;
    opt.relaxed_rules_vulkan   = true;
    opt.suppress_warnings_glsl = true;
    return opt;
}

inline bool CompileBuiltinPassShaders(std::string_view pass_name, std::string_view vert_src,
                                      std::string_view frag_src, std::vector<Uni_ShaderSpv>& spvs) {
    const ShaderCompOpt           opt = BuiltinPassShaderCompOpt();
    std::array<ShaderCompUnit, 2> units {
        ShaderCompUnit { EShLangVertex, std::string(vert_src) },
        ShaderCompUnit { EShLangFragment, std::string(frag_src) },
    };
    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(GlslangSerialiseMutex());
        ok = CompileAndLinkShaderUnits(units, opt, spvs);
    }
    if (! ok) {
        spvs.clear();
        LOG_ERROR(
            "%.*s: shader compile failed", static_cast<int>(pass_name.size()), pass_name.data());
        return false;
    }
    return true;
}

} // namespace vulkan
} // namespace wallpaper
