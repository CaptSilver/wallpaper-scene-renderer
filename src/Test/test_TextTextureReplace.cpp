#include <doctest.h>

#include <string>
#include <vector>

#include "Vulkan/Parameters.hpp"
#include "Vulkan/TextureCacheDetail.hpp"
#include "VulkanRender/TextureRetarget.hpp"

using namespace wallpaper;
using namespace wallpaper::vulkan;

namespace
{
ImageSlotsRef refWithWidth(uint32_t w) {
    ImageSlotsRef   r;
    ImageParameters p;
    p.extent = { w, 8, 1 };
    r.slots.push_back(p);
    return r;
}
} // namespace

TEST_SUITE("TextTextureReplace") {
    // A re-upload copies the source's extent into the cached image, so a
    // source of another size would write outside it.
    TEST_CASE("a re-upload with the cached extent is accepted") {
        CHECK(detail::uploadExtentMatches(128, 64, 128, 64));
    }

    TEST_CASE("a re-upload of a wider source is refused") {
        CHECK_FALSE(detail::uploadExtentMatches(128, 64, 129, 64));
    }

    TEST_CASE("a re-upload of a taller source is refused") {
        CHECK_FALSE(detail::uploadExtentMatches(128, 64, 128, 65));
    }

    TEST_CASE("a re-upload of a smaller source is refused too") {
        CHECK_FALSE(detail::uploadExtentMatches(128, 64, 64, 64));
    }

    TEST_CASE("retargeting rebinds every binding of the key and no other") {
        std::vector<std::string>   names { "_text_1", "other", "_text_1" };
        std::vector<ImageSlotsRef> bound { refWithWidth(10), refWithWidth(20), refWithWidth(10) };
        const auto n = RetargetTextureBindings(names, bound, "_text_1", refWithWidth(99));
        CHECK(n == 2);
        CHECK(bound[0].slots[0].extent.width == 99);
        CHECK(bound[1].slots[0].extent.width == 20);
        CHECK(bound[2].slots[0].extent.width == 99);
    }

    TEST_CASE("retargeting a key the pass does not name touches nothing") {
        std::vector<std::string>   names { "a", "b" };
        std::vector<ImageSlotsRef> bound { refWithWidth(1), refWithWidth(2) };
        CHECK(RetargetTextureBindings(names, bound, "_text_7", refWithWidth(99)) == 0);
        CHECK(bound[0].slots[0].extent.width == 1);
        CHECK(bound[1].slots[0].extent.width == 2);
    }

    TEST_CASE("retargeting tolerates bindings shorter than the names") {
        std::vector<std::string>   names { "_text_1", "_text_1", "_text_1" };
        std::vector<ImageSlotsRef> bound { refWithWidth(1) };
        CHECK(RetargetTextureBindings(names, bound, "_text_1", refWithWidth(5)) == 1);
        CHECK(bound[0].slots[0].extent.width == 5);
    }
}
