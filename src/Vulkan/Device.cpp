#include "Device.hpp"

#include "Utils/Logging.h"
#include "GraphicsPipeline.hpp"
#include "PipelineCacheIO.hpp"
#include "Vulkan/MemoryStatsMath.hpp"
#include "Vulkan/BoundedDeviceIdle.hpp"
#include "Vulkan/VmaBlockPolicy.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace wallpaper::vulkan;

namespace
{

void EnumateDeviceExts(const vvk::PhysicalDevice& gpu, wallpaper::Set<std::string>& set) {
    std::vector<VkExtensionProperties> properties;
    VVK_CHECK_VOID_RE(gpu.EnumerateDeviceExtensionProperties(properties));
    for (auto& ext : properties) {
        set.insert(ext.extensionName);
    }
}

} // namespace

namespace wallpaper::vulkan::queue_selection
{
uint32_t FindUnifiedFamily(const std::vector<uint32_t>& graphics,
                           const std::vector<uint32_t>& present) {
    for (auto g : graphics) {
        for (auto p : present) {
            if (g == p) return g;
        }
    }
    return UINT32_MAX;
}

std::vector<uint32_t> FindGraphicsFamilies(std::span<const VkQueueFamilyProperties> props) {
    std::vector<uint32_t> out;
    uint32_t              index = 0;
    for (auto& prop : props) {
        if (prop.queueFlags & VK_QUEUE_GRAPHICS_BIT) out.push_back(index);
        index++;
    }
    return out;
}
} // namespace wallpaper::vulkan::queue_selection

VkSampleCountFlagBits wallpaper::vulkan::MaxMSAASamples(VkSampleCountFlags color,
                                                        VkSampleCountFlags depth) {
    const VkSampleCountFlags counts = color & depth;
    if (counts & VK_SAMPLE_COUNT_8_BIT) return VK_SAMPLE_COUNT_8_BIT;
    if (counts & VK_SAMPLE_COUNT_4_BIT) return VK_SAMPLE_COUNT_4_BIT;
    if (counts & VK_SAMPLE_COUNT_2_BIT) return VK_SAMPLE_COUNT_2_BIT;
    return VK_SAMPLE_COUNT_1_BIT;
}

bool Device::CheckGPU(vvk::PhysicalDevice gpu, std::span<const Extension> exts,
                      VkSurfaceKHR surface) {
    std::vector<VkDeviceQueueCreateInfo> queues;
    auto                                 props = gpu.GetQueueFamilyProperties();

    // check queue: the same graphics-family rule ChooseDeviceQueue relies on
    // when it takes the first such family.
    if (queue_selection::FindGraphicsFamilies(props).empty()) return false;
    bool has_present_queue { false };
    if (surface) {
        for (uint index = 0; index < props.size(); index++) {
            bool ok { false };
            VVK_CHECK(gpu.GetSurfaceSupportKHR(index, surface, ok));
            if (ok) has_present_queue = true;
        }
    }
    if (surface && ! has_present_queue) return false;

    // check exts
    Set<std::string> extensions;
    EnumateDeviceExts(gpu, extensions);
    for (auto& ext : exts) {
        if (ext.required) {
            if (! exists(extensions, ext.name)) return false;
        }
    }
    return true;
}

std::vector<VkDeviceQueueCreateInfo> Device::ChooseDeviceQueue(VkSurfaceKHR surface) {
    std::vector<VkDeviceQueueCreateInfo> queues;

    auto props = m_gpu.GetQueueFamilyProperties();

    std::vector<uint32_t> graphic_indexs = queue_selection::FindGraphicsFamilies(props);
    // Default: first graphics family for both render and present.  When a
    // surface is provided we prefer a graphics family that ALSO supports
    // presentation — that lets the command pool, the render submit queue, and
    // the present queue all share a family.  Without this preference we'd
    // submit command buffers (allocated from the graphics-family pool) to a
    // present queue from a DIFFERENT family, which violates
    // VUID-vkQueueSubmit-pCommandBuffers-00074 on split-queue GPUs.
    m_graphics_queue.family_index = graphic_indexs.front();
    m_present_queue.family_index  = graphic_indexs.front();
    if (surface) {
        std::vector<uint32_t> present_indexs;
        uint32_t              index = 0;
        for (auto& prop : props) {
            (void)prop;
            bool ok { false };
            VVK_CHECK(m_gpu.GetSurfaceSupportKHR(index, surface, ok))
            if (ok) present_indexs.push_back(index);
            index++;
        };
        if (present_indexs.empty()) {
            LOG_ERROR("not find present queue");
        } else {
            const uint32_t unified =
                queue_selection::FindUnifiedFamily(graphic_indexs, present_indexs);
            if (unified != UINT32_MAX) {
                m_graphics_queue.family_index = unified;
                m_present_queue.family_index  = unified;
            } else {
                // No graphics-and-present family — proper handling needs a
                // second command pool from the present family + a queue-family
                // ownership transfer in FinPass.  Real desktop GPUs all expose
                // at least one graphics+present family, so this branch is a
                // best-effort fallback rather than a tested code path.
                LOG_ERROR("no graphics queue family supports surface presentation - "
                          "renderer may submit cross-family (VUID-vkQueueSubmit-00074)");
                m_present_queue.family_index = present_indexs.front();
            }
        }
    }
    m_graphics_queue.timestamp_valid_bits = props[m_graphics_queue.family_index].timestampValidBits;
    const static float      defaultQueuePriority = 0.0f;
    VkDeviceQueueCreateInfo gi {
        .sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = m_graphics_queue.family_index,
        .queueCount       = 1,
        .pQueuePriorities = &defaultQueuePriority,
    };
    queues.push_back(gi);
    if (m_present_queue.family_index != m_graphics_queue.family_index) {
        VkDeviceQueueCreateInfo pi {
            .sType            = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = m_present_queue.family_index,
            .queueCount       = 1,
            .pQueuePriorities = &defaultQueuePriority,
        };
        queues.push_back(pi);
    }
    return queues;
}

