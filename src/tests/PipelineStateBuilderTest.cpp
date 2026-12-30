#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <stdexcept>
#include <vector>

#include "PipelineStateBuilder.h"

using namespace Muyo;

// #348, #349, #353, #358, #363, #364. These exercise the device-side builder contracts that are
// enforced before any Vulkan call, so they need no device: a wrong module count, a missing stage or
// layout and an ungroupable ray-tracing stage all fail at the builder rather than reaching the driver
// or indexing past a vector. The unused builders #353 removed no longer have cases here.

TEST_CASE("PipelineStateBuilder: setShaderModules requires exactly two modules", "[PipelineStateBuilder]")
{
    const std::vector<VkShaderModule> zeroModules;
    const std::vector<VkShaderModule> oneModule{VkShaderModule{}};
    const std::vector<VkShaderModule> twoModules{VkShaderModule{}, VkShaderModule{}};
    const std::vector<VkShaderModule> threeModules{VkShaderModule{}, VkShaderModule{}, VkShaderModule{}};

    PipelineStateBuilder builder;
    CHECK_THROWS_AS(builder.setShaderModules(zeroModules, nullptr), std::invalid_argument);
    CHECK_THROWS_AS(builder.setShaderModules(oneModule, nullptr), std::invalid_argument);
    CHECK_THROWS_AS(builder.setShaderModules(threeModules, nullptr), std::invalid_argument);
    CHECK_THROWS_WITH(builder.setShaderModules(zeroModules, nullptr),
                      Catch::Matchers::ContainsSubstring("setShaderModules") &&
                          Catch::Matchers::ContainsSubstring("2") && Catch::Matchers::ContainsSubstring("got 0"));
    CHECK_NOTHROW(builder.setShaderModules(twoModules, nullptr));
}

TEST_CASE("PipelineStateBuilder: Build rejects a pipeline with neither a layout nor the heap flag",
          "[PipelineStateBuilder]")
{
    PipelineStateBuilder builder;
    builder.SetShaderModule(VkShaderModule{}, VK_SHADER_STAGE_VERTEX_BIT)
        .SetShaderModule(VkShaderModule{}, VK_SHADER_STAGE_FRAGMENT_BIT);
    CHECK_THROWS_AS(builder.Build(VK_NULL_HANDLE), std::runtime_error);
    CHECK_THROWS_WITH(builder.Build(VK_NULL_HANDLE),
                      Catch::Matchers::ContainsSubstring("PipelineStateBuilder::Build") &&
                          Catch::Matchers::ContainsSubstring("pipeline layout") &&
                          Catch::Matchers::ContainsSubstring("setDescriptorHeap"));
}

TEST_CASE("PipelineStateBuilder: Build rejects a builder with no shader stage", "[PipelineStateBuilder]")
{
    PipelineStateBuilder builder;
    CHECK_THROWS_AS(builder.Build(VK_NULL_HANDLE), std::runtime_error);
    CHECK_THROWS_WITH(builder.Build(VK_NULL_HANDLE),
                      Catch::Matchers::ContainsSubstring("PipelineStateBuilder::Build") &&
                          Catch::Matchers::ContainsSubstring("no shader stage") &&
                          Catch::Matchers::ContainsSubstring("SetShaderModule") &&
                          Catch::Matchers::ContainsSubstring("setShaderModules"));

    // The stage check runs before the layout check, so a builder whose layout requirement is already
    // satisfied still rejects the missing stage instead of reaching Vulkan with stageCount = 0.
    PipelineStateBuilder heapBuilder;
    heapBuilder.setDescriptorHeap();
    CHECK_THROWS_WITH(heapBuilder.Build(VK_NULL_HANDLE), Catch::Matchers::ContainsSubstring("no shader stage"));
}

