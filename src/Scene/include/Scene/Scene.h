#pragma once
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <set>
#include <vector>
#include <string>

#include "SceneTexture.h"
#include "SceneRenderTarget.h"
#include "SceneNode.h"
#include "SceneLight.hpp"
#include "WPPropertyAnimation.h"
#include "Type.hpp"
#include "TextLimits.h"
#include "TextCanvasPlan.h"

#include "Core/NoCopyMove.hpp"

#include <mutex>
#include <atomic>

namespace wallpaper
{
class ParticleSystem;
class ParticleSubSystem;
class IShaderValueUpdater;
class IImageParser;
// Forward-declared, not #include "Image.hpp": this header reaches qml_helper/
// through SceneWallpaper.hpp, and Qt's <QtCore/qobjectdefs.h> #defines
// `slots` away wherever it's already been included in the same translation
// unit -- Image::slots would then silently stop parsing as a declaration
// (see memory/qt-slots-keyword-breaks-scene-headers.md). A shared_ptr<Image>
// member doesn't need Image complete here; only .cpp files that actually
// touch its members need the real header.
struct Image;
class SceneImageEffectLayer;
class WPPuppet; // forward — see WPPuppet.hpp; held by shared_ptr below.

namespace audio
{
class AudioAnalyzer;
}

namespace fs
{
class VFS;
}

struct TextLayerInfo {
    i32         id;
    std::string fontData; // cached raw font bytes
    std::string fontName; // font filename / VFS key (e.g. "Heavy.otf") — needed for
                          // SceneScript thisLayer.font round-trip and for VFS re-resolution
                          // when the JS proxy swaps the font at runtime.
    float       pointsize;
    float       initialPointsize { 0.0f }; // as parsed; never written after
    // The editor's padding round the text box, per axis, in layer units; zero for
    // a layer that draws straight to the screen.
    TextPadding padding;
    // The box the current text lays out to (content plus padding on both sides),
    // in layer units.  This is the size thisLayer.size reports; the saved size
    // goes stale once the text changes.
    i32        layoutW { 0 }, layoutH { 0 };
    TextLimits limits; // authored width/row limits, applied on every re-raster
    // Every layer draws into a canvas planned at parse from the layout of its
    // text (see PlanTextCanvas).  Its extent is canvas.texW x canvas.texH.  A
    // growable layer replaces it when text outgrows it and is clipped only past
    // the growth limits; a layer whose effect chain cuts its render targets from
    // the canvas is not growable and clips instead.
    bool           growable { true };
    TextCanvasPlan canvas;
    double         unitsPerPoint { 1.0 }; // layout/draw scale of the canvas
    bool           overflowLogged { false };
    // The canvas grows when text outgrows it (see GrowTextCanvas), up to these
    // box sizes.  0 means the library-wide limit.
    i32 growLimitW { 0 }, growLimitH { 0 };
    // Set when the GPU refused to grow the canvas for this text at this point
    // size.  The same text is then drawn clipped instead of retrying every
    // frame; any change of text or point size tries growing again.
    bool        growFailed { false };
    std::string growFailedText;
    float       growFailedPointsize { 0.0f };
    // The scene node whose mesh is this layer's card, rewritten when the canvas
    // grows.  Owned by the scene graph.
    SceneNode*  node { nullptr };
    std::string halign;
    std::string valign;
    std::string currentText;              // last rendered text
    std::string textureKey;               // key in textures / tex_cache
    std::string script;                   // JavaScript source from text.script
    std::string scriptProperties;         // JSON string of script properties
    std::string pointsizeUserProp;        // user property name controlling pointsize
    bool        pointsizeDirty { false }; // set when pointsize changes at runtime
    // Forces a re-rasterization with the current text when halign/valign/fontData
    // change at runtime (SceneScript thisLayer.horizontalalign/verticalalign/font/alignment).
    // Cleared once the re-rasterized bitmap has actually reached the GPU; a refused
    // upload leaves it set so the next frame retries.
    bool textStyleDirty { false };
};

struct SceneColorScript {
    i32                  id;
    SceneMaterial*       material;         // material owning g_Color4
    std::string          script;           // JavaScript source from color.script
    std::string          scriptProperties; // JSON string of script properties
    std::array<float, 3> initialColor;
};

// Per-frame inline script attached to an effect-pass uniform via
// `effects[N].passes[M].constantshadervalues[X] = {script, scriptproperties, value}`.
// Game of Life (3453251764) Canvas object carries ~50 of these driving
// `mouseDown`, `mousePos`, `cmd`, `drawRadius`, `birthSurvive` etc. into
// the cell-paint shader; without dispatch the canvas was inert.
//
// The dispatch reuses the existing m_pending_effect_material_values drain
// in SceneWallpaper.cpp — script update() return values get packed into
// the same (nodeId, effectIdx, uniformName, floats) wire as
// thisLayer.getEffect(...).getMaterial().setValue(...).
struct SceneShaderValueScript {
    i32 id { -1 };       // owning layer id (Scene::nodeNameToId)
    i32 effectIdx { 0 }; // index into the layer's scene.json effects array
    // Position of that effect in the layer's built effect list, which is what
    // the render thread indexes.  Differs from effectIdx once an earlier effect
    // went unbuilt or failed to compile; -1 when this effect itself is gone.
    i32                builtEffectIdx { -1 };
    std::string        uniformName;      // author-facing name (alias-resolved at drain)
    std::string        script;           // JavaScript source
    std::string        scriptProperties; // JSON-serialized initial scriptProperties
    std::vector<float> initialValue;     // parsed scene.json `value` (scalar or vec)
    // Hint to the dispatch loop: the script's update(value) wants its arg
    // shaped as scalar (1), Vec2 (2), Vec3 (3), or Vec4 (4).  Inferred from
    // initialValue size; lets the dispatch present `update` with the right
    // typed arg without authors having to manually coerce.
    int argShape { 1 };
};

// A material texture reference resolved to a "Now Playing" system slot
// ($mediaThumbnail / $mediaPreviousThumbnail) during LoadMaterial. `sample`
// and `placeholder` come from the wallpaper's own static fallback texture (or
// a fixed-size transparent placeholder when that fallback is itself missing
// or fails to decode -- never the renderer's degenerate 1x1 fallback image,
// since this slot's own size becomes the resize target for every real
// thumbnail that arrives afterward), captured once at parse time so the
// runtime resize path knows the target size and sampler settings without
// re-touching the parser, and can restore the authored "no art" appearance
// without re-decoding anything.
struct MediaTextureSlot {
    std::string            textureKey;
    i32                    width { 0 };
    i32                    height { 0 };
    TextureSample          sample;
    std::shared_ptr<Image> placeholder;
};

struct VideoTextureInfo {
    std::string textureKey;    // key in Scene::textures / tex_cache
    std::string videoFilePath; // extracted MP4 temp file path
    i32         width { 0 };
    i32         height { 0 };
    // Nodes that sample this texture. The decoder pauses only when ALL owners
    // are invisible; otherwise at least one visible layer needs fresh frames.
    // Wallpaper 3276911872 has 8+ layers sharing one MP4 (morning5, day5,
    // dusk5, night5, and variants "1"/"2"/"3"/"4" under 精细 group) — any one
    // visible means the decoder must run.
    std::vector<SceneNode*> ownerNodes;
    // Back-compat for callers that want any owner pointer:
    SceneNode* ownerNode { nullptr };
};

struct ScenePropertyScript {
    // Where the script is attached on the object.  Object-attached scripts
    // (the common case) bind thisObject == thisLayer.  AnimationLayer
    // scripts — used by puppet wallpapers like Lucy (3521337568) to offset
    // their rigged animation layers at init — must bind thisObject to the
    // specific animation-layer proxy so setFrame/play land on it.
    enum class Attachment : uint8_t
    {
        Object         = 0,
        AnimationLayer = 1,
        Effect         = 2, // effects[N].visible = {"script":...} on an image/text layer
    };

