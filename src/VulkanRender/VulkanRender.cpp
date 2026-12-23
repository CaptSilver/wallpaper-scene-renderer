#include "VulkanRender.hpp"
#include "Image.hpp"

#include "Utils/Logging.h"
#include "Utils/SceneProfiler.h"
#include "RenderGraph/RenderGraph.hpp"
#include "Scene/Scene.h"
#include "Scene/ConcurrentRenderers.h"
#include "Interface/IShaderValueUpdater.h"

#include "Utils/Algorism.h"

#include <glslang/Public/ShaderLang.h>
#include "WPShaderParser.hpp"
#include "WPTexImageParser.hpp"
#include "SpecTexs.hpp"
#include <unordered_set>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cmath>

#include "Vulkan/StagingBufferDetail.hpp"
#include "Vulkan/Device.hpp"
#include "Vulkan/TextureCache.hpp"
#include "Vulkan/TextureCacheDetail.hpp"
#include "Vulkan/Swapchain.hpp"
#include "Vulkan/SwapchainPolicy.hpp"
#include "Vulkan/VulkanExSwapchain.hpp"
#include "Swapchain/ExInteropSync.hpp"

#include "VulkanPass.hpp"
#include "PrePass.hpp"
#include "FinPass.hpp"
#include "VulkanRender/ReadbackPixels.hpp"
#include "SwapchainRecreate.hpp"
#include "CustomShaderPass.hpp"
#include "SkyboxPass.hpp"
#include "CopyPass.hpp"
#include "Resource.hpp"
#include "VulkanRender/PassCacheAlias.hpp"
#include "VulkanRender/PassMerge.hpp"
#include "Vulkan/FenceWaitRetry.hpp"
#include "Vulkan/BoundedDeviceIdle.hpp"
#include "FrameFenceCycle.hpp"

#include "Core/ArrayHelper.hpp"
#include "Core/MapSet.hpp"

#include <cassert>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <mutex>
#include <atomic>
#include <cstdio>

#if ENABLE_RENDERDOC_API
#    include "RenderDoc.h"
#endif

using namespace wallpaper::vulkan;