TEST_CASE("RayTracingPipelineBuilder: accepted stages build the group for their kind", "[PipelineStateBuilder]")
{
    struct AcceptedStage
    {
        VkShaderStageFlagBits stage;
        VkRayTracingShaderGroupTypeKHR groupType;
        const char* name;
    };
    const std::array<AcceptedStage, 4> cases{{
        {VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, "raygen"},
        {VK_SHADER_STAGE_MISS_BIT_KHR, VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, "miss"},
        {VK_SHADER_STAGE_CALLABLE_BIT_KHR, VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, "callable"},
        {VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR, "closest-hit"},
    }};
    for (const AcceptedStage& accepted : cases)
    {
        INFO("stage " << accepted.name);
        RayTracingPipelineBuilder builder;
        CHECK_NOTHROW(builder.AddShaderModule(VkShaderModule{}, accepted.stage));
        const std::vector<VkPipelineShaderStageCreateInfo> stages = builder.GetShaderStageInfos();
        const std::vector<VkRayTracingShaderGroupCreateInfoKHR> groups = builder.GetShaderGroupInfos();
        REQUIRE(stages.size() == 1);
        REQUIRE(groups.size() == 1);
        CHECK(stages[0].stage == accepted.stage);
        CHECK(groups[0].type == accepted.groupType);
        if (accepted.groupType == VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR)
        {
            CHECK(groups[0].generalShader == 0);
            CHECK(groups[0].closestHitShader == VK_SHADER_UNUSED_KHR);
        }
        else
        {
            CHECK(groups[0].generalShader == VK_SHADER_UNUSED_KHR);
            CHECK(groups[0].closestHitShader == 0);
        }
        CHECK(groups[0].anyHitShader == VK_SHADER_UNUSED_KHR);
        CHECK(groups[0].intersectionShader == VK_SHADER_UNUSED_KHR);

        const VkRayTracingPipelineCreateInfoKHR info = builder.Build();
        CHECK(info.stageCount == 1);
        CHECK(info.groupCount == 1);
        CHECK(info.pStages != nullptr);
        CHECK(info.pGroups != nullptr);
    }
}

TEST_CASE("RayTracingPipelineBuilder: mixed accepted stages keep their stage-list indices", "[PipelineStateBuilder]")
{
    RayTracingPipelineBuilder builder;
    builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_RAYGEN_BIT_KHR)
        .AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_MISS_BIT_KHR)
        .AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_CALLABLE_BIT_KHR)
        .AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR);

    const std::vector<VkPipelineShaderStageCreateInfo> stages = builder.GetShaderStageInfos();
    const std::vector<VkRayTracingShaderGroupCreateInfoKHR> groups = builder.GetShaderGroupInfos();
    REQUIRE(stages.size() == 4);
    REQUIRE(groups.size() == 4);
    CHECK(groups[0].type == VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR);
    CHECK(groups[0].generalShader == 0);
    CHECK(groups[1].type == VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR);
    CHECK(groups[1].generalShader == 1);
    CHECK(groups[2].type == VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR);
    CHECK(groups[2].generalShader == 2);
    CHECK(groups[3].type == VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR);
    CHECK(groups[3].closestHitShader == 3);
    CHECK(groups[3].anyHitShader == VK_SHADER_UNUSED_KHR);
    CHECK(groups[3].intersectionShader == VK_SHADER_UNUSED_KHR);

    const VkRayTracingPipelineCreateInfoKHR info = builder.Build();
    CHECK(info.stageCount == 4);
    CHECK(info.groupCount == 4);
}

TEST_CASE("RayTracingPipelineBuilder: stages it cannot group are rejected by name", "[PipelineStateBuilder]")
{
    struct RejectedStage
    {
        VkShaderStageFlagBits stage;
        const char* expectedName;
    };
    const std::array<RejectedStage, 12> cases{{
        {VK_SHADER_STAGE_ANY_HIT_BIT_KHR, "any-hit"},
        {VK_SHADER_STAGE_INTERSECTION_BIT_KHR, "intersection"},
        {VK_SHADER_STAGE_VERTEX_BIT, "vertex"},
        {VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, "tessellation-control"},
        {VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, "tessellation-evaluation"},
        {VK_SHADER_STAGE_GEOMETRY_BIT, "geometry"},
        {VK_SHADER_STAGE_FRAGMENT_BIT, "fragment"},
        {VK_SHADER_STAGE_COMPUTE_BIT, "compute"},
        {VK_SHADER_STAGE_TASK_BIT_EXT, "task"},
        {VK_SHADER_STAGE_MESH_BIT_EXT, "mesh"},
        {VK_SHADER_STAGE_SUBPASS_SHADING_BIT_HUAWEI, "subpass-shading"},
        {VK_SHADER_STAGE_CLUSTER_CULLING_BIT_HUAWEI, "cluster-culling"},
    }};
    for (const RejectedStage& rejected : cases)
    {
        INFO("stage " << rejected.expectedName);
        RayTracingPipelineBuilder builder;
        CHECK_THROWS_AS(builder.AddShaderModule(VkShaderModule{}, rejected.stage), std::runtime_error);
        CHECK_THROWS_WITH(builder.AddShaderModule(VkShaderModule{}, rejected.stage),
                          Catch::Matchers::ContainsSubstring("not supported") &&
                              Catch::Matchers::ContainsSubstring(rejected.expectedName));
        CHECK(builder.GetShaderStageInfos().empty());
        CHECK(builder.GetShaderGroupInfos().empty());
    }

    // A rejected stage does not disturb the stages and groups already added.
    RayTracingPipelineBuilder partial;
    partial.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_RAYGEN_BIT_KHR);
    CHECK_THROWS_AS(partial.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_ANY_HIT_BIT_KHR), std::runtime_error);
    CHECK(partial.GetShaderStageInfos().size() == 1);
    CHECK(partial.GetShaderGroupInfos().size() == 1);
}

