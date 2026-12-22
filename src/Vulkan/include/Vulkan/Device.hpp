#pragma once
#include "Instance.hpp"
#include "Swapchain.hpp"
#include "vk_mem_alloc.h"
#include "Parameters.hpp"
#include "TextureCache.hpp"

#include <array>
#include <span>
#include <vector>

namespace wallpaper
{
namespace vulkan
{

namespace detail
{
// Depth-as-sampled-image gate: optimal tiling is the predicate because
// linear tiling is rarely populated for depth formats, so testing it would
// turn the sampled-depth path off on every real GPU.
inline bool d32Sampleable(const VkFormatProperties& props) {
    return (props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
}

// VMA only reads driver-reported heap budgets when told the extension is on;
// without the flag it falls back to its own bookkeeping.
inline VmaAllocatorCreateFlags memoryBudgetVmaFlags(bool memory_budget_supported) {
    return memory_budget_supported ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0;
}
} // namespace detail

namespace queue_selection
{
// First family that appears in BOTH lists, else UINT32_MAX.  Used by
// Device::ChooseDeviceQueue to pick a single graphics+present family — that
// keeps the command pool, render submit queue, and present queue on the same
// family so command buffers don't get submitted cross-family
// (VUID-vkQueueSubmit-pCommandBuffers-00074).  Pure function — unit-tested
// in test_DeviceQueueSelection.cpp.
uint32_t FindUnifiedFamily(const std::vector<uint32_t>& graphics,
                           const std::vector<uint32_t>& present);

// Indices of the queue families that advertise the graphics bit, in family order.
std::vector<uint32_t> FindGraphicsFamilies(std::span<const VkQueueFamilyProperties> props);
} // namespace queue_selection

// Highest MSAA count (8, 4, 2, else 1) that both the colour and depth framebuffer masks support.
VkSampleCountFlagBits MaxMSAASamples(VkSampleCountFlags color, VkSampleCountFlags depth);

struct PipelineParameters;

class Device : NoCopy, NoMove {
public:
    Device();
    ~Device();

    static bool Create(Instance&, std::span<const Extension> exts, VkExtent2D extent, Device&);
    static bool CheckGPU(vvk::PhysicalDevice gpu, std::span<const Extension> exts,
                         VkSurfaceKHR surface);

    // known_lost skips the idle wait.  That is a trade: a device that was
    // given up on after the fence retries ran out may only be starved, and
    // its last frame can still be running when the buffers and images are
    // freed.  A device the driver reported lost would have answered the wait
    // at once, so the skip buys nothing there; it exists to make the rebuild
    // after a real hang quick.
    void Destroy(bool known_lost = false);

    // Keeps a fence alive whose submit may still be pending after a bounded
    // wait gave up (destroying it then is invalid).  Released by Destroy.
    std::vector<vvk::Fence>& stranded_fences() { return m_stranded_fences; }

    const auto& graphics_queue() const { return m_graphics_queue; }
    const auto& present_queue() const { return m_present_queue; }
    const auto& device() const { return m_device; }
    const auto& handle() const { return m_device; }
    const auto& gpu() const { return m_gpu; }
    // True iff this device advertises VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT on
    // VK_FORMAT_D32_SFLOAT for optimal tiling.  Probed once at Device::Create.
    // Consumers (volumetric chain, future SSAO/DOF) gate the depth-as-sampled
    // path on this; when false, the scene-depth texture slot is left on the
    // 1x1 fallback texture.
    bool                  d32_sampleable() const { return m_d32_sampleable; }
    const auto&           limits() const { return m_limits; }
    float                 maxAnisotropy() const { return m_limits.maxSamplerAnisotropy; }
    VkSampleCountFlagBits maxMSAASamples() const {
        return MaxMSAASamples(m_limits.framebufferColorSampleCounts,
                              m_limits.framebufferDepthSampleCounts);
    }
    const auto& vma_allocator() const { return *m_allocator; }
    const auto& cmd_pool() const { return m_command_pool; }
    // VkPipelineCache shared across all vkCreateGraphicsPipelines calls.
    // Loaded from $XDG_CACHE_HOME/wallpaper-scene-renderer/pipeline.cache at
    // Create() (header-validated against driver vendor/device/UUID) and
    // persisted back in Destroy().  Returns VK_NULL_HANDLE if creation
    // failed — vkCreateGraphicsPipelines accepts that fallback.
    VkPipelineCache pipeline_cache() const { return *m_pipeline_cache; }
    const auto&     swapchain() const { return m_swapchain; }
    Swapchain&      mut_swapchain() { return m_swapchain; }
    const auto&     out_extent() const { return m_extent; }
    void            set_out_extent(VkExtent2D v) { m_extent = v; }

    bool supportExt(std::string_view) const;

    TextureCache& tex_cache() const { return *m_tex_cache; }

    // Per-heap usage/budget snapshot reported by VMA.  When VK_EXT_memory_budget
    // is enabled (driver advertises it AND the VMA flag is set in Device::Create),
    // these numbers come from the driver and include all VRAM consumers
    // process-wide; otherwise they fall back to allocator-internal bookkeeping
    // which only counts bytes this allocator itself has minted.
    struct HeapBudget {
        VkDeviceSize      usage { 0 };
        VkDeviceSize      budget { 0 };
        VkMemoryHeapFlags flags { 0 };
    };
    std::array<HeapBudget, VK_MAX_MEMORY_HEAPS> GetHeapBudgets() const;

    VkDeviceSize GetUsage() const;

    // LOG_INFO lines from vmaCalculateStats: a total, one line per memory heap and
    // per memory type that holds blocks, then a budget line per heap.  GetUsage() is the driver's
    // process-wide figure when VK_EXT_memory_budget is on, so it can include memory VMA never
    // handed out; blockBytes - allocationBytes is the VMA-side slack (reserved block space with
    // nothing placed in it).
    void LogMemoryStats(const char* when) const;

private:
    std::vector<VkDeviceQueueCreateInfo> ChooseDeviceQueue(VkSurfaceKHR = {});

    vvk::DeviceDispatch     dld;
    vvk::Device             m_device;
    vvk::PhysicalDevice     m_gpu;
    vvk::VmaAllocatorHandle m_allocator;

    VkPhysicalDeviceLimits m_limits;
    Set<std::string>       m_extensions;

    Swapchain m_swapchain;

    vvk::CommandPool   m_command_pool;
    vvk::PipelineCache m_pipeline_cache;

    QueueParameters m_graphics_queue;
    QueueParameters m_present_queue;

    // output extent
    VkExtent2D m_extent { 1, 1 };

    // Probed in Device::Create from vkGetPhysicalDeviceFormatProperties on
    // VK_FORMAT_D32_SFLOAT; invariant for a given device.
    bool m_d32_sampleable { false };

    std::unique_ptr<TextureCache> m_tex_cache;

    // After m_device so a Destroy that was never called still drops them first.
    std::vector<vvk::Fence> m_stranded_fences;
};

// The heaps VRAM lives in.  Heap indices are driver-chosen (heap 0 can be
// host memory), so a report keyed on "heap 0" would name the wrong one.
inline Device::HeapBudget
SumDeviceLocalHeaps(const std::array<Device::HeapBudget, VK_MAX_MEMORY_HEAPS>& heaps) {
    Device::HeapBudget sum {};
    for (const auto& h : heaps) {
        if (! (h.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
        sum.usage += h.usage;
        sum.budget += h.budget;
        sum.flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    }
    return sum;
}

} // namespace vulkan
} // namespace wallpaper
