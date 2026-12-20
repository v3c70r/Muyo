// M4 (#398) and M5 (#399): a compute ray-query node in the render graph, without the ray-tracing pipeline.
//
// The node traces a one-triangle TLAS that a preceding AS-build node records. The TLAS is built from a
// test-owned acceleration structure and its address reaches the shader through root data
// (`GetAccelerationStructureAddress` -> push data -> `OpConvertUToAccelerationStructureKHR`), so this
// exercises M4's stage and tier work - the compute AS-read stage and the AS-build stage - and M5's
// root-data representation. The committed hit is compared with the fixture's CPU reference. The same
// graph runs with the RT pipeline absent and present; neither configuration may compile the ray-query
// node differently or require the RT pipeline.
//
// Negative cases run on a device where the RT pipeline is enabled but ray query is not, and on a
// ray-query-only device with a RAY_TRACING node reading the TLAS. Both must fail at AddNode naming the
// missing tier rather than reaching a validation error.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "AccelerationStructureFixture.h"
#include "Debug.h"
#include "DescriptorHeapService.h"
#include "LibraryTestDevice.h"
#include "RayQueryTestShaders.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/RenderGraphNodeResource.h"
#include "RenderGraph/RenderGraphResources.h"
#include "RenderGraph/ShaderSourceProvider.h"
#include "TestShaderSources.h"
#include "VkExtFuncsLoader.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

class RayQueryShaderSource final : public IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "rayQuery.comp") return WordsOf(Muyo::TestShaders::RayQueryWords);
        return std::nullopt;
    }
};

/// Declares the BuildTLAS -> RayQuery graph over `asFixture`'s TLAS and one output buffer.
void DeclareRayQueryGraph(RenderGraphBuilder& builder, AccelerationStructureFixture& asFixture)
{
    builder.ImportResource("RayQueryTLAS", asFixture.TlasResource());
    builder.AddResource("RayQueryOutput", BufferResourceDesc{.count = 4,
                                                             .stride = sizeof(uint32_t),
                                                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                             .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                             .lifetime = ResourceLifetime::Persistent});

    // The build node declares the acceleration-structure write; the graph places the build stage and
    // emits its build -> read barrier. It has no pipeline, so it also needs no heap descriptor.
    builder.AddNode(
        {.nodeName = "BuildTLAS",
         .queueType = QueueType::COMPUTE,
         .resourceUses = {{.handle = ResourceHandle("RayQueryTLAS"),
                           .io = ResourceIOType::WRITE,
                           .usage = ResourceUsage::ACCEL_STRUCTURE,
                           .kind = ResourceKind::ACCELERATION_STRUCTURE}},
         .execute = [&asFixture](RenderGraphNodeContext& context) { asFixture.RecordBuild(context.commandBuffer); }});

    // The ray-query pass reads the structure at the compute stage (rayQuery enabled, RT pipeline not
    // required). The graph passes the TLAS as a root-data device address; the committed-hit flag goes
    // through a heap storage buffer.
    builder.AddNode({.nodeName = "RayQuery",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle("RayQueryTLAS"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE},
                                      {.handle = ResourceHandle("RayQueryOutput"),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER}},
                     .shaderNames = {"rayQuery.comp"},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         const std::optional<uint32_t> outputIndex =
                             context.GetHeapIndex(ResourceHandle("RayQueryOutput"), ResourceUsage::STORAGE_BUFFER);
                         REQUIRE(outputIndex.has_value());
                         const VkDeviceAddress tlasAddress = context.GetAccelerationStructureAddress("RayQueryTLAS");
                         struct Push
                         {
                             uint32_t outputIndex;
                             uint32_t padding;
                             VkDeviceAddress tlasAddress;
                         };
                         static_assert(sizeof(Push) == 16);
                         const Push push{*outputIndex, 0, tlasAddress};
                         context.PushData(0, std::as_bytes(std::span{&push, 1}));
                         vkCmdDispatch(context.commandBuffer, 1, 1, 1);
                     }});
    builder.AddDependency("BuildTLAS", "RayQuery");
}

const CompiledRenderGraphNode* FindNode(RenderGraphBuilder& builder, const std::string& name)
{
    for (const CompiledRenderGraphNode& node : builder.GetCompiledGraph().GetNodes())
    {
        if (node.name == name) return &node;
    }
    return nullptr;
}