    i32                  id;
    std::string          property; // "visible", "origin", "scale", "angles", "alpha"
    std::string          script;
    std::string          scriptProperties; // JSON string
    std::string          layerName;        // name of the parent object for thisLayer.name
    bool                 initialVisible { true };
    std::array<float, 3> initialVec3 { 0, 0, 0 };
    float                initialFloat { 1.0f };
    Attachment           attachment { Attachment::Object };
    i32                  animationLayerIndex { -1 }; // Attachment::AnimationLayer → 0-based idx
    i32                  effectIndex { -1 }; // Attachment::Effect → compacted (post-build) index
};
// Key under which a layer that shares its name with an earlier one is
// registered (nodeNameToId, layerInitialStates, ...).  The earlier layer owns
// the bare name; this keeps the later one addressable by id without letting it
// shadow the owner.
inline std::string DuplicateLayerKey(const std::string& name, i32 id) {
    return name + "#" + std::to_string(id);
}
// Same, but never a key some other object already goes by: a layer authored as
// "X#20" must keep that name even when a later "X" with id 20 needs a key.
// `taken` says whether a key is spoken for (registered or authored).
template<typename Taken>
inline std::string UniqueDuplicateLayerKey(const std::string& name, i32 id, Taken&& taken) {
    std::string key = DuplicateLayerKey(name, id);
    while (taken(key)) key = DuplicateLayerKey(key, id);
    return key;
}

class Scene : NoCopy, NoMove {
public:
    Scene();
    ~Scene();

    std::unordered_map<std::string, SceneTexture>      textures;
    std::unordered_map<std::string, SceneRenderTarget> renderTargets;

    std::unordered_map<std::string, std::shared_ptr<SceneCamera>> cameras;
    std::unordered_map<std::string, std::vector<std::string>>     linkedCameras;

    std::vector<std::unique_ptr<SceneLight>> lights;

    std::shared_ptr<SceneNode>           sceneGraph;
    std::unique_ptr<IShaderValueUpdater> shaderValueUpdater;
    std::unique_ptr<IImageParser>        imageParser;
    std::unique_ptr<fs::VFS>             vfs;

    std::string scene_id { "unknown_id" };

    bool first_frame_ok { false };

    SceneMesh default_effect_mesh;
    // Proxy mesh for per-light volumetric scattering passes.  A 12-vertex / 20-
    // triangle unit icosphere centred at origin; the per-light pass scales and
    // translates this into a world-space light-volume bound.  Populated by
    // GenVolumeSphereMesh in WPSceneParser::InitContext, paralleling
    // default_effect_mesh.
    SceneMesh default_volume_sphere;

    std::unique_ptr<ParticleSystem> paritileSys;

    // Default null so a scene built without an active camera (e.g. the skybox
    // topology tests, or a malformed scene) fails the `activeCamera != nullptr`
    // guards in sceneToRenderGraph instead of dereferencing an uninitialized
    // pointer.  Production sets this during parse.
    SceneCamera* activeCamera { nullptr };

    i32                  ortho[2] { 1920, 1080 }; // w, h
    std::array<float, 3> clearColor { 1.0f, 1.0f, 1.0f };
    std::array<float, 3> ambientColor { 0.2f, 0.2f, 0.2f };
    std::array<float, 3> skylightColor { 0.3f, 0.3f, 0.3f };

    // Opaque depth buffer owned by the Vulkan layer (shared across render passes)
    std::shared_ptr<void> depthBuffer;
    bool                  depthBufferCleared { false };

    // Separate depth buffer for reflection passes (avoids contaminating main depth)
    std::shared_ptr<void>           reflectionDepthBuffer;
    std::unordered_set<std::string> clearedRTs;

    // HDR content pipeline: when true, render targets use RGBA16F and FinPass tonemaps
    bool hdrContent { false };

    // 360° skybox path: set true by WPSceneParser when at least one image layer
    // is flagged `is_skybox: true` in the model or scene JSON.  When set along
    // with skyboxLayerIds and skyboxTexKey, emitSkyboxPass inserts SkyboxPass
    // ahead of the scene's layer passes to draw an equirectangular background
    // into _rt_default from a fixed forward direction (camera tracking is not
    // wired), and WPSceneParser forces single-sampled rendering via
    // skyboxMsaaSamples.  Non-skybox scenes leave this false so every skybox
    // consumer is a no-op and the flat render path is unchanged.
    bool has_skybox { false };

    // Ids of image layers tagged `is_skybox: true`.  Empty when has_skybox is
    // false.  Surface kept narrow so downstream code can iterate authoritative
    // skybox layers without re-walking nodes.  Populated alongside has_skybox
    // in WPSceneParser::ParseImageObj.
    std::vector<i32> skyboxLayerIds;

    // Resolved panorama texture key of the skybox layer — the first material
    // texture of the tagged image object (imgIdToSourceTexture convention).
    // The skybox background pass reads this as its equirect source.  Empty when
    // has_skybox is false or the layer has no samplable base texture, in which
    // case no skybox pass is emitted (the emit gate checks all three).
    std::string skyboxTexKey;

