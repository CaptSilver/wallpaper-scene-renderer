#include <doctest.h>
#include <vulkan/vulkan.h>

#include "Vulkan/Device.hpp"
#include "Vulkan/Instance.hpp"

using wallpaper::vulkan::Device;

// Default-constructed Device (no Create call) must report d32_sampleable()
// as false. The probe in Device::Create sets it to true on most desktop GPUs;
// the default-false guarantees a Device that was never properly initialised
// can't accidentally take path A and crash sampling a non-sampleable image.
TEST_SUITE("Device::d32_sampleable") {
    TEST_CASE("default-constructed Device reports d32_sampleable() == false") {
        Device dev;
        CHECK(dev.d32_sampleable() == false);
    }

    TEST_CASE("d32Sampleable follows optimalTilingFeatures SAMPLED_IMAGE_BIT") {
        VkFormatProperties props {};
        props.optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        CHECK(wallpaper::vulkan::detail::d32Sampleable(props));

        props.optimalTilingFeatures = 0;
        CHECK_FALSE(wallpaper::vulkan::detail::d32Sampleable(props));

        // Linear tiling alone must not enable the path.
        props.linearTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        CHECK_FALSE(wallpaper::vulkan::detail::d32Sampleable(props));
    }
}

TEST_SUITE("Instance::offscreen") {
    TEST_CASE("an instance without a surface is offscreen") {
        wallpaper::vulkan::Instance inst;
        CHECK(inst.offscreen());
    }
}
