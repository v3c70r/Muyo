// M5 (#399): the graph's acceleration-structure representation and RT correctness on RADV.
//
// The representation decision is root-data BDA: a shader receives a TLAS as a 64-bit device address in
// push data or an `AllocateRoot` slice and converts it with `OpConvertUToAccelerationStructureKHR`. The
// cases below prove it for a compute ray-query node and for an RT-pipeline `TraceRay` node, compare the
// committed hit and distance against the fixture's CPU reference, and cover a no-RT-pipeline
// configuration, `inFlightCount > 1`, an async-compute handover and the named errors for an invalid or
// undeclared acceleration structure.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cmath>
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
#include "RayTracingTestShaders.h"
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

/// All embedded modules the M5 graph cases need: the M4 hit-flag ray-query shader, the M5 root-buffer
/// ray-query shader and the three RT-pipeline modules (raygen uses root data, miss/closest-hit do not).
class AccelerationStructureShaderSource final : public IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "rayQuery.comp") return WordsOf(Muyo::TestShaders::RayQueryWords);
        if (shaderName == "rayQueryRoot.comp") return WordsOf(Muyo::TestShaders::RayQueryRootWords);
        if (shaderName == "rtTrace.rgen") return WordsOf(Muyo::TestShaders::RayTracingRayGenWords);
        if (shaderName == "rtTrace.rmiss") return WordsOf(Muyo::TestShaders::RayTracingMissWords);
        if (shaderName == "rtTrace.rchit") return WordsOf(Muyo::TestShaders::RayTracingClosestHitWords);
        return std::nullopt;
    }
};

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

/// A push block carrying a heap index for the output, a padding word and a root-data device address.
struct TlasPush
{
    uint32_t outputIndex = 0;
    uint32_t padding = 0;
    VkDeviceAddress tlasAddress = 0;
};
static_assert(sizeof(TlasPush) == 16, "the M5 shaders expect a 16-byte push block");

/// Read a host-visible float buffer of `count` values.
std::vector<float> ReadFloatBuffer(IGraphBuffer& buffer, size_t count)
{
    std::vector<float> values(count, 0.0F);
    const auto* pMapped = static_cast<const float*>(buffer.Map());
    REQUIRE(pMapped != nullptr);
    std::memcpy(values.data(), pMapped, count * sizeof(float));
    buffer.Unmap();
    return values;
}

/// Check a root-buffer ray-query output (`float[2]`: hit flag, committed t) against the CPU reference.
void CheckRayQueryRootOutput(const std::vector<float>& output, const RayHitReference& reference)
{
    REQUIRE(output.size() == 2);
    INFO("ray-query root output: hit=" << output[0] << " t=" << output[1] << " (CPU reference hit=" << reference.bHit
                                       << " t=" << reference.t << ")");
    CHECK(output[0] == (reference.bHit ? 1.0F : 0.0F));
    CHECK(std::fabs(output[1] - reference.t) < 1e-3F);
}

/// Record the root-data ray-query dispatch for one TLAS: write its address into an `AllocateRoot` slice and
/// push the slice address plus the output heap index.
void ExecuteRootBufferRayQuery(RenderGraphNodeContext& context, const ResourceHandle& tlasHandle,
                               const ResourceHandle& outputHandle)
{
    const std::optional<uint32_t> outputIndex = context.GetHeapIndex(outputHandle, ResourceUsage::STORAGE_BUFFER);
    REQUIRE(outputIndex.has_value());
    RenderGraphRootSlice root = context.AllocateRoot(sizeof(VkDeviceAddress), alignof(VkDeviceAddress));
    REQUIRE(root.host != nullptr);
    context.WriteRootAddress(root, 0, context.GetAccelerationStructureAddress(tlasHandle));
    context.FlushRoot();
    const TlasPush push{*outputIndex, 0, root.deviceAddress};
    context.PushData(0, std::as_bytes(std::span{&push, 1}));
    vkCmdDispatch(context.commandBuffer, 1, 1, 1);
}

/// @return A caller-owned timeline semaphore starting at `initialValue`.
VkSemaphore CreateTimelineSemaphore(VkDevice device, uint64_t initialValue)
{
    VkSemaphoreTypeCreateInfo typeInfo{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    typeInfo.initialValue = initialValue;
    VkSemaphoreCreateInfo createInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    createInfo.pNext = &typeInfo;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    VK_ASSERT(vkCreateSemaphore(device, &createInfo, nullptr, &semaphore));
    return semaphore;
}

/// Signal a timeline semaphore to `value`.
void SignalTimelineSemaphore(VkDevice device, VkSemaphore semaphore, uint64_t value)
{
    VkSemaphoreSignalInfo signalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    signalInfo.semaphore = semaphore;
    signalInfo.value = value;
    VK_ASSERT(vkSignalSemaphore(device, &signalInfo));
}

/// What one execution's build node records: a full build or an in-place refit, for a chosen fixture.
struct RayQueryGraphControl
{
    AccelerationStructureFixture* pBuildFixture = nullptr;  ///< Fixture to build/refit; null means `asFixture`.
    bool bRefit = false;                                    ///< True records an UPDATE build; false a full build.
};

/// Declare the BuildTLAS -> RayQuery graph for a root-buffer TLAS and a host-visible float[2] output.
void DeclareRootBufferRayQueryGraph(RenderGraphBuilder& builder, AccelerationStructureFixture& asFixture,
                                    const std::string& tlasHandle, const std::string& outputHandle,
                                    RayQueryGraphControl* pControl = nullptr)
{
    builder.ImportResource(tlasHandle, asFixture.TlasResource());
    builder.AddResource(outputHandle, BufferResourceDesc{.count = 2,
                                                         .stride = sizeof(float),
                                                         .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                         .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                         .lifetime = ResourceLifetime::Persistent});

    builder.AddNode({.nodeName = "BuildTLAS",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle(tlasHandle),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE}},
                     .execute = [&asFixture, pControl](RenderGraphNodeContext& context)
                     {
                         AccelerationStructureFixture& buildFixture =
                             pControl != nullptr && pControl->pBuildFixture != nullptr ? *pControl->pBuildFixture
                                                                                       : asFixture;
                         if (pControl != nullptr && pControl->bRefit)
                         {
                             buildFixture.RecordRefit(context.commandBuffer);
                         }
                         else
                         {
                             buildFixture.RecordBuild(context.commandBuffer);
                         }
                     }});

    builder.AddNode({.nodeName = "RayQuery",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle(tlasHandle),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE},
                                      {.handle = ResourceHandle(outputHandle),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER}},
                     .shaderNames = {"rayQueryRoot.comp"},
                     .execute = [tlasHandle = ResourceHandle(tlasHandle),
                                 outputHandle = ResourceHandle(outputHandle)](RenderGraphNodeContext& context)
                     { ExecuteRootBufferRayQuery(context, tlasHandle, outputHandle); }});
    builder.AddDependency("BuildTLAS", "RayQuery");
}