    // MSAA policy for skybox scenes: the layer passes resolve their 4x MSAA
    // color buffer over _rt_default at the end of every pass — a fullscreen
    // overwrite that erases whatever the single-sampled skybox background pass
    // drew (and once the first layer LOADs instead of clearing, the MSAA
    // buffer starts as uninitialized memory).  Until the skybox participates
    // in the MSAA chain, skybox scenes render single-sampled.  The parser
    // applies this after object parsing, once has_skybox is final.
    static u32 skyboxMsaaSamples(bool has_skybox, u32 requested) {
        return has_skybox ? 1u : requested;
    }

    // Output-resolution tiers for the automatic MSAA policy, in pixels.
    // Keyed on pixel COUNT, never on width, height or a named mode: a
    // 1440-tall ultrawide is not a 1440p monitor (3440x1440 carries 34% more
    // pixels than 2560x1440, and 5120x1440 nearly as many as 4K), and a
    // rotated panel is the same cost as the landscape one.
    //   <= 3.0 M  : 1920x1080 (2.07 M), 2560x1080 (2.76 M)          -> 4x
    //   <= 6.5 M  : 2560x1440 (3.69 M), 3440x1440 (4.95 M),
    //               3840x1600 (6.14 M)                              -> 2x
    //   above     : 5120x1440 (7.37 M), 3840x2160 (8.29 M)          -> 1x
    static constexpr u64 kMsaa4xMaxPixels = 3000ull * 1000;
    static constexpr u64 kMsaa2xMaxPixels = 6500ull * 1000;

    // Backstop for scenes whose layer count is pathological rather than whose
    // display is large, in resolved samples x pixels x passes.  Measured on an
    // RX 9070 XT against wallpaper 3705485676 (206 passes), uncapped:
    //
    //     1920x1080 4x (1.71 G) : 101 fps      2560x1440 2x (1.52 G) : 87 fps
    //     2560x1440 4x (3.04 G) :  71 fps      3840x2160 2x (3.42 G) : 29 fps
    //     3840x2160 4x (6.83 G) :  19 fps      3840x2160 1x (1.71 G) : 125 fps
    //
    // Set above every tier-approved combination so the tier is what normally
    // decides; this only fires when a scene draws far more layers than the one
    // these numbers came from.
    static constexpr u64 kMsaaResolveBudget = 3000ull * 1000 * 1000;

    // Sample counts this renderer accepts.  Anything else — a typo in the
    // override, a value from a newer build, 0 — is not "close enough to 4",
    // it is a VkSampleCountFlagBits the pipeline was never built for.
    static bool isSupportedMsaaSampleCount(u32 samples) {
        return samples == 1 || samples == 2 || samples == 4 || samples == 8;
    }

    // What the MSAA setting resolved to: the count to ask for, and whether the
    // automatic tiering still applies on top of it.
    struct MsaaRequest {
        u32  samples;
        bool autoScale;
    };

    // Map the user-facing MSAA setting onto a request.  0 means "let the
    // policy decide" and carries the scene's own count through untouched — so
    // a scene the parser already narrowed (a skybox scene, which must render
    // single-sampled) is not handed MSAA back.  Any other recognised value is
    // the user pinning a count, which also switches the tiering off; leaving
    // it on would let the tier override the choice they just made.
    //
    // An unrecognised value — a stale config from an older build, or a newer
    // one written by a future release — falls back to auto rather than to off,
    // because silently disabling MSAA is the more surprising failure.
    static MsaaRequest msaaRequestFromMode(int mode, u32 scene_default) {
        switch (mode) {
        case 1: return { 1u, false };
        case 2: return { 2u, false };
        case 4: return { 4u, false };
        default: return { scene_default, true };
        }
    }

    // Choose a sample count that fits the output the scene is actually drawn
    // to.  Every pass writing _rt_default ends in a full-screen resolve, so
    // the cost scales with output pixels AND with how many layers the scene
    // draws — the sample count multiplies with the layer count, not with the
    // complexity of any one layer.
    //
    // Past a tier the count drops rather than degrading smoothly, because the
    // measured cost is a cliff: at 4K this scene runs 19 fps at 4x and still
    // only 29 fps at 2x, so a halved sample count spends edge quality without
    // buying a playable frame rate.
    //
    // Returns `requested` unchanged when the extent or the pass count is not
    // known yet — estimating from zero would silently disable MSAA everywhere.
    // Never raises the request: it is a ceiling, not a target.
    // concurrent_pixels is what OTHER wallpaper instances in this process are
    // drawing at the same time.  Every screen is its own plasmoid with its own
    // Vulkan device, all sharing one GPU, so two 1440p panels that each decide
    // "2x is affordable" in isolation together push more pixels than the 4K
    // screen that measured 19 fps.  The tier is therefore taken over the whole
    // process's output, while the pass-count backstop stays per-scene (a pass
    // count only describes the scene it belongs to).
    static u32 autoMsaaSamples(u32 requested, u32 out_w, u32 out_h, u32 pass_count,
                               u64 concurrent_pixels = 0) {
        if (requested <= 1) return 1u;
        if (out_w == 0 || out_h == 0 || pass_count == 0) return requested;

        const u64 pixels = (u64)out_w * (u64)out_h;
        const u64 total  = pixels + concurrent_pixels;
        const u32 tier   = total <= kMsaa4xMaxPixels ? 4u : (total <= kMsaa2xMaxPixels ? 2u : 1u);

        u32 samples = requested < tier ? requested : tier;
        if (samples > 1 && pixels * (u64)pass_count * samples > kMsaaResolveBudget) samples = 1u;
        return samples;
    }

    // Resolved per-scene post-processing tier ("ultra"/"displayhdr"/"medium"/
    // "low"/""), after the plugin-level override is applied on top of
    // scene.general.orthogonalprojection.postprocessing.  Stored on Scene so
    // downstream pipeline-build code (volumetric chain QUALITY combo) can
    // read the resolved tier without re-walking the override/scene-json
    // resolution logic that lives in WPSceneParser.cpp.  Empty when neither
    // the scene nor the override sets a value.
    std::string resolved_postprocessing;

