#pragma once
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "Vulkan/Parameters.hpp"

namespace wallpaper
{

// A pass copies its texture handles when it is prepared and pushes them every
// frame.  A bitmap texture that is replaced (a text layer's canvas grew) has
// no render-target slot to refresh those copies from, so they are swapped by
// name.  Returns how many bindings changed.
inline std::size_t RetargetTextureBindings(const std::vector<std::string>&     names,
                                           std::vector<vulkan::ImageSlotsRef>& bound,
                                           std::string_view                    key,
                                           const vulkan::ImageSlotsRef&        fresh) {
    std::size_t changed = 0;
    const auto  n       = std::min(names.size(), bound.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (names[i] != key) continue;
        bound[i] = fresh;
        ++changed;
    }
    return changed;
}

} // namespace wallpaper
