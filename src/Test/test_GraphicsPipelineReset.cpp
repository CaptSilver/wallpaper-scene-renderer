#include <doctest.h>

#include "Vulkan/Device.hpp"
#include "Vulkan/GraphicsPipeline.hpp"
#include "VulkanRender/BuiltinPassShaders.hpp"
#include "VulkanRender/PassPrepareSummary.hpp"
#include "RenderGraph/RenderGraph.hpp"
#include "SceneParseFixtures.hpp"
#include "Utils/Logging.h"
#include "test_scratch.hpp"

#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <unistd.h>

using wallpaper::ShaderType;
using wallpaper::vulkan::CompileBuiltinPassShaders;
using wallpaper::vulkan::DescriptorSetInfo;
using wallpaper::vulkan::Device;
using wallpaper::vulkan::GraphicsPipeline;
using wallpaper::vulkan::kFinPassFragHdrCode;
using wallpaper::vulkan::kFinPassFragSdrCode;
using wallpaper::vulkan::kFinPassVertCode;
using wallpaper::vulkan::kSkyboxFragCode;
using wallpaper::vulkan::kSkyboxVertCode;
using wallpaper::vulkan::LogPassPrepareSummary;
using wallpaper::vulkan::PipelineParameters;
using wallpaper::vulkan::ResetPipelineParameters;
using wallpaper::vulkan::ShaderSpv;
using wallpaper::vulkan::Uni_ShaderSpv;
using wallpaper::vulkan::VulkanPass;

namespace
{

struct CapturedLogEntry {
    int         level;
    std::string message;
};

struct LevelLogCapture {
    LevelLogCapture() {
        entries().clear();
        wallpaper_log_test::setSink(&append);
    }
    ~LevelLogCapture() { wallpaper_log_test::setSink(nullptr); }

    LevelLogCapture(const LevelLogCapture&)            = delete;
    LevelLogCapture& operator=(const LevelLogCapture&) = delete;

    static std::vector<CapturedLogEntry>& entries() {
        static std::vector<CapturedLogEntry> v;
        return v;
    }
    static void append(int level, const char* msg) { entries().push_back({ level, msg }); }

    static bool sawLevelContaining(int level, std::string_view needle) {
        for (const auto& e : entries()) {
            if (e.level == level && e.message.find(needle) != std::string::npos) return true;
        }
        return false;
    }
};

struct EnvOverride {
    const char* name;
    std::string old_val;
    bool        had_old { false };

