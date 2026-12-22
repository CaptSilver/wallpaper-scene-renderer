#pragma once
// PendingUpdateQueues — the render-thread bridge's pending-update state, lifted
// out of RenderHandler (SceneWallpaper.cpp) so its enqueue/merge/drain semantics
// are unit- and race-testable without a Vulkan link.
//
// It owns the four per-tick mutex groups exactly as the live queue did:
//   - m_text_mutex     : text / pointsize / text-style updates
//   - m_color_mutex    : per-layer colour-script writes
//   - m_property_mutex : transform / visible / alpha / particle-rate / effect
//                        visibility / material writes / sprite frame, plus all
//                        scene-level optionals (clear/bloom/camera/ambient/
//                        skylight) and the light vectors.
//   - m_system_texture_mutex : keyed image reuploads for the "Now Playing"
//                        system textures ($mediaThumbnail /
//                        $mediaPreviousThumbnail). Last-write-wins per key,
//                        same as every other group here -- the GUI-thread
//                        crossfade decides which image goes to which key
//                        before this queue ever sees it, so there is nothing
//                        left to merge, only to hand to the render thread.
//
// The setters merge per-tick the same way as before (last-write-wins per key,
// per-field text-style merge, vectors append in order).  Draining stays on the
// caller: withColorLocked / withPropertyLocked / withTextLocked take the group
// mutex and hand the caller mutable refs to that group's maps, so the render
// thread iterates + applies + clears while HOLDING the lock.  The text group
// also offers takeText(), which swaps the maps out so the slow raster and
// upload work runs with no lock held.
//
// Kept GPU-free and decoupled from SceneWallpaper.hpp: applyLayerBatch takes a
// queue-local LayerBatchEntry POD; RenderHandler translates
// SceneWallpaper::LayerBatchUpdate -> LayerBatchEntry at the call boundary.  The
// four scene-level update element structs (CameraLookAtUpdate / LightColorUpdate
// / LightScalarUpdate / LightPositionUpdate) live here since this struct owns
// their vectors/optionals.
#include "Core/Literals.hpp"
#include "Image.hpp"
#include "Scene/TextStyleMerge.hpp"
#include "Scene/TextUploadCommit.hpp"

