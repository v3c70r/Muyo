#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <stdexcept>
#include <vector>

#include "PipelineStateBuilder.h"

using namespace Muyo;

// #348, #349, #358. These exercise the device-side builder contracts that are enforced before any
// Vulkan call, so they need no device: a wrong module count, a missing layout and a rejected
// ray-tracing stage all fail at the builder rather than reaching the driver or indexing past a vector.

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
    CHECK_THROWS_AS(builder.Build(VK_NULL_HANDLE), std::runtime_error);
    CHECK_THROWS_WITH(builder.Build(VK_NULL_HANDLE),
                      Catch::Matchers::ContainsSubstring("PipelineStateBuilder::Build") &&
                          Catch::Matchers::ContainsSubstring("pipeline layout") &&
                          Catch::Matchers::ContainsSubstring("setDescriptorHeap"));
}

TEST_CASE("ComputePipelineBuilder: AddShaderModule rejects a non-compute stage", "[PipelineStateBuilder]")
{
    ComputePipelineBuilder builder;
    CHECK_THROWS_AS(builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_VERTEX_BIT), std::invalid_argument);
    CHECK_THROWS_WITH(builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_VERTEX_BIT),
                      Catch::Matchers::ContainsSubstring("VK_SHADER_STAGE_COMPUTE_BIT"));
    CHECK_NOTHROW(builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_COMPUTE_BIT));
}

TEST_CASE("RayTracingPipelineBuilder: supported stages build their groups", "[PipelineStateBuilder]")
{
    RayTracingPipelineBuilder builder;
    builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_RAYGEN_BIT_KHR)
        .AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_MISS_BIT_KHR)
        .AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR);

    const std::vector<VkPipelineShaderStageCreateInfo> stages = builder.GetShaderStageInfos();
    const std::vector<VkRayTracingShaderGroupCreateInfoKHR> groups = builder.GetShaderGroupInfos();
    REQUIRE(stages.size() == 3);
    REQUIRE(groups.size() == 3);
    CHECK(groups[0].type == VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR);
    CHECK(groups[0].generalShader == 0);
    CHECK(groups[0].closestHitShader == VK_SHADER_UNUSED_KHR);
    CHECK(groups[1].type == VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR);
    CHECK(groups[1].generalShader == 1);
    CHECK(groups[2].type == VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR);
    CHECK(groups[2].closestHitShader == 2);
    CHECK(groups[2].anyHitShader == VK_SHADER_UNUSED_KHR);
    CHECK(groups[2].intersectionShader == VK_SHADER_UNUSED_KHR);

    const VkRayTracingPipelineCreateInfoKHR info = builder.Build();
    CHECK(info.stageCount == 3);
    CHECK(info.groupCount == 3);
    CHECK(info.pStages != nullptr);
    CHECK(info.pGroups != nullptr);
}

TEST_CASE("RayTracingPipelineBuilder: any-hit and intersection stages are rejected by name", "[PipelineStateBuilder]")
{
    RayTracingPipelineBuilder builder;
    CHECK_THROWS_AS(builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_ANY_HIT_BIT_KHR), std::runtime_error);
    CHECK_THROWS_WITH(builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_ANY_HIT_BIT_KHR),
                      Catch::Matchers::ContainsSubstring("any-hit"));
    CHECK_THROWS_AS(builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_INTERSECTION_BIT_KHR),
                    std::runtime_error);
    CHECK_THROWS_WITH(builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_INTERSECTION_BIT_KHR),
                      Catch::Matchers::ContainsSubstring("intersection"));

    // A rejected stage is not appended, so the group indices of later stages stay valid.
    CHECK(builder.GetShaderStageInfos().empty());
    CHECK(builder.GetShaderGroupInfos().empty());
}

TEST_CASE("RayTracingPipelineBuilder: group shader indices refer to the stage list", "[PipelineStateBuilder]")
{
    // A callable stage is listed without a group, so the closest-hit stage lands at index 1 while it is
    // the first grouped stage; its group must point at the stage-list index, not the group count.
    RayTracingPipelineBuilder builder;
    builder.AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_CALLABLE_BIT_KHR)
        .AddShaderModule(VkShaderModule{}, VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR);

    const std::vector<VkPipelineShaderStageCreateInfo> stages = builder.GetShaderStageInfos();
    const std::vector<VkRayTracingShaderGroupCreateInfoKHR> groups = builder.GetShaderGroupInfos();
    REQUIRE(stages.size() == 2);
    REQUIRE(groups.size() == 1);
    CHECK(groups[0].closestHitShader == 1);
}