    // MSAA: 1=off, 2/4/8=sample count (maps to VkSampleCountFlagBits).
    // msaaRequested is what the scene (and later the user setting) asked for;
    // msaaSamples is what the render graph resolved it to for the current
    // output extent and pass count.  They are separate because the graph is
    // recompiled on resolution change — resolving in place would make a 4K
    // downgrade permanent for the rest of the session.
    u32 msaaRequested { 1 };
    u32 msaaSamples { 1 };
    // False when WEKDE_MSAA pinned the count by hand, so a measurement run
    // gets the sample count it asked for instead of the policy's answer.
    bool msaaAutoScale { true };
    // Multisampled color images per render target (owned by Vulkan layer)
    std::unordered_map<std::string, std::shared_ptr<void>> msaaColorImages;
    // Multisampled depth buffers (main + reflection)
    std::shared_ptr<void> msaaDepthBuffer;
    std::shared_ptr<void> msaaReflectionDepthBuffer;

    struct BloomConfig {
        bool                                    enabled { false };
        float                                   strength { 2.0f };
        float                                   threshold { 0.65f };
        std::vector<std::shared_ptr<SceneNode>> nodes;
        std::vector<std::string>                outputs;
    };
    BloomConfig bloomConfig;

    // Volumetric fog scene-level config — mirror of BloomConfig.  Populated by
    // WPSceneParser at end-of-parse based on the per-light castsVolumetrics()
    // predicate.  `enabled` short-circuits the 6-pass chain when no light wants
    // fog; `globalDensityMultiplier` is a stub for a possible scene-global
    // density modulator (a later integration step may plug it through, or
    // remove the field if no source surfaces).
    struct VolumetricsConfig {
        bool  enabled { false };
        float globalDensityMultiplier { 1.0f };
        // QUALITY combo emitted into the per-light volumetric materials,
        // sourced from the per-wallpaper post-processing tier.  Default 2
        // ("medium" tier); the ray-march step count for each tier is
        // determined inside the volumetricsfront.frag shader.  Resolved at
        // scene-build time by BuildVolumetricNodes from
        // Scene::resolved_postprocessing.
        uint32_t quality { 2 };
        // Per-volumetric-light state: the light pointer (non-owning — Scene
        // owns the unique_ptr), the three pre-built SceneNodes that the per-
        // light passes rasterise (back proxy, front proxy, fullscreen
        // alternate for camera-inside-volume), and the per-frame
        // camera-inside flag set by TickVolumetricSelection.  Populated by
        // BuildVolumetricNodes at scene-build time; iterated by the volumetric
        // chain emission code at render-graph-build time.
        struct PerLight {
            SceneLight*                light { nullptr };
            std::shared_ptr<SceneNode> back_node;
            std::shared_ptr<SceneNode> front_node;
            std::shared_ptr<SceneNode> fullscreen_node;
            bool                       is_inside_this_frame { false };
        };
        std::vector<PerLight> per_light;
        // Global single-instance nodes for the post-per-light chain stages.
        std::shared_ptr<SceneNode> blur_h_node;
        std::shared_ptr<SceneNode> blur_v_node;
        std::shared_ptr<SceneNode> combine_node;
    };
    VolumetricsConfig volumetricsConfig;

    struct ReflectionBlurConfig {
        std::vector<std::shared_ptr<SceneNode>> nodes;
        std::vector<std::string>                outputs;
    };
    ReflectionBlurConfig reflectionBlurConfig;

    std::shared_ptr<audio::AudioAnalyzer> audioAnalyzer;
    // true iff some particle subsystem is audio-reactive
    // (audioprocessingmode != 0).  Set once at scene build; lets the render
    // thread skip the per-frame emit-rate map walk + spectrum span fetch on
    // non-reactive scenes without re-scanning particleSubByNodeId.
    bool hasAudioReactiveParticles { false };

    std::vector<TextLayerInfo> textLayers;
    // Transform-only helper nodes (no mesh, never traversed) that carry a
    // baked world transform so a non-effect child can recover its parent's
    // position after that parent's live node was reset to identity for its own
    // effect base pass.  Owned here for scene lifetime; children hold a raw
    // m_parent pointer into them (see WPSceneParser attachTextNodeToScene).
    std::vector<std::shared_ptr<SceneNode>> ownedProxyNodes;

    // Live parent-tracking for attachment/effect-chain children.  An attached
    // child's world is `parentWorld * boneAttOffset * childLocal`; we bake the
    // parse-time value into a proxy node, but a parent whose transform is
    // script-driven at runtime (e.g. a puppet head rotating toward the cursor)
    // then leaves the baked proxy stale and the child detaches.  Each link lets
    // the draw loop recompose the proxy every frame from the parent's *current*
    // world (matching Wallpaper Engine, which never caches the attachment).
    // `offset` is the constant `boneWorld * attachment` factor (identity when
    // the child has no bone attachment).
    struct AttachmentProxyLink {
        SceneNode*      proxy { nullptr }; // proxy whose world is refreshed
        i32             parent_id { -1 };  // live parent to read the world from
        i32             child_id { -1 };   // child node (to re-dirty its subtree)
        Eigen::Matrix4d offset { Eigen::Matrix4d::Identity() };
        int             depth { 0 }; // parent-chain depth; refresh parents first
    };
    std::vector<AttachmentProxyLink> attachmentProxyLinks;

    // Keep-alive owner for proxy nodes used as the TRANSFORM parent of plain
    // (effect-less) children whose real parent node was reset to identity for
    // its own effect chain.  Effect-children anchor their proxy on the
    // SceneImageEffectLayer; plain children have no such owner, so the Scene
    // holds them here (the AttachmentProxyLink above stores only a raw ptr).
    std::vector<std::shared_ptr<SceneNode>> attachmentProxyKeepAlive;

    std::vector<SceneColorScript>       colorScripts;
    std::vector<ScenePropertyScript>    propertyScripts;
    std::vector<SceneShaderValueScript> shaderValueScripts;
    std::vector<VideoTextureInfo>       videoTextures;
    // Populated by LoadMaterial when a pass's usertextures entry names a
    // recognized system slot. Usually empty; at most 2 entries in practice
    // (current + previous track art).
    std::vector<MediaTextureSlot> mediaTextureSlots;