#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wallpaper
{

class SceneMesh;

struct PendingUpdateQueues {
    PendingUpdateQueues()                                      = default;
    PendingUpdateQueues(const PendingUpdateQueues&)            = delete;
    PendingUpdateQueues& operator=(const PendingUpdateQueues&) = delete;
    PendingUpdateQueues(PendingUpdateQueues&&)                 = delete;
    PendingUpdateQueues& operator=(PendingUpdateQueues&&)      = delete;

    // ── Scene-level update element types (owned by the vectors/optionals) ─────
    struct CameraLookAtUpdate {
        std::array<double, 3> eye, center, up;
    };
    struct LightColorUpdate {
        i32                  index;
        std::array<float, 3> color;
    };
    struct LightScalarUpdate {
        i32   index;
        float value;
    };
    // Holds the mesh, not its material: the queued write must stay valid if the
    // scene that owned the effect is replaced before the render thread drains.
    struct UserPropUniformUpdate {
        std::shared_ptr<SceneMesh> mesh;
        std::string                uniform;
        std::vector<float>         value;
    };
    struct LightPositionUpdate {
        i32                  index;
        std::array<float, 3> position;
    };

    // ── applyLayerBatch input (queue-local; RenderHandler translates from
    //    SceneWallpaper::LayerBatchUpdate).  Flags mirror the JS DIRTY_STRIDE
    //    F_* bitmask. ──────────────────────────────────────────────────────────
    static constexpr u32 F_ORIGIN = 1, F_SCALE = 2, F_ANGLES = 4, F_VISIBLE = 8, F_ALPHA = 16;
    struct LayerBatchEntry {
        i32                  id;
        u32                  flags;
        std::array<float, 3> origin;
        std::array<float, 3> scale;
        std::array<float, 3> angles;
        float                alpha;
        u8                   visible;
    };

    // ── Text group (m_text_mutex) ─────────────────────────────────────────────
    void setTextUpdate(i32 id, const std::string& text) {
        std::lock_guard<std::mutex> lock(m_text_mutex);
        m_pending_text_updates[id] = text;
    }
    void setTextPointsize(i32 id, float pointsize) {
        std::lock_guard<std::mutex> lock(m_text_mutex);
        m_pending_pointsize_updates[id] = pointsize;
    }
    void setTextStyle(i32 id, std::string halign, std::string valign, std::string fontName) {
        std::lock_guard<std::mutex> lock(m_text_mutex);
        mergeTextStyle(m_pending_text_style_updates[id], halign, valign, fontName);
    }

    // ── Color group (m_color_mutex) ───────────────────────────────────────────
    void setColorUpdate(i32 id, float r, float g, float b) {
        std::lock_guard<std::mutex> lock(m_color_mutex);
        m_pending_color_updates[id] = { r, g, b };
    }

    // ── System texture group (m_system_texture_mutex) ─────────────────────────
    void setSystemTextureUpdate(std::string key, std::shared_ptr<Image> image) {
        std::lock_guard<std::mutex> lock(m_system_texture_mutex);
        m_pending_system_textures[std::move(key)] = std::move(image);
    }

    // ── Property group (m_property_mutex) ─────────────────────────────────────
    void setNodeTransform(i32 id, const std::string& property, float x, float y, float z) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        auto                        key  = std::make_pair(id, property);
        m_pending_transform_updates[key] = { x, y, z };
    }
    void setNodeVisible(i32 id, bool visible) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_visible_updates[id] = visible;
    }
    void setNodeAlpha(i32 id, float alpha) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_alpha_updates[id] = alpha;
    }
    void setParticleRate(i32 id, float rate) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_particle_rate[id] = rate;
    }
    void setEffectVisible(i32 nodeId, i32 effectIndex, bool visible) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_effect_visible.emplace_back(nodeId, effectIndex, visible);
    }
    void setMaterialValue(i32 nodeId, std::string name, std::vector<float> floats) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_material_values.emplace_back(nodeId, std::move(name), std::move(floats));
    }
    void setEffectMaterialValue(i32 nodeId, i32 effectIdx, std::string name,
                                std::vector<float> floats) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_effect_material_values.emplace_back(
            nodeId, effectIdx, std::move(name), std::move(floats));
    }
    void setUserPropUniform(std::shared_ptr<SceneMesh> mesh, std::string name,
                            std::vector<float> floats) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_user_prop_uniforms.push_back(
            { std::move(mesh), std::move(name), std::move(floats) });
    }
    void setLayerSpriteFrame(i32 nodeId, bool wantsManual, i32 frameIdx) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_sprite_frame[nodeId] = { wantsManual, frameIdx };
    }

    // Scene-level property setters (m_property_mutex)
    void setClearColor(float r, float g, float b) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_clear_color = std::array { r, g, b };
    }
    void setBloomStrength(float v) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_bloom_strength = v;
    }
    void setBloomThreshold(float v) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_bloom_threshold = v;
    }
    void setCameraFov(float v) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_camera_fov = v;
    }
    void setCameraLookAt(float ex, float ey, float ez, float cx, float cy, float cz, float ux,
                         float uy, float uz) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_camera_lookat = CameraLookAtUpdate { { (double)ex, (double)ey, (double)ez },
                                                       { (double)cx, (double)cy, (double)cz },
                                                       { (double)ux, (double)uy, (double)uz } };
    }
    void setAmbientColor(float r, float g, float b) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_ambient_color = std::array { r, g, b };
    }
    void setSkylightColor(float r, float g, float b) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_skylight_color = std::array { r, g, b };
    }
    void setLightColor(i32 index, float r, float g, float b) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_light_colors.push_back({ index, { r, g, b } });
    }
    void setLightRadius(i32 index, float v) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_light_radii.push_back({ index, v });
    }
    void setLightIntensity(i32 index, float v) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_light_intensities.push_back({ index, v });
    }
    void setLightPosition(i32 index, float x, float y, float z) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        m_pending_light_positions.push_back({ index, { x, y, z } });
    }

    // Batched layer-update apply: one property-mutex lock for the whole batch.
    // Unfolds each entry into transform/visible/alpha under the same bitmask the
    // original applyLayerBatch used (F_ORIGIN..F_ALPHA).
    void applyLayerBatch(const std::vector<LayerBatchEntry>& batch) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        for (const auto& e : batch) {
            if (e.flags & F_ORIGIN) {
                m_pending_transform_updates[{ e.id, std::string("origin") }] = { e.origin[0],
                                                                                 e.origin[1],
                                                                                 e.origin[2] };
            }
            if (e.flags & F_SCALE) {
                m_pending_transform_updates[{ e.id, std::string("scale") }] = { e.scale[0],
                                                                                e.scale[1],
                                                                                e.scale[2] };
            }
            if (e.flags & F_ANGLES) {
                m_pending_transform_updates[{ e.id, std::string("angles") }] = { e.angles[0],
                                                                                 e.angles[1],
                                                                                 e.angles[2] };
            }
            if (e.flags & F_VISIBLE) {
                m_pending_visible_updates[e.id] = e.visible != 0;
            }
            if (e.flags & F_ALPHA) {
                m_pending_alpha_updates[e.id] = e.alpha;
            }
        }
    }

    // ── Text drain by swap ────────────────────────────────────────────────────
    // takeText() moves the three text maps out under the lock and returns them,
    // so the render thread can rasterize and upload (FreeType, a queue submit
    // and a device idle) without holding m_text_mutex.  A GUI-thread setter
    // that lands meanwhile fills the now-empty shared maps and is picked up by
    // the next take.
    struct TextBatch {
        std::unordered_map<i32, std::string>            text;
        std::unordered_map<i32, float>                  pointsize;
        std::unordered_map<i32, PendingTextStyleUpdate> style;
    };
    TextBatch takeText() {
        std::lock_guard<std::mutex> lock(m_text_mutex);
        TextBatch                   b;
        b.text.swap(m_pending_text_updates);
        b.pointsize.swap(m_pending_pointsize_updates);
        b.style.swap(m_pending_text_style_updates);
        return b;
    }
    // Puts back text whose upload was refused so the next drain retries it.
    // A write that arrived since takeText() is newer and wins.
    void requeueTextIfAbsent(i32 id, std::string text) {
        std::lock_guard<std::mutex> lock(m_text_mutex);
        m_pending_text_updates.try_emplace(id, std::move(text));
    }

    // ── Drains — caller iterates+applies+clears WHILE HOLDING the group lock ───
    // The color / system-texture / property drains keep the original lock-hold
    // semantics: the caller applies inside the callback, under the group mutex.
    // withTextLocked is the same for the text group, but the render thread uses
    // takeText() instead so it does not hold the lock through GPU work.
    template<class Fn>
    void withTextLocked(Fn&& fn) {
        std::lock_guard<std::mutex> lock(m_text_mutex);
        fn(m_pending_text_updates, m_pending_pointsize_updates, m_pending_text_style_updates);
    }
    template<class Fn>
    void withColorLocked(Fn&& fn) {
        std::lock_guard<std::mutex> lock(m_color_mutex);
        fn(m_pending_color_updates);
    }
    template<class Fn>
    void withSystemTexturesLocked(Fn&& fn) {
        std::lock_guard<std::mutex> lock(m_system_texture_mutex);
        fn(m_pending_system_textures);
    }
    // The property group holds ~18 maps/vectors/optionals; passing the whole
    // queue by ref keeps the moved-in drain body verbatim (q.m_pending_*).
    template<class Fn>
    void withPropertyLocked(Fn&& fn) {
        std::lock_guard<std::mutex> lock(m_property_mutex);
        fn(*this);
    }

    // ── State — public so the withXLocked callbacks (the moved drain bodies)
    //    touch them directly. ────────────────────────────────────────────────
    std::mutex                                      m_text_mutex;
    std::unordered_map<i32, std::string>            m_pending_text_updates;
    std::unordered_map<i32, float>                  m_pending_pointsize_updates;
    std::unordered_map<i32, PendingTextStyleUpdate> m_pending_text_style_updates;

    std::mutex                                    m_color_mutex;
    std::unordered_map<i32, std::array<float, 3>> m_pending_color_updates;

    std::mutex                                              m_system_texture_mutex;
    std::unordered_map<std::string, std::shared_ptr<Image>> m_pending_system_textures;

    std::mutex                                                    m_property_mutex;
    std::map<std::pair<i32, std::string>, std::array<float, 3>>   m_pending_transform_updates;
    std::unordered_map<i32, bool>                                 m_pending_visible_updates;
    std::unordered_map<i32, float>                                m_pending_alpha_updates;
    std::unordered_map<i32, float>                                m_pending_particle_rate;
    std::vector<std::tuple<i32, i32, bool>>                       m_pending_effect_visible;
    std::vector<std::tuple<i32, std::string, std::vector<float>>> m_pending_material_values;
    std::vector<std::tuple<i32, i32, std::string, std::vector<float>>>
                                                  m_pending_effect_material_values;
    std::vector<UserPropUniformUpdate>            m_pending_user_prop_uniforms;
    std::unordered_map<i32, std::pair<bool, i32>> m_pending_sprite_frame;

    std::optional<std::array<float, 3>> m_pending_clear_color;
    std::optional<float>                m_pending_bloom_strength;
    std::optional<float>                m_pending_bloom_threshold;
    std::optional<float>                m_pending_camera_fov;
    std::optional<CameraLookAtUpdate>   m_pending_camera_lookat;
    std::optional<std::array<float, 3>> m_pending_ambient_color;
    std::optional<std::array<float, 3>> m_pending_skylight_color;
    std::vector<LightColorUpdate>       m_pending_light_colors;
    std::vector<LightScalarUpdate>      m_pending_light_radii;
    std::vector<LightScalarUpdate>      m_pending_light_intensities;
    std::vector<LightPositionUpdate>    m_pending_light_positions;
};

