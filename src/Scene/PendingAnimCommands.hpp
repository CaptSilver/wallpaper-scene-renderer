#pragma once
#include "EffectUniformAnimation.hpp"
#include "Scene/Scene.h"
#include "WPPropertyAnimation.h"

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace wallpaper
{

// Script play/pause/stop requests waiting for the render thread: one queue for
// node property animations, one for keyframed effect constants.  Scripts push
// from another thread; the render thread drains each tick.
class PendingAnimCommands {
public:
    struct PropertyCmd {
        i32         nodeId;
        std::string name;
        std::string cmd;
    };

    void pushProperty(i32 nodeId, const std::string& name, const std::string& cmd) {
        std::lock_guard<std::mutex> lock(m_prop_mutex);
        m_prop.push_back({ nodeId, name, cmd });
    }

    void pushEffect(i32 nodeId, i32 effectIdx, const std::string& uniform, const std::string& cmd) {
        std::lock_guard<std::mutex> lock(m_effect_mutex);
        m_effect.push_back({ nodeId, effectIdx, uniform, cmd });
    }

    // Drains the property queue whether or not `anims` has entries: a scene
    // with no node animations would otherwise keep every command forever.
    // Commands that match no animation are dropped.
    void applyProperty(std::unordered_map<i32, std::vector<PropertyAnimation>>& anims) {
        std::vector<PropertyCmd> cmds;
        {
            std::lock_guard<std::mutex> lock(m_prop_mutex);
            cmds.swap(m_prop);
        }
        for (const auto& c : cmds) {
            auto it = anims.find(c.nodeId);
            if (it == anims.end()) continue;
            for (auto& a : it->second) {
                if (a.name != c.name) continue;
                ApplyPropertyAnimCommand(a, c.cmd);
                break;
            }
        }
    }

    // Applies the effect queue and returns the misses not reported before, so
    // the caller logs each dead (layer, effect, uniform) once.
    std::vector<EffectAnimCommand> applyEffect(std::vector<Scene::EffectUniformAnimation>& anims) {
        std::vector<EffectAnimCommand> cmds;
        {
            std::lock_guard<std::mutex> lock(m_effect_mutex);
            cmds.swap(m_effect);
        }
        std::vector<EffectAnimCommand> fresh;
        if (cmds.empty()) return fresh;
        std::vector<EffectAnimCommand> misses;
        ApplyEffectAnimCommands(anims, cmds, &misses);
        for (auto& m : misses) {
            if (m_miss_log.firstMiss(m)) fresh.push_back(std::move(m));
        }
        return fresh;
    }

    // Called when a new scene replaces the current one: commands aimed at the
    // old scene must not start a same-named animation in the next.
    void reset() {
        {
            std::lock_guard<std::mutex> lock(m_prop_mutex);
            m_prop.clear();
        }
        std::lock_guard<std::mutex> lock(m_effect_mutex);
        m_effect.clear();
        m_miss_log.clear();
    }

private:
    mutable std::mutex             m_prop_mutex;
    std::vector<PropertyCmd>       m_prop;
    mutable std::mutex             m_effect_mutex;
    std::vector<EffectAnimCommand> m_effect;
    // Render thread only; m_effect_mutex does not cover it.
    EffectAnimMissLog m_miss_log;
};

} // namespace wallpaper
