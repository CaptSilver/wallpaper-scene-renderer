#pragma once
#include "Scene/Scene.h"
#include "Scene/SceneMaterial.h"
#include "Scene/SceneMesh.h"

#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace wallpaper
{

// A script's play/pause/stop request for one keyframed effect constant.
// `uniform` is the constant's author-facing name; the GLSL name matches too.
struct EffectAnimCommand {
    i32         layerId { -1 };
    i32         effectIdx { -1 }; // scene.json effects-array index, as scripts count
    std::string uniform;
    std::string cmd;
};

// Advances every keyframed effect constant by `dt` seconds and writes the ones
// that moved into their material, flagged dirty so the next frame uploads them.
inline void TickEffectUniformAnimations(std::vector<Scene::EffectUniformAnimation>& anims,
                                        double                                      dt) {
    for (auto& a : anims) {
        SceneMaterial* material = a.mesh ? a.mesh->Material() : nullptr;
        if (material == nullptr || ! TickConstantAnimation(a.anim, dt)) continue;
        material->customShader.constValues[a.uniform] = a.anim.value;
        material->customShader.constValuesDirty       = true;
    }
}

// Applies script commands to the constants they address.  Scripts cannot
// otherwise reach these animations, so a start-paused fade (a media-cover
// crossfade) would hold its first keyframe forever.  After any command the
// current value is written to the material and flagged dirty, so a stop shows
// the rewound frame even though nothing is playing to move it.  Returns how
// many play/pause/stop commands matched no constant, so the caller can report
// a script addressing an effect index the parser never recorded; `misses`, when
// given, receives those commands.
inline i32 ApplyEffectAnimCommands(std::vector<Scene::EffectUniformAnimation>& anims,
                                   const std::vector<EffectAnimCommand>&       cmds,
                                   std::vector<EffectAnimCommand>*             misses = nullptr) {
    i32 unmatched = 0;
    for (const auto& c : cmds) {
        if (c.cmd != "play" && c.cmd != "pause" && c.cmd != "stop") continue;
        bool matched = false;
        for (auto& a : anims) {
            if (a.layerId != c.layerId || a.effectIdx != c.effectIdx) continue;
            if (a.constName != c.uniform && a.uniform != c.uniform) continue;
            matched = true;
            for (auto& [channel, track] : a.anim.tracks) {
                ApplyPropertyAnimCommand(track, c.cmd);
                if (channel < a.anim.value.size())
                    a.anim.value[channel] = ComposePropertyAnimation(track, track.time);
            }
            SceneMaterial* material = a.mesh ? a.mesh->Material() : nullptr;
            if (material == nullptr) continue;
            material->customShader.constValues[a.uniform] = a.anim.value;
            material->customShader.constValuesDirty       = true;
        }
        if (! matched) {
            ++unmatched;
            if (misses) misses->push_back(c);
        }
    }
    return unmatched;
}

// Says whether a missed command is the first for its (layer, effect, uniform),
// so a script that fires the same dead command every tick logs it once.
class EffectAnimMissLog {
public:
    bool firstMiss(const EffectAnimCommand& c) {
        return m_seen.emplace(c.layerId, c.effectIdx, c.uniform).second;
    }

    // A new scene has its own tracks, so a miss it repeats is news again.
    void clear() { m_seen.clear(); }

private:
    std::set<std::tuple<i32, i32, std::string>> m_seen;
};

} // namespace wallpaper