/// Declare the BuildTLAS -> RayQuery graph for an already-imported TLAS and an imported output buffer.
///
/// The imported output lets each in-flight execution be pointed at its own buffer without a graph-owned
/// persistent resource, which `inFlightCount > 1` rejects.
void DeclareImportedOutputRayQueryGraph(RenderGraphBuilder& builder, const std::string& tlasHandle,
                                        const std::string& outputHandle, RayQueryGraphControl& control)
{
    builder.AddNode({.nodeName = "BuildTLAS",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle(tlasHandle),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE}},
                     .execute = [&control](RenderGraphNodeContext& context)
                     {
                         REQUIRE(control.pBuildFixture != nullptr);
                         if (control.bRefit)
                         {
                             control.pBuildFixture->RecordRefit(context.commandBuffer);
                         }
                         else
                         {
                             control.pBuildFixture->RecordBuild(context.commandBuffer);
                         }
                     }});
    builder.AddNode({.nodeName = "RayQuery",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle(tlasHandle),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE},
                                      {.handle = ResourceHandle(outputHandle),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER}},
                     .shaderNames = {"rayQueryRoot.comp"},
                     .execute = [tlasHandle = ResourceHandle(tlasHandle),
                                 outputHandle = ResourceHandle(outputHandle)](RenderGraphNodeContext& context)
                     { ExecuteRootBufferRayQuery(context, tlasHandle, outputHandle); }});
    builder.AddDependency("BuildTLAS", "RayQuery");
}
}  // namespace