    EnvOverride(const char* var, const char* value): name(var) {
        if (const char* cur = std::getenv(var); cur != nullptr) {
            had_old = true;
            old_val = cur;
        }
        if (value != nullptr)
            ::setenv(var, value, 1);
        else
            ::unsetenv(var);
    }
    ~EnvOverride() {
        if (had_old)
            ::setenv(name, old_val.c_str(), 1);
        else
            ::unsetenv(name);
    }
};

struct FakePipelineDeviceState {
    int      create_descriptor_layout_calls { 0 };
    int      create_pipeline_layout_calls { 0 };
    int      create_shader_module_calls { 0 };
    int      create_graphics_pipeline_calls { 0 };
    uint32_t last_stage_count { 0 };
};

FakePipelineDeviceState g_fake_state;

VkResult VKAPI_PTR fakeCreateDescriptorSetLayout(VkDevice, const VkDescriptorSetLayoutCreateInfo*,
                                                 const VkAllocationCallbacks*,
                                                 VkDescriptorSetLayout* out) {
    g_fake_state.create_descriptor_layout_calls++;
    *out = reinterpret_cast<VkDescriptorSetLayout>(0x1001);
    return VK_SUCCESS;
}
void VKAPI_PTR fakeDestroyDescriptorSetLayout(VkDevice, VkDescriptorSetLayout,
                                              const VkAllocationCallbacks*) {}

VkResult VKAPI_PTR fakeCreatePipelineLayout(VkDevice, const VkPipelineLayoutCreateInfo*,
                                            const VkAllocationCallbacks*, VkPipelineLayout* out) {
    g_fake_state.create_pipeline_layout_calls++;
    *out = reinterpret_cast<VkPipelineLayout>(0x2002);
    return VK_SUCCESS;
}
void VKAPI_PTR fakeDestroyPipelineLayout(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) {
}

VkResult VKAPI_PTR fakeCreateShaderModule(VkDevice, const VkShaderModuleCreateInfo*,
                                          const VkAllocationCallbacks*, VkShaderModule* out) {
    g_fake_state.create_shader_module_calls++;
    *out = reinterpret_cast<VkShaderModule>(0x3003);
    return VK_SUCCESS;
}
void VKAPI_PTR fakeDestroyShaderModule(VkDevice, VkShaderModule, const VkAllocationCallbacks*) {}

VkResult VKAPI_PTR fakeCreateGraphicsPipelines(VkDevice, VkPipelineCache, uint32_t createInfoCount,
                                               const VkGraphicsPipelineCreateInfo* pCreateInfos,
                                               const VkAllocationCallbacks*,
                                               VkPipeline* pPipelines) {
    g_fake_state.create_graphics_pipeline_calls++;
    if (createInfoCount > 0 && pCreateInfos != nullptr) {
        g_fake_state.last_stage_count = pCreateInfos[0].stageCount;
    }
    *pPipelines = reinterpret_cast<VkPipeline>(0x4004);
    return VK_SUCCESS;
}
void VKAPI_PTR fakeDestroyPipeline(VkDevice, VkPipeline, const VkAllocationCallbacks*) {}
void VKAPI_PTR fakeDestroyRenderPass(VkDevice, VkRenderPass, const VkAllocationCallbacks*) {}
void VKAPI_PTR fakeDestroyDevice(VkDevice, const VkAllocationCallbacks*) {}

vvk::DeviceDispatch makeFakePipelineDispatch() {
    vvk::DeviceDispatch dld {};
    dld.vkCreateDescriptorSetLayout  = fakeCreateDescriptorSetLayout;
    dld.vkDestroyDescriptorSetLayout = fakeDestroyDescriptorSetLayout;
    dld.vkCreatePipelineLayout       = fakeCreatePipelineLayout;
    dld.vkDestroyPipelineLayout      = fakeDestroyPipelineLayout;
    dld.vkCreateShaderModule         = fakeCreateShaderModule;
    dld.vkDestroyShaderModule        = fakeDestroyShaderModule;
    dld.vkCreateGraphicsPipelines    = fakeCreateGraphicsPipelines;
    dld.vkDestroyPipeline            = fakeDestroyPipeline;
    dld.vkDestroyRenderPass          = fakeDestroyRenderPass;
    dld.vkDestroyDevice              = fakeDestroyDevice;
    return dld;
}

class StubVulkanPass : public VulkanPass {
public:
    struct Desc {
        bool ready { false };
    };
    explicit StubVulkanPass(const Desc& desc) { setPrepared(desc.ready); }
    explicit StubVulkanPass(bool ready) { setPrepared(ready); }
    void prepare(wallpaper::Scene&, const Device&,
                 wallpaper::vulkan::RenderingResources&) override {}
    void execute(const Device&, wallpaper::vulkan::RenderingResources&) override {}
    void destory(const Device&, wallpaper::vulkan::RenderingResources&) override {}
};

Uni_ShaderSpv makeDummyStage(ShaderType stage) {
    auto spv   = std::make_unique<ShaderSpv>();
    spv->stage = stage;
    spv->spirv = { 0x07230203u, 0x00010000u };
    return spv;
}

} // namespace

// FinPass keeps one PipelineParameters for the life of the process and calls
// GraphicsPipeline::create() on it again every scene switch; SkyboxPass shares
// the same shape even though it currently gets a fresh instance per scene.
// Nothing here can build a live VkDescriptorSetLayout without a real Vulkan
// device, so these cases drive PipelineParameters the same way create()'s
// append loop and a pass's destory() do, using default-constructed vvk
// handles (a null handle never reaches the driver, so this stays headless).
TEST_SUITE("GraphicsPipeline::ResetPipelineParameters") {
    TEST_CASE("clears descriptor_layouts and releases layout/handle") {
        PipelineParameters pipeline;
        for (int i = 0; i < 40; i++) pipeline.descriptor_layouts.emplace_back();
        REQUIRE(pipeline.descriptor_layouts.size() == 40);

        ResetPipelineParameters(pipeline);

        CHECK(pipeline.descriptor_layouts.empty());
        CHECK_FALSE(pipeline.layout);
        CHECK_FALSE(pipeline.handle);
    }

    TEST_CASE("40 prepare/destory-shaped cycles never let the layout count climb") {
        PipelineParameters pipeline;
        for (int scene_switch = 0; scene_switch < 40; scene_switch++) {
            // create() resets before appending this call's one descriptor-set
            // layout (FinPass and SkyboxPass each pass exactly one entry).
            ResetPipelineParameters(pipeline);
            pipeline.descriptor_layouts.emplace_back();
            REQUIRE(pipeline.descriptor_layouts.size() == 1);

            // destory() resets again so the next prepare() starts clean.
            ResetPipelineParameters(pipeline);
        }
        CHECK(pipeline.descriptor_layouts.empty());
    }
}

