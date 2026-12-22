#include <doctest.h>

#include <vulkan/vulkan.h>

#include <vector>

#include "vvk/vulkan_wrapper.hpp"

// Instance::EnumeratePhysicalDevices runs entirely through the instance
// dispatch table, so local functions stand in for the driver.  A failed query
// must give an empty list, and a fill call that reports fewer devices than the
// count query must not leave null handles in the result.

namespace
{

VkResult g_count_result { VK_SUCCESS };
VkResult g_fill_result { VK_SUCCESS };
uint32_t g_count { 0 };
uint32_t g_filled_count { 0 };
int      g_fill_calls { 0 };

VkResult VKAPI_PTR fakeEnumerate(VkInstance, uint32_t* count, VkPhysicalDevice* out) {
    if (out == nullptr) {
        // A failing count query leaves *count untouched, like the loader does.
        if (g_count_result == VK_SUCCESS) *count = g_count;
        return g_count_result;
    }
    ++g_fill_calls;
    *count = g_filled_count;
    for (uint32_t i = 0; i < g_filled_count && i < g_count; ++i)
        out[i] = reinterpret_cast<VkPhysicalDevice>(static_cast<uintptr_t>(0x100 + i));
    return g_fill_result;
}
void VKAPI_PTR fakeDestroyInstance(VkInstance, const VkAllocationCallbacks*) {}

vvk::InstanceDispatch makeDispatch() {
    g_count_result = VK_SUCCESS;
    g_fill_result  = VK_SUCCESS;
    g_count        = 0;
    g_filled_count = 0;
    g_fill_calls   = 0;
    vvk::InstanceDispatch dld {};
    dld.vkEnumeratePhysicalDevices = fakeEnumerate;
    dld.vkDestroyInstance          = fakeDestroyInstance;
    return dld;
}

} // namespace

TEST_SUITE("vvk::Instance::EnumeratePhysicalDevices") {
    TEST_CASE("every device the driver reports is wrapped") {
        auto dld       = makeDispatch();
        g_count        = 2;
        g_filled_count = 2;
        vvk::Instance inst(reinterpret_cast<VkInstance>(0x1), dld);

        auto devices = inst.EnumeratePhysicalDevices();
        REQUIRE(devices.size() == 2);
        CHECK(*devices[0] == reinterpret_cast<VkPhysicalDevice>(0x100));
        CHECK(*devices[1] == reinterpret_cast<VkPhysicalDevice>(0x101));
    }
    TEST_CASE("a failed count query gives an empty list and no fill call") {
        auto dld       = makeDispatch();
        g_count_result = VK_ERROR_OUT_OF_HOST_MEMORY;
        vvk::Instance inst(reinterpret_cast<VkInstance>(0x1), dld);

        CHECK(inst.EnumeratePhysicalDevices().empty());
        CHECK(g_fill_calls == 0);
    }
    TEST_CASE("a fill call that shrinks the count drops the unfilled slots") {
        auto dld       = makeDispatch();
        g_count        = 3;
        g_filled_count = 2;
        vvk::Instance inst(reinterpret_cast<VkInstance>(0x1), dld);

        auto devices = inst.EnumeratePhysicalDevices();
        REQUIRE(devices.size() == 2);
        for (auto& d : devices) CHECK(*d != VK_NULL_HANDLE);
    }
    TEST_CASE("VK_INCOMPLETE from the fill call keeps the written devices") {
        auto dld       = makeDispatch();
        g_count        = 2;
        g_filled_count = 2;
        g_fill_result  = VK_INCOMPLETE;
        vvk::Instance inst(reinterpret_cast<VkInstance>(0x1), dld);

        auto devices = inst.EnumeratePhysicalDevices();
        REQUIRE(devices.size() == 2);
        for (auto& d : devices) CHECK(*d != VK_NULL_HANDLE);
    }
    TEST_CASE("a fill call that over-reports is clamped to the buffer size") {
        auto dld       = makeDispatch();
        g_count        = 2;
        g_filled_count = 3;
        g_fill_result  = VK_INCOMPLETE;
        vvk::Instance inst(reinterpret_cast<VkInstance>(0x1), dld);

        auto devices = inst.EnumeratePhysicalDevices();
        REQUIRE(devices.size() == 2);
        for (auto& d : devices) CHECK(*d != VK_NULL_HANDLE);
    }
    TEST_CASE("a failed fill call gives an empty list") {
        auto dld       = makeDispatch();
        g_count        = 2;
        g_filled_count = 2;
        g_fill_result  = VK_ERROR_INITIALIZATION_FAILED;
        vvk::Instance inst(reinterpret_cast<VkInstance>(0x1), dld);

        CHECK(inst.EnumeratePhysicalDevices().empty());
    }
}
