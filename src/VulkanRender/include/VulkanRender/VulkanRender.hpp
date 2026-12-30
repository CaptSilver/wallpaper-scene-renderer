#pragma once

#include "RenderGraph/RenderGraph.hpp"
#include "SceneWallpaperSurface.hpp"
#include "Swapchain/ExSwapchain.hpp"
#include "Type.hpp"

#include <cstdio>
#include <memory>
#include <string>

namespace wallpaper
{
class Scene;
class SceneNode;
struct Image;

namespace vulkan
{
class FinPass;

class VulkanRender {
public:
    VulkanRender();
    ~VulkanRender();

    bool init(RenderInitInfo);

    void destroy();

    void drawFrame(Scene&);
    // Nodiscard: a refused re-upload leaves the old pixels on screen, so the
    // caller must decide whether to retry rather than clear its dirty state.
    [[nodiscard]] bool reuploadTexture(const std::string& key, Image& image);

    // Swap the texture behind `key` for one of another extent and rebind every
    // pass that samples it.  The old texture stays when this returns false.
    // Only call between frames, on the render thread.
    [[nodiscard]] bool replaceTexture(const std::string& key, Image& image);

    // Rewrite the staged vertex data of `node`'s static mesh after the mesh
    // was changed in place (same vertex count).  Nothing reaches the GPU until
    // flushMeshUploads, so a drain that grows several layers pays one upload.
    // Between frames, render thread.
    [[nodiscard]] bool rewriteNodeMesh(SceneNode* node);
    // Upload every mesh rewritten since the last call.  True when none was
    // pending or the upload landed.
    [[nodiscard]] bool flushMeshUploads();

    void clearLastRenderGraph(Scene* scene = nullptr);
    void compileRenderGraph(Scene&, rg::RenderGraph&);
    // Release all resident managed render targets and drain retired images once
    // the device is idle, freeing VRAM during sustained pause.  No-op when
    // residency release is disabled (WEKDE_RT_RESIDENCY=0), uninitialised, or
    // no managed targets are resident.  Render thread only; the next drawFrame()
    // recreates every needed slot transparently through residencyStep().
    void releaseManagedRenderTargets();
    // Logs VMA block/allocation statistics; no-op before the device exists.
    void logMemoryStats(const char* when) const;
    void UpdateCameraFillMode(Scene&, wallpaper::FillMode);

    ExSwapchain* exSwapchain() const;
    bool         inited() const;
    bool         deviceLost() const;
    // False after a compileRenderGraph that bailed out before the scene was
    // uploaded; drawFrame skips every frame until a later compile succeeds.
    bool passLoaded() const;
    // True when deviceLost() was raised by a submit that failed after its fence
    // was reset (nothing will signal it), rather than by VK_ERROR_DEVICE_LOST.
    bool deviceLostFromStrandedFence() const;
    bool hdrContent() const;
    // Update FinPass tonemap state to match the scene's HDR intent. Forces FinPass
    // to re-prepare on next compileRenderGraph if the state changes.
    void setSceneHdrContent(bool hdr);

    // Screenshot support: record a path, then takeScreenshotIfRequested()
    // attempts to capture the most recently presented swapchain image to a PPM
    // file.  screenshotDone() flips true once the current request finishes
    // (whether it succeeded or failed); screenshotOk() is true only when that
    // attempt wrote the file.  Thread-safe; called from the render thread
    // after WaitIdle.
    void setScreenshotPath(const std::string& path);
    bool screenshotDone() const;
    bool screenshotOk() const;

    // Per-pass dump: after the NEXT frame finishes, iterate all
    // CustomShaderPasses and write each one's output render target to
    // `<dir>/pass_<NNN>_<id>_<shader>_<out>.ppm`.  Shows the state of each
    // render target immediately after its producing pass completed —
    // useful for locating where text / colour corruption first appears in
    // an effect chain.  No-op outside first dump frame, so cost is bounded.
    void setPassDumpDir(const std::string& dir);
    bool passDumpDone() const;

    // Push the present-mode policy, output-refresh-hz and target-fps into the
    // live Swapchain so the next acquire/present picks the matching mode.
    // policy is the PresentModePolicy enum encoded as int (0=Auto / 1=Fifo /
    // 2=FifoRelaxed / 3=Mailbox / 4=Immediate).  Forces a swapchain recreate so
    // the new mode takes effect without waiting for the next OUT_OF_DATE.
    // No-op when the renderer isn't initialised yet (the values stick on the
    // Swapchain's pre-Create defaults, picked up at Create() time).  Safe to
    // call before init(); the Swapchain owns the fields and reads them at
    // every Create()/Recreate().
    void setSwapchainPresentPolicy(int policy);
    void setSwapchainOutputRefreshHz(int hz);
    void setSwapchainTargetFps(int fps);

private:
    struct Impl;
    std::unique_ptr<Impl> pImpl;
};
} // namespace vulkan
} // namespace wallpaper