// Re-renders the text layers named in `texts`, then the layers whose style or
// point size changed with no new text, and hands refused uploads back to the
// queue.  `texts` is the batch from takeText(); it is consumed.
//
// A refused GPU upload leaves the layer showing its old texture, so the text
// goes back on the queue (and the dirty flags stay set) and the next frame
// tries again.  Dropping it would strand the layer on stale pixels until some
// unrelated text mutation came along.  Refused layers are skipped by the
// style-only pass, which would otherwise draw their OLD text over the retry.
//
// rasterize(layer, text) returns an object whose `image` converts to bool
// (false: nothing to upload); upload(layer, raster) returns whether the pixels
// reached the GPU.  Both are callbacks so the retry bookkeeping is testable
// without a device.
template<class Layers, class Rasterize, class Upload>
void drainTextRasters(PendingUpdateQueues& queues, std::unordered_map<i32, std::string>& texts,
                      Layers& layers, Rasterize&& rasterize, Upload&& upload) {
    std::unordered_map<i32, std::string> refused;
    for (auto it = texts.begin(); it != texts.end(); it = texts.erase(it)) {
        const i32          id      = it->first;
        const std::string& newText = it->second;
        bool               retry   = false;
        for (auto& tl : layers) {
            if (tl.id != id) continue;
            // Re-rasterize if text, pointsize, or style changed
            if (tl.currentText == newText && ! tl.pointsizeDirty && ! tl.textStyleDirty) break;
            auto raster = rasterize(tl, newText);
            if (raster.image) retry = ! commitTextUpload(tl, &newText, upload(tl, raster));
            break;
        }
        if (retry) refused.emplace(id, newText);
    }
    // Style/pointsize-only updates: layers whose style or point size changed
    // but had no pending text update still need a re-render against the
    // existing currentText.  (Without this pass, halign/font/pointsize changes
    // wouldn't manifest until the next text mutation.)
    for (auto& tl : layers) {
        if (! tl.textStyleDirty && ! tl.pointsizeDirty) continue;
        if (refused.count(tl.id) != 0) continue;
        if (tl.currentText.empty()) {
            tl.textStyleDirty = false;
            tl.pointsizeDirty = false;
            continue;
        }
        auto raster = rasterize(tl, tl.currentText);
        // Flags stay set on a refused upload so the next frame re-renders
        // instead of forgetting the change.
        if (raster.image) commitTextUpload(tl, nullptr, upload(tl, raster));
    }
    // A write the GUI thread queued while the uploads ran is newer and wins.
    for (auto& [id, text] : refused) queues.requeueTextIfAbsent(id, std::move(text));
}

} // namespace wallpaper
