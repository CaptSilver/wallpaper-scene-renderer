#pragma once
#include <memory>
#include <string>

#include "Scene/Scene.h"
#include "Utils/Logging.h"
#include "TextBoxLayout.hpp"
#include "TextLayerResize.hpp"
#include "WPTextRenderer.hpp"
#include "WPTexImageParser.hpp"

namespace wallpaper
{

// True the first time a layer's text is found to need more than its canvas
// holds, so the log says it once per layer and not on every clock tick.
inline bool NoteTextOverflow(TextLayerInfo& tl, const TextBoxFit& fit) {
    if (! fit.overflow || tl.overflowLogged) return false;
    tl.overflowLogged = true;
    return true;
}

inline bool SameTextCanvasGeometry(const TextCanvasPlan& a, const TextCanvasPlan& b) {
    return a.unitsW == b.unitsW && a.unitsH == b.unitsH && a.texW == b.texW && a.texH == b.texH &&
           a.marginX == b.marginX && a.marginY == b.marginY;
}

// Draws `text` into `plan` as a layer on a box canvas, logging the first time
// it needs more than the plan holds.
inline std::shared_ptr<Image> RasterizeIntoPlan(TextLayerInfo& tl, const std::string& text,
                                                const TextCanvasPlan& plan) {
    TextBoxFit fit;
    auto       img = WPTextRenderer::RenderTextBox(tl.fontData,
                                                   tl.pointsize,
                                                   tl.unitsPerPoint,
                                                   text,
                                                   plan,
                                                   tl.halign,
                                                   tl.valign,
                                                   tl.limits,
                                                   &fit);
    if (img && NoteTextOverflow(tl, fit))
        LOG_INFO("text layer id=%d overflows its %dx%d canvas box: needed %dx%d",
                 tl.id,
                 plan.boxW,
                 plan.boxH,
                 fit.neededW,
                 fit.neededH);
    return img;
}

// Rasterize `text` for a text layer into the canvas it currently has.
// Parsing goes through here; the runtime paths use RasterizeTextLayerGrowing.
inline std::shared_ptr<Image> RasterizeTextLayer(TextLayerInfo& tl, const std::string& text) {
    return RasterizeIntoPlan(tl, text, tl.canvas);
}

// What a runtime re-raster produced: the image, the canvas it was drawn into
// and whether that canvas differs from the layer's own.  The layer keeps its
// plan until the GPU side has taken the image (UploadTextLayerRaster).
struct TextRasterOutcome {
    std::shared_ptr<Image> image;
    TextCanvasPlan         plan;
    bool                   grew { false };
    std::string            text; // what was drawn
    // The box the text lays out to, padding included, in layer units.
    i32 boxW { 0 }, boxH { 0 };
};

// The box a laid-out text occupies: its content plus the padding on both sides.
inline void SetLaidOutBox(TextRasterOutcome& out, const TextLayerInfo& tl, i32 contentW,
                          i32 contentH) {
    out.boxW = contentW + 2 * tl.padding.x;
    out.boxH = contentH + 2 * tl.padding.y;
}

// Re-rasterize a layer, growing its canvas first when the text no longer fits
// (layers that are not growable are drawn into the canvas they have).
// A point size change re-plans the canvas for the new metrics; a layer whose
// last growth the GPU refused for this same text and size is drawn clipped
// into its old canvas instead.
inline TextRasterOutcome RasterizeTextLayerGrowing(TextLayerInfo& tl, const std::string& text) {
    TextRasterOutcome out;
    out.plan          = tl.canvas;
    out.text          = text;
    const auto extent = WPTextRenderer::MeasureTextBox(
        tl.fontData, tl.pointsize, tl.unitsPerPoint, text, tl.limits);
    SetLaidOutBox(out, tl, extent.width, extent.height);
    // An effect chain's render targets are cut from the parse-time canvas, so
    // such a layer keeps its extent: longer text is clipped (and logged once).
    if (! tl.growable) {
        out.image = RasterizeTextLayer(tl, text);
        return out;
    }

    const bool backedOff =
        tl.growFailed && tl.growFailedText == text && tl.growFailedPointsize == tl.pointsize;
    if (! backedOff && extent.rowPitch > 0) {
        const double em   = TextEmUnits(tl.pointsize, tl.unitsPerPoint);
        const i32    limW = tl.growLimitW > 0 ? tl.growLimitW : kMaxTextGrowUnits;
        const i32    limH = tl.growLimitH > 0 ? tl.growLimitH : kMaxTextGrowUnits;
        if (tl.pointsizeDirty) {
            bool replanCapped = false;
            out.plan          = ReplanForPointsize(out.plan,
                                                   extent.width,
                                                   extent.height,
                                                   extent.rowPitch,
                                                   em,
                                                   tl.limits,
                                                   limW,
                                                   limH,
                                                   &replanCapped);
            if (replanCapped)
                LOG_INFO("text layer id=%d point-size re-plan held to its growth budget %dx%d",
                         tl.id,
                         limW,
                         limH);
        }

        if (! TextFitsCanvas(out.plan, extent.width, extent.height)) {
            const auto g = GrowTextCanvas(out.plan,
                                          extent.width,
                                          extent.height,
                                          extent.rowPitch,
                                          em,
                                          limW,
                                          limH,
                                          TextGrowth::Double);
            if (g.grew)
                LOG_INFO("text layer id=%d grows its canvas box %dx%d -> %dx%d (needed %dx%d%s)",
                         tl.id,
                         out.plan.boxW,
                         out.plan.boxH,
                         g.plan.boxW,
                         g.plan.boxH,
                         extent.width,
                         extent.height,
                         g.capped ? ", at the size limit" : "");
            out.plan = g.plan;
        }
    }
    out.grew  = ! SameTextCanvasGeometry(out.plan, tl.canvas);
    out.image = RasterizeIntoPlan(tl, text, out.plan);
    return out;
}

// Records the box the layer's text now lays out to, on the layer and in the
// scene's thread-safe mirror that SceneScript reads.
inline void PublishTextLayerBox(Scene& scene, TextLayerInfo& tl, const TextRasterOutcome& out) {
    tl.layoutW = out.boxW;
    tl.layoutH = out.boxH;
    scene.SetTextLayerBox(tl.id, out.boxW, out.boxH);
}

// Hands a re-rasterized layer to the renderer and settles the layer's canvas.
// `Render` provides reuploadTexture, replaceTexture and rewriteNodeMesh (the
// VulkanRender members of those names); the rewritten card reaches the GPU when
// the caller flushes mesh uploads once for the whole drain.  True once the pixels are on the GPU;
// false leaves the layer as it was so the caller retries.
//
// A grown canvas goes in the order that keeps a failure harmless: the new
// texture first (the old one survives a refusal), then the card and the plan
// the layer will draw with.
template<class Render>
bool UploadTextLayerRaster(Scene& scene, TextLayerInfo& tl, TextRasterOutcome& out,
                           Render& render) {
    if (! out.image) return false;
    out.image->key = tl.textureKey;
    if (! out.grew) {
        if (! render.reuploadTexture(tl.textureKey, *out.image)) return false;
        PublishTextLayerBox(scene, tl, out);
        return true;
    }

    if (! render.replaceTexture(tl.textureKey, *out.image)) {
        tl.growFailed          = true;
        tl.growFailedText      = out.text;
        tl.growFailedPointsize = tl.pointsize;
        LOG_ERROR("text layer id=%d could not grow its canvas to %dx%d px; drawing clipped",
                  tl.id,
                  out.plan.texW,
                  out.plan.texH);
        return false;
    }
    tl.growFailed = false;
    tl.growFailedText.clear();
    // A later graph build parses this key again and must find the new extent.
    if (auto* parser = dynamic_cast<WPTexImageParser*>(scene.imageParser.get()))
        parser->RegisterImage(tl.textureKey, out.image);

    tl.canvas    = out.plan;
    tl.texWidth  = out.plan.texW;
    tl.texHeight = out.plan.texH;
    if (! ApplyTextCanvasToNode(tl, out.plan) || ! render.rewriteNodeMesh(tl.node))
        LOG_ERROR("text layer id=%d grew its texture but its card could not be refreshed", tl.id);
    PublishTextLayerBox(scene, tl, out);
    return true;
}

} // namespace wallpaper