TEST_CASE(
    "RenderGraph acceleration structures: a root-buffer TLAS matches the CPU reference with and without "
    "the RT pipeline",
    "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    const RayHitReference reference = CpuReferenceRayHit();
    REQUIRE(reference.bHit);

    for (const bool bWithRayTracingPipeline : {false, true})
    {
        INFO("RT pipeline requested: " << bWithRayTracingPipeline);
        HeapDeviceFeatureRequest request;
        request.bMeshShader = false;
        request.bRayQuery = true;
        request.bRayTracingPipeline = bWithRayTracingPipeline;
        HeapTestDevice fixture(request);
        fixture.RequireRayQuery();
        if (bWithRayTracingPipeline)
        {
            fixture.RequireRayTracingPipeline();
        }
        else
        {
            CHECK_FALSE(fixture.device.IsRayTracingPipelineEnabled());
        }
        REQUIRE(fixture.device.IsAccelerationStructureEnabled());

        VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
        // Zero AS heap slots: the root-data representation must not acquire one (#399).
        DescriptorHeapService::Config heapConfig;
        heapConfig.accelerationSlots = 0;
        DescriptorHeapService heap;
        heap.Initialize(&fixture.device, heapConfig);
        const AccelerationStructureShaderSource shaderSource;
        AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        DeclareRootBufferRayQueryGraph(builder, asFixture, "AsRootTLAS", "AsRootOutput");
        builder.Build();

        const CompiledRenderGraphNode* pBuildNode = FindNode(builder, "BuildTLAS");
        REQUIRE(pBuildNode != nullptr);
        const ResolvedResourceUse* pBuildUse = FindUse(*pBuildNode, "AsRootTLAS", ResourceIOType::WRITE);
        REQUIRE(pBuildUse != nullptr);
        CHECK(pBuildUse->stages == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
        CHECK(pBuildUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);

        const CompiledRenderGraphNode* pQueryNode = FindNode(builder, "RayQuery");
        REQUIRE(pQueryNode != nullptr);
        REQUIRE(pQueryNode->pipeline != VK_NULL_HANDLE);
        CHECK(pQueryNode->bindingPoint == VK_PIPELINE_BIND_POINT_COMPUTE);
        CHECK_FALSE(pQueryNode->isRayTracing);
        const ResolvedResourceUse* pReadUse = FindUse(*pQueryNode, "AsRootTLAS", ResourceIOType::READ);
        REQUIRE(pReadUse != nullptr);
        CHECK(pReadUse->stages == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
        CHECK(pReadUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

        // The graph resolved the TLAS as root data, not a descriptor: no heap index is available for an AS.
        const std::string sTlasHeapKey =
            std::string("AsRootTLAS#") + std::to_string(static_cast<uint32_t>(ResourceUsage::ACCEL_STRUCTURE));
        CHECK_FALSE(pQueryNode->heapIndices.contains(sTlasHeapKey));
        CHECK(heap.GetConfig().accelerationSlots == 0U);

        IGraphBuffer* pOutput = static_cast<IGraphBuffer*>(builder.ResolveResource("AsRootOutput"));
        REQUIRE(pOutput != nullptr);
        const float zeros[2] = {0.0F, 0.0F};
        pOutput->SetData(zeros, sizeof(zeros));

        builder.Execute();
        builder.WaitIdle();

        CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), reference);
    }
}

TEST_CASE(
    "RenderGraph acceleration structures: an RT-pipeline TraceRay reads a root-data TLAS and matches the "
    "CPU reference",
    "[RenderGraphBuilder][RayTracing][DescriptorHeap]")
{
    const RayHitReference reference = CpuReferenceRayHit();
    REQUIRE(reference.bHit);

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = false;
    request.bRayTracingPipeline = true;
    HeapTestDevice fixture(request);
    fixture.RequireRayTracingPipeline();
    // The RT-pipeline path must not depend on ray query or on an 8-byte AS descriptor.
    CHECK_FALSE(fixture.device.IsRayQueryEnabled());
    const VkDeviceSize nAsDescriptorSize =
        fixture.device.GetDescriptorSize(VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR);
    INFO("acceleration-structure descriptor size: " << nAsDescriptorSize);
    CHECK(nAsDescriptorSize > 0);

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService::Config heapConfig;
    heapConfig.accelerationSlots = 0;
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device, heapConfig);
    const AccelerationStructureShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

    constexpr uint32_t kExtent = 4;
    constexpr size_t kReadbackFloats = static_cast<size_t>(kExtent) * kExtent * 2;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("AsRtTLAS", asFixture.TlasResource());
    builder.AddResource("AsRtOutput",
                        ImageResourceDesc{.format = VK_FORMAT_R32G32_SFLOAT,
                                          .extent = {kExtent, kExtent},
                                          .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                          .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("AsRtReadback", BufferResourceDesc{.count = kReadbackFloats,
                                                           .stride = sizeof(float),
                                                           .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                           .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                           .lifetime = ResourceLifetime::Persistent});

    builder.AddNode(
        {.nodeName = "AsRtBuild",
         .queueType = QueueType::COMPUTE,
         .resourceUses = {{.handle = ResourceHandle("AsRtTLAS"),
                           .io = ResourceIOType::WRITE,
                           .usage = ResourceUsage::ACCEL_STRUCTURE,
                           .kind = ResourceKind::ACCELERATION_STRUCTURE}},
         .execute = [&asFixture](RenderGraphNodeContext& context) { asFixture.RecordBuild(context.commandBuffer); }});

    // The RT node auto-issues vkCmdTraceRaysKHR over the storage image's extent after the callback pushes
    // the root-data TLAS address. The image handle reaches the ray generation shader through the heap.
    builder.AddNode({.nodeName = "AsRtTrace",
                     .queueType = QueueType::RAY_TRACING,
                     .resourceUses = {{.handle = ResourceHandle("AsRtTLAS"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE},
                                      {.handle = ResourceHandle("AsRtOutput"),
                                       .io = ResourceIOType::READ_WRITE,
                                       .usage = ResourceUsage::STORAGE_IMAGE,
                                       .kind = ResourceKind::IMAGE}},
                     .rtShaderNames = {"rtTrace.rgen", "rtTrace.rmiss", "rtTrace.rchit"},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         const std::optional<uint32_t> outputIndex =
                             context.GetHeapIndex(ResourceHandle("AsRtOutput"), ResourceUsage::STORAGE_IMAGE);
                         REQUIRE(outputIndex.has_value());
                         const TlasPush push{*outputIndex, 0, context.GetAccelerationStructureAddress("AsRtTLAS")};
                         context.PushData(0, std::as_bytes(std::span{&push, 1}));
                     }});

    builder.AddNode({.nodeName = "AsRtReadback",
                     .queueType = QueueType::COPY,
                     .resourceUses = {{.handle = ResourceHandle("AsRtOutput"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::TRANSFER_SOURCE,
                                       .kind = ResourceKind::IMAGE},
                                      {.handle = ResourceHandle("AsRtReadback"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pImage = context.GetResource<IGraphImage>("AsRtOutput");
                         auto* pReadback = context.GetResource<IGraphBuffer>("AsRtReadback");
                         REQUIRE(pImage != nullptr);
                         REQUIRE(pReadback != nullptr);
                         VkBufferImageCopy region{};
                         region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                         region.imageSubresource.mipLevel = 0;
                         region.imageSubresource.baseArrayLayer = 0;
                         region.imageSubresource.layerCount = 1;
                         region.imageExtent = {kExtent, kExtent, 1};
                         vkCmdCopyImageToBuffer(context.commandBuffer, pImage->getImage(),
                                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pReadback->buffer(), 1, &region);
                     }});
    builder.AddDependency("AsRtBuild", "AsRtTrace");
    builder.AddDependency("AsRtTrace", "AsRtReadback");
    builder.Build();

    const CompiledRenderGraphNode* pBuildNode = FindNode(builder, "AsRtBuild");
    REQUIRE(pBuildNode != nullptr);
    const ResolvedResourceUse* pBuildUse = FindUse(*pBuildNode, "AsRtTLAS", ResourceIOType::WRITE);
    REQUIRE(pBuildUse != nullptr);
    CHECK(pBuildUse->stages == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(pBuildUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);

    const CompiledRenderGraphNode* pTraceNode = FindNode(builder, "AsRtTrace");
    REQUIRE(pTraceNode != nullptr);
    REQUIRE(pTraceNode->pipeline != VK_NULL_HANDLE);
    CHECK(pTraceNode->isRayTracing);
    CHECK(pTraceNode->bindingPoint == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR);
    CHECK(pTraceNode->traceExtent.width == kExtent);
    CHECK(pTraceNode->traceExtent.height == kExtent);
    const ResolvedResourceUse* pTraceUse = FindUse(*pTraceNode, "AsRtTLAS", ResourceIOType::READ);
    REQUIRE(pTraceUse != nullptr);
    CHECK(pTraceUse->stages == VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);
    CHECK(pTraceUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    const std::string sRtTlasHeapKey =
        std::string("AsRtTLAS#") + std::to_string(static_cast<uint32_t>(ResourceUsage::ACCEL_STRUCTURE));
    CHECK_FALSE(pTraceNode->heapIndices.contains(sRtTlasHeapKey));

    builder.Execute();
    builder.WaitIdle();

    IGraphBuffer* pReadback = static_cast<IGraphBuffer*>(builder.ResolveResource("AsRtReadback"));
    REQUIRE(pReadback != nullptr);
    const std::vector<float> pixels = ReadFloatBuffer(*pReadback, kReadbackFloats);
    for (uint32_t y = 0; y < kExtent; ++y)
    {
        for (uint32_t x = 0; x < kExtent; ++x)
        {
            const size_t nBase = (static_cast<size_t>(y) * kExtent + x) * 2;
            INFO("pixel (" << x << ", " << y << "): hit=" << pixels[nBase] << " t=" << pixels[nBase + 1]);
            CHECK(pixels[nBase] == 1.0F);
            CHECK(std::fabs(pixels[nBase + 1] - reference.t) < 1e-3F);
        }
    }
}

TEST_CASE(
    "RenderGraph acceleration structures: in-flight executions use per-slot root data and double-buffered "
    "TLAS imports",
    "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // The second fixture's instance is translated by +1 in z, so its expected committed t is 3.0 while the
    // first's is 2.0. A root slice or TLAS address reused across the two in-flight executions would report
    // the wrong distance, which gives the per-slot root-data check teeth.
    const RayHitReference reference0 = CpuReferenceRayHit(0.0F);
    const RayHitReference reference1 = CpuReferenceRayHit(1.0F);
    REQUIRE(reference0.bHit);
    REQUIRE(reference1.bHit);
    REQUIRE(std::fabs(reference1.t - reference0.t) > 0.5F);

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService::Config heapConfig;
    heapConfig.accelerationSlots = 0;
    heapConfig.ringSlots = 16;
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device, heapConfig);
    const AccelerationStructureShaderSource shaderSource;
    AccelerationStructureFixture asFixture0(fixture.device, fixture.allocator, 0.0F);
    AccelerationStructureFixture asFixture1(fixture.device, fixture.allocator, 1.0F);

    const auto makeOutput = [&graphAllocator](const char* name)
    {
        return graphAllocator.CreateBuffer(
            2 * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            GraphMemoryUsage::CpuToGpu, name, GraphBufferPool::Default);
    };
    std::unique_ptr<IGraphBuffer> pOutput0 = makeOutput("AsInFlightOutput0");
    std::unique_ptr<IGraphBuffer> pOutput1 = makeOutput("AsInFlightOutput1");
    REQUIRE(pOutput0 != nullptr);
    REQUIRE(pOutput1 != nullptr);
    const float zeros[2] = {0.0F, 0.0F};
    pOutput0->SetData(zeros, sizeof(zeros));
    pOutput1->SetData(zeros, sizeof(zeros));

    AccelerationStructureFixture* pCurrentFixture = &asFixture0;
    // Two slots so the second execution is recorded and submitted while the first is still in flight.
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource},
                               2);
    builder.ImportResource("AsInFlightTLAS", asFixture0.TlasResource());
    builder.ImportResource("AsInFlightOutput", pOutput0.get());
    builder.AddNode({.nodeName = "BuildTLAS",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle("AsInFlightTLAS"),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE}},
                     .execute = [&pCurrentFixture](RenderGraphNodeContext& context)
                     { pCurrentFixture->RecordBuild(context.commandBuffer); }});
    builder.AddNode({.nodeName = "RayQuery",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle("AsInFlightTLAS"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE},
                                      {.handle = ResourceHandle("AsInFlightOutput"),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER}},
                     .shaderNames = {"rayQueryRoot.comp"},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         const std::optional<uint32_t> outputIndex =
                             context.GetHeapIndex(ResourceHandle("AsInFlightOutput"), ResourceUsage::STORAGE_BUFFER);
                         REQUIRE(outputIndex.has_value());
                         RenderGraphRootSlice root =
                             context.AllocateRoot(sizeof(VkDeviceAddress), alignof(VkDeviceAddress));
                         REQUIRE(root.host != nullptr);
                         context.WriteRootAddress(root, 0, context.GetAccelerationStructureAddress("AsInFlightTLAS"));
                         context.FlushRoot();
                         const TlasPush push{*outputIndex, 0, root.deviceAddress};
                         context.PushData(0, std::as_bytes(std::span{&push, 1}));
                         vkCmdDispatch(context.commandBuffer, 1, 1, 1);
                     }});
    builder.AddDependency("BuildTLAS", "RayQuery");
    builder.Build();

    builder.Execute(RenderGraphExecuteInfo{});
    // No Build: re-point both imports to the second fixture/buffer and execute again while the first is
    // still in flight. Each execution's root arena belongs to its own slot, and its TLAS address must be
    // the one resolved for that execution.
    pCurrentFixture = &asFixture1;
    builder.ImportResource("AsInFlightTLAS", asFixture1.TlasResource());
    builder.ImportResource("AsInFlightOutput", pOutput1.get());
    builder.Execute(RenderGraphExecuteInfo{});
    builder.WaitIdle();

    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput0, 2), reference0);
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput1, 2), reference1);
}