    // Runtime user property bindings for instant updates
    struct UserPropVisibility {
        SceneNode*  node;
        bool        defaultVisible; // original value without override
        std::string conditionValue; // combo: visible when prop == this value (empty = boolean)
        std::string rawVisibleJson; // raw JSON of "visible" field for re-resolution
    };
    // Shares ownership of the mesh like EffectUniformAnimation does: an effect
    // dropped after its binding was recorded (RemoveFailedEffects reaped it)
    // would otherwise leave the write going through a freed material.
    struct UserPropUniform {
        std::shared_ptr<SceneMesh> mesh;
        std::string                uniformName; // glsl uniform name (e.g. "g_UserAlpha")
    };
    std::unordered_map<std::string, std::vector<UserPropVisibility>> userPropVisBindings;
    std::unordered_map<std::string, std::vector<UserPropUniform>>    userPropUniformBindings;
    // Effect-level counterpart of UserPropVisibility -- a user-bound
    // `visible` field on one of an object's effects (rather than the object
    // itself).  Indices are resolved by wek::resolvePendingUserPropEffectVis
    // against the layer's final, post-compaction m_effects, so effectIndex
    // here is always safe to hand straight to SceneImageEffectLayer::GetEffect.
    struct UserPropEffectVisibility {
        i32         nodeId;         // object id -- same key space as nodeEffectLayerMap
        i32         effectIndex;    // index into the LIVE (post-compaction) m_effects
        bool        defaultVisible; // value resolved at parse time
        std::string rawVisibleJson; // raw JSON of the effect's "visible" field, for re-resolution
    };
    std::unordered_map<std::string, std::vector<UserPropEffectVisibility>>
        userPropEffectVisBindings;
    // User properties read into something parsing consumed once (an object's
    // color, a texture variant, a script's seed values, ...), mapped to the
    // fields they fed. Nothing in the live scene re-reads those, so changing
    // one needs a reload even when the same property also has a runtime binding.
    std::map<std::string, std::set<std::string>> userPropStaticUses;
    // Node lookup by ID for visibility updates and SceneScript getLayer
    // resolution.
    //
    // LIFETIME INVARIANT: built once during parse (WPSceneParser populates
    // entries as nodes are constructed).  Never erased or cleared at
    // runtime -- destruction of the Scene shared_ptr frees the entries
    // atomically along with the SceneNodes themselves (raw pointers alias
    // owners elsewhere in Scene).  Per-frame iteration is safe for the
    // duration the Scene is observable to the render thread.  The
    // SceneScript thisScene.destroyLayer shim is a JS-side visibility flip
    // + pool bookkeeping that does NOT touch this map.  If a future change
    // adds a runtime erase path, switch to weak_ptr or coordinated-erase
    // before landing that change -- the regression tests under
    // TEST_SUITE("ParticleSubByNodeId Lifetime") will fail loudly first.
    std::unordered_map<i32, SceneNode*> nodeById;
    // Node ID → effect layer for redirecting property script transform updates.
    // Nodes with effect chains need transforms applied to the final composite
    // node rather than the world node (which stays at identity for base render).
    std::unordered_map<i32, SceneImageEffectLayer*> nodeEffectLayerMap;
    // Node ID → puppet for SceneScript thisLayer.getBoneIndex(name) lookups.
    // Mirrors WPSceneParser's transient context.node_puppet so the runtime can
    // resolve attachment names to bone indices for cross-puppet rigging.
    std::unordered_map<i32, std::shared_ptr<WPPuppet>> nodePuppetMap;
    // Layer name → node ID mapping for thisScene.getLayer()
    std::unordered_map<std::string, i32> nodeNameToId;

    // Image-layer id → static base texture name (e.g. "ynight_tm2k").  Populated
    // during ParseImageObj from `wpimgobj.material.textures.front()`.  Read by
    // ParseSpecTexName to route `_rt_imageLayerComposite_<id>_b` references —
    // an undocumented WE convention some custom effects use to mean "my parent
    // layer's pre-effect content" — to the layer's static base instead of the
    // post-effect _rt_link_<id> that the `_a` suffix maps to.  Without this,
    // a layer whose own effect samples its own `_b` reads back its own previous
    // post-effect output (cumulative UV drift each frame).  Driver: Real-Time
    // Earth (3557068717) id 424's `____________` UV-scroll effect samples
    // `_rt_imageLayerComposite_424_b` to phase-shift its source by UTC time.
    std::unordered_map<i32, std::string> imgIdToSourceTexture;
    // Ids of every image object whose `image` names a compose/passthrough model
    // (composelayer.json, projectlayer.json) -- populated alongside the
    // imgIdToSourceTexture registration attempt in applyImagePreRoutingDefaults,
    // for exactly the layers where that registration can never structurally
    // succeed (their base texture is always a spec tex -- see that function's
    // comment). Lets ParseSpecTexName's `_b` fallback log say why there's no
    // entry instead of a generic "missing" message indistinguishable from an
    // authored typo. Not consulted for anything beyond that log line yet.
    std::unordered_set<i32> composeLayerIds;
    // JSON-authored parent for each object ID — populated at parse time
    // straight from scene.json's `parent` field.  Used by
    // SerializeLayerInitialStates to emit `pn` (parent name) when the
    // runtime SceneNode hierarchy has been rewired through effect-RT
    // wrappers and no longer reflects the JSON parent.  Background under
    // `Text Container` in Floating Cat (3367988661) is the driver: the
    // runtime SceneNode.Parent() walks up the effect-RT chain to the scene
    // root, while the script-visible parent should still be `Text Container`.
    std::unordered_map<i32, i32> jsonParentId;

    // Per-node SceneScript-driven sprite frame override.  Populated by
    // SceneWallpaper::setLayerSpriteFrame when JS writes
    // `thisLayer.getTextureAnimation().setFrame(N)`.  The per-frame uniform
    // updater (WPShaderValueUpdater::UpdateUniforms) consults this map for
    // each sprite it processes — when an entry exists for the owning node,
    // the sprite is pinned to that frame via SpriteAnimation::SetManualFrame
    // (suppressing auto-advance); absent entries restore auto-advance.
    // Solves Game of Life (3453251764) color/tool buttons cycling through
    // their 3-frame sprite sheets at the texture's authored rate.
    // The bool is a "wants-manual" toggle (false = explicit auto-advance
    // restore), the i32 is the desired frame index when manual is true.
    std::unordered_map<i32, std::pair<bool, i32>> nodeSpriteFrame;

