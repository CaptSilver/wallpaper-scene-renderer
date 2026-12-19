#include <doctest.h>

#include <string>
#include <vector>

#include "VideoDecoderOwners.hpp"

using wallpaper::findDecoderEntryByOwnerId;
using wallpaper::VideoDecoderOwners;

namespace
{
struct Entry {
    std::string        key;
    VideoDecoderOwners owners;
};
} // namespace

TEST_SUITE("VideoDecoderOwners") {
    TEST_CASE("an entry is found by its primary owner id") {
        std::vector<Entry> entries { { "a", { 5, {} } }, { "b", { 9, {} } } };
        auto*              hit = findDecoderEntryByOwnerId(entries, 9);
        REQUIRE(hit != nullptr);
        CHECK(hit->key == "b");
    }

    TEST_CASE("a shared video resolves from any of its sampler ids") {
        std::vector<Entry> entries { { "shared", { 5, { 11, 12, 13 } } } };
        for (int id : { 5, 11, 12, 13 }) {
            auto* hit = findDecoderEntryByOwnerId(entries, id);
            REQUIRE(hit != nullptr);
            CHECK(hit->key == "shared");
        }
    }

    TEST_CASE("an entry with no primary owner still matches its sampler list") {
        std::vector<Entry> entries { { "only-list", { std::nullopt, { 21 } } } };
        CHECK(findDecoderEntryByOwnerId(entries, 21) != nullptr);
    }

    TEST_CASE("an unknown id and an ownerless entry both miss") {
        std::vector<Entry> entries { { "none", {} }, { "x", { 3, { 4 } } } };
        CHECK(findDecoderEntryByOwnerId(entries, 99) == nullptr);
        CHECK(findDecoderEntryByOwnerId(entries, 0) == nullptr);
    }
}
