#pragma once
#include <algorithm>
#include <cmath>

#include "Core/Literals.hpp"
#include "TextLimits.h"

namespace wallpaper
{

// Longest side of a text canvas.  A layer that needs more draws at a reduced
// scale; the card stays in layer units.
inline constexpr i32 kMaxTextCanvasSide = 4096;

// Layers whose text can grow without a limit still get this much room: 16 ems
// across and two rows down.
inline constexpr double kTextFloorEms  = 16.0;
inline constexpr i32    kTextFloorRows = 2;

// The one canvas a text layer draws into.  The box starts as what the layer's
// text and limits ask for plus headroom; when text outgrows it the plan grows
// (GrowTextCanvas) and the layer's texture is replaced, since a re-upload must
// keep its extent.
struct TextCanvasPlan {
    i32   boxW { 1 }, boxH { 1 };       // layout capacity, layer units
    i32   marginX { 0 }, marginY { 0 }; // kept round the box on each side, layer units
    i32   unitsW { 1 }, unitsH { 1 };   // whole card: box plus margins, layer units
    i32   texW { 1 }, texH { 1 };       // canvas pixels
    float pxPerUnit { 1.0f };           // below 1 once the cap bites
    i32   marginXPx { 0 }, marginYPx { 0 };
};

// Most layer units a canvas may grow to on one side.  Beyond that the text is
// clipped; texture memory, not layout, is what this protects.
inline constexpr i32 kMaxTextGrowUnits = 16384;

// Everything derived from a box and its margins: the card, the texture extent
// and the scale the cap forces.  Shared by planning and growth so both agree
// on how an oversized box is reduced.
inline TextCanvasPlan FinishTextCanvasPlan(i32 boxW, i32 boxH, i32 marginX, i32 marginY) {
    TextCanvasPlan p;
    p.boxW    = std::max<i32>(1, boxW);
    p.boxH    = std::max<i32>(1, boxH);
    p.marginX = marginX;
    p.marginY = marginY;
    p.unitsW  = p.boxW + 2 * p.marginX;
    p.unitsH  = p.boxH + 2 * p.marginY;

    const double cap = static_cast<double>(kMaxTextCanvasSide);
    const double r   = std::min({ 1.0, cap / p.unitsW, cap / p.unitsH });
    p.pxPerUnit      = static_cast<float>(r);
    p.texW      = std::clamp<i32>(static_cast<i32>(std::ceil(p.unitsW * r)), 1, kMaxTextCanvasSide);
    p.texH      = std::clamp<i32>(static_cast<i32>(std::ceil(p.unitsH * r)), 1, kMaxTextCanvasSide);
    p.marginXPx = static_cast<i32>(std::lround(p.marginX * r));
    p.marginYPx = static_cast<i32>(std::lround(p.marginY * r));
    return p;
}

// Half a row on every side: enough for an italic or script overhang, a
// negative left bearing, or accents stacked above the ascender.
inline i32 TextCanvasMargin(i32 rowPitch) { return std::max<i32>(2, (rowPitch + 1) / 2); }

// The editor's padding for a layer that is drawn through an offscreen pass
// (effects, a colour blend mode, an opaque background), in layer units per
// axis.  Zero on an axis keeps the default half-row margin there, so ink that
// overhangs the box is not cut.
struct TextPadding {
    i32 x { 0 }, y { 0 };
};

// Capacity of a text layer, per axis: a limited axis gets its limit, an
// unlimited one the floor, and neither is smaller than the initial text.
// contentW/H are the laid-out initial text, rowPitch and emUnits its metrics.
inline TextCanvasPlan PlanTextCanvas(i32 contentW, i32 contentH, i32 rowPitch, double emUnits,
                                     const TextLimits& limits, TextPadding padding = {}) {
    const i32 defaultMargin = TextCanvasMargin(rowPitch);
    const i32 marginX       = padding.x > 0 ? padding.x : defaultMargin;
    const i32 marginY       = padding.y > 0 ? padding.y : defaultMargin;

    // The floor is headroom for later growth, so it never costs resolution on
    // its own: capped to what the canvas holds at scale 1.
    const i32 floorW = std::min<i32>(static_cast<i32>(std::ceil(kTextFloorEms * emUnits)),
                                     kMaxTextCanvasSide - 2 * marginX);
    const i32 floorH = std::min<i32>(kTextFloorRows * rowPitch, kMaxTextCanvasSide - 2 * marginY);

    const i32 wantW = (limits.limitWidth && limits.maxWidth > 0.0f)
                          ? static_cast<i32>(std::floor(limits.maxWidth))
                          : floorW;
    const i32 wantH = limits.maxRows > 0 ? limits.maxRows * rowPitch : floorH;
    return FinishTextCanvasPlan(std::max<i32>({ 1, contentW, wantW }),
                                std::max<i32>({ 1, contentH, wantH }),
                                marginX,
                                marginY);
}

// How much extra room a growth step takes.  Double suits a layer whose canvas
// is only a texture (text can keep appending); Fit takes just what is needed,
// for a canvas that is also the space effects are drawn in.
enum class TextGrowth
{
    Double,
    Fit,
};

struct TextCanvasGrowth {
    TextCanvasPlan plan;
    bool           grew { false };   // the box got larger on some axis
    bool           capped { false }; // the need went past the unit limit
};

// The plan after text of needW x needH layer units outgrew `cur`.  Only an
// axis that overflowed changes, it never gets smaller, and it stops at
// maxBoxW/maxBoxH (the caller's budget, itself at most kMaxTextGrowUnits).
// Widths grow in whole ems and heights in whole rows so successive steps land
// on the same grid.
inline TextCanvasGrowth GrowTextCanvas(const TextCanvasPlan& cur, i32 needW, i32 needH,
                                       i32 rowPitch, double emUnits, i32 maxBoxW, i32 maxBoxH,
                                       TextGrowth policy) {
    auto roundUp = [](i32 v, double step) {
        if (step < 1.0) return v;
        return static_cast<i32>(std::ceil(static_cast<double>(v) / step) * step);
    };
    auto axis = [&](i32 curBox, i32 need, double step, i32 limit, bool& capped) {
        if (need <= curBox) return curBox;
        i32 want = need;
        if (policy == TextGrowth::Double) want = std::max<i32>(need, 2 * curBox);
        want = roundUp(want, step);
        if (want > limit) {
            capped = true;
            want   = limit;
        }
        return std::max<i32>(curBox, want);
    };

    TextCanvasGrowth out;
    const i32        boxW = axis(cur.boxW, needW, emUnits, maxBoxW, out.capped);
    const i32 boxH = axis(cur.boxH, needH, static_cast<double>(rowPitch), maxBoxH, out.capped);
    out.grew       = boxW != cur.boxW || boxH != cur.boxH;
    out.plan       = out.grew ? FinishTextCanvasPlan(boxW, boxH, cur.marginX, cur.marginY) : cur;
    return out;
}

// The plan after the point size changed: planned afresh for the new metrics,
// but neither the box nor the margins shrink, so a layer dragged smaller keeps
// the extent it has (and its texture) and one dragged larger only grows.  The
// fresh box is held to the layer's growth budget (limW/limH) like any other
// growth; a box already past the budget stays as it is.  `capped` is set when
// the budget cut the fresh plan.
inline TextCanvasPlan ReplanForPointsize(const TextCanvasPlan& cur, i32 contentW, i32 contentH,
                                         i32 rowPitch, double emUnits, const TextLimits& limits,
                                         i32 limW = kMaxTextGrowUnits, i32 limH = kMaxTextGrowUnits,
                                         bool* capped = nullptr) {
    const auto fresh = PlanTextCanvas(contentW, contentH, rowPitch, emUnits, limits);
    if (capped) *capped = fresh.boxW > limW || fresh.boxH > limH;
    return FinishTextCanvasPlan(std::max(cur.boxW, std::min(fresh.boxW, limW)),
                                std::max(cur.boxH, std::min(fresh.boxH, limH)),
                                std::max(cur.marginX, fresh.marginX),
                                std::max(cur.marginY, fresh.marginY));
}

// What a layout needs, in layer units: the box the saved size would describe.
struct TextBoxExtent {
    i32 width { 0 }, height { 0 }, rowPitch { 0 };
};

// How a raster compared with its canvas: the box the laid-out text needed and
// whether that went past what the plan reserved.
struct TextBoxFit {
    i32  neededW { 0 }, neededH { 0 };
    bool overflow { false };
};

// Whether text laid out needW by needH layer units fits the plan's box.
inline bool TextFitsCanvas(const TextCanvasPlan& p, i32 needW, i32 needH) {
    return needW <= p.boxW && needH <= p.boxH;
}

} // namespace wallpaper
