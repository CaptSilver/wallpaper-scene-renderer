#pragma once

#include <vulkan/vulkan.h>

namespace wallpaper::vulkan::detail
{

// Cap VMA's large-heap block size at 32 MiB instead of VMA's 256 MiB default.
// Bounds worst-case shared-block tail slack per memory type to < 32 MiB, while
// VMA's > blockSize/2 heuristic (16 MiB) routes full-screen 4K targets
// (31.6 MiB RGBA8/D32, 63.3 MiB RGBA16F) straight to exact-fit dedicated
// allocations with zero slack and keeps smaller textures/buffers sub-allocated.
inline constexpr VkDeviceSize preferredLargeHeapBlockSize() {
    return VkDeviceSize { 32 } * 1024 * 1024;
}

} // namespace wallpaper::vulkan::detail
