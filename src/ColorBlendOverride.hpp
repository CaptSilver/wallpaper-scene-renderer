#pragma once
#include "Type.hpp"

namespace wallpaper
{

// The blend each step of an image layer uses once its colorBlendMode has a
// hardware equivalent (`override`, or Disable for none).
struct LayerBlend {
    BlendMode base;  // the layer's own image draw
    BlendMode final; // the step that composites the layer onto the scene
};

// colorBlendMode says how the finished layer composites onto the scene.
// - Opaque (hardware Screen) ignores alpha, so on a layer with effects the
//   image draw into the chain's ping-pong buffer must not leave colour where
//   the image is transparent: it uses PremultipliedColorOnly so transparent
//   pixels stay zeroed while keeping the buffer's alpha.
// - Normal (shader BLENDMODE passthrough) blends against the screen in
//   fragment code and writes screen.a into gl_FragColor.a, so the terminal
//   must overwrite directly while the base draw keeps the material's own
//   blend into the cleared ping-pong buffer.
// - Additive already weights colour by alpha (SRC_ALPHA) and applies to both
//   steps.
inline LayerBlend SplitColorBlendOverride(BlendMode material, BlendMode override, bool hasEffect) {
    const BlendMode final = override != BlendMode::Disable ? override : material;
    if (hasEffect && override == BlendMode::Opaque)
        return { BlendMode::PremultipliedColorOnly, final };
    if (hasEffect && override == BlendMode::Normal) return { material, final };
    return { final, final };
}

} // namespace wallpaper