// 10 s per fence wait (see FenceWaitRetry.hpp).  The arithmetic there has to be 64-bit: in
// unsigned int it wraps to 1.41 s, which promoted any 4.2 s stall to device-lost.
constexpr uint64_t vk_wait_time { kFenceWaitNs };
static_assert(vk_wait_time == 10'000'000'000ull);
// 2 frames in flight: lets CPU record frame N+1 while GPU executes frame N,
// collapsing drawFrame wallclock from (CPU + GPU) to max(CPU, GPU) at
// steady state.  Per-slot resources: command buffer, fence, semaphore pair,
// and a staging slot inside m_dyn_buf (GPU buffer stays shared — intra-
// queue ordering serialises the copies).
constexpr uint32_t kFramesInFlight = 2;
// 1 one-shot upload cmd (vertex_buf seeding at compile) + kFramesInFlight
// render cmds (one per in-flight slot).
constexpr uint32_t vk_command_num { 1 + kFramesInFlight };

// Like vvk's VVK_CHECK_ACT but also sets m_device_lost on VK_ERROR_DEVICE_LOST,
// so the caller's frame bails out through the device-lost recovery path.
#define VVK_CHECK_DEVICE_LOST_ACT(act, f)                         \
    {                                                             \
        VkResult _res = (f);                                      \
        if (_res != VK_SUCCESS && _res != VK_SUBOPTIMAL_KHR) {    \
            LOG_ERROR("VkResult is \"%s\"", vvk::ToString(_res)); \
            if (_res == VK_ERROR_DEVICE_LOST) {                   \
                m_device_lost = true;                             \
            }                                                     \
            act;                                                  \
        }                                                         \
    }
#define VVK_CHECK_DEVICE_LOST(f) VVK_CHECK_DEVICE_LOST_ACT(return, f)
// For the frame steps that report "abandoned" as a bool instead of returning
// from the draw call itself.
#define VVK_CHECK_DEVICE_LOST_BOOL(f) VVK_CHECK_DEVICE_LOST_ACT(return false, f)

constexpr std::array base_inst_exts {
    Extension { false, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME },
};
constexpr std::array base_device_exts {
    Extension { false, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME },
    Extension { true, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME },
    Extension { true, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME },
    Extension { true, VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME },
    Extension { true, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME },
    Extension { true, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME }
};

struct VulkanRender::Impl {
    Impl() = default;
    ~Impl() {
        // Stop counting toward other screens' quality tier once this renderer
        // is gone (screen unplug, wallpaper switch, containment teardown).
        ConcurrentRenderers::Instance().Remove(this);
    }

    bool init(RenderInitInfo);
    void destroy();
    bool hdrOutput() const { return m_hdr_output; }
    bool hdrContent() const { return m_hdr_content; }

    void drawFrame(Scene&);

    bool CreateRenderingResource(RenderingResources&, vvk::CommandBuffer cmd);
    bool CreateRenderFinishedSemaphores();
    void DestroyRenderingResource(RenderingResources&);

    void clearLastRenderGraph(Scene* scene);
    void waitDeviceIdleBounded(const char* what);
    // The device was given up on and nothing known to be running needs the wait.
    // A stranded frame fence or re-upload copy sets m_device_lost too but
    // leaves the device healthy with work possibly still running.
    bool idleWaitSkippableNow() const {
        return vulkan::idleWaitSkippable(
            m_device_lost, m_fence_stranded || m_device->tex_cache().ReuploadStranded());
    }
    bool rewriteNodeMesh(SceneNode* node);
    bool flushMeshUploads();
    bool m_mesh_upload_pending { false };
    void compileRenderGraph(Scene&, rg::RenderGraph&);
    void UpdateCameraFillMode(Scene&, wallpaper::FillMode);

    bool     initRes();
    void     drawFrameSwapchain();
    void     drawFrameOffscreen();
    VkResult drainRenderDone(size_t slot);
    void     setRenderTargetSize(Scene&, rg::RenderGraph&);

    // Routes a failed frame cycle into the device-lost recovery.  A submit
    // failure other than DEVICE_LOST (e.g. out of memory) leaves the slot's
    // fence reset and never signalled; see frameCycleNeedsRecovery.
    // Returns false when the frame must stop.
    bool checkFrameCycle(VkResult cycle, bool fence_stranded) {
        if (cycle == VK_SUCCESS || cycle == VK_SUBOPTIMAL_KHR) return true;
        LOG_ERROR("VkResult is \"%s\"", vvk::ToString(cycle));
        if (frameCycleNeedsRecovery(cycle, fence_stranded)) {
            // The recovery path says "device lost" either way; name the real
            // cause (and record it for deviceLostFromStrandedFence) so a
            // rebuild loop is readable.
            if (cycle != VK_ERROR_DEVICE_LOST) {
                LOG_ERROR("submit failed (%s) after fence reset; fence stranded, rebuilding device",
                          vvk::ToString(cycle));
                m_fence_stranded = true;
            }
            m_device_lost = true;
        }
        return false;
    }

    Instance                m_instance;
    std::unique_ptr<Device> m_device;

    std::unique_ptr<PrePass> m_prepass { nullptr };
    std::unique_ptr<FinPass> m_finpass { nullptr };

    ReDrawCB m_redraw_cb;

    std::unique_ptr<StagingBuffer> m_vertex_buf { nullptr };
    std::unique_ptr<StagingBuffer> m_dyn_buf { nullptr };

    vvk::CommandBuffers                             m_cmds;
    vvk::CommandBuffer                              m_upload_cmd;
    std::array<vvk::CommandBuffer, kFramesInFlight> m_render_cmds;

    bool m_with_surface { false };
    // Written on the render thread at init, read from the main looper via
    // renderInited() (the post-init property replay does exactly that).
    std::atomic<bool> m_inited { false };
    bool              m_pass_loaded { false };
    bool              m_staging_ok { true };
    bool              m_device_lost { false };
    // Set with m_device_lost when the cause was a submit that failed after its
    // fence was reset, not a real VK_ERROR_DEVICE_LOST; lets the recovery log
    // name what actually happened.
    bool m_fence_stranded { false };

    bool m_hdr_output { false };
    bool m_hdr_content { false };
    // Set when Acquire or Present returns VK_ERROR_OUT_OF_DATE_KHR (Wayland
    // resize / output unplug). Consumed at the start of the next
    // drawFrameSwapchain to drop in a fresh swapchain via Swapchain::Recreate.
    bool m_swapchain_needs_recreate { false };

    std::unique_ptr<VulkanExSwapchain>              m_ex_swapchain;
    std::array<RenderingResources, kFramesInFlight> m_rendering_resources;
    uint64_t                                        m_frame_index { 0 };

    // Per slot, for the submit that drains a dropped frame's render-done.  Made
    // on first use, unsignalled, and reset after every wait.
    std::array<vvk::Fence, kFramesInFlight> m_fence_drain;

    // Swapchain synchronization semaphores — one pair per in-flight slot.
    std::array<vvk::Semaphore, kFramesInFlight> m_sem_image_available;
    // One per swapchain image, indexed by the acquired image: the present that
    // waits on a semaphore is only done with it when that image comes back from
    // acquire, which the frame-slot fence does not tell us.
    std::vector<vvk::Semaphore> m_sem_render_finished;

    std::vector<VulkanPass*> m_passes;

    // Frame-scoped record of which depth images this frame's passes have
    // already cleared+transitioned (CustomShaderPass::recordDepthInit's
    // per-handle latch); cleared at the top of each drawFrame*/drawFrameOffscreen
    // and wired onto every CustomShaderPass in compileRenderGraph via
    // setDepthInitedFrameSet.  Lives here, not as a namespace-scope global in
    // CustomShaderPass.cpp, so it only dies when this Impl does -- which
    // ~MainHandler already guarantees happens after the render Looper is
    // joined, instead of whenever exit() happens to run static destructors
    // relative to a render thread that might still be mid-frame.
    std::unordered_set<VkImage> m_depth_inited_frame;

    // Keys (render-target slot ids; image handles for depth and MSAA) of what
    // some pass actually drew this frame and the frame before.  Lets a cached
    // pass notice that a producer it samples re-ran; the previous frame's set
    // covers a reader ordered ahead of its writer.  Advanced with the depth
    // tracker at the top of each frame.
    std::unordered_set<ResidencyKey> m_rewritten_frame;
    std::unordered_set<ResidencyKey> m_rewritten_last_frame;

    // Screenshot request.  Set from any thread via setScreenshotPath;
    // consumed on the render thread inside drawFrameSwapchain after WaitIdle.
    std::mutex        m_screenshot_mutex;
    std::string       m_pending_screenshot_path;
    std::atomic<bool> m_screenshot_done { false };

    // Per-pass RT dump request.  When set, after the next frame's WaitIdle
    // we iterate every CustomShaderPass, read back its output image, and
    // write a PPM file.  Drops the dir on completion so repeat captures
    // need a fresh set-call.
    std::mutex        m_pass_dump_mutex;
    std::string       m_pending_pass_dump_dir;
    std::atomic<bool> m_pass_dump_done { false };

    void takeScreenshotIfRequested(VkImage swap_image, VkFormat swap_format, uint32_t width,
                                   uint32_t height);
    void dumpPassesIfRequested();

    // Residency: per-pass demand inputs fixed at compile, the per-frame half,
    // the slot table by id and which slots need a clear when they get an image.
    std::vector<PassDemandStatic> m_demand_static;
    std::vector<PassDemandFrame>  m_demand_frame;
    // Reused every frame so an idle frame allocates nothing.
    DemandResult      m_demand_result;
    std::vector<bool> m_resident_now, m_blocked;
    // Set at load: every managed slot has its image, so with the eager switch on
    // there is nothing for the per-frame step to create, release or block.
    bool                           m_eager_all_resident { false };
    std::vector<RtSlot*>           m_slot_by_id;
    std::vector<bool>              m_slot_clear_on_attach;
    std::vector<CustomShaderPass*> m_csp_by_pass; // parallel to m_passes; nullptr for other kinds
    // Passes drawing into each slot, by slot id: their framebuffers go with
    // the image.
    std::vector<std::vector<CustomShaderPass*>> m_slot_writers;
    std::uint32_t                               m_rt_hold_frames { kDefaultHoldFrames };
    bool                                        m_rt_release_enabled { true };
    void                                        releaseSlot(RtSlot& slot);
    // Two timestamps per in-flight frame around the initial-state batch, read
    // back under the fence of the frame that wrote them.  Only when debug
    // logging is on: the measurement is for the frame-time report.
    vvk::QueryPool                    m_rt_timestamps;
    bool                              m_rt_gpu_timing { false };
    std::array<bool, kFramesInFlight> m_rt_ts_pending {};
    // Set while recording; becomes m_rt_ts_pending only once the frame is
    // submitted, since a frame abandoned after record leaves queries nobody
    // will ever complete.
    bool m_rt_ts_recorded { false };
    // Counts and step cost since the last DIAG line; reset there.
    ResidencyWindow m_rt_window;

    void                     buildResidencyTables();
    const std::vector<bool>& computeDemand();
    void                     applyOutputNeeded(const std::vector<bool>& needed);
    void                     noteCreateFailure(RtSlot& slot, bool log);
    void                     createLoadSlots(std::vector<SlotId>& fresh);
    void                     residencyStep(RenderingResources& rr);
};

// Write a swapchain image to a PPM file.  Called with the device idle.
// Returns true on success.  Keeps a small code footprint — PPM is a trivial
// header-plus-RGB format, avoids pulling in a PNG encoder.
static bool writeSwapchainToPPM(Device& device, VkImage swap_image, VkFormat swap_format,
                                uint32_t width, uint32_t height, VkImageLayout layout,
                                const std::string& path) {
    // Sized from the swapchain's real format: an HDR swapchain is RGBA16F, and a
    // 4-byte-per-pixel buffer let the image copy overrun it.
    const uint32_t bpp = BytesPerPixelFor(swap_format);
    if (bpp == 0) {
        LOG_ERROR("Screenshot: unsupported swapchain format %d", (int)swap_format);
        return false;
    }
    const VkDeviceSize bufferSize = (VkDeviceSize)width * height * bpp;

    // 1) Host-visible staging buffer that we can map after the copy.
    VmaBufferParameters staging;
    staging.req_size = bufferSize;
    {
        VkBufferCreateInfo ci {
            .sType                 = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext                 = nullptr,
            .flags                 = 0,
            .size                  = bufferSize,
            .usage                 = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode           = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices   = nullptr,
        };
        VmaAllocationCreateInfo vma_info = {};
        vma_info.usage                   = VMA_MEMORY_USAGE_CPU_ONLY;
        if (vvk::CreateBuffer(device.vma_allocator(), ci, vma_info, staging.handle) != VK_SUCCESS) {
            LOG_ERROR("Screenshot: failed to create staging buffer");
            return false;
        }
    }

    // 2) Allocate a one-shot command buffer.  CommandPool::Allocate returns
    //    VkResult (VK_SUCCESS == 0), so check against VK_SUCCESS rather than
    //    the implicit-bool convert that would invert the meaning.
    vvk::CommandBuffers cmds;
    if (device.cmd_pool().Allocate(1, VK_COMMAND_BUFFER_LEVEL_PRIMARY, cmds) != VK_SUCCESS) {
        LOG_ERROR("Screenshot: failed to allocate command buffer");
        return false;
    }
    vvk::CommandBuffer cmd(cmds[0], device.handle().Dispatch());

    // 3) Record: transition swapchain image to TRANSFER_SRC, copy to buffer, back to its handoff
    // layout.
    VkCommandBufferBeginInfo begin {
        .sType            = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext            = nullptr,
        .flags            = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    };
    if (cmd.Begin(begin) != VK_SUCCESS) {
        LOG_ERROR("Screenshot: cmd Begin failed");
        return false;
    }

    VkImageMemoryBarrier toSrc {
        .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext               = nullptr,
        .srcAccessMask       = VK_ACCESS_MEMORY_READ_BIT,
        .dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout           = layout,
        .newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image               = swap_image,
        .subresourceRange    = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, toSrc);

    VkBufferImageCopy region {
        .bufferOffset      = 0,
        .bufferRowLength   = 0,
        .bufferImageHeight = 0,
        .imageSubresource  = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset       = { 0, 0, 0 },
        .imageExtent       = { width, height, 1 },
    };
    cmd.CopyImageToBuffer(
        swap_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, *staging.handle, region);

    VkImageMemoryBarrier toPresent = toSrc;
    toPresent.srcAccessMask        = VK_ACCESS_TRANSFER_READ_BIT;
    toPresent.dstAccessMask        = VK_ACCESS_MEMORY_READ_BIT;
    toPresent.oldLayout            = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toPresent.newLayout            = layout;
    cmd.PipelineBarrier(
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, toPresent);

    if (cmd.End() != VK_SUCCESS) {
        LOG_ERROR("Screenshot: cmd End failed");
        return false;
    }

    // 4) Submit and wait.  Using graphics queue — same one the swapchain image
    //    belongs to, so no queue ownership transfer needed.
    VkSubmitInfo sub {
        .sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext                = nullptr,
        .waitSemaphoreCount   = 0,
        .pWaitSemaphores      = nullptr,
        .pWaitDstStageMask    = nullptr,
        .commandBufferCount   = 1,
        .pCommandBuffers      = cmd.address(),
        .signalSemaphoreCount = 0,
        .pSignalSemaphores    = nullptr,
    };
    if (device.graphics_queue().handle.Submit(sub, {}) != VK_SUCCESS) {
        LOG_ERROR("Screenshot: queue Submit failed");
        return false;
    }
    if (device.graphics_queue().handle.WaitIdle() != VK_SUCCESS) {
        LOG_ERROR("Screenshot: queue WaitIdle failed");
        return false;
    }

    // 5) Map memory, write PPM header + RGB rows.
    void* mapped = nullptr;
    if (staging.handle.MapMemory(&mapped) != VK_SUCCESS) {
        LOG_ERROR("Screenshot: map failed");
        return false;
    }

    FILE* f = std::fopen(path.c_str(), "wb");
    if (! f) {
        LOG_ERROR("Screenshot: cannot open '%s' for write", path.c_str());
        staging.handle.UnMapMemory();
        return false;
    }
    std::fprintf(f, "P6\n%u %u\n255\n", width, height);

    const auto*          pixels = static_cast<const uint8_t*>(mapped);
    std::vector<uint8_t> row(static_cast<size_t>(width) * 3);
    for (uint32_t y = 0; y < height; y++) {
        SwapchainRowToRGB8(pixels + (size_t)y * width * bpp, swap_format, width, row.data());
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    staging.handle.UnMapMemory();

    LOG_NOTICE("Screenshot saved: %s (%ux%u)", path.c_str(), width, height);
    return true;
}

void VulkanRender::Impl::takeScreenshotIfRequested(VkImage swap_image, VkFormat swap_format,
                                                   uint32_t width, uint32_t height) {
    std::string path;
    {
        std::lock_guard<std::mutex> lk(m_screenshot_mutex);
        path = std::move(m_pending_screenshot_path);
        m_pending_screenshot_path.clear();
    }
    if (path.empty()) return;
    const auto layout =
        readbackLayout(classifyPresentTarget(m_with_surface, m_ex_swapchain != nullptr));
    writeSwapchainToPPM(*m_device, swap_image, swap_format, width, height, layout, path);
    m_screenshot_done.store(true, std::memory_order_release);
}

// Per-pass dump state.  CustomShaderPass::execute pushes an entry + records
// the image→staging copy into the current cmd buffer.  After the frame is
// submitted and idle, dumpPassesIfRequested() maps each staging buffer and
// writes a PPM.  Using raw globals (extern) because VulkanPass doesn't have
// a context object we can thread state through, and adding one would touch
// every pass subclass for a debug-only feature.
namespace wallpaper
{
namespace vulkan
{
struct PassDumpEntry {
    VmaBufferParameters staging;
    uint32_t            width;
    uint32_t            height;
    VkFormat            format;
    std::string         shader;
    std::string         output;
    int32_t             node_id;
    size_t              pass_index;
};

bool                        g_pass_dump_active  = false;
std::vector<PassDumpEntry>* g_pass_dump_entries = nullptr;
Device const*               g_pass_dump_device  = nullptr;
static size_t               g_pass_dump_counter = 0;

// Cumulative staging buffer allocation across the current dump's record phase.
// Reset by dumpPassesIfRequested() when phase transitions 0→1 (arm).
static uint64_t g_pass_dump_total_bytes = 0;

void g_pass_dump_record(const vvk::CommandBuffer& cmd, VkImage image, VkFormat format, uint32_t w,
                        uint32_t h, const std::string& shader, const std::string& output,
                        int32_t node_id) {
    if (! g_pass_dump_active || ! g_pass_dump_entries || ! g_pass_dump_device) return;
    if (image == VK_NULL_HANDLE || w == 0 || h == 0) return;

    // Reject formats we don't know how to convert to PPM — writing with a
    // wrong bytes-per-pixel produced garbage/empty PPMs on HDR scenes
    // (RGBA16F = 8bpp, previously hardcoded to 4bpp).
    const uint32_t bpp = BytesPerPixelFor(format);
    if (bpp == 0) {
        static int s_unknown_fmt = 0;
        if (++s_unknown_fmt <= 5) {
            LOG_INFO("pass dump: skip idx=%zu id=%d %s -> %s (unknown VkFormat=%d)",
                     g_pass_dump_counter,
                     node_id,
                     shader.c_str(),
                     output.c_str(),
                     (int)format);
        }
        g_pass_dump_counter++;
        return;
    }

    // Cap total staging across the entire dump.  VMA CPU_ONLY + tmpfs PPM
    // output share the same RAM pool on Bazzite (/tmp is tmpfs), so the
    // dump competes with its own output for memory.  8 GiB default covers
    // NieR-scale scenes end-to-end — 128 passes × ~30 MB base + a handful of
    // 3840×2160 effect RTs at 66 MB each.  Override via WEKDE_PASS_DUMP_MEM_MB.
    static const uint64_t s_mem_budget = [] {
        const char* v  = std::getenv("WEKDE_PASS_DUMP_MEM_MB");
        uint64_t    mb = 8192;
        if (v && v[0]) {
            char*    end = nullptr;
            uint64_t n   = std::strtoull(v, &end, 10);
            if (n > 0 && n < 65536) mb = n;
        }
        return mb * 1024ull * 1024ull;
    }();
    const uint64_t this_entry_bytes = (uint64_t)w * h * bpp;
    if (g_pass_dump_total_bytes + this_entry_bytes > s_mem_budget) {
        static int s_budget_skips = 0;
        if (++s_budget_skips <= 5) {
            LOG_INFO("pass dump: budget exhausted at idx=%zu (%.1f MB would exceed %.1f MB cap), "
                     "skipping this + subsequent passes — raise WEKDE_PASS_DUMP_MEM_MB if needed",
                     g_pass_dump_counter,
                     (double)(g_pass_dump_total_bytes + this_entry_bytes) / (1024.0 * 1024.0),
                     (double)s_mem_budget / (1024.0 * 1024.0));
        }
        g_pass_dump_counter++;
        return;
    }

    // Skip enormous RTs — dumping a scene's full 4K background uses ~66MB
    // per pass, and cumulatively the ~200 passes exhaust VMA host memory so
    // MapMemory hangs mid-loop.  8 MP covers character layers up to 2252x2306
    // while still keeping the 4K (8.3 MP) scene-wide RTs out.
    constexpr uint64_t kMaxPixels = 8ull * 1024 * 1024;
    if ((uint64_t)w * h > kMaxPixels) {
        static int s_skipped = 0;
        if (++s_skipped <= 10) {
            LOG_INFO("pass dump: skip idx=%zu id=%d %s -> %s (%ux%u, too large)",
                     g_pass_dump_counter,
                     node_id,
                     shader.c_str(),
                     output.c_str(),
                     w,
                     h);
        }
        g_pass_dump_counter++;
        return;
    }
    LOG_INFO("pass dump: record idx=%zu id=%d %s -> %s (%ux%u fmt=%d bpp=%u)",
             g_pass_dump_counter,
             node_id,
             shader.c_str(),
             output.c_str(),
             w,
             h,
             (int)format,
             bpp);

    const VkDeviceSize bufferSize = (VkDeviceSize)w * h * bpp;
    PassDumpEntry      entry {};
    entry.width            = w;
    entry.height           = h;
    entry.format           = format;
    entry.shader           = shader;
    entry.output           = output;
    entry.node_id          = node_id;
    entry.pass_index       = g_pass_dump_counter++;
    entry.staging.req_size = bufferSize;

    VkBufferCreateInfo ci {
        .sType                 = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext                 = nullptr,
        .flags                 = 0,
        .size                  = bufferSize,
        .usage                 = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode           = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices   = nullptr,
    };
    VmaAllocationCreateInfo vma_info = {};
    vma_info.usage                   = VMA_MEMORY_USAGE_CPU_ONLY;
    if (vvk::CreateBuffer(
            g_pass_dump_device->vma_allocator(), ci, vma_info, entry.staging.handle) !=
        VK_SUCCESS) {
        LOG_ERROR("pass dump: staging alloc failed");
        return;
    }

    // At this point in CustomShaderPass::execute, EndRenderPass has just
    // fired.  The render pass's finalLayout was SHADER_READ_ONLY_OPTIMAL
    // (for intermediate RTs) or COLOR_ATTACHMENT_OPTIMAL (some passes);
    // we use ALL_COMMANDS → TRANSFER pipeline barrier with the old layout
    // marked UNDEFINED would discard data, so we accept SHADER_READ_ONLY
    // here and the Vulkan runtime will complain loudly if we're wrong.
    VkImageMemoryBarrier toSrc {
        .sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext               = nullptr,
        .srcAccessMask       = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image               = image,
        .subresourceRange    = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    cmd.PipelineBarrier(
        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, toSrc);

    VkBufferImageCopy region {
        .bufferOffset      = 0,
        .bufferRowLength   = 0,
        .bufferImageHeight = 0,
        .imageSubresource  = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset       = { 0, 0, 0 },
        .imageExtent       = { w, h, 1 },
    };
    cmd.CopyImageToBuffer(
        image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, *entry.staging.handle, region);

    VkImageMemoryBarrier toBack = toSrc;
    toBack.srcAccessMask        = VK_ACCESS_TRANSFER_READ_BIT;
    toBack.dstAccessMask        = VK_ACCESS_SHADER_READ_BIT;
    toBack.oldLayout            = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toBack.newLayout            = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    cmd.PipelineBarrier(
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, toBack);

    g_pass_dump_total_bytes += this_entry_bytes;
    g_pass_dump_entries->push_back(std::move(entry));
}
} // namespace vulkan
} // namespace wallpaper

void VulkanRender::Impl::dumpPassesIfRequested() {
    // Two phases.  On a newly requested dump, we arm the globals so the
    // NEXT frame's pass executes record copies into staging.  On the
    // following frame (if entries exist), we unmap+write+reset.
    std::string dir;
    {
        std::lock_guard<std::mutex> lk(m_pass_dump_mutex);
        dir = m_pending_pass_dump_dir;
    }

    static std::string                                   s_dump_dir;
    static std::vector<wallpaper::vulkan::PassDumpEntry> s_entries;
    static int                                           s_phase = 0; // 0 idle, 1 armed

    using wallpaper::vulkan::g_pass_dump_active;
    using wallpaper::vulkan::g_pass_dump_counter;
    using wallpaper::vulkan::g_pass_dump_device;
    using wallpaper::vulkan::g_pass_dump_entries;

    if (s_phase == 0 && ! dir.empty()) {
        s_dump_dir = dir;
        s_entries.clear();
        wallpaper::vulkan::g_pass_dump_counter     = 0;
        wallpaper::vulkan::g_pass_dump_total_bytes = 0;
        wallpaper::vulkan::g_pass_dump_entries     = &s_entries;
        wallpaper::vulkan::g_pass_dump_device      = m_device.get();
        wallpaper::vulkan::g_pass_dump_active      = true;
        s_phase                                    = 1;
        LOG_INFO("pass dump: armed for next frame (dir=%s)", s_dump_dir.c_str());
        return;
    }

    if (s_phase == 1) {
        // Frame completed with copies recorded.  Write PPMs now.
        wallpaper::vulkan::g_pass_dump_active = false;

        std::error_code ec;
        std::filesystem::create_directories(s_dump_dir, ec);

        auto sanitize = [](std::string s) {
            for (auto& c : s)
                if (c == '/' || c == '\\' || c == ':') c = '_';
            if (s.size() > 64) s.resize(64);
            return s;
        };

        // Pre-write: tally total staging memory so the log tells us whether we're
        // about to OOM.  HDR scenes (RGBA16F = 8bpp) use 2x the staging of SDR —
        // 128 passes × 2560×1440 × 8 = 3.7GB — which used to hang the render
        // thread on VMA MapMemory while the entries were iterated.  We now free
        // each staging immediately after its PPM write so only one is resident.
        {
            uint64_t total_bytes = 0;
            for (auto& e : s_entries) total_bytes += e.staging.req_size;
            LOG_INFO("pass dump: %zu entries queued, total staging %.1f MB",
                     s_entries.size(),
                     (double)total_bytes / (1024.0 * 1024.0));
        }

        size_t written = 0;
        for (auto& entry : s_entries) {
            void* mapped = nullptr;
            if (entry.staging.handle.MapMemory(&mapped) != VK_SUCCESS) {
                // Free anyway so subsequent iterations can allocate.
                entry.staging = wallpaper::vulkan::VmaBufferParameters {};
                continue;
            }

            char name_buf[64];
            std::snprintf(
                name_buf, sizeof(name_buf), "pass_%04zu_id%d", entry.pass_index, entry.node_id);
            std::string path = s_dump_dir + "/" + name_buf + "_" + sanitize(entry.shader) + "_" +
                               sanitize(entry.output) + ".ppm";

            FILE* f = std::fopen(path.c_str(), "wb");
            // Companion alpha PGM (only for 8bpc formats) so we can inspect the
            // alpha channel of every pass — required for diagnosing edge-bleed
            // composite issues where the alpha mask doesn't match what the
            // RGB-only PPM suggests.
            std::string alpha_path = path.substr(0, path.size() - 4) + "_alpha.pgm";
            FILE*       af         = nullptr;
            if (f) {
                std::fprintf(f, "P6\n%u %u\n255\n", entry.width, entry.height);
                std::vector<uint8_t> row((size_t)entry.width * 3);
                std::vector<uint8_t> alpha_row((size_t)entry.width);
                const bool           is_8bpc = (BytesPerPixelFor(entry.format) == 4);
                if (is_8bpc) {
                    af = std::fopen(alpha_path.c_str(), "wb");
                    if (af) std::fprintf(af, "P5\n%u %u\n255\n", entry.width, entry.height);
                }

                for (uint32_t y = 0; y < entry.height; y++) {
                    PassDumpRowToRGB8(static_cast<const uint8_t*>(mapped),
                                      entry.format,
                                      entry.width,
                                      y,
                                      row.data(),
                                      alpha_row.data());
                    if (is_8bpc && af) std::fwrite(alpha_row.data(), 1, alpha_row.size(), af);
                    std::fwrite(row.data(), 1, row.size(), f);
                }
                std::fclose(f);
                if (af) std::fclose(af);
                written++;
            }
            entry.staging.handle.UnMapMemory();
            // Free this entry's staging NOW so VMA can reuse the pages for the
            // next iteration.  Without this, all 128 staging buffers stay
            // resident until the for-loop ends (then s_entries.clear() drops
            // them) — at 30MB each that's 3.7GB peak on HDR scenes, enough to
            // hang MapMemory mid-loop on the render thread and block the
            // --screenshot-frames exit path.
            entry.staging = wallpaper::vulkan::VmaBufferParameters {};
        }
        LOG_INFO("pass dump: wrote %zu PPMs -> %s", written, s_dump_dir.c_str());
        s_entries.clear();
        wallpaper::vulkan::g_pass_dump_entries = nullptr;
        wallpaper::vulkan::g_pass_dump_device  = nullptr;
        s_phase                                = 0;
        {
            std::lock_guard<std::mutex> lk(m_pass_dump_mutex);
            m_pending_pass_dump_dir.clear();
        }
        m_pass_dump_done.store(true, std::memory_order_release);
    }
}

VulkanRender::VulkanRender(): pImpl(std::make_unique<Impl>()) {}
VulkanRender::~VulkanRender() {};

bool VulkanRender::inited() const { return pImpl->m_inited; }
bool VulkanRender::deviceLost() const { return pImpl->m_device_lost; }
bool VulkanRender::passLoaded() const { return pImpl->m_pass_loaded; }
bool VulkanRender::deviceLostFromStrandedFence() const {
    return pImpl->m_device_lost && pImpl->m_fence_stranded;
}
bool VulkanRender::hdrContent() const { return pImpl->m_hdr_content; }
void VulkanRender::setSceneHdrContent(bool hdr) {
    if (! pImpl->m_finpass) return;
    if (pImpl->m_finpass->hdrContent() == hdr) return;
    pImpl->m_finpass->setHdrContent(hdr);
    pImpl->m_finpass->markNeedsReprepare();
}

bool VulkanRender::init(RenderInitInfo info) { return pImpl->init(info); }
void VulkanRender::destroy() { pImpl->destroy(); }
void VulkanRender::drawFrame(Scene& scene) { pImpl->drawFrame(scene); };
bool VulkanRender::reuploadTexture(const std::string& key, Image& image) {
    if (! pImpl->m_inited || ! pImpl->m_device) return false;
    auto& cache = pImpl->m_device->tex_cache();
    bool  ok    = cache.ReuploadTex(key, image);
    // Callers drop the result, and a copy that never finished leaves every
    // later re-upload refused: report it so recovery rebuilds the device.
    if (cache.ReuploadStranded()) pImpl->m_device_lost = true;
    return ok;
}
bool VulkanRender::replaceTexture(const std::string& key, Image& image) {
    if (! pImpl->m_inited || ! pImpl->m_device) return false;
    auto fresh = pImpl->m_device->tex_cache().ReplaceTex(key, image);
    if (fresh.slots.empty()) return false;
    for (auto* csp : pImpl->m_csp_by_pass)
        if (csp != nullptr) csp->retargetTexture(key, fresh);
    return true;
}

bool VulkanRender::rewriteNodeMesh(SceneNode* node) {
    if (! pImpl->m_inited || ! pImpl->m_device || node == nullptr) return false;
    return pImpl->rewriteNodeMesh(node);
}

bool VulkanRender::flushMeshUploads() {
    if (! pImpl->m_inited || ! pImpl->m_device) return false;
    return pImpl->flushMeshUploads();
}

void VulkanRender::clearLastRenderGraph(Scene* scene) { pImpl->clearLastRenderGraph(scene); };
void VulkanRender::compileRenderGraph(Scene& scene, rg::RenderGraph& rg) {
    pImpl->compileRenderGraph(scene, rg);
};
void VulkanRender::logMemoryStats(const char* when) const {
    if (pImpl->m_device) pImpl->m_device->LogMemoryStats(when);
}
void VulkanRender::UpdateCameraFillMode(Scene& scene, wallpaper::FillMode fill) {
    pImpl->UpdateCameraFillMode(scene, fill);
};

wallpaper::ExSwapchain* VulkanRender::exSwapchain() const { return pImpl->m_ex_swapchain.get(); };

void VulkanRender::setScreenshotPath(const std::string& path) {
    std::lock_guard<std::mutex> lk(pImpl->m_screenshot_mutex);
    pImpl->m_pending_screenshot_path = path;
    pImpl->m_screenshot_done.store(false, std::memory_order_release);
}
bool VulkanRender::screenshotDone() const {
    return pImpl->m_screenshot_done.load(std::memory_order_acquire);
}

void VulkanRender::setPassDumpDir(const std::string& dir) {
    std::lock_guard<std::mutex> lk(pImpl->m_pass_dump_mutex);
    pImpl->m_pending_pass_dump_dir = dir;
    pImpl->m_pass_dump_done.store(false, std::memory_order_release);
}
bool VulkanRender::passDumpDone() const {
    return pImpl->m_pass_dump_done.load(std::memory_order_acquire);
}

void VulkanRender::setSwapchainPresentPolicy(int policy) {
    if (! pImpl->m_device) return;
    if (! pImpl->m_with_surface) {
        // Offscreen (the plasmashell plugin): there is no swapchain and never
        // will be — the recreate flag would rot unset.  Say so instead of
        // logging "will recreate" for a recreate that cannot happen.
        LOG_INFO("swapchain setting ignored: offscreen renderer has no swapchain");
        return;
    }
    auto  p    = static_cast<PresentModePolicy>(policy);
    auto& swap = pImpl->m_device->mut_swapchain();
    if (swap.presentPolicy() == p) return;
    swap.setPresentPolicy(p);
    // Force the next acquire to rebuild the swapchain so the new mode applies
    // without waiting for an OUT_OF_DATE from the surface.  The Swapchain
    // re-runs pickPresentMode() inside Recreate() against the cached fields.
    pImpl->m_swapchain_needs_recreate = true;
    LOG_INFO("swapchain present policy queued: %d (will recreate)", policy);
}

void VulkanRender::setSwapchainOutputRefreshHz(int hz) {
    if (! pImpl->m_device) return;
    if (! pImpl->m_with_surface) {
        // Offscreen (the plasmashell plugin): there is no swapchain and never
        // will be — the recreate flag would rot unset.  Say so instead of
        // logging "will recreate" for a recreate that cannot happen.
        LOG_INFO("swapchain setting ignored: offscreen renderer has no swapchain");
        return;
    }
    auto& swap = pImpl->m_device->mut_swapchain();
    if (swap.outputRefreshHz() == hz) return;
    swap.setOutputRefreshHz(hz);
    // Auto policy depends on this in pickPresentMode's threshold math.
    // Recreate to re-evaluate; non-Auto policies are unaffected and recreating
    // is still cheap (single VkSwapchainCreateInfoKHR call with oldSwapchain).
    pImpl->m_swapchain_needs_recreate = true;
    LOG_INFO("swapchain output refresh hz queued: %d (will recreate)", hz);
}

void VulkanRender::setSwapchainTargetFps(int fps) {
    if (! pImpl->m_device) return;
    if (! pImpl->m_with_surface) {
        // Offscreen (the plasmashell plugin): there is no swapchain and never
        // will be — the recreate flag would rot unset.  Say so instead of
        // logging "will recreate" for a recreate that cannot happen.
        LOG_INFO("swapchain setting ignored: offscreen renderer has no swapchain");
        return;
    }
    auto& swap = pImpl->m_device->mut_swapchain();
    if (swap.targetFps() == fps) return;
    swap.setTargetFps(fps);
    // Same rationale as setSwapchainOutputRefreshHz — Auto policy reads this
    // at Create()/Recreate() time, so recreate to pick the right mode.
    pImpl->m_swapchain_needs_recreate = true;
    LOG_INFO("swapchain target fps queued: %d (will recreate)", fps);
}

bool VulkanRender::Impl::init(RenderInitInfo info) {
    if (m_inited) return true;

    m_redraw_cb = info.redraw_callback;
    VkExtent2D extent { info.width, info.height };
    if (extent.width * extent.height < 500 * 500) {
        LOG_ERROR("too small swapchain image size: %dx%d", extent.width, extent.height);
    } else {
        LOG_INFO("set swapchain image size: %dx%d", extent.width, extent.height);
    }

    std::vector<Extension> inst_exts { base_inst_exts.begin(), base_inst_exts.end() };
    std::vector<Extension> device_exts { base_device_exts.begin(), base_device_exts.end() };

    if (! info.offscreen) {
        std::transform(info.surface_info.instanceExts.begin(),
                       info.surface_info.instanceExts.end(),
                       std::back_inserter(inst_exts),
                       [](const auto& s) {
                           return Extension { true, s.c_str() };
                       });
        device_exts.push_back({ true, VK_KHR_SWAPCHAIN_EXTENSION_NAME });
    }

    std::vector<InstanceLayer> inst_layers;
    // valid layer
    if (info.enable_valid_layer) {
        inst_layers.push_back({ true, VALIDATION_LAYER_NAME });
        LOG_INFO("vulkan valid layer \"%s\" enabled", VALIDATION_LAYER_NAME.data());
    }

    if (! Instance::Create(m_instance, inst_exts, inst_layers)) {
        LOG_ERROR("init vulkan failed");
        return false;
    }
    if (! info.offscreen) {
        VkSurfaceKHR surface;
        VVK_CHECK_ACT(
            {
                LOG_ERROR("create vulkan surface failed");
                return false;
            },
            info.surface_info.createSurfaceOp(*m_instance.inst(), &surface));
        m_instance.setSurface(VkSurfaceKHR(surface));
        m_with_surface = true;
    }
    {
        auto surface   = *m_instance.surface();
        auto check_gpu = [&device_exts, surface](const vvk::PhysicalDevice& gpu) {
            return Device::CheckGPU(gpu, device_exts, surface);
        };
        if (! m_instance.ChoosePhysicalDevice(check_gpu, info.uuid)) return false;
    }

    {
        m_device = std::make_unique<Device>();
        if (! Device::Create(m_instance, device_exts, extent, *m_device)) {
            LOG_ERROR("init vulkan device failed");
            return false;
        }
    }

    if (info.offscreen) {
        VkFormat ex_fmt = exSwapchainFormat(info.hdr_output);
        m_ex_swapchain  = CreateExSwapchain(*m_device,
                                            extent.width,
                                            extent.height,
                                            (info.offscreen_tiling == TexTiling::OPTIMAL
                                                 ? VK_IMAGE_TILING_OPTIMAL
                                                 : VK_IMAGE_TILING_LINEAR),
                                            ex_fmt,
                                            info.interop_sync);
        m_with_surface  = false;
        // Three external images have to allocate and export an fd; a GPU that
        // has just reset or is out of VRAM fails that.  Bail here so the
        // caller's device-lost retry runs, and name the stage in the journal.
        if (! m_ex_swapchain) {
            LOG_ERROR("create offscreen swapchain failed");
            return false;
        }
        LOG_INFO("offscreen swapchain: images handed over %s",
                 m_ex_swapchain->interopSync() ? "with semaphores"
                                               : "unsynchronised (WEKDE_INTEROP_SYNC=0 or no "
                                                 "GL_EXT_semaphore_fd)");
    }

    // The exported swapchain may have dropped to 8-bit when the driver would
    // not export 16-bit float.  Passthrough skips the tonemap, so believing
    // the request rather than the result would clip a linear HDR image into
    // an 8-bit target.
    m_hdr_output =
        m_ex_swapchain ? m_ex_swapchain->format() == kExSwapchainHdrFormat : info.hdr_output;
    m_hdr_content = info.hdr_content || m_hdr_output; // HDR output implies HDR content

    if (! initRes()) return false;

    m_rt_hold_frames     = ParseHoldFrames(std::getenv("WEKDE_RT_RELEASE_FRAMES"));
    m_rt_release_enabled = ! m_device->tex_cache().eagerManaged();
    LOG_INFO("RT-RESIDENCY: %s, hold %u frames",
             m_rt_release_enabled ? "on" : "off (WEKDE_RT_RESIDENCY=0)",
             m_rt_hold_frames);

    m_rt_gpu_timing =
        wallpaper::LogDebugEnabled() && m_device->graphics_queue().timestamp_valid_bits != 0;
    if (m_rt_gpu_timing) {
        const VkQueryPoolCreateInfo ci {
            .sType              = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .pNext              = nullptr,
            .flags              = 0,
            .queryType          = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount         = 2 * kFramesInFlight,
            .pipelineStatistics = 0,
        };
        if (m_device->handle().CreateQueryPool(ci, m_rt_timestamps) != VK_SUCCESS) {
            LOG_INFO("RT-RESIDENCY: timestamp query pool unavailable, GPU timing off");
            m_rt_gpu_timing = false;
        }
    }

    // Initialize glslang once at startup.  Routed through WPShaderParser so it
    // serialises against any concurrent shader compilation on the parser thread.
    WPShaderParser::InitGlslang();

    m_inited = true;
    return m_inited;
}

bool VulkanRender::Impl::initRes() {
    m_prepass = std::make_unique<PrePass>(PrePass::Desc {});
    m_finpass = std::make_unique<FinPass>(FinPass::Desc {});
    m_finpass->setHdrPassthrough(m_hdr_output);
    m_finpass->setHdrContent(m_hdr_content);
    switch (classifyPresentTarget(m_with_surface, m_ex_swapchain != nullptr)) {
    case PresentTarget::Surface:
        m_finpass->setPresentFormat(m_device->swapchain().format());
        m_finpass->setPresentQueueIndex(m_device->present_queue().family_index);
        m_finpass->setPresentLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        break;
    case PresentTarget::ExportedOffscreen:
        m_finpass->setPresentFormat(m_ex_swapchain->format());
        m_finpass->setPresentLayout(VK_IMAGE_LAYOUT_GENERAL);
        m_finpass->setPresentQueueIndex(VK_QUEUE_FAMILY_EXTERNAL);
        break;
    case PresentTarget::None:
        // init() already refuses to get here, and the exhaustive switch is what
        // keeps it that way: the format read above can only run once we know
        // the swapchain exists, so m_inited never promises a present target
        // that the per-frame acquire will then dereference and fault on.
        LOG_ERROR("no present target: offscreen swapchain missing");
        return false;
    }

    m_vertex_buf = std::make_unique<StagingBuffer>(*m_device,
                                                   2 * 1024 * 1024,
                                                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    m_dyn_buf    = std::make_unique<StagingBuffer>(*m_device,
                                                   2 * 1024 * 1024,
                                                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                                       VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                                   kFramesInFlight);
    if (! m_vertex_buf->allocate()) return false;
    if (! m_dyn_buf->allocate()) return false;
    {
        auto& pool = m_device->cmd_pool();
        VVK_CHECK_BOOL_RE(pool.Allocate(vk_command_num, VK_COMMAND_BUFFER_LEVEL_PRIMARY, m_cmds));
        m_upload_cmd = vvk::CommandBuffer(m_cmds[0], m_device->handle().Dispatch());
        for (uint32_t i = 0; i < kFramesInFlight; ++i) {
            m_render_cmds[i] = vvk::CommandBuffer(m_cmds[1 + i], m_device->handle().Dispatch());
        }
    }
    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        if (! CreateRenderingResource(m_rendering_resources[i], m_render_cmds[i])) return false;
    }
    if (m_with_surface && ! CreateRenderFinishedSemaphores()) return false;

#if ENABLE_RENDERDOC_API
    load_renderdoc_api();
#endif
    return true;
}

void VulkanRender::Impl::destroy() {
    if (! m_inited) return;

    // Finalize glslang (paired with InitializeProcess in init).  Routed via
    // WPShaderParser so it shares the parser-side glslang serialisation lock.
    WPShaderParser::FinalGlslang();

    waitDeviceIdleBounded("render destroy");
    if (m_device && m_device->handle()) {
        // res — destroy uses slot 0's RenderingResources for fixed members
        // (command ref, staging pointers); per-slot fences/semaphores are
        // released individually below.
        for (auto& p : m_passes) {
            p->destory(*m_device, m_rendering_resources[0]);
        }
        m_device->tex_cache().DrainRetired();
        m_device->tex_cache().ReleaseStrandedFences();
        m_vertex_buf->destroy();
        m_dyn_buf->destroy();

        m_rt_timestamps = vvk::QueryPool {};

        // Release sync objects before destroying device
        for (uint32_t i = 0; i < kFramesInFlight; ++i) {
            m_sem_image_available[i].reset();
            m_rendering_resources[i].fence_frame.reset();
            m_fence_drain[i].reset();
        }
        m_sem_render_finished.clear();

        m_device->Destroy(idleWaitSkippableNow());
    }
    m_instance.Destroy();
}

bool VulkanRender::Impl::CreateRenderFinishedSemaphores() {
    m_sem_render_finished.clear();
    VkSemaphoreCreateInfo sem_ci { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                   .pNext = nullptr };
    m_sem_render_finished.resize(m_device->swapchain().images().size());
    for (auto& sem : m_sem_render_finished) {
        VVK_CHECK_BOOL_RE(m_device->handle().CreateSemaphore(sem_ci, sem));
    }
    return true;
}

bool VulkanRender::Impl::CreateRenderingResource(RenderingResources& rr, vvk::CommandBuffer cmd) {
    rr.command = cmd;
    // Fences start signaled so the first frame can wait on them with zero
    // latency (no "first pass" branch in drawFrame).
    VVK_CHECK_BOOL_RE(m_device->handle().CreateFence(
        VkFenceCreateInfo {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .pNext = nullptr,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        },
        rr.fence_frame));

    // Which slot in m_sem_image_available this RR maps
    // to — use address arithmetic so the mapping stays correct regardless
    // of how the array was passed in.
    const size_t slot = size_t(&rr - &m_rendering_resources[0]);
    if (m_with_surface && slot < kFramesInFlight) {
        VkSemaphoreCreateInfo sem_ci { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                       .pNext = nullptr };
        VVK_CHECK_BOOL_RE(m_device->handle().CreateSemaphore(sem_ci, m_sem_image_available[slot]));
    }

    rr.vertex_buf = m_vertex_buf.get();
    rr.dyn_buf    = m_dyn_buf.get();
    return true;
}

void VulkanRender::Impl::DestroyRenderingResource(RenderingResources&) {}

// VulkanExSwapchain* VulkanRender::exSwapchain() const { return m_ex_swapchain.get(); }

void VulkanRender::Impl::drawFrame([[maybe_unused]] Scene& scene) {
    WEK_PROFILE_SCOPE("VulkanRender::drawFrame");
    if (! (m_inited && m_pass_loaded)) return;

    // Periodic diagnostics: frame time + VMA usage + process RSS
    {
        static int    s_diag_frame   = 0;
        static auto   s_diag_start   = std::chrono::steady_clock::now();
        static auto   s_last_frame   = s_diag_start;
        static double s_frame_sum_ms = 0;
        static double s_frame_max_ms = 0;
        static int    s_frame_count  = 0;

        auto   now      = std::chrono::steady_clock::now();
        double frame_ms = std::chrono::duration<double, std::milli>(now - s_last_frame).count();
        s_last_frame    = now;
        s_frame_sum_ms += frame_ms;
        if (frame_ms > s_frame_max_ms) s_frame_max_ms = frame_ms;
        s_frame_count++;

        static const int s_diag_every =
            (int)detail::parseQueryCapEnv(std::getenv("WEKDE_DIAG_FRAMES"), 1800, 30, 1000000);
        if (++s_diag_frame % s_diag_every == 0) { // default: every ~60s at 30fps
            double elapsed_s = std::chrono::duration<double>(now - s_diag_start).count();
            double avg_ms    = s_frame_count > 0 ? s_frame_sum_ms / s_frame_count : 0;
            double vma_mb    = m_device->GetUsage() / (1024.0 * 1024.0);

            // Read process RSS from /proc/self/statm
            long rss_pages = 0;
            if (FILE* f = fopen("/proc/self/statm", "r")) {
                long dummy;
                fscanf(f, "%ld %ld", &dummy, &rss_pages);
                fclose(f);
            }
            double rss_mb = rss_pages * 4096.0 / (1024.0 * 1024.0);

            extern int g_cache_hits;
            extern int g_cache_misses;
            extern int g_invisible_skips;
            int        hits    = g_cache_hits;
            int        misses  = g_cache_misses;
            int        hidden  = g_invisible_skips;
            double     hit_pct = (hits + misses) > 0 ? 100.0 * hits / double(hits + misses) : 0.0;
            LOG_INFO("DIAG t=%.0fs frame=%d avg=%.1fms max=%.1fms VMA=%.1fMB RSS=%.1fMB "
                     "cache=%d/%d (%.0f%% skip) hidden=%d",
                     elapsed_s,
                     s_diag_frame,
                     avg_ms,
                     s_frame_max_ms,
                     vma_mb,
                     rss_mb,
                     hits,
                     hits + misses,
                     hit_pct,
                     hidden);
            // About a dozen lines per tick: for measurement runs, not the journal.
            if (wallpaper::LogDebugEnabled()) m_device->LogMemoryStats("diag");
            LOG_INFO("RT-RESIDENCY since last DIAG: created=%llu released=%llu failed=%llu "
                     "step_us_sum=%llu step_us_max=%llu steps=%llu",
                     (unsigned long long)m_rt_window.created,
                     (unsigned long long)m_rt_window.released,
                     (unsigned long long)m_rt_window.failed,
                     (unsigned long long)m_rt_window.step_us_sum,
                     (unsigned long long)m_rt_window.step_us_max,
                     (unsigned long long)m_rt_window.steps);
            m_rt_window       = {};
            g_cache_hits      = 0;
            g_cache_misses    = 0;
            g_invisible_skips = 0;
            s_frame_sum_ms    = 0;
            s_frame_max_ms    = 0;
            s_frame_count     = 0;
        }
    }

#if ENABLE_RENDERDOC_API
    if (rdoc_api)
        rdoc_api->StartFrameCapture(
            RENDERDOC_DEVICEPOINTER_FROM_VKINSTANCE((VkInstance)m_instance.inst()), NULL);
#endif

    if (m_instance.offscreen()) {
        drawFrameOffscreen();
    } else {
        drawFrameSwapchain();
    }

    if (m_redraw_cb) m_redraw_cb();

#if ENABLE_RENDERDOC_API
    if (rdoc_api)
        rdoc_api->EndFrameCapture(
            RENDERDOC_DEVICEPOINTER_FROM_VKINSTANCE((VkInstance)m_instance.inst()), NULL);
#endif
}

void VulkanRender::Impl::drawFrameSwapchain() {
    WEK_PROFILE_SCOPE("VulkanRender::drawFrameSwapchain");
    const size_t        slot = m_frame_index % kFramesInFlight;
    RenderingResources& rr   = m_rendering_resources[slot];

    uint32_t image_index = 0;

    // Everything between the slot fence's wait and the submit.  Returning
    // false abandons the frame; runFrameFenceCycle then leaves the fence and
    // the frame index alone, so the next frame retries this same slot against
    // a fence it can still wait on.
    auto record_frame = [&]() -> bool {
        // If the previous frame's Acquire/Present saw OUT_OF_DATE (Wayland
        // resize, output unplug, etc.), recreate the swapchain before doing
        // any further work. The half-signaled image-available semaphore from
        // the failed Acquire must also be replaced (no way to "unsignal" it).
        if (m_swapchain_needs_recreate) {
            const bool ready = runSwapchainRecreate(SwapchainRecreateOps {
                // Make sure no GPU work is still reading the old swapchain images.
                .wait_device_idle =
                    [this]() {
                        VVK_CHECK_DEVICE_LOST_BOOL(m_device->handle().WaitIdle());
                        return true;
                    },
                .recreate =
                    [this]() {
                        const VkExtent2D ext = m_device->swapchain().extent();
                        if (! m_device->mut_swapchain().Recreate(
                                *m_device, *m_instance.surface(), ext)) {
                            LOG_ERROR(
                                "Swapchain::Recreate failed after OUT_OF_DATE — skipping frame");
                            return false;
                        }
                        return true;
                    },
                .invalidate_view_caches =
                    [this]() {
                        m_finpass->invalidateFramebuffers();
                    },
                .replace_acquire_semaphore =
                    [this, slot]() {
                        m_sem_image_available[slot].reset();
                        VkSemaphoreCreateInfo sem_ci {
                            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                            .pNext = nullptr,
                            .flags = 0,
                        };
                        VVK_CHECK_BOOL_RE(m_device->handle().CreateSemaphore(
                            sem_ci, m_sem_image_available[slot]));
                        // The image count can change on recreate, and the
                        // idle wait above means no present still holds these.
                        return CreateRenderFinishedSemaphores();
                    },
            });
            // Leave the flag set on failure so the next frame retries.
            if (ready) m_swapchain_needs_recreate = false;
            // Skip rendering this frame; let the next one go against the new chain.
            return false;
        }

        // Point m_dyn_buf's staging writes at this slot before we begin
        // recording.  update_op lambdas called during execute() will hit the
        // selected slot; recordUpload / gpuBuf likewise.
        m_dyn_buf->setCurrentSlot(slot);

        {
            VkResult acq = m_device->handle().AcquireNextImageKHR(*m_device->swapchain().handle(),
                                                                  vk_wait_time,
                                                                  *m_sem_image_available[slot],
                                                                  {},
                                                                  &image_index);
            const SwapResult sr = classifySwapResult(acq);
            if (sr == SwapResult::NeedsRecreate) {
                m_swapchain_needs_recreate = true;
                return false;
            }
            if (sr == SwapResult::Fatal) {
                LOG_ERROR("AcquireNextImageKHR fatal: %s", vvk::ToString(acq));
                if (acq == VK_ERROR_DEVICE_LOST) m_device_lost = true;
                return false;
            }
        }
        const auto& image = m_device->swapchain().images()[image_index];

        m_finpass->setPresent(image);

        const VkResult begin_res = rr.command.Begin(VkCommandBufferBeginInfo {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        });
        m_dyn_buf->recordUpload(rr.command);
        {
            static bool _dumped             = false;
            static int  _render_frame_count = 0;
            int         prepared_count = 0, skipped_count = 0;
            // Reset per-frame exec pass counter (extern from CustomShaderPass)
            extern int g_exec_pass_counter;
            extern int g_exec_frame_counter;
            g_exec_pass_counter  = 0;
            g_exec_frame_counter = _render_frame_count;
            m_depth_inited_frame.clear();
            rr.group_abandoned = false;
            AdvanceRewrittenFrame(m_rewritten_frame, m_rewritten_last_frame);
            residencyStep(rr);
            for (auto* p : m_passes) {
                if (p->prepared()) {
                    p->execute(*m_device, rr);
                    prepared_count++;
                } else {
                    skipped_count++;
                }
            }
            if (! _dumped) {
                LOG_INFO("render frame: %d passes executed, %d skipped (not prepared), %zu total",
                         prepared_count,
                         skipped_count,
                         m_passes.size());
                _dumped = true;
            }
            _render_frame_count++;
        }
        const VkResult end_res = rr.command.End();
        if (! vulkan::detail::commandRecordSucceeded(begin_res, end_res)) {
            LOG_ERROR("command buffer recording failed: begin %s, end %s",
                      vvk::ToString(begin_res),
                      vvk::ToString(end_res));
            return false;
        }
        return true;
    };

    VkPipelineStageFlags wait_dst_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo         sub_info {
        .sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext                = nullptr,
        .waitSemaphoreCount   = 1,
        .pWaitSemaphores      = m_sem_image_available[slot].address(),
        .pWaitDstStageMask    = &wait_dst_stage,
        .commandBufferCount   = 1,
        .pCommandBuffers      = rr.command.address(),
        .signalSemaphoreCount = 1,
        // Set in .submit: image_index is only known once record_frame has
        // acquired, and a swapchain recreate there rebuilds the vector.
        .pSignalSemaphores = nullptr,
    };

    // Wait for the slot's previous in-flight submission (two frames ago)
    // to complete.  This is the "GPU done" barrier — it sits at the head of
    // the frame rather than the tail of the previous one so frame N+1's CPU
    // record can overlap with frame N's GPU execution.  waitFenceWithRetry
    // rides VK_TIMEOUT as operational (3 × 10 s grace) before promoting to
    // DEVICE_LOST so sustained GPU starvation (gaming + video encoding +
    // wallpaper) no longer wedges the renderer with an unsignalled fence.
    bool           submitted = false;
    bool           stranded  = false;
    const VkResult cycle     = runFrameFenceCycle(
        FrameFenceCycleOps {
            .wait_fence =
                [&rr]() {
                    return waitFenceWithRetry(
                        [&rr](uint64_t wait_ns) {
                            return rr.fence_frame.Wait(wait_ns);
                        },
                        vk_wait_time);
                },
            .record = record_frame,
            .reset_fence =
                [&rr]() {
                    return rr.fence_frame.Reset();
                },
            // Submit with this slot's fence — consumed at the start of a future
            // drawFrame call when the same slot is re-selected.
            .submit =
                [&]() {
                    sub_info.pSignalSemaphores = m_sem_render_finished[image_index].address();
                    return m_device->present_queue().handle.Submit(sub_info, *rr.fence_frame);
                },
        },
        m_frame_index,
        submitted,
        &stranded);
    if (! checkFrameCycle(cycle, stranded)) return;
    if (! submitted) return;
    m_rt_ts_pending[slot] = m_rt_ts_recorded;

    const auto&      image = m_device->swapchain().images()[image_index];
    VkPresentInfoKHR present_info {
        .sType              = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .pNext              = nullptr,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores    = m_sem_render_finished[image_index].address(),
        .swapchainCount     = 1,
        .pSwapchains        = m_device->swapchain().handle().address(),
        .pImageIndices      = &image_index,
    };
    {
        VkResult         pres = m_device->present_queue().handle.Present(present_info);
        const SwapResult sr   = classifySwapResult(pres);
        if (sr == SwapResult::NeedsRecreate) {
            // Work is already submitted; just trigger recreate before the
            // next frame. Fall through to the normal frame epilogue so the
            // screenshot/dump readback still runs against this frame.
            m_swapchain_needs_recreate = true;
        } else if (sr == SwapResult::Fatal) {
            LOG_ERROR("QueuePresent fatal: %s", vvk::ToString(pres));
            if (pres == VK_ERROR_DEVICE_LOST) m_device_lost = true;
            return;
        }
    }

    // Screenshot/pass-dump readback needs the JUST-SUBMITTED work to have
    // completed.  No more queue WaitIdle — wait locally on this slot's
    // fence only when a dump is pending; common-case returns immediately.
    bool need_readback = false;
    {
        std::lock_guard<std::mutex> lock(m_screenshot_mutex);
        need_readback |= ! m_pending_screenshot_path.empty();
    }
    {
        std::lock_guard<std::mutex> lock(m_pass_dump_mutex);
        need_readback |= ! m_pending_pass_dump_dir.empty();
    }
    if (need_readback) {
        VVK_CHECK_DEVICE_LOST(waitFenceWithRetry(
            [&rr](uint64_t wait_ns) {
                return rr.fence_frame.Wait(wait_ns);
            },
            vk_wait_time));
        takeScreenshotIfRequested(image.handle,
                                  m_device->swapchain().format(),
                                  m_device->swapchain().extent().width,
                                  m_device->swapchain().extent().height);
        dumpPassesIfRequested();
    }
}
// Consumes a dropped frame's render-done in a submit that does nothing else,
// and returns once the GPU has run it.  The consumer can then take the image
// without racing the drain for the signal.  The frame that signalled
// render-done has retired by now, so the wait is short and the frame's own
// submit still overlaps with the CPU.
VkResult VulkanRender::Impl::drainRenderDone(size_t slot) {
    auto& fence = m_fence_drain[slot];
    if (! fence) {
        const VkResult made = m_device->handle().CreateFence(
            VkFenceCreateInfo { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .pNext = nullptr },
            fence);
        if (made != VK_SUCCESS) return made;
    }
    const VkSemaphore          wait_sem   = m_ex_swapchain->inprogressRenderDone();
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo               drain {
        .sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext              = nullptr,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores    = &wait_sem,
        .pWaitDstStageMask  = &wait_stage,
    };
    if (const VkResult r = m_device->graphics_queue().handle.Submit(drain, *fence); r != VK_SUCCESS)
        return r;
    const VkResult waited = waitFenceWithRetry(
        [&fence](uint64_t wait_ns) {
            return fence.Wait(wait_ns);
        },
        vk_wait_time);
    if (waited != VK_SUCCESS) return waited;
    return fence.Reset();
}

void VulkanRender::Impl::drawFrameOffscreen() {
    WEK_PROFILE_SCOPE("VulkanRender::drawFrameOffscreen");
    const size_t        slot  = m_frame_index % kFramesInFlight;
    RenderingResources& rr    = m_rendering_resources[slot];
    ImageParameters     image = m_ex_swapchain->GetInprogressImage();

    auto record_frame = [&]() -> bool {
        m_dyn_buf->setCurrentSlot(slot);

        m_finpass->setPresent(image);

        const VkResult begin_res = rr.command.Begin(VkCommandBufferBeginInfo {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .pNext = nullptr,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        });
        m_dyn_buf->recordUpload(rr.command);

        {
            static bool _dumped             = false;
            static int  _render_frame_count = 0;
            int         prepared_count = 0, skipped_count = 0;
            // Reset per-frame counters (extern from CustomShaderPass)
            extern int g_exec_pass_counter;
            extern int g_exec_frame_counter;
            g_exec_pass_counter  = 0;
            g_exec_frame_counter = _render_frame_count;
            m_depth_inited_frame.clear();
            rr.group_abandoned = false;
            AdvanceRewrittenFrame(m_rewritten_frame, m_rewritten_last_frame);
            residencyStep(rr);
            for (auto* p : m_passes) {
                if (p->prepared()) {
                    p->execute(*m_device, rr);
                    prepared_count++;
                } else {
                    skipped_count++;
                }
            }
            if (! _dumped) {
                LOG_INFO(
                    "render frame (offscreen): %d passes executed, %d skipped (not prepared), %zu "
                    "total",
                    prepared_count,
                    skipped_count,
                    m_passes.size());
                _dumped = true;
            }
            _render_frame_count++;
        }

        const VkResult end_res = rr.command.End();
        if (! vulkan::detail::commandRecordSucceeded(begin_res, end_res)) {
            LOG_ERROR("command buffer recording failed: begin %s, end %s",
                      vvk::ToString(begin_res),
                      vvk::ToString(end_res));
            return false;
        }
        return true;
    };

    // Release or a dropped frame's render-done gate everything this submit does
    // to the image; render-done tells the consumer the image is written.
    const auto sync =
        PlanExSubmitSync(m_ex_swapchain->inprogressWait(), m_ex_swapchain->interopSync());

    bool           submitted = false;
    bool           stranded  = false;
    const VkResult cycle     = runFrameFenceCycle(
        FrameFenceCycleOps {
            // Wait on THIS slot's previous submission (two frames back) — lets
            // frame N+1 record while frame N's GPU work runs.  At steady state
            // with GPU-fast scenes the wait is ~0; with GPU-slow scenes it's
            // the GPU/CPU time delta, still less than the full GPU time.  Same
            // bounded retry path as drawFrameSwapchain (3 × 10 s grace on
            // VK_TIMEOUT before DEVICE_LOST promotion).
            .wait_fence =
                [&rr]() {
                    return waitFenceWithRetry(
                        [&rr](uint64_t wait_ns) {
                            return rr.fence_frame.Wait(wait_ns);
                        },
                        vk_wait_time);
                },
            .record = record_frame,
            .reset_fence =
                [&rr]() {
                    return rr.fence_frame.Reset();
                },
            .submit =
                [&]() {
                    if (sync.drain_submit) {
                        const VkResult drained = drainRenderDone(slot);
                        if (drained != VK_SUCCESS) return drained;
                    }
                    const VkSemaphore          wait_sem   = m_ex_swapchain->inprogressRelease();
                    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
                    const VkSemaphore          signal_sem = m_ex_swapchain->inprogressRenderDone();

                    VkSubmitInfo sub_info {
                        .sType                = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .pNext                = nullptr,
                        .waitSemaphoreCount   = sync.wait_release ? 1u : 0u,
                        .pWaitSemaphores      = sync.wait_release ? &wait_sem : nullptr,
                        .pWaitDstStageMask    = sync.wait_release ? &wait_stage : nullptr,
                        .commandBufferCount   = 1,
                        .pCommandBuffers      = rr.command.address(),
                        .signalSemaphoreCount = sync.signal_render_done ? 1u : 0u,
                        .pSignalSemaphores    = sync.signal_render_done ? &signal_sem : nullptr,
                    };
                    return m_device->graphics_queue().handle.Submit(sub_info, *rr.fence_frame);
                },
        },
        m_frame_index,
        submitted,
        &stranded);
    if (! checkFrameCycle(cycle, stranded) || ! submitted) return;
    m_rt_ts_pending[slot] = m_rt_ts_recorded;

    // Wait for this slot's work before publishing only when a screenshot or
    // pass-dump reads the output image.  Same per-slot fence wait as the
    // swapchain path.  Every other frame is published straight after the submit;
    // a dropped frame's render-done was already drained and waited for in
    // drainRenderDone (see ExSubmitSync::drain_submit).
    bool need_readback = false;
    {
        std::lock_guard<std::mutex> lock(m_screenshot_mutex);
        need_readback |= ! m_pending_screenshot_path.empty();
    }
    {
        std::lock_guard<std::mutex> lock(m_pass_dump_mutex);
        need_readback |= ! m_pending_pass_dump_dir.empty();
    }
    if (need_readback) {
        VVK_CHECK_DEVICE_LOST(waitFenceWithRetry(
            [&rr](uint64_t wait_ns) {
                return rr.fence_frame.Wait(wait_ns);
            },
            vk_wait_time));
    }
    if (need_readback) {
        takeScreenshotIfRequested(
            image.handle, m_ex_swapchain->format(), image.extent.width, image.extent.height);
        dumpPassesIfRequested();
    }

    m_ex_swapchain->renderFrame();
}

void VulkanRender::Impl::setRenderTargetSize(Scene& scene, [[maybe_unused]] rg::RenderGraph& rg) {
    auto& ext = m_device->out_extent();
    for (auto& item : scene.renderTargets) {
        auto& rt = item.second;
        if (rt.bind.enable && rt.bind.screen) {
            rt.width  = (i32)(rt.bind.scale * ext.width);
            rt.height = (i32)(rt.bind.scale * ext.height);
        }
    }
    for (auto& item : scene.renderTargets) {
        auto& rt = item.second;
        if (rt.bind.screen || ! rt.bind.enable) continue;
        auto bind_rt = scene.renderTargets.find(rt.bind.name);
        if (rt.bind.name.empty() || bind_rt == scene.renderTargets.end()) {
            LOG_ERROR("unknonw render target bind: %s", rt.bind.name.c_str());
            continue;
        }
        rt.width  = (i32)(rt.bind.scale * bind_rt->second.width);
        rt.height = (i32)(rt.bind.scale * bind_rt->second.height);
    }
    for (auto& item : scene.renderTargets) {
        auto& rt = item.second;
        if (! item.first.empty() && (rt.width * rt.height <= 4)) {
            // Pre-existing diagnostic — RT was never given a real size.
            // Common for SceneScript-effect text layers whose initial body
            // is empty/placeholder so texW/texH stay tiny (Cyberpunk Lucy
            // 2866203962 spawns 4 such ping-pongs from its media-player
            // text effect chain).  The render-graph pass cache treats them
            // as no-ops so behavior is correct; only the log noise was the
            // problem.  Demoted from ERROR to INFO.
            LOG_INFO("render target %s left at placeholder size — effect "
                     "chain skipped",
                     item.first.c_str());
        } else if (rt.has_mipmap) {
            rt.mipmap_level =
                std::max(3u,
                         static_cast<uint>(std::floor(std::log2(std::min(rt.width, rt.height))))) -
                2u;
        }
    }
    scene.shaderValueUpdater->SetScreenSize((i32)ext.width, (i32)ext.height);
}

void VulkanRender::Impl::UpdateCameraFillMode(wallpaper::Scene&   scene,
                                              wallpaper::FillMode fillmode) {
    using namespace wallpaper;
    auto width  = m_device->out_extent().width;
    auto height = m_device->out_extent().height;

    if (width == 0) return;
    double sw = scene.ortho[0], sh = scene.ortho[1];
    double fboAspect = width / (double)height, sAspect = sw / sh;
    // "global" is normally always created, but an empty/malformed scene that
    // reaches fill-mode update would throw out_of_range from .at() onto the
    // render worker thread; guard+return.
    if (! exists(scene.cameras, std::string("global"))) {
        LOG_ERROR("UpdateCameraFillMode: 'global' camera missing");
        return;
    }
    auto& gCam = *scene.cameras.at("global");

    // 3D perspective scenes: global camera IS perspective, no separate global_perspective
    if (gCam.IsPerspective()) {
        gCam.SetAspect(fboAspect);
        gCam.Update();

        // Update ortho overlay camera for flat image layers.
        // Keep height=1.0, adjust width to match viewport aspect ratio.
        if (scene.cameras.count("global_ortho")) {
            auto& orthoCam = *scene.cameras.at("global_ortho");
            orthoCam.SetWidth(fboAspect);
            orthoCam.SetHeight(1.0);
            orthoCam.Update();
            // A compose layer drawn flat in a 3D scene now mirrors
            // "global_ortho" (assembleEffectChain), so its camera has to
            // hear about this resize the same way "global"'s followers
            // always have — otherwise it keeps the aspect it had at load
            // time through every later fill-mode/orientation change.
            scene.UpdateLinkedCamera("global_ortho");
        }
        // Compose layers that draw through the perspective camera itself
        // (parented to a 3D model, or declared perspective) are followers of
        // "global" even in a 3D scene; propagate the aspect change to them.
        scene.UpdateLinkedCamera("global");
        return;
    }

    // Non-perspective scenes pair "global" (ortho) with "global_perspective";
    // guard the .at() against a malformed scene missing the perspective cam.
    if (! exists(scene.cameras, std::string("global_perspective"))) {
        LOG_ERROR("UpdateCameraFillMode: 'global_perspective' camera missing");
        return;
    }
    auto& gPerCam = *scene.cameras.at("global_perspective");
    // assum cam
    switch (fillmode) {
    case FillMode::STRETCH:
        gCam.SetWidth(sw);
        gCam.SetHeight(sh);
        gPerCam.SetAspect(sAspect);
        gPerCam.SetFov(algorism::CalculatePersperctiveFov(1000.0f, gCam.Height()));
        break;
    case FillMode::ASPECTFIT:
        if (fboAspect < sAspect) {
            // scale height
            gCam.SetWidth(sw);
            gCam.SetHeight(sw / fboAspect);
        } else {
            gCam.SetWidth(sh * fboAspect);
            gCam.SetHeight(sh);
        }
        gPerCam.SetAspect(fboAspect);
        gPerCam.SetFov(algorism::CalculatePersperctiveFov(1000.0f, gCam.Height()));
        break;
    case FillMode::ASPECTCROP:
    default:
        if (fboAspect > sAspect) {
            // scale height
            gCam.SetWidth(sw);
            gCam.SetHeight(sw / fboAspect);
        } else {
            gCam.SetWidth(sh * fboAspect);
            gCam.SetHeight(sh);
        }
        gPerCam.SetAspect(fboAspect);
        gPerCam.SetFov(algorism::CalculatePersperctiveFov(1000.0f, gCam.Height()));
        break;
    }
    gCam.Update();
    gPerCam.Update();
    scene.UpdateLinkedCamera("global");
}

// Replaces vkDeviceWaitIdle, which blocks forever on a GPU that hung without
// the driver declaring loss.  The wait is bounded by the retried fence wait
// (3 x 10 s); if the device is judged lost it returns instead of hanging.
// Skipped when the device is already known lost; a stranded fence leaves the
// device healthy with the other slot's frame possibly still running, so that
// case still waits.  Nothing is waited on, and nothing logged, for a device
// already known lost.
void VulkanRender::Impl::waitDeviceIdleBounded(const char* what) {
    if (! m_device || ! m_device->handle()) return;
    if (idleWaitSkippableNow()) return;
    auto res = vulkan::waitDeviceIdleBounded(m_device->handle(),
                                             m_device->graphics_queue().handle,
                                             m_device->present_queue().handle,
                                             vk_wait_time,
                                             &m_device->stranded_fences());
    if (res.result != VK_SUCCESS) {
        LOG_ERROR("%s: GPU did not go idle (%s)", what, vvk::ToString(res.result));
    }
    if (res.device_lost) m_device_lost = true;
}

void VulkanRender::Impl::clearLastRenderGraph(Scene* scene) {
    // Ensure GPU is idle before destroying resources to prevent GPUVM faults
    // (bounded: a hung GPU must not hang the teardown).
    waitDeviceIdleBounded("render graph teardown");
    for (auto& p : m_passes) {
        // Passes only reference the fixed members (staging pointers) from
        // RenderingResources; slot 0 is representative.
        p->destory(*m_device, m_rendering_resources[0]);
    }
    m_passes.clear();
    // Clear() drains the retire ring before it drops the slots, so no second drain here.
    m_device->tex_cache().Clear();
    // The tables point into the slots and passes just destroyed.
    m_slot_by_id.clear();
    m_slot_writers.clear();
    m_csp_by_pass.clear();
    m_demand_static.clear();
    m_demand_frame.clear();
    m_eager_all_resident = false;
    m_rt_ts_recorded     = false;
    m_slot_clear_on_attach.clear();

    // (Removed: g_msaa_color_inited.clear() — the MSAA first-use latch now
    // lives on VmaImageParameters as initial_layout_transitioned and dies
    // with the VkImage handle.  See barrier-emit site in CustomShaderPass.cpp.)

    // Release GPU images stored in Scene before VMA allocator is destroyed.
    // These are shared_ptr<VmaImageParameters> erased to shared_ptr<void>.
    if (scene) {
        scene->depthBuffer.reset();
        scene->reflectionDepthBuffer.reset();
        scene->msaaDepthBuffer.reset();
        scene->msaaReflectionDepthBuffer.reset();
        scene->msaaColorImages.clear();
    }

    m_vertex_buf->destroy();
    m_dyn_buf->destroy();

    // A failed allocate leaves staging slots without buffers; the next compile
    // would map them. Refuse to compile until a later clear succeeds.
    m_staging_ok = m_vertex_buf->allocate() && m_dyn_buf->allocate();
    if (! m_staging_ok) LOG_ERROR("staging buffer reallocation failed after render graph teardown");
}

void VulkanRender::Impl::compileRenderGraph(Scene& scene, rg::RenderGraph& rg) {
    if (! m_inited) return;
    m_pass_loaded = false;
    if (! m_staging_ok) {
        LOG_ERROR("render graph not compiled: staging buffers are unavailable");
        return;
    }

    // Open a new query-tex generation before (re)building the passes.  Render
    // targets queried by this compile are stamped live and protected from LRU
    // eviction (they back the framebuffers each pass builds on its first record,
    // and evicting one mid-scene is a use-after-free); RTs left over from a
    // previous scene fall to a prior generation and become reclaimable.
    m_device->tex_cache().beginQueryGeneration();

    auto nodes             = rg.topologicalOrder();
    auto node_release_texs = rg.getLastReadTexs(nodes);

    // Resolve MSAA here, the one point that knows both halves of its cost:
    // the output extent and how many passes will resolve into _rt_default.
    // Always from msaaRequested, never from the previous answer, so a
    // recompile at a lower resolution can raise the count back up.
    if (scene.msaaAutoScale) {
        const auto& out    = m_device->out_extent();
        auto&       others = ConcurrentRenderers::Instance();
        others.Set(this, (u64)out.width * (u64)out.height);
        const u64 concurrent = others.PixelsExcluding(this);
        const u32 msaa       = Scene::autoMsaaSamples(
            scene.msaaRequested, out.width, out.height, (u32)nodes.size(), concurrent);
        if (msaa != scene.msaaSamples) {
            LOG_INFO("MSAA resolved: x%u -> x%u (%ux%u, %zu passes, %llu px on other screens)",
                     scene.msaaRequested,
                     msaa,
                     out.width,
                     out.height,
                     nodes.size(),
                     (unsigned long long)concurrent);
        }
        scene.msaaSamples = msaa;
    }

    m_passes.clear();
    m_passes.resize(nodes.size());

    std::transform(nodes.begin(),
                   nodes.end(),
                   node_release_texs.begin(),
                   m_passes.begin(),
                   [&rg](auto& id, auto& texs) {
                       auto* pass = rg.getPass(id);
                       assert(pass != nullptr);
                       VulkanPass* vpass = static_cast<VulkanPass*>(pass);
                       // LOG_INFO("----release tex");
                       for (auto& tex : texs) {
                           vpass->addReleaseTexs(spanone<const std::string_view> { tex->key() });
                           //    LOG_INFO("%s", tex->key().data());
                       }
                       return vpass;
                   });

    m_passes.insert(m_passes.begin(), m_prepass.get());
    m_passes.push_back(m_finpass.get());

    setRenderTargetSize(scene, rg);

    scene.depthBufferCleared = false;
    scene.clearedRTs.clear();

    // m_passes was just rebuilt above (rg.getPass(id) constructs a fresh
    // CustomShaderPass per node -- see SceneToRenderGraph.cpp /
    // VolumetricChain.cpp), so every one of them needs pointing at this
    // Impl's depth-init tracker again before anything calls execute().  Not
    // part of CustomShaderPass's own constructor (see setDepthInitedFrameSet
    // in the header) precisely because the pointer has to survive a graph
    // rebuild while m_depth_inited_frame itself does not move.
    for (auto* p : m_passes) {
        if (auto* csp = dynamic_cast<CustomShaderPass*>(p)) {
            csp->setDepthInitedFrameSet(&m_depth_inited_frame);
            csp->setRewrittenFrameSets(&m_rewritten_frame, &m_rewritten_last_frame);
        }
    }

    // Every pass's own prepare() call below blocks synchronously on
    // WPTexImageParser::Parse() for each texture it samples. For a scene
    // with many distinct large textures that is multiple seconds of
    // stbi_load_from_memory run serially on this thread -- which is also
    // the only thread that ever produces a frame for this wallpaper
    // (Looper serializes CMD_DRAW behind this CMD_SET_SCENE handler, see
    // SceneWallpaper.cpp). Warm WPTexImageParser's own cache across a
    // small thread pool first, so the prepare() loop below mostly hits
    // already-decoded results instead of decoding one texture at a time.
    if (auto* tex_parser = dynamic_cast<WPTexImageParser*>(scene.imageParser.get())) {
        std::unordered_set<std::string> wanted;
        for (auto* p : m_passes) {
            if (auto* csp = dynamic_cast<CustomShaderPass*>(p)) {
                for (auto& tex : csp->desc().textures) {
                    // Mirror CustomShaderPass::prepare()'s own skip rules
                    // (empty slot, `_rt_`-prefixed render-target alias):
                    // neither name ever reaches Parse() from prepare(), so
                    // prefetching them is pure waste -- a guaranteed VFS
                    // miss and a "not found in vfs" log line for nothing.
                    if (tex.empty() || IsSpecTex(tex)) continue;
                    wanted.insert(tex);
                }
            } else if (auto* sky = dynamic_cast<SkyboxPass*>(p)) {
                if (! sky->desc().pano_tex_key.empty()) wanted.insert(sky->desc().pano_tex_key);
            }
        }
        std::vector<std::string> names(wanted.begin(), wanted.end());
        // Decode is CPU-bound, so this doesn't need to chase every hardware
        // thread: capping at 8 (floor of 4 in case hardware_concurrency()
        // is unreliable or returns 0) keeps nearly all of the parallel win
        // without letting a wide box multiply WPTexImageParser::Parse()'s
        // per-call memory budget (WPTexImageParser.cpp's total_bytes cap is
        // local to one Parse(), not shared) by an unbounded worker count.
        const unsigned worker_count = std::clamp(std::thread::hardware_concurrency(), 4u, 8u);
        PrefetchTextures(*tex_parser, names, worker_count);
    }

    // Prepare-time writes to dyn_buf (UBO defaults, fillBuf zero-init)
    // must land in every slot so that after the first slot switch we
    // still see the seeded state.  We turn broadcast on for the duration
    // of pass prepare and off before rendering begins.
    m_dyn_buf->setBroadcastMode(true);
    for (auto* p : m_passes) {
        if (! p->prepared()) {
            // Slot 0's RenderingResources is handed in (staging pointers
            // are fixed across slots; per-slot fence/cmd are not used at
            // prepare time).
            p->prepare(scene, *m_device, m_rendering_resources[0]);
        }
    }
    m_dyn_buf->setBroadcastMode(false);

    // Diagnostic: log pass prepare results
    {
        int prepared_count = 0, failed_count = 0;
        for (size_t i = 0; i < nodes.size(); i++) {
            auto* vpass = static_cast<VulkanPass*>(rg.getPass(nodes[i]));
            auto* pnode = rg.getPassNode(nodes[i]);
            if (! vpass->prepared()) {
                LOG_ERROR("pass[%zu] '%.*s' FAILED to prepare",
                          i,
                          (int)pnode->name().size(),
                          pnode->name().data());
                failed_count++;
            } else {
                prepared_count++;
            }
        }
        LOG_INFO("compileRenderGraph: %d passes prepared, %d FAILED, %zu total (+prepass+finpass)",
                 prepared_count,
                 failed_count,
                 nodes.size());
    }

    // Pass-output cache gating: skip-on-reexec is safe ONLY when the
    // pass's cached output bytes remain valid at the moment downstream
    // passes next read them, AND the cached value is still the correct
    // result.  Both conditions must hold:
    //   (1) sole writer of its output render target — any aliased write (earlier
    //       OR later) would overwrite the cached bytes on the next frame;
    //   (2) every RT-input is either static (not written by any pass) or
    //       produced by another safe-to-skip pass — else the inputs
    //       drift frame-to-frame while the cached output stays fixed,
    //       producing stale composites (regression reproducer:
    //       wallpaper 3018516781 — 2B composite pass reads dynamic
    //       shake/waterwaves pingpong, character vanished after frame 0).
    //
    // See ComputeIsSafeToSkip (pure, unit-tested in test_PassCacheAlias.cpp).
    {
        std::vector<ResidencyKey>              outputs;
        std::vector<std::vector<ResidencyKey>> inputs;
        std::vector<bool>                      cacheable;
        std::vector<CustomShaderPass*>         csps;
        outputs.reserve(m_passes.size());
        inputs.reserve(m_passes.size());
        cacheable.reserve(m_passes.size());
        csps.reserve(m_passes.size());
        for (auto* p : m_passes) {
            auto* csp = dynamic_cast<CustomShaderPass*>(p);
            csps.push_back(csp);
            if (csp && csp->prepared()) {
                outputs.push_back(csp->outputKey());
                std::vector<ResidencyKey> in_keys;
                in_keys.reserve(csp->desc().vk_textures.size());
                const auto& in_slots = csp->desc().in_slots;
                for (std::size_t ti = 0; ti < csp->desc().vk_textures.size(); ++ti) {
                    const auto& slots = csp->desc().vk_textures[ti];
                    // A render target is keyed by its slot; anything else is a
                    // bitmap keyed by handle.  An unbound binding (nullable or
                    // empty texture) gets the null key so the safety analysis
                    // ignores it rather than indexing an empty vector in
                    // getActive().
                    if (ti < in_slots.size() && in_slots[ti] != nullptr) {
                        in_keys.push_back(KeyForSlot(in_slots[ti]));
                    } else if (slots.slots.empty()) {
                        in_keys.push_back(ResidencyKey {});
                    } else {
                        in_keys.push_back(KeyForImage(slots.getActive().handle));
                    }
                }
                inputs.push_back(std::move(in_keys));
                cacheable.push_back(CacheableForSafetyAnalysis(
                    csp->isCacheable(), csp->desc().hideable != HideableKind::None));
            } else if (auto* cp = dynamic_cast<CopyPass*>(p); cp && cp->prepared()) {
                // CopyPass writes to `_rt_link_<id>`, which the RT allocator
                // frequently aliases to the same VkImage as an upstream
                // pingpong — if we don't account for it, the sole-writer
                // check lies and caches an upstream base pass whose output
                // the copy then overwrites every frame (Lucy cloud scroll
                // feedback loop).  Treat the copy as an unconditional
                // non-cacheable writer of dst so alias analysis sees two
                // writers and refuses to cache either.
                outputs.push_back(KeyForSlot(cp->desc().dst_slot));
                inputs.push_back({ KeyForSlot(cp->desc().src_slot) });
                cacheable.push_back(false);
            } else if (auto* sky = dynamic_cast<SkyboxPass*>(p); sky && sky->prepared()) {
                // The skybox redraws _rt_default every frame.  Left as a null
                // output it would be invisible to the analysis, and a cacheable
                // pass sampling _rt_default would freeze on the first frame.
                outputs.push_back(KeyForSlot(sky->desc().out_slot));
                inputs.emplace_back();
                cacheable.push_back(false);
            } else if (auto* pre = dynamic_cast<PrePass*>(p); pre && pre->prepared()) {
                // PrePass clears _rt_default each frame; same reasoning.
                outputs.push_back(KeyForSlot(pre->desc().result_slot));
                inputs.emplace_back();
                cacheable.push_back(false);
            } else {
                outputs.push_back(ResidencyKey {});
                inputs.emplace_back();
                cacheable.push_back(false);
            }
        }
        auto safe = ComputeIsSafeToSkip<ResidencyKey>(outputs, inputs, cacheable);

        // Cached passes re-check the inputs they sample against what was
        // redrawn (see DecidePassCache); inputs written later in the order are
        // read a frame behind and get the previous frame's set.
        auto backward = ClassifyBackwardInputs<ResidencyKey>(outputs, inputs);
        for (std::size_t i = 0; i < m_passes.size(); ++i) {
            if (csps[i] && csps[i]->prepared())
                csps[i]->setInputKeys(inputs[i], std::move(backward[i]));
        }

        int cacheable_total = 0;
        int cache_gated     = 0;
        for (std::size_t i = 0; i < m_passes.size(); ++i) {
            auto* csp = csps[i];
            if (! csp || ! csp->prepared() || ! csp->isCacheable()) continue;
            cacheable_total++;
            // EligibleForOutputCache folds two carve-outs on top of the alias
            // verdict: _rt_default is never cached (PrePass clears it every
            // frame, so a cached CSP for it would leave clearcolor visible
            // once the cache marks it skip-safe), and neither is a terminal-
            // hideable pass, even on a private offscreen RT (which pipeline
            // it draws depends on runtime visibility -- caching would freeze
            // whichever one happened to run through the next toggle).
            if (EligibleForOutputCache(csp->desc().output == SpecTex_Default,
                                       csp->desc().hideable != HideableKind::None,
                                       safe[i])) {
                csp->setCanCache(true);
                cache_gated++;
                auto&             d    = csp->desc();
                const std::string shad = d.node && d.node->Mesh() && d.node->Mesh()->Material()
                                             ? d.node->Mesh()->Material()->customShader.shader->name
                                             : "?";
                LOG_INFO("  cached pass#%zu shader='%s' out='%s' node_id=%d",
                         i,
                         shad.c_str(),
                         d.output.c_str(),
                         d.node ? d.node->ID() : -1);
            }
        }
        LOG_INFO("pass cache: %d cacheable, %d safe-to-skip → can skip on re-exec",
                 cacheable_total,
                 cache_gated);
    }

    // Render pass merging: a scene whose layers all composite into
    // _rt_default emits one begin/store/transition per layer — plus a
    // full-screen MSAA resolve per layer — and frame time tracks the pass
    // count almost linearly.  Consecutive passes that target exactly the same
    // attachments and read none of them are recorded as consecutive draws in
    // one render pass instead.  ComputePassMergeRoles (pure, unit-tested in
    // test_PassMerge.cpp) owns the decision; it only ever groups neighbours,
    // so nothing is reordered.
    {
        // Escape hatch for the field: WEKDE_PASS_MERGE=0 puts every pass back
        // in its own render pass instance, which is what to try first if a
        // wallpaper renders differently on a driver we have not seen.
        static const bool s_merge_enabled = []() {
            const char* v = std::getenv("WEKDE_PASS_MERGE");
            return ! (v && v[0] == '0');
        }();

        using MergeH = ResidencyKey;

        std::vector<PassMergeInfo<MergeH>> infos;
        std::vector<CustomShaderPass*>     merge_csps;
        infos.reserve(m_passes.size());
        merge_csps.reserve(m_passes.size());
        for (auto* p : m_passes) {
            auto*                 csp = dynamic_cast<CustomShaderPass*>(p);
            PassMergeInfo<MergeH> info {};
            // A cacheable pass returns early on re-execute, so it can never
            // hold a group's begin or end.  Everything that is not a plain
            // CustomShaderPass draw — PrePass, FinPass, CopyPass — stays a
            // hard boundary as well.
            if (csp != nullptr && csp->prepared() && ! csp->canCache()) {
                const auto& d   = csp->desc();
                info.mergeable =
                    PassIsMergeable(csp->prepared(), csp->canCache(), csp->samplesLiveDepth());
                info.color_view = csp->outputKey();
                info.msaa_view  = KeyForImage(d.msaaColorView);
                info.depth_view = KeyForImage(d.depthView);
                info.samples    = (unsigned)d.msaaSamples;
                // A prepared pass always has an out_slot: prepare() returns
                // before setPrepared when the output or its slot is missing.
                info.width         = (unsigned)d.out_slot->key.width;
                info.height        = (unsigned)d.out_slot->key.height;
                info.clears_output = d.clears_output;
                for (auto h : { csp->outputKey(),
                                KeyForImage(d.msaaColorImage),
                                KeyForImage(d.depthImage) }) {
                    if (h != ResidencyKey {}) info.attachment_images.push_back(h);
                }
                for (std::size_t ti = 0; ti < d.vk_textures.size(); ++ti) {
                    if (ti < d.in_slots.size() && d.in_slots[ti] != nullptr) {
                        info.sampled_images.push_back(KeyForSlot(d.in_slots[ti]));
                        continue;
                    }
                    // Every slot, not just the active one: sprite animation
                    // switches slots between frames while the role assignment
                    // is made once per compile.
                    for (auto const& img : d.vk_textures[ti].slots) {
                        if (img.handle != VK_NULL_HANDLE) {
                            info.sampled_images.push_back(KeyForImage(img.handle));
                        }
                    }
                }
            }
            infos.push_back(std::move(info));
            merge_csps.push_back(csp);
        }

        auto roles  = s_merge_enabled
                          ? ComputePassMergeRoles<MergeH>(infos)
                          : std::vector<PassMergeRole>(m_passes.size(), PassMergeRole::Standalone);
        int  groups = 0, merged_passes = 0;
        for (std::size_t i = 0; i < m_passes.size(); ++i) {
            if (merge_csps[i] != nullptr) merge_csps[i]->setMergeRole(roles[i]);
            if (roles[i] == PassMergeRole::GroupBegin) groups++;
            if (roles[i] != PassMergeRole::Standalone) merged_passes++;
        }
        LOG_INFO("pass merge: %d groups over %d passes, %d fewer render pass instances "
                 "(%zu passes total)",
                 groups,
                 merged_passes,
                 merged_passes - groups,
                 m_passes.size());
    }

    buildResidencyTables();
    std::vector<SlotId> fresh;
    createLoadSlots(fresh);

    VVK_CHECK_VOID_RE(m_upload_cmd.Begin(VkCommandBufferBeginInfo {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    }));
    m_vertex_buf->recordUpload(m_upload_cmd);
    for (SlotId id : fresh)
        m_device->tex_cache().RecInitialState(
            m_upload_cmd, *m_slot_by_id[id], m_slot_clear_on_attach[id]);
    VVK_CHECK_VOID_RE(m_upload_cmd.End());
    {
        // Use fence instead of WaitIdle for better performance
        vvk::Fence upload_fence;
        VVK_CHECK_VOID_RE(m_device->handle().CreateFence(
            VkFenceCreateInfo {
                .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
            },
            upload_fence));

        VkSubmitInfo sub_info {
            .sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext              = nullptr,
            .commandBufferCount = 1,
            .pCommandBuffers    = m_upload_cmd.address(),
        };
        VVK_CHECK_DEVICE_LOST(m_device->graphics_queue().handle.Submit(sub_info, *upload_fence));
        // Retried like the frame fences; a persistent timeout becomes DEVICE_LOST
        // so recovery recompiles instead of leaving the scene undrawn.
        VkResult waited = waitUploadFenceOrIdle(
            [&](uint64_t t) {
                return upload_fence.Wait(t);
            },
            vk_wait_time,
            // Unbounded vkDeviceWaitIdle, reached only when the wait failed for a
            // reason other than a timeout, i.e. the GPU is still answering.
            [&] {
                return m_device->handle().WaitIdle();
            });
        // A failed wait may leave the upload still pending (a timeout always does),
        // and destroying the fence under it is invalid.  Park it until the device
        // is destroyed, as the re-upload copy fences are.
        if (waited != VK_SUCCESS) m_device->stranded_fences().push_back(std::move(upload_fence));
        VVK_CHECK_DEVICE_LOST(waited);
    }
    m_pass_loaded = true;
};

// The static vertex buffer is uploaded once at compile.  A mesh rewritten in
// place afterwards (a text card whose canvas grew) is written to the staging
// copy here and goes up in flushMeshUploads.  The staging buffer outlives the
// compile (recordUpload only unmaps it), so the rewrite is not lost.
bool VulkanRender::Impl::rewriteNodeMesh(SceneNode* node) {
    bool any = false;
    for (auto* csp : m_csp_by_pass) {
        if (csp == nullptr || csp->desc().node != node) continue;
        if (csp->rewriteStaticVertices(*m_vertex_buf)) any = true;
    }
    m_mesh_upload_pending = m_mesh_upload_pending || any;
    return any;
}

// One device wait and one copy for however many meshes were rewritten, with the
// device idle so no frame is still reading the buffer.
bool VulkanRender::Impl::flushMeshUploads() {
    if (! m_mesh_upload_pending) return true;
    m_mesh_upload_pending = false;

    VVK_CHECK_BOOL_RE(m_device->handle().WaitIdle());
    VVK_CHECK_BOOL_RE(m_upload_cmd.Begin(VkCommandBufferBeginInfo {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    }));
    if (! m_vertex_buf->recordUpload(m_upload_cmd)) {
        LOG_ERROR("flushMeshUploads: vertex upload could not be recorded");
        (void)m_upload_cmd.End();
        return false;
    }
    VVK_CHECK_BOOL_RE(m_upload_cmd.End());
    VkSubmitInfo sub_info {
        .sType              = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext              = nullptr,
        .commandBufferCount = 1,
        .pCommandBuffers    = m_upload_cmd.address(),
    };
    VVK_CHECK_BOOL_RE(m_device->graphics_queue().handle.Submit(sub_info));
    VVK_CHECK_BOOL_RE(m_device->handle().WaitIdle());
    return true;
}

void VulkanRender::Impl::buildResidencyTables() {
    auto& cache = m_device->tex_cache();
    m_slot_by_id.assign(cache.slotCount(), nullptr);
    for (auto& sp : cache.slots()) m_slot_by_id[sp->id] = sp.get();

    m_demand_static.assign(m_passes.size(), {});
    m_demand_frame.assign(m_passes.size(), {});
    m_csp_by_pass.assign(m_passes.size(), nullptr);
    m_slot_writers.assign(cache.slotCount(), {});
    std::vector<bool> clears(m_passes.size(), true);
    for (std::size_t i = 0; i < m_passes.size(); ++i) {
        VulkanPass*       p = m_passes[i];
        PassDemandStatic& s = m_demand_static[i];
        m_csp_by_pass[i]    = dynamic_cast<CustomShaderPass*>(p);
        if (! p->prepared()) continue; // an unprepared pass is neither a writer nor a reader
        if (auto* csp = m_csp_by_pass[i]) {
            s         = PassDemandStaticFor(csp->desc());
            clears[i] = csp->desc().clears_output;
            if (csp->desc().out_slot) m_slot_writers[csp->desc().out_slot->id].push_back(csp);
            // A framebuffer rebuilt over a new image may still be in a
            // submitted frame; the ring holds it until that frame retires.
            csp->setFramebufferRetirer([this](vvk::Framebuffer fb) {
                m_device->tex_cache().RetireFramebuffer(std::move(fb), m_frame_index);
            });
        } else if (auto* cp = dynamic_cast<CopyPass*>(p)) {
            s.out         = KeyForSlot(cp->desc().dst_slot);
            s.out_managed = cp->desc().dst_slot != nullptr && cp->desc().dst_slot->managed();
            s.own_inputs  = { KeyForSlot(cp->desc().src_slot) };
            clears[i]     = true; // a copy overwrites the whole destination
        } else if (auto* sky = dynamic_cast<SkyboxPass*>(p)) {
            s.out = KeyForSlot(sky->desc().out_slot);
        } else if (auto* pre = dynamic_cast<PrePass*>(p)) {
            s.out = KeyForSlot(pre->desc().result_slot);
        }
    }
    m_slot_clear_on_attach = ComputeClearOnAttach(m_demand_static, clears, cache.slotCount());
}

const std::vector<bool>& VulkanRender::Impl::computeDemand() {
    for (std::size_t i = 0; i < m_passes.size(); ++i)
        m_demand_frame[i] =
            m_passes[i]->prepared() ? m_passes[i]->demandFrame() : PassDemandFrame {};
    ComputeFrameDemandInto(
        m_demand_static, m_demand_frame, m_device->tex_cache().slotCount(), m_demand_result);
    return m_demand_result.needed;
}

// Tell each pass whether its output is wanted.  Under the eager switch every
// pass draws as it always did.  Runs at load and again every frame, so a layer
// shown after load gets its writer back.
void VulkanRender::Impl::applyOutputNeeded(const std::vector<bool>& needed) {
    const bool eager = m_device->tex_cache().eagerManaged();
    for (std::size_t i = 0; i < m_passes.size(); ++i)
        m_passes[i]->setOutputNeeded(eager || PassOutputNeeded(m_demand_static[i], needed));
}

// One more failed create on a slot: lengthen its streak, schedule the retry,
// and (on the first failure of a streak, if the caller allows) say how much
// device-local memory was in use, which is what tells an out-of-memory failure
// from a bad format.
void VulkanRender::Impl::noteCreateFailure(RtSlot& slot, bool log) {
    const auto v            = NoteCreateFailureFor(slot.create_fail_streak, m_frame_index);
    slot.create_fail_streak = v.streak;
    slot.retry_after_frame  = v.retry_after;
    if (! (log && v.first_of_streak)) return;
    const auto vram = SumDeviceLocalHeaps(m_device->GetHeapBudgets());
    LOG_ERROR("render target %u (%dx%d) could not be created; device-local usage "
              "%.1f of %.1f MB, retry after frame %llu",
              slot.id,
              slot.key.width,
              slot.key.height,
              (double)vram.usage / (1024.0 * 1024.0),
              (double)vram.budget / (1024.0 * 1024.0),
              (unsigned long long)slot.retry_after_frame);
}

// Load is not a show: create what default visibility needs (everything under
// WEKDE_RT_RESIDENCY=0), and let the caller batch the initial clears into the
// vertex upload submit instead of one submit-and-wait per image.
void VulkanRender::Impl::createLoadSlots(std::vector<SlotId>& fresh) {
    auto&       cache  = m_device->tex_cache();
    const auto& needed = computeDemand();
    applyOutputNeeded(needed);
    unsigned managed = 0, resident = 0, failed = 0;
    for (RtSlot* s : m_slot_by_id) {
        if (s == nullptr || ! s->managed()) continue;
        ++managed;
        if (! s->resident() && (needed[s->id] || cache.eagerManaged())) {
            if (cache.CreateImageForSlot(*s)) {
                fresh.push_back(s->id);
            } else {
                // Under memory pressure at load every slot fails the same way, so
                // only the first reports; the summary below carries the count.
                noteCreateFailure(*s, failed == 0);
                ++failed;
            }
        }
        resident += s->resident() ? 1u : 0u;
    }
    m_eager_all_resident = cache.eagerManaged() && failed == 0;
    // Under WEKDE_RT_RESIDENCY=0 the images were attached when the slots were
    // queried, so "resident" is the number that means the same in both modes.
    LOG_INFO("RT-RESIDENCY load: %u of %u managed render targets resident (%zu created now), "
             "%u failed, %u slots",
             resident,
             managed,
             fresh.size(),
             failed,
             (unsigned)cache.slotCount());
}

// The framebuffers go with the image: a pass rebuilds its own on the next
// record that finds a new image (FramebufferNeedsRebuild).
void VulkanRender::Impl::releaseSlot(RtSlot& slot) {
    std::vector<vvk::Framebuffer> fbs;
    for (CustomShaderPass* csp : m_slot_writers[slot.id])
        if (auto fb = csp->takeFramebuffer()) fbs.push_back(std::move(*fb));
    m_device->tex_cache().ReleaseSlot(slot, std::move(fbs), m_frame_index);
}

void VulkanRender::Impl::residencyStep(RenderingResources& rr) {
    WEK_PROFILE_SCOPE("VulkanRender::residencyStep");
    const auto t0    = std::chrono::steady_clock::now();
    auto&      cache = m_device->tex_cache();
    // Blocked is a per-frame verdict (set below from what this frame could
    // create).  Clearing it first keeps last frame's verdict out of this
    // frame's demand: the reader of a failed slot still counts as drawing, so
    // the slot stays needed, nothing releases it, and CanRetryCreate alone
    // decides when the create is tried again.
    for (CustomShaderPass* csp : m_csp_by_pass)
        if (csp != nullptr) csp->setBlockedThisFrame(false);
    cache.CollectRetired(m_frame_index, kFramesInFlight);
    const auto elapsed_us = [&t0]() {
        return (std::uint64_t)std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - t0)
            .count();
    };
    if (m_eager_all_resident) {
        // WEKDE_RT_RESIDENCY=0 with every image created at load: every pass
        // draws (applyOutputNeeded set that at load), nothing is created or
        // released, nothing can be blocked.  Skip the demand walk entirely.
        m_rt_ts_recorded = false; // nothing was stamped this frame
        m_rt_window.add(0, 0, 0, elapsed_us());
        return;
    }
    const uint32_t ts_slot = (uint32_t)(m_frame_index % kFramesInFlight);
    if (m_rt_gpu_timing) {
        // This frame already waited on this slot's fence at its head, so the
        // queries written two frames ago are complete.
        if (m_rt_ts_pending[ts_slot]) {
            std::array<uint64_t, 2> ts {};
            if (m_rt_timestamps.GetResults(2 * ts_slot, 2, ts, 0) == VK_SUCCESS)
                LOG_DEBUG("RT-RESIDENCY gpu frame=%llu initial_state_us=%.1f",
                          (unsigned long long)(m_frame_index - kFramesInFlight),
                          TimestampDeltaUs(ts[0],
                                           ts[1],
                                           m_device->graphics_queue().timestamp_valid_bits,
                                           m_device->limits().timestampPeriod));
            m_rt_ts_pending[ts_slot] = false;
        }
        rr.command.ResetQueryPool(*m_rt_timestamps, 2 * ts_slot, 2);
        // BOTTOM_OF_PIPE on both stamps: the delta then covers only what is
        // recorded between them, not the drain of earlier work.
        rr.command.WriteTimestamp(
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *m_rt_timestamps, 2 * ts_slot);
    }
    const auto& needed = computeDemand();
    applyOutputNeeded(needed);
    unsigned created = 0, failed = 0, resident = 0, wanted = 0, released = 0;
    for (RtSlot* s : m_slot_by_id) {
        if (s == nullptr || ! s->managed()) continue;
        const bool want = needed[s->id];
        wanted += want ? 1u : 0u;
        switch (DecideSlotAction(
            s->resident(), want, s->idle_frames, m_rt_hold_frames, m_rt_release_enabled)) {
        case SlotAction::Keep: ++resident; break;
        case SlotAction::None: resident += s->resident() ? 1u : 0u; break;
        case SlotAction::Release:
            releaseSlot(*s);
            ++released;
            break;
        case SlotAction::Create:
            if (! CanRetryCreate(m_frame_index, s->retry_after_frame)) break;
            if (cache.CreateImageForSlot(*s)) {
                cache.RecInitialState(rr.command, *s, m_slot_clear_on_attach[s->id]);
                // Readers cached against the old bytes must redraw.
                m_rewritten_frame.insert(ResidencyKey::ForSlot(s->id));
                ++created;
                ++resident;
            } else {
                ++failed;
                noteCreateFailure(*s, true);
            }
            break;
        }
    }
    if (m_rt_gpu_timing) {
        rr.command.WriteTimestamp(
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *m_rt_timestamps, 2 * ts_slot + 1);
        m_rt_ts_recorded = created != 0;
    }
    if (failed != 0 && m_rt_release_enabled) {
        // Make room now: every resident slot nobody needs goes, hold or not.
        // Not under WEKDE_RT_RESIDENCY=0, whose contract is that nothing is
        // ever released.
        for (RtSlot* s : m_slot_by_id) {
            if (s == nullptr || ! s->managed() || ! s->resident() || needed[s->id]) continue;
            releaseSlot(*s);
            ++released;
        }
    }
    {
        // Blocking is one level deep on purpose: a visible reader of a blocked
        // writer's (resident) output samples stale or cleared bytes for the
        // backoff window, a missing effect rather than garbage.  Chasing the
        // block down the chain would hide whole layers for a transient failure.
        // Each pass gets two per-frame verdicts at fixed points: output-needed
        // is set right after computeDemand(); blocked is cleared before it
        // (top of this function) and set here, from what is resident once the
        // create loop and any collapse are done.
        m_resident_now.assign(cache.slotCount(), false);
        for (RtSlot* s : m_slot_by_id)
            if (s != nullptr) m_resident_now[s->id] = s->resident();
        ComputeBlockedPassesInto(m_demand_static, m_demand_frame, m_resident_now, m_blocked);
        for (std::size_t i = 0; i < m_csp_by_pass.size(); ++i)
            if (m_csp_by_pass[i] != nullptr) m_csp_by_pass[i]->setBlockedThisFrame(m_blocked[i]);
    }
    // Every frame pays for the demand walk, so the cost is taken on idle frames too.
    const auto us = elapsed_us();
    m_rt_window.add(created, released, failed, us);
    if (created != 0 || released != 0 || failed != 0) {
        LOG_DEBUG("RT-RESIDENCY frame=%llu created=%u released=%u failed=%u resident=%u needed=%u "
                  "cpu_us=%llu",
                  (unsigned long long)m_frame_index,
                  created,
                  released,
                  failed,
                  resident,
                  wanted,
                  (unsigned long long)us);
    }
}