TEST_CASE(
    "RenderGraph acceleration structures: an async compute TLAS build hands over to a graphics-queue ray "
    "query",
    "[RenderGraphBuilder][RayQuery][DescriptorHeap][Transfer]")
{
    const RayHitReference reference = CpuReferenceRayHit();
    REQUIRE(reference.bHit);

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();
    if (!fixture.device.IsComputeQueueDedicated())
    {
        SKIP(
            "this device has one queue family, so the graph takes the single-queue path and records no "
            "release/acquire handover for the TLAS");
    }

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const AccelerationStructureShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("AsAsyncTLAS", asFixture.TlasResource());
    builder.AddResource("AsAsyncOutput", BufferResourceDesc{.count = 4,
                                                            .stride = sizeof(uint32_t),
                                                            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                            .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                            .lifetime = ResourceLifetime::Persistent});
    // The build runs on the dedicated async compute family; the ray query is a non-async compute node, which
    // the graph schedules on the graphics family, so the TLAS crosses a queue-family boundary.
    builder.AddNode(
        {.nodeName = "AsAsyncBuild",
         .queueType = QueueType::COMPUTE,
         .async = true,
         .resourceUses = {{.handle = ResourceHandle("AsAsyncTLAS"),
                           .io = ResourceIOType::WRITE,
                           .usage = ResourceUsage::ACCEL_STRUCTURE,
                           .kind = ResourceKind::ACCELERATION_STRUCTURE}},
         .execute = [&asFixture](RenderGraphNodeContext& context) { asFixture.RecordBuild(context.commandBuffer); }});
    builder.AddNode({.nodeName = "AsAsyncQuery",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle("AsAsyncTLAS"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE},
                                      {.handle = ResourceHandle("AsAsyncOutput"),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER}},
                     .shaderNames = {"rayQuery.comp"},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         const std::optional<uint32_t> outputIndex =
                             context.GetHeapIndex(ResourceHandle("AsAsyncOutput"), ResourceUsage::STORAGE_BUFFER);
                         REQUIRE(outputIndex.has_value());
                         const TlasPush push{*outputIndex, 0, context.GetAccelerationStructureAddress("AsAsyncTLAS")};
                         context.PushData(0, std::as_bytes(std::span{&push, 1}));
                         vkCmdDispatch(context.commandBuffer, 1, 1, 1);
                     }});
    builder.AddDependency("AsAsyncBuild", "AsAsyncQuery");
    builder.Build();

    const RenderGraphExecutionPlan& plan = builder.GetExecutionPlan();
    REQUIRE(plan.GetSegmentCount() == 2);
    REQUIRE(plan.GetTransferCount() == 1);
    CHECK(plan.transfers[0].handle == "AsAsyncTLAS");
    CHECK(plan.transfers[0].producerFamily == fixture.device.GetComputeQueueFamily());
    CHECK(plan.transfers[0].consumerFamily == fixture.device.GetGraphicsQueueFamily());

    const CompiledRenderGraphNode* pBuildNode = FindNode(builder, "AsAsyncBuild");
    REQUIRE(pBuildNode != nullptr);
    const ResolvedResourceUse* pBuildUse = FindUse(*pBuildNode, "AsAsyncTLAS", ResourceIOType::WRITE);
    REQUIRE(pBuildUse != nullptr);
    CHECK(pBuildUse->stages == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    const CompiledRenderGraphNode* pQueryNode = FindNode(builder, "AsAsyncQuery");
    REQUIRE(pQueryNode != nullptr);
    const ResolvedResourceUse* pReadUse = FindUse(*pQueryNode, "AsAsyncTLAS", ResourceIOType::READ);
    REQUIRE(pReadUse != nullptr);
    CHECK(pReadUse->stages == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);

    IGraphBuffer* pOutput = static_cast<IGraphBuffer*>(builder.ResolveResource("AsAsyncOutput"));
    REQUIRE(pOutput != nullptr);
    const uint32_t zero = 0;
    pOutput->SetData(&zero, sizeof(zero));

    builder.Execute();
    builder.WaitIdle();

    const auto* pMapped = static_cast<const uint32_t*>(pOutput->Map());
    REQUIRE(pMapped != nullptr);
    const uint32_t hit = *pMapped;
    pOutput->Unmap();
    INFO("async-handover ray-query hit: " << hit);
    CHECK(hit == (reference.bHit ? 1U : 0U));
}

TEST_CASE(
    "RenderGraph acceleration structures: an in-place refit keeps the imported address and updates the ray "
    "query",
    "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // M6 (#400): a refit (VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR) reuses the same structure and address.
    // The graph still sees an ACCEL_STRUCTURE WRITE on the refit node, emits the build->read barrier into the query,
    // and hands the unchanged address to the shader; no re-import or root refresh is involved.
    const RayHitReference initialReference = CpuReferenceRayHit(0.0F);
    const RayHitReference refitReference = CpuReferenceRayHit(1.0F);
    REQUIRE(initialReference.bHit);
    REQUIRE(refitReference.bHit);
    REQUIRE(std::fabs(refitReference.t - initialReference.t) > 0.5F);

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService::Config heapConfig;
    heapConfig.accelerationSlots = 0;
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device, heapConfig);
    const AccelerationStructureShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator, 0.0F);
    RayQueryGraphControl control;

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    DeclareRootBufferRayQueryGraph(builder, asFixture, "AsRefitTLAS", "AsRefitOutput", &control);
    builder.Build();

    const CompiledRenderGraphNode* pBuildNode = FindNode(builder, "BuildTLAS");
    REQUIRE(pBuildNode != nullptr);
    const ResolvedResourceUse* pBuildUse = FindUse(*pBuildNode, "AsRefitTLAS", ResourceIOType::WRITE);
    REQUIRE(pBuildUse != nullptr);
    CHECK(pBuildUse->stages == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(pBuildUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    const CompiledRenderGraphNode* pQueryNode = FindNode(builder, "RayQuery");
    REQUIRE(pQueryNode != nullptr);
    const ResolvedResourceUse* pReadUse = FindUse(*pQueryNode, "AsRefitTLAS", ResourceIOType::READ);
    REQUIRE(pReadUse != nullptr);
    CHECK(pReadUse->stages == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    CHECK(pReadUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    const VkDeviceAddress addressBefore = asFixture.TlasResource()->GetDeviceAddress();
    const VkBuffer backingBefore = asFixture.TlasResource()->GetBackingBuffer();
    REQUIRE(addressBefore == asFixture.TlasAddress());
    REQUIRE(addressBefore != 0);

    IGraphBuffer* pOutput = static_cast<IGraphBuffer*>(builder.ResolveResource("AsRefitOutput"));
    REQUIRE(pOutput != nullptr);
    const float zeros[2] = {0.0F, 0.0F};
    pOutput->SetData(zeros, sizeof(zeros));
    builder.Execute();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), initialReference);

    // The second execution records an UPDATE build for the same structure, with the instance transform changed on
    // the host. The imported object, structure handle and address are untouched.
    control.bRefit = true;
    asFixture.SetInstanceTranslationZ(1.0F);
    pOutput->SetData(zeros, sizeof(zeros));
    builder.Execute();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), refitReference);

    CHECK(asFixture.TlasResource()->GetDeviceAddress() == addressBefore);
    CHECK(asFixture.TlasResource()->GetBackingBuffer() == backingBefore);
    CHECK(asFixture.TlasAddress() == addressBefore);
    CHECK(builder.ResolveResource("AsRefitTLAS") == asFixture.TlasResource());
}

