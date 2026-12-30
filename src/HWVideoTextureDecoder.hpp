#pragma once
#include "VideoTextureDecoder.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

typedef void*        EGLDisplay;
typedef void*        EGLContext;
typedef void*        EGLConfig;
typedef unsigned int GLuint;
struct gbm_device;

namespace wallpaper
{

/// A DRM render node the hardware decoder can run on, with the kernel driver
/// bound to it ("i915", "amdgpu", "nvidia", ...).  `driver` is empty when it
/// can't be told (not a device node, no sysfs entry).
struct HwDecodeRenderNode {
    std::filesystem::path path;
    std::string           driver;
};

/// Kernel driver of the character device major:minor, read from
/// <sysRoot>/dev/char/<major>:<minor>/device/driver.  Empty when there is none.
std::string hwDecodeKernelDriver(unsigned int devMajor, unsigned int devMinor,
                                 const std::filesystem::path& sysRoot = "/sys");

/// Puts `nodes` in the order they are tried: nodes that can do VA-API first,
/// the proprietary NVIDIA driver (no VA-API; decodes through nvdec) last, by
/// file name inside each group.  On a hybrid laptop that is the integrated GPU
/// first, whatever order the directory lists the nodes in.
void sortHwDecodeRenderNodes(std::vector<HwDecodeRenderNode>& nodes);

/// mpv's hwdec for a node bound to `driver`: "nvdec" for the NVIDIA driver,
/// which has no VA-API, "vaapi" for everything else.  One decoder, not a list:
/// a list would let a failed VA-API on an iGPU wake the NVIDIA card for nvdec.
const char* hwDecodeHwdecFor(std::string_view driver);

/// mpv's `gpu-hwdec-interop` matching `driver`: "cuda" for NVIDIA, "vaapi"
/// for everything else.  Pinning this stops libmpv's default "auto" (= "all")
/// from probing drmprime-overlay against drm_params.fd == -1 or waking an idle
/// NVIDIA GPU on a hybrid laptop.
const char* hwDecodeInteropFor(std::string_view driver);

/// True when `driver` needs `MPV_RENDER_PARAM_DRM_DISPLAY_V2` carrying a DRM
/// render-node fd (VA-API); NVIDIA's CUDA/NVDEC interop does not.
bool hwDecodeUsesDrmRenderNode(std::string_view driver);

/// RAII scope guard that binds an EGL context on construction and unbinds
/// (`EGL_NO_CONTEXT`) on destruction or `release()`.  Non-copyable,
/// non-movable; skips unbinding when construction failed to bind.
class ScopedEglContext {
public:
    using MakeCurrentFn = std::function<bool(EGLDisplay, EGLContext)>;

    ScopedEglContext(EGLDisplay display, EGLContext context);
    ScopedEglContext(EGLDisplay display, EGLContext context, MakeCurrentFn makeCurrent);
    ~ScopedEglContext();

    ScopedEglContext(const ScopedEglContext&)            = delete;
    ScopedEglContext& operator=(const ScopedEglContext&) = delete;
    ScopedEglContext(ScopedEglContext&&)                 = delete;
    ScopedEglContext& operator=(ScopedEglContext&&)      = delete;

    bool bound() const noexcept { return m_bound; }
    void release() noexcept;

private:
    EGLDisplay    m_display { nullptr };
    MakeCurrentFn m_makeCurrent;
    bool          m_bound { false };
};

/// Ordered hooks for tearing down an HWVideoTextureDecoder's GL/mpv/EGL/GBM/FD
/// resources on any thread (e.g. `wek:reaper`).
struct HwVideoTeardownOps {
    ScopedEglContext::MakeCurrentFn             makeCurrent;
    std::function<void()>                       freeMpvRenderCtx;
    std::function<void()>                       cleanupGL;
    std::function<void()>                       terminateMpv;
    std::function<void(EGLDisplay, EGLContext)> destroyContext;
    std::function<void(EGLDisplay)>             terminateDisplay;
    std::function<void()>                       releaseThread;
    std::function<void()>                       destroyGbm;
    std::function<void()>                       closeFds;
};

/// Tears down HW video decoder resources in the required EGL/mpv order:
/// bind EGL -> freeMpvRenderCtx -> cleanupGL (if bound) -> unbind ->
/// terminateMpv -> destroyContext -> terminateDisplay -> releaseThread ->
/// destroyGbm -> closeFds.
void teardownHwVideoDecoder(EGLDisplay& display, EGLContext& context,
                            const HwVideoTeardownOps& ops);

/// The renderD* entries of `driRoot`, in the order they are tried.
std::vector<HwDecodeRenderNode>
listHwDecodeRenderNodes(const std::filesystem::path& driRoot,
                        const std::filesystem::path& sysRoot = "/sys");

/// Hardware-accelerated video texture decoder using mpv's OpenGL render API
/// with a headless EGL context. VA-API (nvdec on the NVIDIA driver) decodes on
/// GPU, mpv renders to GL FBO, glReadPixels copies RGBA to CPU buffer for
/// Vulkan upload.
class HWVideoTextureDecoder : public VideoTextureDecoder {
public:
    HWVideoTextureDecoder(int width, int height);
    ~HWVideoTextureDecoder() override;

    bool open(const std::string& path, std::string* outError = nullptr) override;

protected:
    void renderFrame() override;

private:
    bool initEGL(std::string* outError = nullptr);
    void teardown();
    void cleanupGL();

    EGLDisplay    m_eglDisplay { nullptr };
    EGLContext    m_eglContext { nullptr };
    ::gbm_device* m_gbmDevice { nullptr };
    int           m_drmFd { -1 };
    // The render node again, opened a second time for VA-API (see open()).
    int         m_vaFd { -1 };
    std::string m_nodePath;
    std::string m_nodeDriver; // kernel driver of m_nodePath, picks the hwdec

    GLuint m_fbo { 0 };
    GLuint m_fboTex { 0 };
};

} // namespace wallpaper