    // Per-node sprite playback snapshot, written each render tick by
    // WPShaderValueUpdater after the sprite advances, read by the
    // SceneScript bridge for `thisLayer.getTextureAnimation()`'s frameCount /
    // duration / getFrame() / isPlaying().  Without a live read-back, the JS
    // proxy hardcoded frameCount=1 and currentFrame=0, which made authoring
    // patterns like `frame === ani.frameCount - 1` (Rella firework script
    // 3363252053) fire every tick and tear through the pause/resume cycle.
    // Populated from the first sprite of the first pass; multiple passes for
    // the same node share authored frametimes, so the representative sprite
    // is in sync with the rest within one tick.
    struct NodeSpriteSnapshot {
        u32   numFrames { 0 };
        u32   currentFrame { 0 };
        float duration { 0.0f }; // sum of authored frametimes, seconds
        bool  isManualPin { false };
    };
    // Laid-out box per text layer id, mirrored from TextLayerInfo each time the
    // render thread settles a text layer so the script thread can read it
    // without touching textLayers.
    void SetTextLayerBox(i32 id, i32 w, i32 h) {
        std::lock_guard<std::mutex> lk(textLayerBoxMutex);
        textLayerBox[id] = { w, h };
    }
    bool GetTextLayerBox(i32 id, i32& w, i32& h) const {
        std::lock_guard<std::mutex> lk(textLayerBoxMutex);
        auto                        it = textLayerBox.find(id);
        if (it == textLayerBox.end()) return false;
        w = it->second.first;
        h = it->second.second;
        return true;
    }

    std::unordered_map<i32, NodeSpriteSnapshot>  nodeSpriteSnapshot;
    mutable std::mutex                           nodeSpriteSnapshotMutex;
    std::unordered_map<i32, std::pair<i32, i32>> textLayerBox;
    mutable std::mutex                           textLayerBoxMutex;
    // Consumer-gate flag.  Latched true by the first call to
    // getLayerSpriteSnapshot (thisLayer.getTextureAnimation() bridge).
    // The per-frame producer in WPShaderValueUpdater skips publication
    // when this is false.  Sticky-on within a scene; resets implicitly
    // on scene swap (a new Scene is constructed).  Mirrors the
    // WorldCacheGate pattern.
    mutable std::atomic<bool> needsSpriteSnapshot { false };

    // Layer name → initial transform state for JS proxy initialization
    struct LayerInitialState {
        // The authored name when the layer is registered under a derived key
        // (a later duplicate); scripts read this as thisLayer.name.  Empty when
        // the key is the name.
        std::string          displayName;
        std::array<float, 3> origin { 0, 0, 0 };
        std::array<float, 3> scale { 1, 1, 1 };
        std::array<float, 3> angles { 0, 0, 0 };
        std::array<float, 2> size { 0, 0 }; // layer pixel dimensions for hit testing
        // Where the card's centre sits relative to the authored origin, in the
        // layer's own (unscaled) space.  Non-zero for aligned layers, whose card
        // is drawn off the node; hit testing adds it to the centre.
        std::array<float, 2> anchor { 0, 0 };
        // Per-layer parallax depth (default 0 = no parallax).  Cursor hit-
        // testing mirrors WPShaderValueUpdater's MVP adjustment so clicks
        // land where the parallax-shifted layer is actually rendered.
        std::array<float, 2> parallaxDepth { 0, 0 };
        bool                 visible { true };
        // World-space origin and scale, baked at parse time from the full
        // parent chain (including image-object ancestors).  Cursor hit-test
        // uses these to compare against world-space cursor coordinates;
        // without them the test compared a world cursor against a local
        // origin and missed every parented button (Game of Life
        // 3453251764 Tool Selection / Color / Blueprint buttons all clicked
        // through to whatever was rendered behind them).  Stable for the
        // lifetime of the scene — scripts that mutate origin/scale at
        // runtime accept hit-test drift until next setSource.
        std::array<float, 3> worldOrigin { 0, 0, 0 };
        std::array<float, 3> worldScale { 1, 1, 1 };
        // The card anchor pushed through the layer's world linear part, so a
        // mirrored or rotated layer's card lands on the side it is drawn.
        std::array<float, 2> worldAnchor { 0, 0 };
        // The xy block of the world linear part, row-major {m00, m01, m10, m11}.
        // Rotation, mirroring and scale all live here, so the cursor hit test can
        // bring the cursor into the layer's own frame instead of using a
        // world-aligned box.
        std::array<float, 4> worldAxes { 1, 0, 0, 1 };
    };
    std::unordered_map<std::string, LayerInitialState> layerInitialStates;

    // Layer name → ordered list of effect names for SceneScript getEffect()
    std::unordered_map<std::string, std::vector<std::string>> layerEffectNames;
    // Same layers, parallel to layerEffectNames: whether each effect was built
    // visible, so getEffect(...).visible starts out matching the renderer.
    std::unordered_map<std::string, std::vector<bool>> layerEffectVisible;

    // Node ids of the layers whose effects a SceneScript can hide or show with
    // getEffect(...).visible.  The script's target is not known until it runs,
    // so every built effect of these layers is a hideable pass: a hidden one
    // draws its input through instead of leaving the layer's buffer cleared.
    std::unordered_set<i32> scriptEffectVisLayers;

    // SceneScript dynamic-asset pools.  For each path passed to
    // engine.registerAsset(...), a pre-allocated pool of hidden scene nodes is
    // created at parse time.  thisScene.createLayer(asset) pops one off the
    // pool (sets visible=true), and destroyLayer pushes it back.  The vector
    // stores the pool layer names; look them up via nodeNameToId /
    // layerInitialStates like any other named layer.
    std::unordered_map<std::string, std::vector<std::string>> assetPools;

    // Node ID → particle subsystem, for pool-backed particle assets.  When
    // the render thread sees a pool particle node's visibility flip from
    // false to true (via createLayer), it calls Reset() on the matching
    // subsystem so the burst emitter re-fires.
    //
    // LIFETIME INVARIANT: built once during parse (WPSceneParser at two
    // sites).  Never erased or cleared at runtime.  The raw pointer aliases
    // a unique_ptr in ParticleSystem::subsystems, also parse-only filled.
    // Destruction of the Scene frees both atomically.
    //
    // The SceneScript thisScene.destroyLayer shim is a JS-side visibility
    // flip + pool bookkeeping -- it does NOT touch this map nor delete the
    // subsystem; the subsystem stays alive (and silent -- IsVisible() ==
    // false short-circuits draw).  Callers iterating this map per-frame
    // can rely on raw-pointer stability for the duration the Scene
    // shared_ptr is observable to the render thread.
    //
    // The `if (!sub || ...)` guard at the emit-rate scan site is defensive
    // against a future state where some code path nulls a slot; today it
    // never fires.  Tests under TEST_SUITE("ParticleSubByNodeId Lifetime")
    // pin this contract -- if they fail, the invariant has been broken and
    // the consumer-side iteration must switch to weak_ptr or coordinated-
    // erase before landing the change that broke it.
    std::unordered_map<i32, ParticleSubSystem*> particleSubByNodeId;

