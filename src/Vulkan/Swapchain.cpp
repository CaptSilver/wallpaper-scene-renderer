#include "Swapchain.hpp"

#include "Device.hpp"

#include <algorithm>

using namespace wallpaper::vulkan;

struct SwapChainSupportDetails {
    VkSurfaceCapabilitiesKHR        capabilities;
    std::vector<VkSurfaceFormatKHR> formats;
    std::vector<VkPresentModeKHR>   presentModes;
};

namespace
{

// Human-readable name for a VkPresentModeKHR — used in the create-time
// LOG_NOTICE so a user bug report indicates which mode was actually picked.
const char* present_mode_name(VkPresentModeKHR m) {
    switch (m) {
        case VK_PRESENT_MODE_IMMEDIATE_KHR:    return "IMMEDIATE";
        case VK_PRESENT_MODE_MAILBOX_KHR:      return "MAILBOX";
        case VK_PRESENT_MODE_FIFO_KHR:         return "FIFO";
        case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
        default:                                return "UNKNOWN";
    }
}

bool querySwapChainSupport(const vvk::PhysicalDevice& gpu, VkSurfaceKHR surface,
                           SwapChainSupportDetails& details) {
    VVK_CHECK_BOOL_RE(gpu.GetSurfaceCapabilitiesKHR(surface, details.capabilities));
    VVK_CHECK_BOOL_RE(gpu.GetSurfaceFormatsKHR(surface, details.formats));
    VVK_CHECK_BOOL_RE(gpu.GetSurfacePresentModesKHR(surface, details.presentModes));
    // chooseSwapSurfaceFormat indexes element 0 unconditionally, so an empty
    // list is a read past the end rather than a failed create.  A surface
    // advertising no format cannot be presented to anyway.
    if (details.formats.empty()) {
        LOG_ERROR("surface advertises no formats");
        return false;
    }
    return true;
}

VkSurfaceFormatKHR chooseSwapSurfaceFormat(std::span<const VkSurfaceFormatKHR> availableFormats) {
    for (const auto& availableFormat : availableFormats) {
        if (availableFormat.format == VK_FORMAT_B8G8R8A8_UNORM ||
            availableFormat.format == VK_FORMAT_R8G8B8A8_UNORM) {
            if (availableFormat.colorSpace == VK_COLORSPACE_SRGB_NONLINEAR_KHR)
                return availableFormat;
        }
    }
    auto& format = availableFormats[0];
    LOG_NOTICE("swapchain format: %s, color space: %s",
               vvk::ToString(format.format),
               vvk::ToString(format.colorSpace));
    return format;
}

std::optional<vvk::ImageView> CreateSwapImageView(const vvk::Device& device, VkFormat format,
                                                  VkImage image) {
    VkImageViewCreateInfo ci {
        .sType    = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext    = nullptr,
        .image    = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format   = format,
        .subresourceRange =
            VkImageSubresourceRange {
                .aspectMask     = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel   = 0,
                .levelCount     = 1,
                .baseArrayLayer = 0,
                .layerCount     = 1,
            },
    };
    vvk::ImageView view;
    if (auto res = device.CreateImageView(ci, view); res != VK_SUCCESS) {
        LOG_ERROR("swapchain image view creation failed: %d", static_cast<int>(res));
        return std::nullopt;
    }
    return view;
}
} // namespace

const vvk::SwapchainKHR& Swapchain::handle() const { return m_handle; }
VkFormat                 Swapchain::format() const { return m_format.format; };
VkExtent2D               Swapchain::extent() const { return m_extent; };

std::span<const ImageParameters> Swapchain::images() const { return m_images; }

VkPresentModeKHR Swapchain::presentMode() const { return m_present_mode; };

bool Swapchain::build(Device& device, VkSurfaceKHR surface, VkExtent2D extent, VkSwapchainKHR old) {
    SwapChainSupportDetails swap_details;
    if (! querySwapChainSupport(device.gpu(), surface, swap_details)) return false;

    m_format = chooseSwapSurfaceFormat(swap_details.formats);

    const auto& surfaceCapabilities = swap_details.capabilities;

    const uint32_t image_count = chooseSwapchainImageCount(surfaceCapabilities);
    m_extent                   = chooseSwapchainExtent(surfaceCapabilities, extent);
    m_present_mode             = pickPresentMode(
        swap_details.presentModes, m_present_policy, m_target_fps, m_output_refresh_hz);

    const auto sci = makeSwapchainCreateInfo(
        surface, surfaceCapabilities, m_format, m_extent, m_present_mode, image_count, old);

    VVK_CHECK_BOOL_RE(device.device().CreateSwapchainKHR(sci, m_handle));

    std::vector<VkImage> images;
    VVK_CHECK_BOOL_RE(m_handle.GetImages(images));
    m_images.reserve(images.size());
    m_imageviews.reserve(images.size());
    for (VkImage image : images) {
        auto view = CreateSwapImageView(device.device(), m_format.format, image);
        // A null view would reach the framebuffer attachment; fail the build
        // instead so the caller sees it.
        if (! view.has_value()) return false;
        ImageParameters image_paras {};
        image_paras.handle = image;
        image_paras.extent = { m_extent.width, m_extent.height, 1 };
        m_imageviews.emplace_back(std::move(view.value()));
        image_paras.view = *m_imageviews.back();
        m_images.push_back(image_paras);
    }
    return true;
}

bool Swapchain::Create(Device& device, VkSurfaceKHR surface, VkExtent2D extent, Swapchain& swap) {
    if (! swap.build(device, surface, extent, VK_NULL_HANDLE)) return false;
    // Diagnostic: log the picked mode so a user bug report indicates which
    // mode the surface ended up on (the Auto policy fall-backs are not
    // observable in the QML config, only here).  Not logged on Recreate,
    // which would spam on Wayland resize.
    LOG_NOTICE("swapchain present mode = %s on %dHz output for fps %d (policy=%d)",
               present_mode_name(swap.m_present_mode),
               swap.m_output_refresh_hz,
               swap.m_target_fps,
               static_cast<int>(swap.m_present_policy));
    return true;
}

bool Swapchain::Recreate(Device& device, VkSurfaceKHR surface, VkExtent2D extent) {
    // Hand the driver the old swapchain so it can recycle pool memory.
    // The image views referencing the old swapchain's images must be
    // dropped before the old handle is destroyed (Vulkan validation); the
    // handle itself must outlive the create call.
    vvk::SwapchainKHR old_handle = std::move(m_handle);
    m_images.clear();
    m_imageviews.clear();
    return build(device, surface, extent, *old_handle);
}