bool Device::Create(Instance& inst, std::span<const Extension> exts, VkExtent2D extent,
                    Device& device) {
    device.dld      = vvk::DeviceDispatch { inst.inst().Dispatch() };
    device.m_gpu    = inst.gpu();
    device.m_limits = inst.gpu().GetProperties().limits;
    device.set_out_extent(extent);

    Set<std::string> tested_exts;
    {
        EnumateDeviceExts(inst.gpu(), device.m_extensions);
        for (auto& ext : exts) {
            bool ok = device.supportExt(ext.name);
            if (ok) tested_exts.insert(std::string(ext.name));
            if (ext.required && ! ok) {
                LOG_ERROR("required vulkan device extension \"%s\" is not supported",
                          ext.name.data());
                return false;
            }
        }
    }
    std::vector<const char*> tested_exts_c { tested_exts.size() };
    std::transform(
        tested_exts.begin(), tested_exts.end(), tested_exts_c.begin(), [](const auto& s) {
            return s.c_str();
        });
    // Enable device features
    VkPhysicalDeviceFeatures2KHR features2 {
        .sType    = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2_KHR,
        .pNext    = nullptr,
        .features = {},
    };
    {
        VkPhysicalDeviceFeatures2KHR supported {
            .sType    = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2_KHR,
            .pNext    = nullptr,
            .features = {},
        };
        inst.gpu().GetFeatures2KHR(supported);
        if (supported.features.samplerAnisotropy) {
            features2.features.samplerAnisotropy = VK_TRUE;
            LOG_INFO("Anisotropic filtering enabled (max %.0f)",
                     device.m_limits.maxSamplerAnisotropy);
        }
        if (supported.features.geometryShader) {
            features2.features.geometryShader = VK_TRUE;
            LOG_INFO("Geometry shader feature enabled");
        }
    }

    // Probe whether VK_FORMAT_D32_SFLOAT supports sampled-image usage with
    // optimal tiling.  This invariant gates the depth-sample path used by
    // the volumetric chain (and any future SSAO/DOF).  On modern desktop
    // GPUs (RADV, NVIDIA, Intel) the bit is set; on lavapipe and some
    // mobile/headless drivers it is not, and a pass asking for scene depth
    // gets the 1x1 fallback texture in place of a sampleable depth image.
    {
        const VkFormatProperties fmt_props = inst.gpu().GetFormatProperties(VK_FORMAT_D32_SFLOAT);
        device.m_d32_sampleable            = detail::d32Sampleable(fmt_props);
        LOG_INFO("D32_SFLOAT optimal-tiling sampled-image support: %s",
                 device.m_d32_sampleable ? "yes" : "no");
    }

    bool rq_surface = ! inst.offscreen();
    VVK_CHECK_BOOL_RE(vvk::Device::Create(device.m_device,
                                          *device.m_gpu,
                                          device.ChooseDeviceQueue(*inst.surface()),
                                          tested_exts_c,
                                          &features2,
                                          device.dld));

    // VK_CHECK_RESULT_BOOL_RE(CreateDevice(inst, device.ChooseDeviceQueue(inst.surface()),
    // tested_exts_c, &device.m_device));

    device.m_graphics_queue.handle = device.m_device.GetQueue(device.m_graphics_queue.family_index);
    device.m_present_queue.handle  = device.m_device.GetQueue(device.m_present_queue.family_index);

    if (rq_surface) {
        if (! Swapchain::Create(device, *inst.surface(), extent, device.m_swapchain)) {
            LOG_ERROR("create swapchain failed");
            return false;
        }
    }
    {
        // No TRANSIENT_BIT: the per-frame render command buffers live for the
        // whole session (1+kFramesInFlight), so the "short-lived" hint would
        // mislead the driver allocator.  RESET_COMMAND_BUFFER_BIT plus the
        // CB.Begin(ONE_TIME_SUBMIT) call sites already provide per-CB reset.
        VkCommandPoolCreateInfo info { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                       .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                       .queueFamilyIndex = device.m_graphics_queue.family_index };
        VVK_CHECK_BOOL_RE(device.m_device.CreateCommandPool(info, device.m_command_pool));
    }
    {
        VmaAllocatorCreateInfo allocatorInfo      = {};
        allocatorInfo.vulkanApiVersion            = WP_VULKAN_VERSION;
        allocatorInfo.physicalDevice              = *device.m_gpu;
        allocatorInfo.device                      = *device.m_device;
        allocatorInfo.instance                    = *inst.inst();
        allocatorInfo.preferredLargeHeapBlockSize = detail::preferredLargeHeapBlockSize();
        const bool budget_ext = device.supportExt(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        allocatorInfo.flags |= detail::memoryBudgetVmaFlags(budget_ext);
        if (budget_ext) {
            LOG_INFO("VMA: VK_EXT_memory_budget enabled (driver-reported VRAM pressure)");
        } else {
            LOG_INFO("VMA: VK_EXT_memory_budget not supported "
                     "(allocator-internal bookkeeping only)");
        }
        VVK_CHECK_BOOL_RE(vvk::CreateVmaAllocator(allocatorInfo, device.m_allocator));
    }
    {
        // Best-effort pipeline cache.  Failure here is non-fatal — the renderer
        // works without it, just at the cost of recompiling SPIR-V on every
        // scene reload (50-200 graphics pipelines per scene).
        const auto        path = pipeline_cache_io::PathFromEnv();
        std::vector<char> blob;
        if (! path.empty()) {
            blob = pipeline_cache_io::Read(path);
            if (! blob.empty() &&
                ! pipeline_cache_io::HeaderMatches(blob, device.m_gpu.GetProperties())) {
                LOG_INFO(
                    "pipeline cache: header mismatch (driver/GPU changed) - discarding %zu bytes",
                    blob.size());
                blob.clear();
            }
        }
        VkPipelineCacheCreateInfo pc_ci {
            .sType           = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
            .pNext           = nullptr,
            .flags           = 0,
            .initialDataSize = blob.size(),
            .pInitialData    = blob.empty() ? nullptr : blob.data(),
        };
        VkResult res = device.m_device.CreatePipelineCache(pc_ci, device.m_pipeline_cache);
        if (res != VK_SUCCESS) {
            LOG_ERROR("pipeline cache: vkCreatePipelineCache failed (%s) - continuing without",
                      vvk::ToString(res));
            // m_pipeline_cache stays default-constructed -> *m_pipeline_cache == VK_NULL_HANDLE,
            // which vkCreateGraphicsPipelines accepts.
        } else if (! blob.empty()) {
            LOG_INFO("pipeline cache: loaded %zu bytes from %s", blob.size(), path.c_str());
        }
    }
    device.m_tex_cache = std::make_unique<TextureCache>(device);
    return true;
}

VkDeviceSize Device::GetUsage() const {
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
    vmaGetHeapBudgets(*m_allocator, budgets);
    VkDeviceSize total = 0;
    for (auto& b : budgets) total += b.usage;
    return total;
}

void Device::LogMemoryStats(const char* when) const {
    VmaStats stats {};
    vmaCalculateStats(*m_allocator, &stats);
    const auto& mem = m_gpu.GetMemoryProperties().memoryProperties;

    // The VMA version this builds against does not split out dedicated
    // allocations: each one counts as a block holding one allocation.
    auto line = [&](const char* label, const VmaStatInfo& d) {
        const auto mb =
            MemoryStatsMbOf(d.usedBytes, d.unusedBytes, d.unusedRangeSizeMax, d.allocationSizeMax);
        LOG_INFO("VMA-STATS %s %s: blocks=%u allocs=%u used=%.1fMB unused=%.1fMB "
                 "blockTotal=%.1fMB unusedRanges=%u unusedMax=%.1fMB allocMax=%.1fMB",
                 when,
                 label,
                 d.blockCount,
                 d.allocationCount,
                 mb.used,
                 mb.unused,
                 mb.block_total,
                 d.unusedRangeCount,
                 mb.unused_range_max,
                 mb.alloc_max);
    };
    line("total", stats.total);
    for (uint32_t i = 0; i < mem.memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
        if (stats.memoryHeap[i].blockCount == 0) continue;
        char label[16];
        snprintf(label, sizeof(label), "heap%u", i);
        line(label, stats.memoryHeap[i]);
    }
    for (uint32_t i = 0; i < mem.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
        if (stats.memoryType[i].blockCount == 0) continue;
        char label[16];
        snprintf(label, sizeof(label), "type%u(h%u)", i, mem.memoryTypes[i].heapIndex);
        line(label, stats.memoryType[i]);
    }

    VmaBudget budgets[VK_MAX_MEMORY_HEAPS] {};
    vmaGetHeapBudgets(*m_allocator, budgets);
    for (uint32_t i = 0; i < mem.memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
        LOG_INFO("VMA-STATS %s budget heap%u: usage=%.1fMB blockBytes=%.1fMB allocBytes=%.1fMB "
                 "budget=%.1fMB",
                 when,
                 i,
                 BytesToMb(budgets[i].usage),
                 BytesToMb(budgets[i].blockBytes),
                 BytesToMb(budgets[i].allocationBytes),
                 BytesToMb(budgets[i].budget));
    }
    LOG_INFO("VMA-STATS %s GetUsage=%.1fMB", when, BytesToMb(GetUsage()));

    // WEKDE_VMA_DUMP=<prefix> also writes VMA's per-allocation JSON map (size, image vs
    // buffer, usage flags) to <prefix>.<when>.json, for attributing where the bytes went.
    if (const char* prefix = std::getenv("WEKDE_VMA_DUMP"); prefix && *prefix) {
        char* json = nullptr;
        vmaBuildStatsString(*m_allocator, &json, VK_TRUE);
        const std::string path = std::string(prefix) + "." + when + ".json";
        if (FILE* f = fopen(path.c_str(), "w")) {
            fputs(json, f);
            fclose(f);
            LOG_INFO("VMA-STATS %s allocation map written to %s", when, path.c_str());
        }
        vmaFreeStatsString(*m_allocator, json);
    }
}

std::array<Device::HeapBudget, VK_MAX_MEMORY_HEAPS> Device::GetHeapBudgets() const {
    std::array<HeapBudget, VK_MAX_MEMORY_HEAPS> out {};
    VmaBudget                                   budgets[VK_MAX_MEMORY_HEAPS] {};
    vmaGetHeapBudgets(*m_allocator, budgets);
    const VkPhysicalDeviceMemoryProperties props = m_gpu.GetMemoryProperties().memoryProperties;
    for (uint32_t i = 0; i < VK_MAX_MEMORY_HEAPS && i < props.memoryHeapCount; ++i) {
        out[i].usage  = budgets[i].usage;
        out[i].budget = budgets[i].budget;
        out[i].flags  = props.memoryHeaps[i].flags;
    }
    return out;
}

void Device::Destroy(bool known_lost) {
    // Bounded: a hung GPU must not hang the teardown.  A marker fence per
    // queue replaces vkDeviceWaitIdle.  known_lost skips it so the rebuild
    // after a hang does not spend another 30 s; see the header for what that
    // risks on a GPU that was only starved.
    if (! known_lost) {
        auto idle = waitDeviceIdleBounded(m_device,
                                          m_graphics_queue.handle,
                                          m_present_queue.handle,
                                          kFenceWaitNs,
                                          &m_stranded_fences);
        if (idle.result != VK_SUCCESS)
            LOG_ERROR("device destroy: GPU did not go idle (%s)", vvk::ToString(idle.result));
    }
    // Persist pipeline cache before its Handle dtor destroys it.  The wait
    // above ensures no driver thread is still touching the cache.  Failures
    // here are non-fatal — worst case we recompile on next launch.
    if (m_pipeline_cache) {
        size_t bytes = 0;
        if (m_device.GetPipelineCacheData(*m_pipeline_cache, &bytes, nullptr) == VK_SUCCESS &&
            bytes > 0) {
            std::vector<char> blob(bytes);
            if (m_device.GetPipelineCacheData(*m_pipeline_cache, &bytes, blob.data()) ==
                VK_SUCCESS) {
                const auto path = pipeline_cache_io::PathFromEnv();
                if (! path.empty() && pipeline_cache_io::Write(path, blob.data(), bytes)) {
                    LOG_INFO("pipeline cache: persisted %zu bytes to %s", bytes, path.c_str());
                }
            }
        }
    }
    // Last, so a fence a timed-out wait left behind outlives the wait above.
    m_stranded_fences.clear();
}

Device::Device(): m_tex_cache(std::make_unique<TextureCache>(*this)) {}
Device::~Device() {};

bool Device::supportExt(std::string_view name) const { return exists(m_extensions, name); }