TEST_CASE("RenderGraph acceleration structures: a recreated structure is used only after re-import and root refresh",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // M6 (#400): an import keeps the object and address the host gave it. Creating a new structure and pointing the
    // build callback at it without re-importing leaves the graph handing the old address to the shader, so the
    // trace still reads the old structure; re-importing the new structure refreshes the address the per-execution
    // root data carries.
    const RayHitReference reference0 = CpuReferenceRayHit(0.0F);
    const RayHitReference reference1 = CpuReferenceRayHit(1.0F);
    const RayHitReference reference2 = CpuReferenceRayHit(2.0F);
    REQUIRE(reference0.bHit);
    REQUIRE(reference1.bHit);
    REQUIRE(reference2.bHit);
    REQUIRE(std::fabs(reference1.t - reference0.t) > 0.5F);
    REQUIRE(std::fabs(reference2.t - reference1.t) > 0.5F);

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService::Config heapConfig;
    heapConfig.accelerationSlots = 0;
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device, heapConfig);
    const AccelerationStructureShaderSource shaderSource;
    AccelerationStructureFixture asFixture0(fixture.device, fixture.allocator, 0.0F);
    RayQueryGraphControl control;

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    DeclareRootBufferRayQueryGraph(builder, asFixture0, "AsRecreateTLAS", "AsRecreateOutput", &control);
    builder.Build();
    IGraphBuffer* pOutput = static_cast<IGraphBuffer*>(builder.ResolveResource("AsRecreateOutput"));
    REQUIRE(pOutput != nullptr);
    const float zeros[2] = {0.0F, 0.0F};
    pOutput->SetData(zeros, sizeof(zeros));
    builder.Execute();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), reference0);

    // Recreate: a fresh structure at a different address. Re-importing it is what makes the graph hand its
    // address to the shader; the root slice is written per execution from the current import.
    AccelerationStructureFixture asFixture1(fixture.device, fixture.allocator, 1.0F);
    REQUIRE(asFixture1.TlasAddress() != asFixture0.TlasAddress());
    control.pBuildFixture = &asFixture1;
    builder.ImportResource("AsRecreateTLAS", asFixture1.TlasResource());
    CHECK(builder.ResolveResource("AsRecreateTLAS") == asFixture1.TlasResource());
    pOutput->SetData(zeros, sizeof(zeros));
    builder.Execute();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), reference1);

    // No re-import: building a third structure does not change what the graph resolves or hands to the shader, so
    // the trace still reads the second structure. The graph cannot see an outside creation; re-import is the
    // host's half of the contract.
    AccelerationStructureFixture asFixture2(fixture.device, fixture.allocator, 2.0F);
    control.pBuildFixture = &asFixture2;
    CHECK(builder.ResolveResource("AsRecreateTLAS") == asFixture1.TlasResource());
    pOutput->SetData(zeros, sizeof(zeros));
    builder.Execute();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), reference1);

    // Re-importing the third structure completes the refresh.
    builder.ImportResource("AsRecreateTLAS", asFixture2.TlasResource());
    CHECK(builder.ResolveResource("AsRecreateTLAS") == asFixture2.TlasResource());
    pOutput->SetData(zeros, sizeof(zeros));
    builder.Execute();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), reference2);
}

TEST_CASE(
    "RenderGraph acceleration structures: rebuilding a structure used by an in-flight execution is rejected "
    "by name",
    "[RenderGraphBuilder][RayQuery][DescriptorHeap][InFlight]")
{
    // M6 (#400): the graph's barriers and root data are per execution and do not order one execution against
    // another. A single import rebuilt while its previous execution is still in flight is a data race, so Execute
    // rejects it by name; the documented alternatives are two imports (double buffering) or inFlightCount = 1.
    const RayHitReference reference = CpuReferenceRayHit();
    REQUIRE(reference.bHit);

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService::Config heapConfig;
    heapConfig.accelerationSlots = 0;
    heapConfig.ringSlots = 16;
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device, heapConfig);
    const AccelerationStructureShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

    std::unique_ptr<IGraphBuffer> pOutput = graphAllocator.CreateBuffer(
        2 * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        GraphMemoryUsage::CpuToGpu, "AsGuardOutput", GraphBufferPool::Default);
    REQUIRE(pOutput != nullptr);

    RayQueryGraphControl control;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource},
                               2);
    control.pBuildFixture = &asFixture;
    builder.ImportResource("AsGuardTLAS", asFixture.TlasResource());
    builder.ImportResource("AsGuardOutput", pOutput.get());
    DeclareImportedOutputRayQueryGraph(builder, "AsGuardTLAS", "AsGuardOutput", control);
    builder.Build();
    const float zeros[2] = {0.0F, 0.0F};
    pOutput->SetData(zeros, sizeof(zeros));

    VkDevice vkDevice = fixture.device.GetDevice();
    VkSemaphore gate = CreateTimelineSemaphore(vkDevice, 0);
    // The gate keeps execution 1 deterministically in flight: its first segment waits on a timeline value only the
    // test signals, so slot 0 cannot complete before the second Execute runs.
    builder.Execute(RenderGraphExecuteInfo{.waitSemaphore = gate, .waitValue = 1});
    CHECK_THROWS_WITH(builder.Execute(RenderGraphExecuteInfo{}),
                      ContainsSubstring("Node 'BuildTLAS'") &&
                          ContainsSubstring("writes imported acceleration structure") &&
                          ContainsSubstring("'AsGuardTLAS'") && ContainsSubstring("in-flight execution") &&
                          ContainsSubstring("inFlightCount = 1"));

    // Releasing the gate lets the first execution finish. The rejected execution recorded nothing, so the first
    // result is intact and the drained slot can be reused for another execution of the same import.
    SignalTimelineSemaphore(vkDevice, gate, 1);
    builder.WaitIdle();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), reference);
    pOutput->SetData(zeros, sizeof(zeros));
    builder.Execute();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), reference);
    vkDestroySemaphore(vkDevice, gate, nullptr);
}

