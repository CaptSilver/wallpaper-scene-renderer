#include <doctest.h>

#include <string_view>

#include "vvk/vulkan_wrapper.hpp"

TEST_SUITE("vvk::ToString") {
    TEST_CASE("VkFormat names the enumerator") {
        CHECK(std::string_view(vvk::ToString(VK_FORMAT_B8G8R8A8_UNORM)) ==
              "VK_FORMAT_B8G8R8A8_UNORM");
        CHECK(std::string_view(vvk::ToString(VK_FORMAT_R8G8B8A8_SRGB)) ==
              "VK_FORMAT_R8G8B8A8_SRGB");
        CHECK(std::string_view(vvk::ToString(VK_FORMAT_UNDEFINED)) == "VK_FORMAT_UNDEFINED");
    }

    TEST_CASE("VkFormat falls back for an unlisted value") {
        CHECK(std::string_view(vvk::ToString(static_cast<VkFormat>(0x7ffffff0))) ==
              "VK_FORMAT_UNKNOWN");
    }

    TEST_CASE("VkColorSpaceKHR names the enumerator") {
        CHECK(std::string_view(vvk::ToString(VK_COLOR_SPACE_HDR10_ST2084_EXT)) ==
              "VK_COLOR_SPACE_HDR10_ST2084_EXT");
        CHECK(std::string_view(vvk::ToString(VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)) ==
              "VK_COLOR_SPACE_SRGB_NONLINEAR_KHR");
    }

    TEST_CASE("VkColorSpaceKHR falls back for an unlisted value") {
        CHECK(std::string_view(vvk::ToString(static_cast<VkColorSpaceKHR>(0x7ffffff0))) ==
              "VK_COLOR_SPACE_UNKNOWN");
    }

    TEST_CASE("VkResult names the enumerator") {
        CHECK(std::string_view(vvk::ToString(VK_SUCCESS)) == "VK_SUCCESS");
    }
}