    // Sound layer info for SceneScript play/stop/pause API (enumerateLayers)
    struct SoundLayerInfo {
        std::string name;        // registration key
        std::string displayName; // authored name when the key is derived; else empty
        float       initialVolume { 1.0f };
        bool        startsilent { false };
        void*       streamPtr { nullptr }; // WPSoundStream* (type-erased)
    };
    std::vector<SoundLayerInfo> soundLayers;

    // Sound volume scripts: evaluated at runtime to control per-stream volume
    struct VolumeKeyframe {
        float frame { 0 };
        float value { 0 };
    };
    struct VolumeAnimationData {
        std::string                 name;
        std::string                 mode { "loop" };
        float                       fps { 30.0f };
        float                       length { 0 };
        std::vector<VolumeKeyframe> keyframes;
    };
    struct SoundVolumeScript {
        std::string         script;
        std::string         scriptProperties;
        std::string         layerName; // sound layer name for thisLayer binding
        float               initialVolume { 1.0f };
        void*               streamPtr { nullptr }; // WPSoundStream* (type-erased)
        bool                hasAnimation { false };
        VolumeAnimationData animation;
    };
    std::vector<SoundVolumeScript> soundVolumeScripts;

    // Keyframe property animations keyed by scene-node id.  One vector entry
    // per named animation (uniqueness within a node's vector is enforced by
    // WE authoring; we don't deduplicate).  Ticked each frame on the render
    // thread; values written directly into the node's material const data.
    std::unordered_map<i32, std::vector<PropertyAnimation>> nodePropertyAnimations;

    // Keyframed effect shader constants (an opacity fade, a pulsing scale):
    // the mesh whose material each one drives, and its GLSL uniform.  Ticked
    // with nodePropertyAnimations on the render thread.  The record shares
    // ownership of the mesh: an effect dropped after registration (a later
    // pass failed to load, or RemoveFailedEffects reaped it) would otherwise
    // leave the tick writing through a freed material.
    struct EffectUniformAnimation {
        std::shared_ptr<SceneMesh> mesh;
        std::string                uniform;
        ConstantAnimation          anim;
        // Which constant this is, so a script holding the layer, effect and
        // constant name can start or stop it.  constName is the author-facing
        // key from scene.json (uniform is the GLSL name it resolves to).
        i32 layerId { -1 };
        // Index into the layer's scene.json effects array, which is what
        // scripts count by.  Not the built-effect position: an effect that was
        // never built still occupies its slot here.
        i32         effectIdx { -1 };
        std::string constName {};
    };
    std::vector<EffectUniformAnimation> effectUniformAnimations;

    double elapsingTime { 0.0f }, frameTime { 0.0f };
    void   PassFrameTime(double t) {
        frameTime = t;
        elapsingTime += t;
    }

    // Serialize all layer initial states (origin/scale/angles/visible/size/
    // parallaxDepth/effects/parent-name) to a JSON string consumed by the
    // SceneScript JS proxy initializer (_layerInitStates).  Implemented in
    // Scene.cpp to keep nlohmann/json out of this header.
    std::string SerializeLayerInitialStates() const;

    // Non-throwing render-target lookup.  Returns nullptr when `name` is
    // absent instead of throwing std::out_of_range like renderTargets.at().
    // Used by the render passes (CustomShaderPass / CopyPass) so a malformed
    // scene that references a missing RT logs+skips rather than escaping an
    // exception onto the render worker thread (see Looper try/catch).  Inline
    // so no new translation-unit symbol / plugin .so linkage change.
    SceneRenderTarget* tryGetRenderTarget(const std::string& name) {
        auto it = renderTargets.find(name);
        return it != renderTargets.end() ? &it->second : nullptr;
    }
    const SceneRenderTarget* tryGetRenderTarget(const std::string& name) const {
        auto it = renderTargets.find(name);
        return it != renderTargets.end() ? &it->second : nullptr;
    }

    void UpdateLinkedCamera(const std::string& name) {
        if (linkedCameras.count(name) != 0) {
            auto& cams = linkedCameras.at(name);
            for (auto& cam : cams) {
                if (cameras.count(cam) != 0) {
                    cameras.at(cam)->Clone(*cameras.at(name));
                    cameras.at(cam)->Update();
                }
            }
        }
    }

    // Keep "reflected_perspective" synced with the active perspective camera
    // (falling back to "global" when activeCamera is unset).  No-op when no
    // reflection camera exists or the source camera is not perspective.
    void SyncReflectedCamera() {
        auto it = cameras.find("reflected_perspective");
        if (it == cameras.end() || ! it->second) return;
        const SceneCamera* src = activeCamera;
        if (! src) {
            if (auto git = cameras.find("global"); git != cameras.end()) src = git->second.get();
        }
        if (! src || ! src->IsPerspective()) return;
        wallpaper::SyncReflectedCamera(*src, *it->second);
    }

    // Pointers to all lights where SceneLight::castsVolumetrics() is currently
    // true.  Walks lights[] once; cheap enough to call at scene-build and at
    // the start of each frame.  Pointers remain valid for the lifetime of
    // Scene.
    std::vector<SceneLight*> volumetricLights() const;

    // Update per_light[i].is_inside_this_frame based on the camera's current
    // world position vs each light's world origin + radius.  Called from the
    // render-thread per-frame tick before the volumetric uniform pump.  No-op
    // when volumetricsConfig.per_light is empty or activeCamera is null.
    // A camera AT exactly the surface (distance == radius) is treated as
    // outside so the front-face geometry path stays in control.
    void TickVolumetricSelection();

    // ===================================================================
    // Pending parent-change queue — drained at the start of
    // RenderHandler::CMD_DRAW.  Same pattern as m_pending_material_values.
    // Each pair is (child_node_id, new_parent_id).  parent_id == -1 means
    // "reattach to scene root".  Mutex-guarded.
    // ===================================================================
    void QueueParentChange(i32 child_id, i32 parent_id) {
        std::lock_guard<std::mutex> lk(m_pending_parent_mutex);
        m_pending_parent_changes.emplace_back(child_id, parent_id);
    }

    std::vector<std::pair<i32, i32>> TakePendingParentChanges() {
        std::lock_guard<std::mutex> lk(m_pending_parent_mutex);
        return TakePendingParentChanges_locked();
    }