TEST_CASE("RenderGraph acceleration structures: inFlightCount = 1 serialises a rebuild of one import",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap][InFlight]")
{
    // M6 (#400): the other documented in-flight alternative to double buffering. With one slot, AcquireSlot waits
    // for the previous execution before recording the refit, so the same structure is never built twice at once.
    const RayHitReference initialReference = CpuReferenceRayHit(0.0F);
    const RayHitReference refitReference = CpuReferenceRayHit(1.0F);
    REQUIRE(initialReference.bHit);
    REQUIRE(refitReference.bHit);

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService::Config heapConfig;
    heapConfig.accelerationSlots = 0;
    heapConfig.ringSlots = 16;
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device, heapConfig);
    const AccelerationStructureShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator, 0.0F);
    RayQueryGraphControl control;

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    DeclareRootBufferRayQueryGraph(builder, asFixture, "AsSerialTLAS", "AsSerialOutput", &control);
    builder.Build();
    IGraphBuffer* pOutput = static_cast<IGraphBuffer*>(builder.ResolveResource("AsSerialOutput"));
    REQUIRE(pOutput != nullptr);
    const float zeros[2] = {0.0F, 0.0F};
    pOutput->SetData(zeros, sizeof(zeros));

    // Both submissions are non-blocking; the second Execute's AcquireSlot is what waits for the first slot. The
    // refit would be invalid without that wait because the first execution's build is its update source.
    builder.Execute(RenderGraphExecuteInfo{});
    control.bRefit = true;
    asFixture.SetInstanceTranslationZ(1.0F);
    builder.Execute(RenderGraphExecuteInfo{});
    builder.WaitIdle();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput, 2), refitReference);
}

TEST_CASE("RenderGraph acceleration structures: double-buffered imports sustain concurrent rebuilds in flight",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap][InFlight]")
{
    // M6 (#400): two imports are two structures with distinct handles and addresses. Each in-flight execution
    // builds/refits its own and hands over its own address, so the in-flight guard allows both even though
    // execution 1 is held in flight by a caller timeline while execution 2 is recorded and submitted.
    const RayHitReference reference0 = CpuReferenceRayHit(0.0F);
    const RayHitReference reference1 = CpuReferenceRayHit(1.0F);
    const RayHitReference reference2 = CpuReferenceRayHit(2.0F);
    const RayHitReference reference3 = CpuReferenceRayHit(3.0F);
    for (const RayHitReference& reference : {reference0, reference1, reference2, reference3})
    {
        REQUIRE(reference.bHit);
    }
    REQUIRE(std::fabs(reference1.t - reference0.t) > 0.5F);
    REQUIRE(std::fabs(reference2.t - reference1.t) > 0.5F);
    REQUIRE(std::fabs(reference3.t - reference2.t) > 0.5F);

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService::Config heapConfig;
    heapConfig.accelerationSlots = 0;
    heapConfig.ringSlots = 16;
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device, heapConfig);
    const AccelerationStructureShaderSource shaderSource;
    AccelerationStructureFixture asFixture0(fixture.device, fixture.allocator, 0.0F);
    AccelerationStructureFixture asFixture1(fixture.device, fixture.allocator, 1.0F);
    REQUIRE(asFixture0.TlasAddress() != asFixture1.TlasAddress());

    const auto makeOutput = [&graphAllocator](const char* name)
    {
        return graphAllocator.CreateBuffer(
            2 * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            GraphMemoryUsage::CpuToGpu, name, GraphBufferPool::Default);
    };
    std::unique_ptr<IGraphBuffer> pOutput0 = makeOutput("AsDoubleOutput0");
    std::unique_ptr<IGraphBuffer> pOutput1 = makeOutput("AsDoubleOutput1");
    REQUIRE(pOutput0 != nullptr);
    REQUIRE(pOutput1 != nullptr);

    RayQueryGraphControl control;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource},
                               2);
    builder.ImportResource("AsDoubleTLAS", asFixture0.TlasResource());
    builder.ImportResource("AsDoubleOutput", pOutput0.get());
    control.pBuildFixture = &asFixture0;
    DeclareImportedOutputRayQueryGraph(builder, "AsDoubleTLAS", "AsDoubleOutput", control);
    builder.Build();

    VkDevice vkDevice = fixture.device.GetDevice();
    VkSemaphore gate = CreateTimelineSemaphore(vkDevice, 0);
    const float zeros[2] = {0.0F, 0.0F};

    // Round 1: initial build of each structure, with execution 1 held in flight while execution 2 runs.
    control.pBuildFixture = &asFixture0;
    pOutput0->SetData(zeros, sizeof(zeros));
    builder.Execute(RenderGraphExecuteInfo{.waitSemaphore = gate, .waitValue = 1});
    control.pBuildFixture = &asFixture1;
    builder.ImportResource("AsDoubleTLAS", asFixture1.TlasResource());
    builder.ImportResource("AsDoubleOutput", pOutput1.get());
    pOutput1->SetData(zeros, sizeof(zeros));
    builder.Execute(RenderGraphExecuteInfo{});
    SignalTimelineSemaphore(vkDevice, gate, 1);
    builder.WaitIdle();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput0, 2), reference0);
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput1, 2), reference1);

    // Round 2: both structures are refit in place; their addresses do not change, and each execution still owns
    // one structure.
    const VkDeviceAddress address0 = asFixture0.TlasResource()->GetDeviceAddress();
    const VkDeviceAddress address1 = asFixture1.TlasResource()->GetDeviceAddress();
    control.bRefit = true;
    control.pBuildFixture = &asFixture0;
    asFixture0.SetInstanceTranslationZ(2.0F);
    pOutput0->SetData(zeros, sizeof(zeros));
    builder.ImportResource("AsDoubleTLAS", asFixture0.TlasResource());
    builder.ImportResource("AsDoubleOutput", pOutput0.get());
    builder.Execute(RenderGraphExecuteInfo{.waitSemaphore = gate, .waitValue = 2});
    control.pBuildFixture = &asFixture1;
    asFixture1.SetInstanceTranslationZ(3.0F);
    pOutput1->SetData(zeros, sizeof(zeros));
    builder.ImportResource("AsDoubleTLAS", asFixture1.TlasResource());
    builder.ImportResource("AsDoubleOutput", pOutput1.get());
    builder.Execute(RenderGraphExecuteInfo{});
    SignalTimelineSemaphore(vkDevice, gate, 2);
    builder.WaitIdle();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput0, 2), reference2);
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput1, 2), reference3);
    CHECK(asFixture0.TlasResource()->GetDeviceAddress() == address0);
    CHECK(asFixture1.TlasResource()->GetDeviceAddress() == address1);
    vkDestroySemaphore(vkDevice, gate, nullptr);
}