TEST_CASE("PipelineStateBuilder: the blend and raster builders set logic op, blend constants and bias clamp",
          "[PipelineStateBuilder]")
{
    // M13a (#405): the builders expose the complete blend/depth-bias state the graph's PSODesc converts,
    // so a caller using PipelineStateBuilder directly has the same fields.
    RasterizationStateCIBuilder raster;
    const VkPipelineRasterizationStateCreateInfo rasterInfo = raster.SetDepthBiasEnable(true)
                                                                  .SetDepthBiasConstantFactor(-0.5F)
                                                                  .SetDepthBiasClamp(0.25F)
                                                                  .SetDepthBiasSlopeFactor(1.5F)
                                                                  .Build();
    CHECK(rasterInfo.depthBiasEnable == VK_TRUE);
    CHECK(rasterInfo.depthBiasConstantFactor == -0.5F);
    CHECK(rasterInfo.depthBiasClamp == 0.25F);
    CHECK(rasterInfo.depthBiasSlopeFactor == 1.5F);

    BlendStateCIBuilder blend;
    const std::array<float, 4> constants{0.125F, 0.25F, 0.375F, 0.5F};
    const VkPipelineColorBlendStateCreateInfo blendInfo = blend.setAttachments(1)
                                                              .AddAttachment(VkPipelineColorBlendAttachmentState{})
                                                              .SetLogicOpEnable(true)
                                                              .SetLogicOp(VK_LOGIC_OP_XOR)
                                                              .SetBlendConstants(constants)
                                                              .Build();
    CHECK(blendInfo.logicOpEnable == VK_TRUE);
    CHECK(blendInfo.logicOp == VK_LOGIC_OP_XOR);
    CHECK(blendInfo.attachmentCount == 2);
    CHECK(blendInfo.pAttachments != nullptr);
    CHECK(blendInfo.blendConstants[0] == 0.125F);
    CHECK(blendInfo.blendConstants[1] == 0.25F);
    CHECK(blendInfo.blendConstants[2] == 0.375F);
    CHECK(blendInfo.blendConstants[3] == 0.5F);

    // The defaults are unchanged: logic op off with COPY, constants zero.
    const VkPipelineColorBlendStateCreateInfo defaultBlend = BlendStateCIBuilder{}.Build();
    CHECK(defaultBlend.logicOpEnable == VK_FALSE);
    CHECK(defaultBlend.logicOp == VK_LOGIC_OP_COPY);
    CHECK(defaultBlend.blendConstants[0] == 0.0F);
    CHECK(RasterizationStateCIBuilder{}.Build().depthBiasClamp == 0.0F);

    // M13c (#405): the depth-stencil builder carries the depth-bounds state the graph PSODesc converts.
    const VkPipelineDepthStencilStateCreateInfo defaultDepthStencil = DepthStencilCIBuilder{}.Build();
    CHECK(defaultDepthStencil.depthBoundsTestEnable == VK_FALSE);
    const VkPipelineDepthStencilStateCreateInfo depthBounds =
        DepthStencilCIBuilder{}.setDepthBounds(true, 0.25F, 0.75F).Build();
    CHECK(depthBounds.depthBoundsTestEnable == VK_TRUE);
    CHECK(depthBounds.minDepthBounds == 0.25F);
    CHECK(depthBounds.maxDepthBounds == 0.75F);
}
