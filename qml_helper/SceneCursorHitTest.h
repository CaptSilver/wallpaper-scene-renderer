#pragma once

#include <QtQml/QJSValue>
#include <cmath>

namespace scenebackend
{

// Camera-parallax parameters, mirror of WPShaderValueUpdater::m_parallax +
// m_mousePos.  The shader MVP path shifts a node's model matrix by
// `(nodePos - camPos + mouseVec) * parallaxDepth * amount` for main-camera
// draws, and we mirror the same offset here so clicks land on the layer's
// rendered position.
//
// Layer eligibility is already baked into the proxy's _state.parallaxDepth:
// WPSceneParser zeros it for layers whose final main-camera draw is a
// compose node that doesn't inherit parallax (see ParseImageObj's
// `!hasEffect` branch).  That means you can always pass the global config
// through `para.enable = true` — the shift degenerates to zero per-layer
// when the depth is zero, so layers not visibly shifted are hit-tested
// at their authored origin.
struct CursorParallax {
    bool  enable { false };
    float amount { 0.5f };
    float mouseInfluence { 0.1f };
    float camX { 0.0f }; // camera position X in scene units (ortho center)
    float camY { 0.0f };
    float mouseNx { 0.5f }; // mouse X widget-normalized 0..1
    float mouseNy { 0.5f }; // mouse Y widget-normalized 0..1 (top-down)
    float orthoW { 1920.0f };
    float orthoH { 1080.0f };
};

// Hit-test against a layer proxy built by _makeLayerProxy (SceneBackend
// embeds its state under `_state` with origin/scale/size subobjects).
// Centered on origin, width/height scaled by |scale|, or tested in the layer's
// own frame when the proxy carries `worldAxes`.  Returns false when
// size is zero or the proxy lacks the expected shape — text layers that
// don't route through WPImageObject used to fall into that case;
// WPSceneParser now feeds text dimensions through nameToObjState so the
// hitbox matches the rendered text.
//
// When `para.enable` is true and the proxy carries a non-zero `parallaxDepth`,
// the hit-test centre is shifted by the same amount the shader MVP shifts the
// rendered quad, so a mouse-driven parallax offset doesn't take cursor clicks
// out from under the layer they're supposed to hit.
inline bool hitTestLayerProxy(const QJSValue& thisLayerProxy, float sceneX, float sceneY,
                              const CursorParallax& para = {}) {
    if (! thisLayerProxy.isObject()) return false;
    QJSValue state = thisLayerProxy.property("_state");
    if (! state.isObject()) return false;

    // WE `solid` field: when explicitly false the layer opts out of cursor
    // hit-testing.  Wallpaper 2866203962's playerplay alpha script toggles
    // `element.solid = false` when media-control buttons fade out so the
    // invisible quads don't swallow clicks meant for the layers below.
    // Undefined means "on" by default — scripts only set it explicitly.
    QJSValue solid = state.property("solid");
    if (solid.isBool() && solid.toBool() == false) return false;

    // Prefer parse-time-baked worldOrigin / worldScale when present.  Those
    // compose the full authored parent chain (image AND group ancestors),
    // so the world-space cursor compares against the world-space layer rect.
    // The local `origin`/`scale` properties are still authoritative for
    // unparented layers (top-level scene objects, dynamic-pool slots, and
    // layers whose script has rewritten `.origin = ...` at runtime), so
    // fall back to them when worldOrigin is missing.
    QJSValue size = state.property("size");
    QJSValue origin, scale;
    bool     usedWorld = false;
    QJSValue wo        = state.property("worldOrigin");
    QJSValue ws        = state.property("worldScale");
    if (wo.isObject() && ws.isObject()) {
        origin    = wo;
        scale     = ws;
        usedWorld = true;
    } else {
        origin = state.property("origin");
        scale  = state.property("scale");
    }

    float ox = (float)origin.property("x").toNumber();
    float oy = (float)origin.property("y").toNumber();
    float sx = (float)scale.property("x").toNumber();
    float sy = (float)scale.property("y").toNumber();
    float sw = (float)size.property("x").toNumber();
    float sh = (float)size.property("y").toNumber();
    if (sw <= 0 || sh <= 0) return false;

    // Apply parallax shift so the hit-test matches the rendered visual.
    // Mirrors WPShaderValueUpdater.cpp's MVP branch.
    if (para.enable) {
        QJSValue pd = state.property("parallaxDepth");
        float    dx = (float)pd.property("x").toNumber();
        float    dy = (float)pd.property("y").toNumber();
        if (dx != 0.0f || dy != 0.0f) {
            float mouseVx = (0.5f - para.mouseNx) * para.orthoW * para.mouseInfluence;
            float mouseVy = (para.mouseNy - 0.5f) * para.orthoH * para.mouseInfluence;
            float paraX   = (ox - para.camX + mouseVx) * dx * para.amount;
            float paraY   = (oy - para.camY + mouseVy) * dy * para.amount;
            ox += paraX;
            oy += paraY;
        }
    }

    // An aligned layer's card is drawn off its origin by `anchor`, after the
    // parallax shift (which the renderer takes from the bare node origin).
    // With a world origin the shift comes pre-transformed (`worldAnchor`), so a
    // mirrored or rotated layer keeps its card on the side it is drawn.
    QJSValue anchor      = state.property("anchor");
    QJSValue worldAnchor = state.property("worldAnchor");
    if (usedWorld && worldAnchor.isObject()) {
        ox += (float)worldAnchor.property("x").toNumber();
        oy += (float)worldAnchor.property("y").toNumber();
    } else if (anchor.isObject()) {
        ox += (float)anchor.property("x").toNumber() * sx;
        oy += (float)anchor.property("y").toNumber() * sy;
    }

    // A rotated or sheared layer is a box in its own frame, not in the scene's.
    // The world linear part carries scale too, so the delta from the card centre
    // goes through its inverse and meets the local-size box.
    QJSValue axes = state.property("worldAxes");
    if (usedWorld && axes.isArray()) {
        float a   = (float)axes.property(0).toNumber();
        float b   = (float)axes.property(1).toNumber();
        float c   = (float)axes.property(2).toNumber();
        float d   = (float)axes.property(3).toNumber();
        float det = a * d - b * c;
        // A flattened layer has no inverse; the aligned box below still answers.
        if (std::isfinite(det) && std::abs(det) > 1e-9f) {
            float dx = sceneX - ox;
            float dy = sceneY - oy;
            float lx = (d * dx - b * dy) / det;
            float ly = (-c * dx + a * dy) / det;
            return std::abs(lx) < sw / 2.0f && std::abs(ly) < sh / 2.0f;
        }
    }

    float halfW = sw * std::abs(sx) / 2.0f;
    float halfH = sh * std::abs(sy) / 2.0f;
    return std::abs(sceneX - ox) < halfW && std::abs(sceneY - oy) < halfH;
}

} // namespace scenebackend