TEST_CASE("RenderGraph acceleration structures: read-only sharing across in-flight executions is allowed",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap][InFlight]")
{
    // M6 (#400): the in-flight guard rejects rebuilds, not sharing. A structure built once and only read by two
    // overlapping executions is safe and stays allowed; each execution still gets its own root-data address and
    // its own output.
    const RayHitReference reference = CpuReferenceRayHit();
    REQUIRE(reference.bHit);

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService::Config heapConfig;
    heapConfig.accelerationSlots = 0;
    heapConfig.ringSlots = 16;
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device, heapConfig);
    const AccelerationStructureShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);
    asFixture.BuildImmediately();

    const auto makeOutput = [&graphAllocator](const char* name)
    {
        return graphAllocator.CreateBuffer(
            2 * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            GraphMemoryUsage::CpuToGpu, name, GraphBufferPool::Default);
    };
    std::unique_ptr<IGraphBuffer> pOutput0 = makeOutput("AsReadOnlyOutput0");
    std::unique_ptr<IGraphBuffer> pOutput1 = makeOutput("AsReadOnlyOutput1");
    REQUIRE(pOutput0 != nullptr);
    REQUIRE(pOutput1 != nullptr);

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource},
                               2);
    builder.ImportResource("AsReadOnlyTLAS", asFixture.TlasResource());
    builder.ImportResource("AsReadOnlyOutput", pOutput0.get());
    builder.AddNode({.nodeName = "ReadOnlyQuery",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle("AsReadOnlyTLAS"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE},
                                      {.handle = ResourceHandle("AsReadOnlyOutput"),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER}},
                     .shaderNames = {"rayQueryRoot.comp"},
                     .execute = [](RenderGraphNodeContext& context) {
                         ExecuteRootBufferRayQuery(context, ResourceHandle("AsReadOnlyTLAS"),
                                                   ResourceHandle("AsReadOnlyOutput"));
                     }});
    builder.Build();

    VkDevice vkDevice = fixture.device.GetDevice();
    VkSemaphore gate = CreateTimelineSemaphore(vkDevice, 0);
    const float zeros[2] = {0.0F, 0.0F};
    pOutput0->SetData(zeros, sizeof(zeros));
    builder.Execute(RenderGraphExecuteInfo{.waitSemaphore = gate, .waitValue = 1});
    builder.ImportResource("AsReadOnlyOutput", pOutput1.get());
    pOutput1->SetData(zeros, sizeof(zeros));
    builder.Execute(RenderGraphExecuteInfo{});
    SignalTimelineSemaphore(vkDevice, gate, 1);
    builder.WaitIdle();
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput0, 2), reference);
    CheckRayQueryRootOutput(ReadFloatBuffer(*pOutput1, 2), reference);
    vkDestroySemaphore(vkDevice, gate, nullptr);
}

TEST_CASE(
    "RenderGraph acceleration structures: a shader that uses an acceleration structure must declare its "
    "READ use",
    "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const AccelerationStructureShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.AddResource("AsUndeclaredOutput", BufferResourceDesc{.count = 2,
                                                                 .stride = sizeof(float),
                                                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                 .memoryProperties = GraphMemoryUsage::CpuToGpu});
    RenderGraphNodeCreateInfo node;
    node.nodeName = "AsUndeclaredUse";
    node.queueType = QueueType::COMPUTE;
    node.resourceUses = {{.handle = ResourceHandle("AsUndeclaredOutput"),
                          .io = ResourceIOType::WRITE,
                          .usage = ResourceUsage::STORAGE_BUFFER,
                          .kind = ResourceKind::BUFFER}};
    node.shaderNames = {"rayQueryRoot.comp"};
    node.execute = [](RenderGraphNodeContext&) {};
    CHECK_THROWS_WITH(builder.AddNode(node), ContainsSubstring("Node 'AsUndeclaredUse'") &&
                                                 ContainsSubstring("'rayQueryRoot.comp'") &&
                                                 ContainsSubstring("ACCEL_STRUCTURE READ use"));
}

