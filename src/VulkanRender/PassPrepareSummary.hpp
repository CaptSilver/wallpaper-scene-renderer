#pragma once

#include "RenderGraph/RenderGraph.hpp"
#include "VulkanPass.hpp"
#include "Utils/Logging.h"

#include <span>

namespace wallpaper
{
namespace vulkan
{

struct PassPrepareCounts {
    int    prepared { 0 };
    int    failed { 0 };
    size_t total { 0 };
};

// Logs each unprepared pass by name (including PrePass and FinPass, which live
// outside the render-graph node list) and emits the compileRenderGraph summary.
inline PassPrepareCounts LogPassPrepareSummary(const rg::RenderGraph&      rg,
                                               std::span<const rg::NodeID> nodes,
                                               const VulkanPass*           prepass,
                                               const VulkanPass*           finpass) {
    PassPrepareCounts counts {};

    auto checkNamed = [&](const char* name, const VulkanPass* pass) {
        if (pass == nullptr) return;
        counts.total++;
        if (! pass->prepared()) {
            LOG_ERROR("pass '%s' FAILED to prepare", name);
            counts.failed++;
        } else {
            counts.prepared++;
        }
    };

    checkNamed("PrePass", prepass);

    for (size_t i = 0; i < nodes.size(); i++) {
        auto* vpass = static_cast<VulkanPass*>(rg.getPass(nodes[i]));
        auto* pnode = rg.getPassNode(nodes[i]);
        counts.total++;
        if (! vpass->prepared()) {
            LOG_ERROR("pass[%zu] '%.*s' FAILED to prepare",
                      i,
                      static_cast<int>(pnode->name().size()),
                      pnode->name().data());
            counts.failed++;
        } else {
            counts.prepared++;
        }
    }

    checkNamed("FinPass", finpass);

    LOG_INFO("compileRenderGraph: %d passes prepared, %d FAILED, %zu total",
             counts.prepared,
             counts.failed,
             counts.total);
    return counts;
}

} // namespace vulkan
} // namespace wallpaper