    // Apply all queued parent changes against the live SceneNode tree.
    // Called from RenderHandler::DRAW.  Handles: child id miss (skip),
    // parent id miss (skip), parent_id == -1 (reattach to sceneGraph),
    // and old-parent extraction via SceneNode::ExtractChild + new-parent
    // re-attach via AppendChild (re-wires both m_parent and
    // m_visibility_parent).
    //
    // m_pending_parent_mutex is held across the WHOLE drain (not just the
    // queue swap), because the mutation rewrites SceneNode::m_parent and the
    // m_children lists that the cross-thread reader (ResolveParentNodeId, on
    // the QML thread) walks under the same lock — otherwise that walk would
    // see a torn parent pointer / a std::list mid-mutation.
    void ApplyPendingParentChanges() {
        std::lock_guard<std::mutex> lk(m_pending_parent_mutex);
        auto                        pending = TakePendingParentChanges_locked();
        for (auto& [child_id, parent_id] : pending) {
            auto child_it = nodeById.find(child_id);
            if (child_it == nodeById.end()) continue;
            SceneNode* child_raw = child_it->second;
            if (! child_raw) continue;

            SceneNode* new_parent = nullptr;
            if (parent_id == -1) {
                new_parent = sceneGraph.get();
            } else {
                auto parent_it = nodeById.find(parent_id);
                if (parent_it == nodeById.end()) continue;
                new_parent = parent_it->second;
            }
            if (! new_parent) continue;

            SceneNode* old_parent = child_raw->Parent();
            if (! old_parent) continue;
            auto child_sp = old_parent->ExtractChild(child_raw);
            if (! child_sp) continue;
            new_parent->AppendChild(child_sp);
        }
    }

    // Resolve the scene-graph parent of `childId` to its node id (or -1 if the
    // child is unknown, has no parent, or the parent isn't in nodeById).
    // Taken under m_pending_parent_mutex so it never races
    // ApplyPendingParentChanges / ApplyPendingChildSorts rewriting m_parent and
    // the children lists on the render thread.  Returns a plain value type so
    // no SceneNode pointer escapes the lock (used by SceneScript
    // getBoneIndex's parent-walk on the QML thread).
    i32 ResolveParentNodeId(i32 childId) const {
        std::lock_guard<std::mutex> lk(m_pending_parent_mutex);
        auto                        cit = nodeById.find(childId);
        if (cit == nodeById.end() || ! cit->second) return -1;
        SceneNode* parent = cit->second->Parent();
        if (! parent) return -1;
        for (auto& [pid, pnode] : nodeById) {
            if (pnode == parent) return pid;
        }
        return -1;
    }

    // ===================================================================
    // Pending child-sort queue — drained alongside parent-change queue at
    // the start of RenderHandler::CMD_DRAW.  Each pair is
    // (child_node_id, target_index).  target_index clamps to
    // [0, parent->children.size()-1].  Mutex-guarded.
    //
    // Used by SceneScript thisScene.sortLayer(layer, index) so wallpapers
    // (Blue Archive 2764537029 visualizer) can keep dynamically-spawned
    // layers at a specific depth slot relative to siblings.
    // ===================================================================
    void QueueChildSort(i32 child_id, i32 target_index) {
        std::lock_guard<std::mutex> lk(m_pending_sort_mutex);
        m_pending_child_sorts.emplace_back(child_id, target_index);
    }

    std::vector<std::pair<i32, i32>> TakePendingChildSorts() {
        std::lock_guard<std::mutex>      lk(m_pending_sort_mutex);
        std::vector<std::pair<i32, i32>> out;
        out.swap(m_pending_child_sorts);
        return out;
    }

    // Apply queued child sorts.  Each sort extracts the child from its
    // current parent's children list and re-inserts at target_index
    // (clamped).  Unknown ids and orphan children skip silently.
    //
    // The queue swap uses m_pending_sort_mutex (released before we take the
    // tree lock — no nesting), then the tree mutation is held under
    // m_pending_parent_mutex so it shares the same exclusion as
    // ApplyPendingParentChanges and ResolveParentNodeId (it rewrites m_parent
    // and m_children just like AppendChild does).
    void ApplyPendingChildSorts() {
        auto                        pending = TakePendingChildSorts();
        std::lock_guard<std::mutex> lk(m_pending_parent_mutex);
        for (auto& [child_id, target_index] : pending) {
            auto child_it = nodeById.find(child_id);
            if (child_it == nodeById.end()) continue;
            SceneNode* child_raw = child_it->second;
            if (! child_raw) continue;
            SceneNode* parent = child_raw->Parent();
            if (! parent) continue;
            auto child_sp = parent->ExtractChild(child_raw);
            if (! child_sp) continue;
            parent->InsertChildAt(child_sp, target_index);
        }
    }

private:
    // No-lock queue swap; caller must already hold m_pending_parent_mutex.
    std::vector<std::pair<i32, i32>> TakePendingParentChanges_locked() {
        std::vector<std::pair<i32, i32>> out;
        out.swap(m_pending_parent_changes);
        return out;
    }

    // mutable: ResolveParentNodeId is const but must lock to read the tree.
    mutable std::mutex               m_pending_parent_mutex;
    std::vector<std::pair<i32, i32>> m_pending_parent_changes;
    std::mutex                       m_pending_sort_mutex;
    std::vector<std::pair<i32, i32>> m_pending_child_sorts;
};

// Perspective branch of viewport fill-mode updates: applies `fboAspect` to
// "global", resizes the "global_ortho" overlay (height 1.0, width fboAspect),
// refreshes linked camera followers, and syncs "reflected_perspective" from
// "global".  No-op when "global" is absent or not perspective.
inline void ApplyPerspectiveFillModeAspect(Scene& scene, double fboAspect) {
    auto git = scene.cameras.find("global");
    if (git == scene.cameras.end() || ! git->second || ! git->second->IsPerspective()) return;
    auto& gCam = *git->second;
    gCam.SetAspect(fboAspect);
    gCam.Update();

    if (auto oit = scene.cameras.find("global_ortho"); oit != scene.cameras.end() && oit->second) {
        auto& orthoCam = *oit->second;
        orthoCam.SetWidth(fboAspect);
        orthoCam.SetHeight(1.0);
        orthoCam.Update();
        scene.UpdateLinkedCamera("global_ortho");
    }
    scene.UpdateLinkedCamera("global");
    if (auto rit = scene.cameras.find("reflected_perspective");
        rit != scene.cameras.end() && rit->second) {
        SyncReflectedCamera(gCam, *rit->second);
    }
}

} // namespace wallpaper
