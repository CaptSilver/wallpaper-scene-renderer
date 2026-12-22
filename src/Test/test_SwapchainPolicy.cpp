#include <doctest.h>
#include "Vulkan/SwapchainPolicy.hpp"

using namespace wallpaper::vulkan;

TEST_SUITE("SwapchainPolicy::classifySwapResult") {
    TEST_CASE("VK_SUCCESS is Ok") { CHECK(classifySwapResult(VK_SUCCESS) == SwapResult::Ok); }
    TEST_CASE("VK_SUBOPTIMAL_KHR is Ok (swapchain still usable)") {
        CHECK(classifySwapResult(VK_SUBOPTIMAL_KHR) == SwapResult::Ok);
    }
    TEST_CASE("VK_ERROR_OUT_OF_DATE_KHR signals recreate (Wayland resize)") {
        CHECK(classifySwapResult(VK_ERROR_OUT_OF_DATE_KHR) == SwapResult::NeedsRecreate);
    }
    TEST_CASE("VK_ERROR_SURFACE_LOST_KHR signals recreate") {
        CHECK(classifySwapResult(VK_ERROR_SURFACE_LOST_KHR) == SwapResult::NeedsRecreate);
    }
    TEST_CASE("VK_ERROR_DEVICE_LOST is fatal") {
        CHECK(classifySwapResult(VK_ERROR_DEVICE_LOST) == SwapResult::Fatal);
    }
    TEST_CASE("VK_ERROR_OUT_OF_HOST_MEMORY is fatal") {
        CHECK(classifySwapResult(VK_ERROR_OUT_OF_HOST_MEMORY) == SwapResult::Fatal);
    }
}

TEST_SUITE("Vulkan present target selection") {
    TEST_CASE("owning a window surface presents through the on-screen swapchain") {
        CHECK(classifyPresentTarget(/*with_surface=*/true, /*ex_swapchain_created=*/true) ==
              PresentTarget::Surface);
        // The exported swapchain is irrelevant once we own a surface.
        CHECK(classifyPresentTarget(/*with_surface=*/true, /*ex_swapchain_created=*/false) ==
              PresentTarget::Surface);
    }
    TEST_CASE("offscreen renderer presents into its exported swapchain") {
        CHECK(classifyPresentTarget(/*with_surface=*/false, /*ex_swapchain_created=*/true) ==
              PresentTarget::ExportedOffscreen);
    }
    // The exported swapchain allocates three dma-buf-backed images, and that
    // fails on a GPU that has just reset or has run out of VRAM.  There is
    // nothing to present into then, so it must be a distinct answer: the
    // renderer aborts init and the caller retries, instead of reading a format
    // off a swapchain that was never built.
    TEST_CASE("offscreen renderer whose exported swapchain failed has no present target") {
        CHECK(classifyPresentTarget(/*with_surface=*/false, /*ex_swapchain_created=*/false) ==
              PresentTarget::None);
    }
}

TEST_SUITE("Vulkan readback layout and usage") {
    // PRESENT_SRC_KHR needs VK_KHR_swapchain; the offscreen path never enables
    // it and hands its image off in GENERAL, so a barrier naming PRESENT_SRC
    // there is invalid.
    TEST_CASE("on-screen swapchain images are read back from and returned to PRESENT_SRC") {
        CHECK(readbackLayout(PresentTarget::Surface) == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    TEST_CASE(
        "exported images are read back from and returned to the layout they are handed off in") {
        CHECK(readbackLayout(PresentTarget::ExportedOffscreen) == VK_IMAGE_LAYOUT_GENERAL);
        CHECK(readbackLayout(PresentTarget::None) == VK_IMAGE_LAYOUT_GENERAL);
    }
    TEST_CASE("exported images can be rendered into, sampled, blitted to and copied from") {
        constexpr VkImageUsageFlags u = kExImageUsage;
        CHECK((u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0);
        CHECK((u & VK_IMAGE_USAGE_SAMPLED_BIT) != 0);
        CHECK((u & VK_IMAGE_USAGE_TRANSFER_DST_BIT) != 0);
        CHECK((u & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0);
    }
}

TEST_SUITE("SwapchainPolicy::makeSwapchainCreateInfo") {
    namespace
    {
    VkSwapchainCreateInfoKHR make(VkSwapchainKHR old) {
        VkSurfaceCapabilitiesKHR caps {};
        caps.currentTransform = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
        VkSurfaceFormatKHR format { VK_FORMAT_B8G8R8A8_UNORM, VK_COLORSPACE_SRGB_NONLINEAR_KHR };
        return makeSwapchainCreateInfo(reinterpret_cast<VkSurfaceKHR>(0x10),
                                       caps,
                                       format,
                                       VkExtent2D { 640, 480 },
                                       VK_PRESENT_MODE_MAILBOX_KHR,
                                       4,
                                       old);
    }
    } // namespace

    TEST_CASE("carries the chosen surface, format, extent, mode and image count") {
        const auto ci = make(VK_NULL_HANDLE);
        CHECK(ci.sType == VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
        CHECK(ci.surface == reinterpret_cast<VkSurfaceKHR>(0x10));
        CHECK(ci.minImageCount == 4);
        CHECK(ci.imageFormat == VK_FORMAT_B8G8R8A8_UNORM);
        CHECK(ci.imageColorSpace == VK_COLORSPACE_SRGB_NONLINEAR_KHR);
        CHECK(ci.imageExtent.width == 640);
        CHECK(ci.imageExtent.height == 480);
        CHECK(ci.presentMode == VK_PRESENT_MODE_MAILBOX_KHR);
        CHECK(ci.imageArrayLayers == 1);
        CHECK(ci.imageSharingMode == VK_SHARING_MODE_EXCLUSIVE);
    }
    TEST_CASE("images are written to and blitted into") {
        CHECK(make(VK_NULL_HANDLE).imageUsage ==
              (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
    }
    TEST_CASE("surface transform comes from the capabilities; alpha is opaque and clipped") {
        const auto ci = make(VK_NULL_HANDLE);
        CHECK(ci.preTransform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR);
        CHECK(ci.compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR);
        CHECK(ci.clipped == VK_TRUE);
    }
    TEST_CASE("the old swapchain is passed through for recreation") {
        CHECK(make(VK_NULL_HANDLE).oldSwapchain == VK_NULL_HANDLE);
        const auto old = reinterpret_cast<VkSwapchainKHR>(0x20);
        CHECK(make(old).oldSwapchain == old);
    }
}