const ResolvedResourceUse* FindUse(const CompiledRenderGraphNode& node, const ResourceHandle& handle, ResourceIOType io)
{
    for (const ResolvedResourceUse& use : node.resourceUses)
    {
        if (use.handle == handle && use.io == io) return &use;
    }
    return nullptr;
}

/// Builds, runs and checks the ray-query graph on a device with heap + ray query, optionally with the
/// RT pipeline requested alongside it.
void RunRayQueryGraph(bool bWithRayTracingPipeline)
{
    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = bWithRayTracingPipeline;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();
    if (bWithRayTracingPipeline)
    {
        fixture.RequireRayTracingPipeline();
        REQUIRE(fixture.device.IsRayQueryEnabled());
    }
    else
    {
        CHECK_FALSE(fixture.device.IsRayTracingPipelineEnabled());
    }
    REQUIRE(fixture.device.IsAccelerationStructureEnabled());

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const RayQueryShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    DeclareRayQueryGraph(builder, asFixture);
    builder.Build();

    // The graph resolved the AS uses to the stages M4 requires: build for the writer, compute for the
    // ray-query reader. The pipeline is a compute pipeline even when the RT pipeline is enabled.
    const CompiledRenderGraphNode* pBuildNode = FindNode(builder, "BuildTLAS");
    REQUIRE(pBuildNode != nullptr);
    const ResolvedResourceUse* pBuildUse = FindUse(*pBuildNode, "RayQueryTLAS", ResourceIOType::WRITE);
    REQUIRE(pBuildUse != nullptr);
    CHECK(pBuildUse->stages == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(pBuildUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);

    const CompiledRenderGraphNode* pQueryNode = FindNode(builder, "RayQuery");
    REQUIRE(pQueryNode != nullptr);
    REQUIRE(pQueryNode->pipeline != VK_NULL_HANDLE);
    CHECK(pQueryNode->bindingPoint == VK_PIPELINE_BIND_POINT_COMPUTE);
    CHECK_FALSE(pQueryNode->isRayTracing);
    const ResolvedResourceUse* pReadUse = FindUse(*pQueryNode, "RayQueryTLAS", ResourceIOType::READ);
    REQUIRE(pReadUse != nullptr);
    CHECK(pReadUse->stages == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    CHECK(pReadUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    // Zero the output so a node that never ran cannot report the expected hit by accident.
    IGraphBuffer* pOutput = static_cast<IGraphBuffer*>(builder.ResolveResource("RayQueryOutput"));
    REQUIRE(pOutput != nullptr);
    const uint32_t zero = 0;
    pOutput->SetData(&zero, sizeof(zero));

    builder.Execute();
    builder.WaitIdle();

    uint32_t hit = 0;
    const auto* pMapped = static_cast<const uint32_t*>(pOutput->Map());
    REQUIRE(pMapped != nullptr);
    std::memcpy(&hit, pMapped, sizeof(hit));
    pOutput->Unmap();
    INFO("ray-query committed-hit flag: " << hit);
    const RayHitReference reference = CpuReferenceRayHit();
    REQUIRE(reference.bHit);
    CHECK(hit == (reference.bHit ? 1U : 0U));
}
}  // namespace

TEST_CASE("RenderGraph ray query: a compute node traces a TLAS without requiring the RT pipeline",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // M4 acceptance: the same compute ray-query graph runs in a ray-query-only configuration and in one
    // where the RT pipeline is also enabled. RT-pipeline presence must not change the compute stage or
    // make ray query depend on it.
    SECTION("ray query only (RT pipeline absent)") { RunRayQueryGraph(/*bWithRayTracingPipeline=*/false); }
    SECTION("ray query with the RT pipeline enabled") { RunRayQueryGraph(/*bWithRayTracingPipeline=*/true); }
}

TEST_CASE("RenderGraph ray query: a ray-query shader and AS read are rejected without the ray-query tier",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // The RT pipeline being enabled does not make ray query legal. A compute node whose shader requires
    // rayQuery is rejected at AddNode by name, before the module reaches vkCreateShaderModule; an AS read
    // on a compute node is rejected by the stage/tier policy with the node and resource named.
    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = false;
    request.bRayTracingPipeline = true;
    HeapTestDevice fixture(request);
    fixture.RequireHeap();
    if (!fixture.capabilities.bRayTracingPipelineSupported)
    {
        SkipHeapCase(
            "this device does not expose VK_KHR_ray_tracing_pipeline, so the RT-pipeline-without-ray-"
            "query configuration cannot be created");
    }
    fixture.RequireRayTracingPipeline();
    REQUIRE_FALSE(fixture.device.IsRayQueryEnabled());

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const RayQueryShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

    RenderGraphBuilder shaderBuilder(RenderGraphServices{.device = &fixture.device,
                                                         .resourceAllocator = &graphAllocator,
                                                         .descriptorHeap = &heap,
                                                         .shaderSource = &shaderSource});
    shaderBuilder.AddResource("RayQueryOutput", BufferResourceDesc{.count = 4,
                                                                   .stride = sizeof(uint32_t),
                                                                   .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                   .memoryProperties = GraphMemoryUsage::CpuToGpu});
    RenderGraphNodeCreateInfo deniedShader;
    deniedShader.nodeName = "RayQueryDenied";
    deniedShader.queueType = QueueType::COMPUTE;
    deniedShader.resourceUses = {{.handle = ResourceHandle("RayQueryOutput"),
                                  .io = ResourceIOType::WRITE,
                                  .usage = ResourceUsage::STORAGE_BUFFER,
                                  .kind = ResourceKind::BUFFER}};
    deniedShader.shaderNames = {"rayQuery.comp"};
    deniedShader.execute = [](RenderGraphNodeContext&) {};
    CHECK_THROWS_WITH(shaderBuilder.AddNode(deniedShader), ContainsSubstring("Node 'RayQueryDenied'") &&
                                                               ContainsSubstring("rayQuery") &&
                                                               ContainsSubstring("VK_KHR_ray_query"));

    RenderGraphBuilder barrierBuilder(RenderGraphServices{.device = &fixture.device,
                                                          .resourceAllocator = &graphAllocator,
                                                          .descriptorHeap = &heap,
                                                          .shaderSource = &shaderSource});
    barrierBuilder.ImportResource("RayQueryTLAS", asFixture.TlasResource());
    RenderGraphNodeCreateInfo deniedRead;
    deniedRead.nodeName = "RayQueryReadDenied";
    deniedRead.queueType = QueueType::COMPUTE;
    deniedRead.resourceUses = {{.handle = ResourceHandle("RayQueryTLAS"),
                                .io = ResourceIOType::READ,
                                .usage = ResourceUsage::ACCEL_STRUCTURE,
                                .kind = ResourceKind::ACCELERATION_STRUCTURE}};
    deniedRead.execute = [](RenderGraphNodeContext&) {};
    CHECK_THROWS_WITH(barrierBuilder.AddNode(deniedRead),
                      ContainsSubstring("Node 'RayQueryReadDenied'") && ContainsSubstring("'RayQueryTLAS'") &&
                          ContainsSubstring("VK_KHR_ray_query") && ContainsSubstring("rayQuery"));
}

TEST_CASE("RenderGraph ray query: a ray-tracing AS read still requires the RT pipeline tier",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // The other half of the stage policy: a RAY_TRACING node reading an acceleration structure depends on
    // the RT pipeline tier even when ray query is enabled. On a ray-query-only device AddNode names the
    // missing VK_KHR_ray_tracing_pipeline feature before any pipeline is built.
    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();
    REQUIRE_FALSE(fixture.device.IsRayTracingPipelineEnabled());
    REQUIRE(fixture.device.IsAccelerationStructureEnabled());

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

    RenderGraphBuilder builder(
        RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator, .descriptorHeap = &heap});
    builder.ImportResource("RayQueryTLAS", asFixture.TlasResource());
    RenderGraphNodeCreateInfo traceNode;
    traceNode.nodeName = "TraceDenied";
    traceNode.queueType = QueueType::RAY_TRACING;
    traceNode.resourceUses = {{.handle = ResourceHandle("RayQueryTLAS"),
                               .io = ResourceIOType::READ,
                               .usage = ResourceUsage::ACCEL_STRUCTURE,
                               .kind = ResourceKind::ACCELERATION_STRUCTURE}};
    traceNode.execute = [](RenderGraphNodeContext&) {};
    CHECK_THROWS_WITH(builder.AddNode(traceNode),
                      ContainsSubstring("Node 'TraceDenied'") && ContainsSubstring("'RayQueryTLAS'") &&
                          ContainsSubstring("VK_KHR_ray_tracing_pipeline") && ContainsSubstring("rayTracingPipeline"));
}