TEST_SUITE("GraphicsPipeline::create") {
    TEST_CASE("refuses to create a pipeline when no shader stages are added") {
        g_fake_state        = {};
        auto            dld = makeFakePipelineDispatch();
        vvk::Device     dev(reinterpret_cast<VkDevice>(0x1), dld);
        vvk::RenderPass pass(reinterpret_cast<VkRenderPass>(0x5005), *dev, dld);

        PipelineParameters params;
        params.descriptor_layouts.emplace_back();

        DescriptorSetInfo desc_info {};
        GraphicsPipeline  pipeline;
        pipeline.toDefault();
        pipeline.addDescriptorSetInfo(wallpaper::spanone { desc_info });

        LevelLogCapture logs;
        const bool      ok = pipeline.create(dev, VK_NULL_HANDLE, pass, params);

        CHECK_FALSE(ok);
        CHECK(g_fake_state.create_descriptor_layout_calls == 0);
        CHECK(g_fake_state.create_pipeline_layout_calls == 0);
        CHECK(g_fake_state.create_shader_module_calls == 0);
        CHECK(g_fake_state.create_graphics_pipeline_calls == 0);
        CHECK(params.descriptor_layouts.empty());
        CHECK_FALSE(params.handle);
        CHECK(static_cast<bool>(pass));
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "stage"));
    }

    TEST_CASE("creates a pipeline when vertex and fragment stages are added") {
        g_fake_state        = {};
        auto            dld = makeFakePipelineDispatch();
        vvk::Device     dev(reinterpret_cast<VkDevice>(0x1), dld);
        vvk::RenderPass pass(reinterpret_cast<VkRenderPass>(0x5005), *dev, dld);

        PipelineParameters params;
        GraphicsPipeline   pipeline;
        pipeline.toDefault();
        pipeline.addStage(makeDummyStage(ShaderType::VERTEX));
        pipeline.addStage(makeDummyStage(ShaderType::FRAGMENT));

        const bool ok = pipeline.create(dev, VK_NULL_HANDLE, pass, params);

        CHECK(ok);
        CHECK(g_fake_state.create_pipeline_layout_calls == 1);
        CHECK(g_fake_state.create_shader_module_calls == 2);
        CHECK(g_fake_state.create_graphics_pipeline_calls == 1);
        CHECK(g_fake_state.last_stage_count == 2u);
        CHECK(static_cast<bool>(params.handle));
        CHECK(static_cast<bool>(params.pass));
    }

    TEST_CASE("Device overload returns false with zero stages without touching the driver") {
        Device             dev;
        vvk::RenderPass    pass;
        PipelineParameters params;
        GraphicsPipeline   pipeline;
        pipeline.toDefault();

        LevelLogCapture logs;
        CHECK_FALSE(pipeline.create(dev, pass, params));
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "stage"));
    }
}

TEST_SUITE("BuiltinPassShaders") {
    TEST_CASE("FinPass SDR shader pair compiles to vertex and fragment SPIR-V") {
        wek::test::ensureGlslangInit();
        std::vector<Uni_ShaderSpv> spvs;
        REQUIRE(CompileBuiltinPassShaders("FinPass", kFinPassVertCode, kFinPassFragSdrCode, spvs));
        REQUIRE(spvs.size() == 2u);
        CHECK(spvs[0]->stage == ShaderType::VERTEX);
        CHECK_FALSE(spvs[0]->spirv.empty());
        CHECK(spvs[1]->stage == ShaderType::FRAGMENT);
        CHECK_FALSE(spvs[1]->spirv.empty());
    }

    TEST_CASE("FinPass HDR shader pair compiles to vertex and fragment SPIR-V") {
        wek::test::ensureGlslangInit();
        std::vector<Uni_ShaderSpv> spvs;
        REQUIRE(CompileBuiltinPassShaders("FinPass", kFinPassVertCode, kFinPassFragHdrCode, spvs));
        REQUIRE(spvs.size() == 2u);
        CHECK(spvs[0]->stage == ShaderType::VERTEX);
        CHECK_FALSE(spvs[0]->spirv.empty());
        CHECK(spvs[1]->stage == ShaderType::FRAGMENT);
        CHECK_FALSE(spvs[1]->spirv.empty());
    }

    TEST_CASE("SkyboxPass shader pair compiles to vertex and fragment SPIR-V") {
        wek::test::ensureGlslangInit();
        std::vector<Uni_ShaderSpv> spvs;
        REQUIRE(CompileBuiltinPassShaders("SkyboxPass", kSkyboxVertCode, kSkyboxFragCode, spvs));
        REQUIRE(spvs.size() == 2u);
        CHECK(spvs[0]->stage == ShaderType::VERTEX);
        CHECK_FALSE(spvs[0]->spirv.empty());
        CHECK(spvs[1]->stage == ShaderType::FRAGMENT);
        CHECK_FALSE(spvs[1]->spirv.empty());
    }

    TEST_CASE("returns false, clears output, and logs pass name when compilation fails") {
        wek::test::ensureGlslangInit();
        const std::string scratch = wallpaper::test::ScratchDir("builtin_shader_fail", ::getpid());
        EnvOverride       rt_dir("XDG_RUNTIME_DIR", scratch.c_str());
        EnvOverride       tmp_dir("TMPDIR", scratch.c_str());

        std::vector<Uni_ShaderSpv> spvs;
        spvs.push_back(makeDummyStage(ShaderType::VERTEX));

        LevelLogCapture logs;
        const bool      ok = CompileBuiltinPassShaders(
            "FinPass", kFinPassVertCode, "#version 320 es\nvoid main() { bad_symbol(); }\n", spvs);

        CHECK_FALSE(ok);
        CHECK(spvs.empty());
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "FinPass"));

        LevelLogCapture sky_logs;
        const bool      sky_ok =
            CompileBuiltinPassShaders("SkyboxPass",
                                      kSkyboxVertCode,
                                      "#version 320 es\nvoid main() { bad_symbol(); }\n",
                                      spvs);
        CHECK_FALSE(sky_ok);
        CHECK(spvs.empty());
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "SkyboxPass"));
    }
}