TEST_CASE("RenderGraph acceleration structures: the host-owned import contract is validated by name",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // M6 (#400): the host-owned contract is checked where the graph can see it. ImportResource validates the
    // structure handle, backing buffer, backing-buffer usage bits and 256-byte-aligned device address; a structure
    // mutated after import is re-validated at Build and before recording at Execute; an AS import is kind-stable.
    const auto makeAccessor = [](VkAccelerationStructureKHR handle, VkDeviceAddress address, VkBuffer backing,
                                 VkBufferUsageFlags backingUsage)
    {
        TestAccelerationStructure accessor;
        accessor.Reset(handle, address, backing, backingUsage);
        return accessor;
    };
    const auto makeValidAccessor = [&makeAccessor]()
    {
        return makeAccessor(reinterpret_cast<VkAccelerationStructureKHR>(0x10), 0x1000,
                            reinterpret_cast<VkBuffer>(0x20), kAccelerationStructureBackingBufferUsage);
    };
    const auto makeBuildNode = []()
    {
        return RenderGraphNodeCreateInfo{.nodeName = "AsInvalidBuild",
                                         .queueType = QueueType::COMPUTE,
                                         .resourceUses = {{.handle = ResourceHandle("AsInvalidTLAS"),
                                                           .io = ResourceIOType::WRITE,
                                                           .usage = ResourceUsage::ACCEL_STRUCTURE,
                                                           .kind = ResourceKind::ACCELERATION_STRUCTURE}},
                                         .execute = [](RenderGraphNodeContext&) {}};
    };

    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const AccelerationStructureShaderSource shaderSource;
    const RenderGraphServices services{.device = &fixture.device,
                                       .resourceAllocator = &graphAllocator,
                                       .descriptorHeap = &heap,
                                       .shaderSource = &shaderSource};
    const auto kValidHandle = reinterpret_cast<VkAccelerationStructureKHR>(0x10);
    const auto kValidBacking = reinterpret_cast<VkBuffer>(0x20);

    SECTION("ImportResource rejects an invalid acceleration structure by name")
    {
        RenderGraphBuilder builder(services);
        CHECK_THROWS_WITH(
            builder.ImportResource("AsNullResource", nullptr),
            ContainsSubstring("ImportResource('AsNullResource')") && ContainsSubstring("resource is null"));

        TestAccelerationStructure misaligned =
            makeAccessor(kValidHandle, 0x204, kValidBacking, kAccelerationStructureBackingBufferUsage);
        CHECK_THROWS_WITH(builder.ImportResource("AsInvalidTLAS", &misaligned),
                          ContainsSubstring("ImportResource('AsInvalidTLAS')") &&
                              ContainsSubstring("imported an invalid acceleration structure") &&
                              ContainsSubstring("not a multiple of 256"));

        TestAccelerationStructure nullHandle =
            makeAccessor(VK_NULL_HANDLE, 0x1000, kValidBacking, kAccelerationStructureBackingBufferUsage);
        CHECK_THROWS_WITH(builder.ImportResource("AsInvalidTLAS", &nullHandle),
                          ContainsSubstring("ImportResource('AsInvalidTLAS')") && ContainsSubstring("handle is null"));

        TestAccelerationStructure noBacking =
            makeAccessor(kValidHandle, 0x1000, VK_NULL_HANDLE, kAccelerationStructureBackingBufferUsage);
        CHECK_THROWS_WITH(
            builder.ImportResource("AsInvalidTLAS", &noBacking),
            ContainsSubstring("ImportResource('AsInvalidTLAS')") && ContainsSubstring("no backing buffer"));

        TestAccelerationStructure noStorage =
            makeAccessor(kValidHandle, 0x1000, kValidBacking, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        CHECK_THROWS_WITH(builder.ImportResource("AsInvalidTLAS", &noStorage),
                          ContainsSubstring("ImportResource('AsInvalidTLAS')") &&
                              ContainsSubstring("backing buffer was created without") &&
                              ContainsSubstring("VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR"));

        TestAccelerationStructure noAddress =
            makeAccessor(kValidHandle, 0x1000, kValidBacking, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR);
        CHECK_THROWS_WITH(builder.ImportResource("AsInvalidTLAS", &noAddress),
                          ContainsSubstring("ImportResource('AsInvalidTLAS')") &&
                              ContainsSubstring("backing buffer was created without") &&
                              ContainsSubstring("VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT"));
    }

    SECTION("Build re-validates an acceleration structure mutated after import")
    {
        TestAccelerationStructure accessor = makeValidAccessor();
        RenderGraphBuilder builder(services);
        builder.ImportResource("AsInvalidTLAS", &accessor);
        accessor.Reset(kValidHandle, 0x204, kValidBacking, kAccelerationStructureBackingBufferUsage);
        builder.AddNode(makeBuildNode());
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("Node 'AsInvalidBuild'") &&
                                               ContainsSubstring("'AsInvalidTLAS'") &&
                                               ContainsSubstring("not a multiple of 256"));

        accessor = makeValidAccessor();
        RenderGraphBuilder nullHandleBuilder(services);
        nullHandleBuilder.ImportResource("AsInvalidTLAS", &accessor);
        accessor.Reset(VK_NULL_HANDLE, 0x1000, kValidBacking, kAccelerationStructureBackingBufferUsage);
        nullHandleBuilder.AddNode(makeBuildNode());
        CHECK_THROWS_WITH(nullHandleBuilder.Build(), ContainsSubstring("Node 'AsInvalidBuild'") &&
                                                         ContainsSubstring("'AsInvalidTLAS'") &&
                                                         ContainsSubstring("handle is null"));

        accessor = makeValidAccessor();
        RenderGraphBuilder usageBuilder(services);
        usageBuilder.ImportResource("AsInvalidTLAS", &accessor);
        accessor.Reset(kValidHandle, 0x1000, kValidBacking, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        usageBuilder.AddNode(makeBuildNode());
        CHECK_THROWS_WITH(usageBuilder.Build(),
                          ContainsSubstring("Node 'AsInvalidBuild'") && ContainsSubstring("'AsInvalidTLAS'") &&
                              ContainsSubstring("backing buffer was created without") &&
                              ContainsSubstring("VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR"));
    }

    SECTION("Execute re-validates an acceleration structure mutated after Build")
    {
        TestAccelerationStructure accessor = makeValidAccessor();
        RenderGraphBuilder builder(services);
        builder.ImportResource("AsInvalidTLAS", &accessor);
        builder.AddNode(makeBuildNode());
        REQUIRE_NOTHROW(builder.Build());
        accessor.Reset(kValidHandle, 0x204, kValidBacking, kAccelerationStructureBackingBufferUsage);
        CHECK_THROWS_WITH(builder.Execute(), ContainsSubstring("Node 'AsInvalidBuild'") &&
                                                 ContainsSubstring("'AsInvalidTLAS'") &&
                                                 ContainsSubstring("not a multiple of 256"));
    }

    SECTION("a structure changed after import must be re-imported before Build")
    {
        TestAccelerationStructure accessor = makeValidAccessor();
        RenderGraphBuilder builder(services);
        builder.ImportResource("AsInvalidTLAS", &accessor);
        // A recreated structure with a different handle, address and backing buffer. The fields are valid, so the
        // contract check passes; the import snapshot is what rejects the mutation without a re-import.
        accessor.Reset(reinterpret_cast<VkAccelerationStructureKHR>(0x11), 0x2000, reinterpret_cast<VkBuffer>(0x21),
                       kAccelerationStructureBackingBufferUsage);
        builder.AddNode(makeBuildNode());
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("Node 'AsInvalidBuild'") &&
                                               ContainsSubstring("'AsInvalidTLAS'") &&
                                               ContainsSubstring("changed since it was imported") &&
                                               ContainsSubstring("re-imported with ImportResource"));

        // Importing the new identity refreshes the snapshot, so the same declaration builds.
        RenderGraphBuilder reimportBuilder(services);
        reimportBuilder.ImportResource("AsInvalidTLAS", &accessor);
        reimportBuilder.AddNode(makeBuildNode());
        CHECK_NOTHROW(reimportBuilder.Build());
    }

    SECTION("a re-imported invalid structure is rejected at ImportResource and keeps the previous import")
    {
        AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);
        RenderGraphBuilder builder(services);
        DeclareRootBufferRayQueryGraph(builder, asFixture, "AsRepointedTLAS", "AsRepointedOutput");
        builder.Build();
        TestAccelerationStructure invalid =
            makeAccessor(reinterpret_cast<VkAccelerationStructureKHR>(1), 0x204, reinterpret_cast<VkBuffer>(1),
                         kAccelerationStructureBackingBufferUsage);
        CHECK_THROWS_WITH(
            builder.ImportResource("AsRepointedTLAS", &invalid),
            ContainsSubstring("ImportResource('AsRepointedTLAS')") && ContainsSubstring("not a multiple of 256"));
        CHECK(builder.ResolveResource("AsRepointedTLAS") == asFixture.TlasResource());
    }

    SECTION("an acceleration-structure import cannot be re-pointed to another resource kind")
    {
        AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);
        std::unique_ptr<IGraphBuffer> pBuffer =
            graphAllocator.CreateBuffer(sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, GraphMemoryUsage::GpuOnly,
                                        "AsKindBuffer", GraphBufferPool::Default);
        REQUIRE(pBuffer != nullptr);

        RenderGraphBuilder builder(services);
        builder.ImportResource("AsKindStable", asFixture.TlasResource());
        CHECK_THROWS_WITH(builder.ImportResource("AsKindStable", pBuffer.get()),
                          ContainsSubstring("ImportResource('AsKindStable')") &&
                              ContainsSubstring("was imported as an acceleration structure") &&
                              ContainsSubstring("cannot be re-pointed to a buffer"));
        CHECK(builder.ResolveResource("AsKindStable") == asFixture.TlasResource());

        RenderGraphBuilder reverseBuilder(services);
        reverseBuilder.ImportResource("AsKindStable", pBuffer.get());
        CHECK_THROWS_WITH(reverseBuilder.ImportResource("AsKindStable", asFixture.TlasResource()),
                          ContainsSubstring("ImportResource('AsKindStable')") &&
                              ContainsSubstring("was imported as a buffer") &&
                              ContainsSubstring("cannot be re-pointed to an acceleration structure"));
        CHECK(reverseBuilder.ResolveResource("AsKindStable") == pBuffer.get());
    }
}
