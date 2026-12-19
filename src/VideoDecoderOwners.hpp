#pragma once

#include <cstdint>
#include <optional>
#include <type_traits>
#include <vector>

namespace wallpaper
{
// Node ids of the layers that sample one video texture. Plain ids rather than
// SceneNode pointers: other threads look decoders up by id while the render
// thread may be freeing the scene those nodes live in.
struct VideoDecoderOwners {
    std::optional<int32_t> ownerId;
    std::vector<int32_t>   ownerIds;

    bool owns(int32_t nodeId) const {
        if (ownerId && *ownerId == nodeId) return true;
        for (int32_t id : ownerIds)
            if (id == nodeId) return true;
        return false;
    }
};

// First entry (anything with an `owners` member) that a node id belongs to.
template<typename Entries>
auto* findDecoderEntryByOwnerId(Entries& entries, int32_t nodeId) {
    for (auto& e : entries)
        if (e.owners.owns(nodeId)) return &e;
    using Entry = std::remove_reference_t<decltype(*entries.begin())>;
    return static_cast<Entry*>(nullptr);
}
} // namespace wallpaper