TEST_SUITE("PassPrepareSummary") {
    TEST_CASE("reports unprepared PrePass by name and counts it as failed") {
        wallpaper::rg::RenderGraph rg;
        rg.addPass<StubVulkanPass>(
            "layer0", wallpaper::rg::PassNode::Type::CustomShader, [](auto&, auto& desc) {
                desc.ready = true;
            });
        auto nodes = rg.topologicalOrder();

        StubVulkanPass prepass(false);
        StubVulkanPass finpass(true);

        LevelLogCapture logs;
        const auto      counts = LogPassPrepareSummary(rg, nodes, &prepass, &finpass);

        CHECK(counts.prepared == 2);
        CHECK(counts.failed == 1);
        CHECK(counts.total == 3u);
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "PrePass"));
        CHECK_FALSE(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "FinPass"));
    }

    TEST_CASE("reports unprepared FinPass by name and counts it as failed") {
        wallpaper::rg::RenderGraph rg;
        rg.addPass<StubVulkanPass>(
            "layer0", wallpaper::rg::PassNode::Type::CustomShader, [](auto&, auto& desc) {
                desc.ready = true;
            });
        auto nodes = rg.topologicalOrder();

        StubVulkanPass prepass(true);
        StubVulkanPass finpass(false);

        LevelLogCapture logs;
        const auto      counts = LogPassPrepareSummary(rg, nodes, &prepass, &finpass);

        CHECK(counts.prepared == 2);
        CHECK(counts.failed == 1);
        CHECK(counts.total == 3u);
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "FinPass"));
        CHECK_FALSE(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "PrePass"));
    }

    TEST_CASE("counts PrePass, graph passes, and FinPass together in summary") {
        wallpaper::rg::RenderGraph rg;
        rg.addPass<StubVulkanPass>(
            "skybox", wallpaper::rg::PassNode::Type::CustomShader, [](auto&, auto& desc) {
                desc.ready = false;
            });
        rg.addPass<StubVulkanPass>(
            "layer1", wallpaper::rg::PassNode::Type::CustomShader, [](auto&, auto& desc) {
                desc.ready = true;
            });
        auto nodes = rg.topologicalOrder();

        StubVulkanPass prepass(false);
        StubVulkanPass finpass(false);

        const bool prev_info = wallpaper::LogInfoEnabled();
        wallpaper::SetLogInfoEnabled(true);
        LevelLogCapture logs;
        const auto      counts = LogPassPrepareSummary(rg, nodes, &prepass, &finpass);
        wallpaper::SetLogInfoEnabled(prev_info);

        CHECK(counts.prepared == 1);
        CHECK(counts.failed == 3);
        CHECK(counts.total == 4u);
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "PrePass"));
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "skybox"));
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "FinPass"));
        CHECK(LevelLogCapture::sawLevelContaining(LOGLEVEL_INFO,
                                                  "1 passes prepared, 3 FAILED, 4 total"));
    }

    TEST_CASE("skips null PrePass and FinPass without crashing") {
        wallpaper::rg::RenderGraph rg;
        rg.addPass<StubVulkanPass>(
            "layer0", wallpaper::rg::PassNode::Type::CustomShader, [](auto&, auto& desc) {
                desc.ready = true;
            });
        auto nodes = rg.topologicalOrder();

        LevelLogCapture logs;
        const auto      counts = LogPassPrepareSummary(rg, nodes, nullptr, nullptr);

        CHECK(counts.prepared == 1);
        CHECK(counts.failed == 0);
        CHECK(counts.total == 1u);
        CHECK_FALSE(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "PrePass"));
        CHECK_FALSE(LevelLogCapture::sawLevelContaining(LOGLEVEL_ERROR, "FinPass"));
    }
}
