// The graph's resource/allocator boundary, exercised without the engine (#272), and the compute-only
// execution path that has no renderer in it (#54).
//
// This binary links `muyo_rg` and `muyo_device` only. It builds a device, a VMA allocator and the
// device-side graph allocator by construction, then runs a graph that owns a buffer - no
// `RenderResourceManager`, no engine resource class, no engine global. If the graph regains an engine
// dependency, this target stops linking, which is the check issue #272 asks for.
//
// The compute-only case below adds the half a renderer cannot state: a hand-built plan whose only
// segment is `COMPUTE`, no attachment and no graphics node, chained across two executions through a
// caller-owned timeline. It runs on whatever device is present - a single family takes the
// compute-on-graphics-family path, a dedicated family takes the compute queue - and the device line it
// prints records which one ran.

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "Debug.h"
#include "LibraryTestDevice.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphExecutionPlan.h"
#include "RenderGraph/RenderGraphExecutor.h"
#include "RenderGraph/RenderGraphTrace.h"
#include "TestShaderSources.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;
}  // namespace

TEST_CASE("RenderGraph standalone: a CPU node writes a graph-owned buffer", "[RenderGraph][Standalone]")
{
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);

    RenderGraphBuilder builder(RenderGraphServices{.device = &standalone.device, .resourceAllocator = &graphAllocator});

    constexpr uint32_t kExpected = 0xC0FFEEu;
    builder.AddResource("StandaloneOut", BufferResourceDesc{.count = 1,
                                                            .stride = sizeof(uint32_t),
                                                            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                            .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                            .lifetime = ResourceLifetime::Persistent});
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "WriteStandaloneOut",
                                              .queueType = QueueType::CPU,
                                              .resourceUses = {{.handle = ResourceHandle("StandaloneOut"),
                                                                .io = ResourceIOType::HOST_WRITE,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER}},
                                              .execute = [](RenderGraphNodeContext& context)
                                              {
                                                  IGraphBuffer* pBuffer =
                                                      context.GetResource<IGraphBuffer>("StandaloneOut");
                                                  REQUIRE(pBuffer != nullptr);
                                                  const uint32_t value = kExpected;
                                                  pBuffer->SetData(&value, sizeof(value));
                                              }});

    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    // Resolve through the graph's own surface: the resource is a graph-owned buffer, and the resolver
    // returns it mutable, so host readback and upload need no const_cast (#341).
    IGraphResource* pResource = builder.ResolveResource("StandaloneOut");
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
    auto* pBuffer = static_cast<IGraphBuffer*>(pResource);
    REQUIRE(pBuffer->buffer() != VK_NULL_HANDLE);
    REQUIRE(pBuffer->GetSize() == sizeof(uint32_t));
    // The graph-owned usage survives the VMA-backed allocator's translation unchanged (#293), and the
    // mapping behind it is what makes the host write above valid.
    CHECK(pBuffer->GetMemoryUsage() == GraphMemoryUsage::CpuToGpu);

    // Readback: the CPU node's upload is visible through the resolver's mutable pointer.
    const auto* pMapped = static_cast<const uint32_t*>(pBuffer->Map());
    REQUIRE(pMapped != nullptr);
    CHECK(*pMapped == kExpected);
    pBuffer->Unmap();

    // Upload: a host write through the same pointer lands in the graph-owned buffer.
    constexpr uint32_t kHostValue = 0x1234ABCDu;
    pBuffer->SetData(&kHostValue, sizeof(kHostValue));
    const auto* pHostMapped = static_cast<const uint32_t*>(pBuffer->Map());
    REQUIRE(pHostMapped != nullptr);
    CHECK(*pHostMapped == kHostValue);
    pBuffer->Unmap();
}

TEST_CASE("RenderGraph standalone: shader names on CPU and COPY nodes are rejected at AddNode",
          "[RenderGraph][Standalone][NodeShape]")
{
    // #375. The device-free rule is covered in RenderGraphNodeShapeTest; this case keeps the contract
    // observable through the public AddNode path too, where the old revision accepted the declaration (and
    // then acquired static heap descriptors for a pipeline it never created).
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);
    const RenderGraphServices services{.device = &standalone.device, .resourceAllocator = &graphAllocator};

    {
        RenderGraphBuilder builder(services);
        RenderGraphNodeCreateInfo cpu;
        cpu.nodeName = "CpuShaderNode";
        cpu.queueType = QueueType::CPU;
        cpu.shaderNames = {"ignored"};
        CHECK_THROWS_WITH(builder.AddNode(cpu), Catch::Matchers::ContainsSubstring("CPU node 'CpuShaderNode'") &&
                                                    Catch::Matchers::ContainsSubstring("creates no pipeline"));
    }
    {
        RenderGraphBuilder builder(services);
        RenderGraphNodeCreateInfo copy;
        copy.nodeName = "CopyShaderNode";
        copy.queueType = QueueType::COPY;
        copy.shaderNames = {"ignored"};
        copy.execute = [](RenderGraphNodeContext&) {};
        CHECK_THROWS_WITH(builder.AddNode(copy), Catch::Matchers::ContainsSubstring("COPY node 'CopyShaderNode'") &&
                                                     Catch::Matchers::ContainsSubstring("creates no pipeline"));
    }
}

TEST_CASE("RenderGraph standalone: a shaderless COPY node compiles and executes", "[RenderGraph][Standalone][Copy]")
{
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &standalone.device, .resourceAllocator = &graphAllocator});

    bool bExecuted = false;
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "CopyNoShader",
                                              .queueType = QueueType::COPY,
                                              .execute = [&bExecuted](RenderGraphNodeContext& context)
                                              { bExecuted = context.commandBuffer != VK_NULL_HANDLE; }});

    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    CHECK(bExecuted);
}

TEST_CASE("RenderGraph standalone: a shader node on a heap-less device is rejected at Build naming the heap",
          "[RenderGraph][Standalone][HeapFloor]")
{
    // D1/M9 (#401): the graph path is descriptor-heap-only. `StandaloneDevice` requests no device
    // extensions, so the heap extensions stay disabled even on a physical device that exposes them.
    // A shaderless COPY node builds a graph with no pipeline and still executes; a node with a shader
    // compiles a heap-flagged pipeline, so Build rejects it by node name and the missing descriptor heap
    // instead of failing later in a pipeline or descriptor call.
    StandaloneDevice standalone;
    REQUIRE_FALSE(standalone.device.IsDescriptorHeapEnabled());
    INFO("descriptor heap supported on this device: " << standalone.device.IsDescriptorHeapSupported());
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);
    const TestShaderSource shaderSource;

    {
        RenderGraphBuilder copyBuilder(
            RenderGraphServices{.device = &standalone.device, .resourceAllocator = &graphAllocator});
        bool bExecuted = false;
        copyBuilder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "CopyWithoutHeap",
                                                      .queueType = QueueType::COPY,
                                                      .execute = [&bExecuted](RenderGraphNodeContext& context)
                                                      { bExecuted = context.commandBuffer != VK_NULL_HANDLE; }});
        copyBuilder.Build();
        copyBuilder.Execute();
        copyBuilder.WaitIdle();
        CHECK(bExecuted);
    }

    {
        RenderGraphBuilder shaderBuilder(RenderGraphServices{
            .device = &standalone.device, .resourceAllocator = &graphAllocator, .shaderSource = &shaderSource});
        shaderBuilder.AddResource("HeapOut", BufferResourceDesc{.count = 1,
                                                                .stride = sizeof(uint32_t),
                                                                .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                .memoryProperties = GraphMemoryUsage::GpuOnly,
                                                                .lifetime = ResourceLifetime::Persistent});
        shaderBuilder.AddNode(RenderGraphNodeCreateInfo{
            .nodeName = "ShaderNeedsHeap",
            .queueType = QueueType::COMPUTE,
            .resourceUses = {{.handle = ResourceHandle("HeapOut"),
                              .io = ResourceIOType::WRITE,
                              .usage = ResourceUsage::STORAGE_BUFFER,
                              .kind = ResourceKind::BUFFER}},
            .shaderNames = {"plainCompute"},
            .execute = [](RenderGraphNodeContext& context) { vkCmdDispatch(context.commandBuffer, 1, 1, 1); }});
        CHECK_THROWS_WITH(shaderBuilder.Build(),
                          Catch::Matchers::ContainsSubstring("Node 'ShaderNeedsHeap'") &&
                              Catch::Matchers::ContainsSubstring("needs the descriptor heap") &&
                              Catch::Matchers::ContainsSubstring("VK_EXT_descriptor_heap") &&
                              Catch::Matchers::ContainsSubstring("VK_KHR_shader_untyped_pointers"));
    }
}

TEST_CASE("RenderGraph standalone: a graph-owned image is an IGraphImage", "[RenderGraph][Standalone]")
{
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);

    RenderGraphBuilder builder(RenderGraphServices{.device = &standalone.device, .resourceAllocator = &graphAllocator});
    builder.AddResource("StandaloneTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                              .extent = {8, 8},
                                                              .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
                                                              .lifetime = ResourceLifetime::Persistent});
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "ClearStandaloneTarget",
                                              .queueType = QueueType::CPU,
                                              .resourceUses = {{.handle = ResourceHandle("StandaloneTarget"),
                                                                .io = ResourceIOType::READ,
                                                                .usage = ResourceUsage::SAMPLED,
                                                                .kind = ResourceKind::IMAGE}},
                                              .execute = [](RenderGraphNodeContext&) {}});

    builder.Build();

    IGraphResource* pResource = builder.ResolveResource("StandaloneTarget");
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::IMAGE);
    auto* pImage = static_cast<IGraphImage*>(pResource);
    CHECK(pImage->getImage() != VK_NULL_HANDLE);
    CHECK(pImage->getView() != VK_NULL_HANDLE);
    CHECK(pImage->GetImageFormat() == VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(pImage->GetImageExtent().width == 8);
    CHECK(pImage->GetImageExtent().height == 8);
}

TEST_CASE("RenderGraph standalone: HOST_WRITE rejects usages outside the graph's host-visible promise",
          "[RenderGraph][Standalone]")
{
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);

    RenderGraphBuilder builder(RenderGraphServices{.device = &standalone.device, .resourceAllocator = &graphAllocator});

    // The two-value allowlist is checked before anything is allocated, so a declaration outside it is
    // rejected with the values a caller has to use instead.
    auto addHostWriteAndExpectRejection = [&builder](const std::string& handle, GraphMemoryUsage usage)
    {
        builder.AddResource(handle, BufferResourceDesc{.count = 1,
                                                       .stride = sizeof(uint32_t),
                                                       .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                       .memoryProperties = usage,
                                                       .lifetime = ResourceLifetime::Persistent});
        CHECK_THROWS_WITH(
            builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "HostWrite" + handle,
                                                      .queueType = QueueType::CPU,
                                                      .resourceUses = {{.handle = ResourceHandle(handle),
                                                                        .io = ResourceIOType::HOST_WRITE,
                                                                        .usage = ResourceUsage::STORAGE_BUFFER,
                                                                        .kind = ResourceKind::BUFFER}},
                                                      .execute = [](RenderGraphNodeContext&) {}}),
            Catch::Matchers::ContainsSubstring("graph's host-visible usages") &&
                Catch::Matchers::ContainsSubstring("GraphMemoryUsage::CpuToGpu") &&
                Catch::Matchers::ContainsSubstring("GraphMemoryUsage::CpuOnly"));
    };

    addHostWriteAndExpectRejection("GpuOut", GraphMemoryUsage::GpuOnly);
    // GpuToCpu is rejected as well, even though the VMA-backed allocator maps it to a mode that guarantees
    // HOST_VISIBLE: the graph's two-value promise is narrower than the allocator's mapping (#370 review A1).
    addHostWriteAndExpectRejection("ReadbackOut", GraphMemoryUsage::GpuToCpu);
}

TEST_CASE("RenderGraph standalone: FreeBuffer leaves the buffer and memory block null",
          "[RenderGraph][Standalone][Allocator]")
{
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);
    RenderGraph::IGraphResourceAllocator& allocator = graphAllocator;

    VkBuffer buffer = VK_NULL_HANDLE;
    GraphMemoryBlock memory;
    allocator.AllocateBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, GraphMemoryUsage::CpuToGpu, buffer, memory);
    REQUIRE(buffer != VK_NULL_HANDLE);
    REQUIRE_FALSE(memory.IsNull());

    allocator.FreeBuffer(buffer, memory);
    CHECK(memory.IsNull());
    CHECK(buffer == VK_NULL_HANDLE);
}

TEST_CASE("RenderDevice: two devices and their allocators coexist", "[RenderDevice][Standalone]")
{
    // The device layer has no process-wide device or allocator, so two independently constructed devices
    // and their own VMA allocators must be able to allocate and map memory in the same process (#324).
    StandaloneDevice first;
    StandaloneDevice second;
    REQUIRE(first.device.GetDevice() != VK_NULL_HANDLE);
    REQUIRE(second.device.GetDevice() != VK_NULL_HANDLE);
    CHECK(first.device.GetDevice() != second.device.GetDevice());

    VkGraphResourceAllocator firstAllocator(first.device, first.allocator);
    VkGraphResourceAllocator secondAllocator(second.device, second.allocator);

    VkBuffer firstBuffer = VK_NULL_HANDLE;
    GraphMemoryBlock firstMemory;
    VkBuffer secondBuffer = VK_NULL_HANDLE;
    GraphMemoryBlock secondMemory;
    firstAllocator.AllocateBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, GraphMemoryUsage::CpuToGpu, firstBuffer,
                                  firstMemory);
    secondAllocator.AllocateBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, GraphMemoryUsage::CpuToGpu, secondBuffer,
                                   secondMemory);
    REQUIRE(firstBuffer != VK_NULL_HANDLE);
    REQUIRE(secondBuffer != VK_NULL_HANDLE);
    REQUIRE_FALSE(firstMemory.IsNull());
    REQUIRE_FALSE(secondMemory.IsNull());

    void* pFirst = firstAllocator.MapMemory(firstMemory, 0);
    void* pSecond = secondAllocator.MapMemory(secondMemory, 0);
    REQUIRE(pFirst != nullptr);
    REQUIRE(pSecond != nullptr);
    const uint32_t firstValue = 0x11111111u;
    const uint32_t secondValue = 0x22222222u;
    std::memcpy(pFirst, &firstValue, sizeof(firstValue));
    std::memcpy(pSecond, &secondValue, sizeof(secondValue));
    CHECK(*static_cast<const uint32_t*>(pFirst) == firstValue);
    CHECK(*static_cast<const uint32_t*>(pSecond) == secondValue);
    firstAllocator.UnmapMemory(firstMemory);
    secondAllocator.UnmapMemory(secondMemory);

    firstAllocator.FreeBuffer(firstBuffer, firstMemory);
    secondAllocator.FreeBuffer(secondBuffer, secondMemory);
}

TEST_CASE("Device handles: VkMemoryAllocator frees leave both handles null", "[Device][Handles][Allocator]")
{
    StandaloneDevice standalone;
    VkMemoryAllocator& memory = standalone.allocator;

    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation bufferAllocation = VK_NULL_HANDLE;
    memory.AllocateBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU, buffer,
                          bufferAllocation);
    REQUIRE(buffer != VK_NULL_HANDLE);
    REQUIRE(bufferAllocation != VK_NULL_HANDLE);
    memory.FreeBuffer(buffer, bufferAllocation);
    CHECK(buffer == VK_NULL_HANDLE);
    CHECK(bufferAllocation == VK_NULL_HANDLE);

    // An unbound buffer is freed with a null allocation; the buffer handle is still cleared.
    VkBuffer unbound = VK_NULL_HANDLE;
    memory.CreateUnboundBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, unbound);
    REQUIRE(unbound != VK_NULL_HANDLE);
    VmaAllocation noAllocation = VK_NULL_HANDLE;
    memory.FreeBuffer(unbound, noAllocation);
    CHECK(unbound == VK_NULL_HANDLE);
    CHECK(noAllocation == VK_NULL_HANDLE);

    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent.width = 8;
    imageInfo.extent.height = 8;
    imageInfo.extent.depth = 1;
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation imageAllocation = VK_NULL_HANDLE;
    memory.AllocateImage(&imageInfo, VMA_MEMORY_USAGE_GPU_ONLY, image, imageAllocation);
    REQUIRE(image != VK_NULL_HANDLE);
    REQUIRE(imageAllocation != VK_NULL_HANDLE);
    memory.FreeImage(image, imageAllocation);
    CHECK(image == VK_NULL_HANDLE);
    CHECK(imageAllocation == VK_NULL_HANDLE);

    VkBuffer forRequirements = VK_NULL_HANDLE;
    memory.CreateUnboundBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, forRequirements);
    const VkMemoryRequirements requirements = memory.QueryBufferRequirements(forRequirements);
    VmaAllocation block = memory.AllocateAliasingBlock(requirements, VMA_MEMORY_USAGE_GPU_ONLY);
    REQUIRE(block != VK_NULL_HANDLE);
    VmaAllocation noMemory = VK_NULL_HANDLE;
    memory.FreeBuffer(forRequirements, noMemory);
    memory.FreeAliasingBlock(block);
    CHECK(block == VK_NULL_HANDLE);

    // A null block is ignored, and the other null-handle free is a no-op.
    memory.FreeAliasingBlock(block);
    CHECK(block == VK_NULL_HANDLE);
    VkBuffer noBuffer = VK_NULL_HANDLE;
    VmaAllocation noBlock = VK_NULL_HANDLE;
    memory.FreeBuffer(noBuffer, noBlock);
    CHECK(noBuffer == VK_NULL_HANDLE);
    CHECK(noBlock == VK_NULL_HANDLE);
    VkImage noImage = VK_NULL_HANDLE;
    memory.FreeImage(noImage, noBlock);
    CHECK(noImage == VK_NULL_HANDLE);
    CHECK(noBlock == VK_NULL_HANDLE);
}

TEST_CASE("RenderGraph standalone: FreeAliasingBlock leaves the memory block null",
          "[RenderGraph][Standalone][Allocator]")
{
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);
    RenderGraph::IGraphResourceAllocator& allocator = graphAllocator;

    VkBuffer buffer = allocator.CreateUnboundBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    REQUIRE(buffer != VK_NULL_HANDLE);
    const VkMemoryRequirements requirements = allocator.QueryBufferRequirements(buffer);
    GraphMemoryBlock block = allocator.AllocateAliasingBlock(requirements, GraphMemoryUsage::GpuOnly);
    REQUIRE_FALSE(block.IsNull());

    allocator.DestroyUnboundBuffer(buffer);
    allocator.FreeAliasingBlock(block);
    CHECK(block.IsNull());

    // A null block is ignored, so the now-cleared handle can be passed again.
    allocator.FreeAliasingBlock(block);
    CHECK(block.IsNull());
}

TEST_CASE("Device handles: Free*CommandBuffer leaves the command buffer null", "[Device][Handles]")
{
    ValidatedDevice standalone;
    VkRenderDevice& device = standalone.device;

    VkCommandBuffer staticPrimary = device.AllocateStaticPrimaryCommandbuffer();
    REQUIRE(staticPrimary != VK_NULL_HANDLE);
    device.FreeStaticPrimaryCommandbuffer(staticPrimary);
    CHECK(staticPrimary == VK_NULL_HANDLE);

    VkCommandBuffer reusable = device.AllocateReusablePrimaryCommandbuffer();
    REQUIRE(reusable != VK_NULL_HANDLE);
    device.FreeReusablePrimaryCommandbuffer(reusable);
    CHECK(reusable == VK_NULL_HANDLE);

    VkCommandBuffer immediate = device.AllocateImmediateCommandBuffer();
    REQUIRE(immediate != VK_NULL_HANDLE);
    device.FreeImmediateCommandBuffer(immediate);
    CHECK(immediate == VK_NULL_HANDLE);

    if (device.GetComputeQueueFamily() != UINT32_MAX)
    {
        VkCommandBuffer compute = device.AllocateComputeCommandBuffer();
        REQUIRE(compute != VK_NULL_HANDLE);
        device.FreeComputeCommandBuffer(compute);
        CHECK(compute == VK_NULL_HANDLE);
    }

    // A null handle is ignored, so a cleared command buffer can be passed back to any Free*.
    VkCommandBuffer alreadyNull = VK_NULL_HANDLE;
    device.FreeStaticPrimaryCommandbuffer(alreadyNull);
    device.FreeReusablePrimaryCommandbuffer(alreadyNull);
    device.FreeImmediateCommandBuffer(alreadyNull);
    device.FreeComputeCommandBuffer(alreadyNull);
    CHECK(alreadyNull == VK_NULL_HANDLE);
}

namespace
{
/// Begin and end every command buffer of a slot, so the plan can be submitted with no work in it.
void RecordEmptyCommandBuffers(const RenderGraphExecutor::ExecutionSlot& slot)
{
    for (VkCommandBuffer cmdBuf : slot.segmentCommandBuffers)
    {
        VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_ASSERT(vkBeginCommandBuffer(cmdBuf, &beginInfo));
        VK_ASSERT(vkEndCommandBuffer(cmdBuf));
    }
}

/// @return A caller-owned timeline semaphore starting at `initialValue`.
VkSemaphore CreateTimeline(VkDevice device, uint64_t initialValue)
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
}  // namespace

TEST_CASE("RenderGraph standalone: a COMPUTE-only plan chains two executions through a caller-owned timeline",
          "[RenderGraph][Standalone][ComputeOnly]")
{
    // Issue #54's in-tree statement that the execution path needs no renderer. The plan is built by hand,
    // so the case depends on neither a builder nor a topology: one segment, scheduled on the compute
    // queue, with no node, no colour attachment and no resource. That is a plan and a timeline rather
    // than a fixture, and it holds on a device with a dedicated compute family and on one without.
    ValidatedDevice standalone;
    VkRenderDevice& renderDevice = standalone.device;

    // State the validation claim instead of assuming it. With the layer and messenger installed a
    // validation ERROR aborts the run, so a green run is a validation-clean run in Debug and Release.
    REQUIRE(renderDevice.IsValidationLayerEnabled());
    REQUIRE(renderDevice.HasDebugMessenger());

    RenderGraphExecutionPlan plan;
    plan.segments = {{QueueType::COMPUTE, 0, 1}};
    REQUIRE(plan.GetSegmentCount() == 1);
    CHECK(plan.segments[0].queueType == QueueType::COMPUTE);
    CHECK(plan.GetTransferCount() == 0);
    CHECK(plan.cpuNodes.empty());

    // No graphics-family assumption: the compute queue key resolves to the compute family, which is the
    // graphics family on a single-family device and a separate family where one exists. Both topologies
    // run this case; the [test device] line says which one did.
    const RenderGraphQueueFamilies families{renderDevice.GetGraphicsQueueFamily(),
                                            renderDevice.GetComputeQueueFamily()};
    CHECK(GetQueueFamilyForQueueType(QueueType::COMPUTE, families) == renderDevice.GetComputeQueueFamily());
    REQUIRE(renderDevice.GetComputeQueue() != VK_NULL_HANDLE);

    // Two in-flight slots, so the second execution is accepted while the first is still outstanding.
    // One slot is the documented backpressure path and would make the second AcquireSlot wait for the
    // first to complete, which is exactly the serialisation this case exists to rule out.
    RenderGraphExecutor executor(&renderDevice, 2);
    REQUIRE(executor.GetInFlightCount() == 2);
    CHECK(executor.GetQueueForType(QueueType::COMPUTE) == renderDevice.GetComputeQueue());

    VkDevice device = renderDevice.GetDevice();
    // Caller-owned timelines. `gate` keeps the first execution outstanding until the test releases it;
    // `chain` is the timeline the two executions are chained through - the first signals it, the second
    // waits on it - and neither belongs to the executor.
    VkSemaphore gate = CreateTimeline(device, 0);
    VkSemaphore chain = CreateTimeline(device, 0);
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence firstDone = VK_NULL_HANDLE;
    VkFence secondDone = VK_NULL_HANDLE;
    VK_ASSERT(vkCreateFence(device, &fenceInfo, nullptr, &firstDone));
    VK_ASSERT(vkCreateFence(device, &fenceInfo, nullptr, &secondDone));

    // Execution 1: waits on the caller's gate, signals the chain at value 1 and its own fence.
    const RenderGraphExecutor::ExecutionSlot first = executor.AcquireSlot(plan);
    RecordEmptyCommandBuffers(first);
    executor.Submit(plan, first,
                    RenderGraphExecuteInfo{.waitSemaphore = gate,
                                           .waitValue = 1,
                                           .signalSemaphore = chain,
                                           .signalValue = 1,
                                           .signalFence = firstDone});

    // Execution 2 is submitted without waiting for the first, and waits on the chain at value 2 - a
    // value the first execution does not signal. That is what separates "chained through the caller's
    // timeline" from "waits for the previous execution to finish": the first can complete and signal 1,
    // and the second must still be outstanding because 2 has not been reached.
    const RenderGraphExecutor::ExecutionSlot second = executor.AcquireSlot(plan);
    RecordEmptyCommandBuffers(second);
    executor.Submit(plan, second,
                    RenderGraphExecuteInfo{.waitSemaphore = chain, .waitValue = 2, .signalFence = secondDone});

    // Work outstanding, with both submissions made: the gate is uncrossed, so the first cannot have
    // completed, and the second was accepted before it did.
    uint64_t gateValue = 0;
    VK_ASSERT(vkGetSemaphoreCounterValue(device, gate, &gateValue));
    CHECK(gateValue == 0);
    CHECK(vkGetFenceStatus(device, firstDone) == VK_NOT_READY);
    // 100 ms is several orders of magnitude longer than an empty submission takes, so a dropped wait
    // signals the second fence well within it and this check fails. A zero timeout would be satisfied
    // by ordinary submit latency and prove nothing.
    CHECK(vkWaitForFences(device, 1, &secondDone, VK_TRUE, 100'000'000) == VK_TIMEOUT);

    // Release the gate. Execution 1 completes and signals the chain at 1; execution 2 waits for 2, so it
    // is still outstanding even though the first has finished.
    VkSemaphoreSignalInfo signalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    signalInfo.semaphore = gate;
    signalInfo.value = 1;
    VK_ASSERT(vkSignalSemaphore(device, &signalInfo));
    REQUIRE(vkWaitForFences(device, 1, &firstDone, VK_TRUE, 5'000'000'000) == VK_SUCCESS);

    uint64_t chainValue = 0;
    VK_ASSERT(vkGetSemaphoreCounterValue(device, chain, &chainValue));
    CHECK(chainValue == 1);
    CHECK(vkWaitForFences(device, 1, &secondDone, VK_TRUE, 100'000'000) == VK_TIMEOUT);

    // The caller advances the chain past the value the second execution waits for, and it completes.
    signalInfo.semaphore = chain;
    signalInfo.value = 2;
    VK_ASSERT(vkSignalSemaphore(device, &signalInfo));
    REQUIRE(vkWaitForFences(device, 1, &secondDone, VK_TRUE, 5'000'000'000) == VK_SUCCESS);

    executor.WaitIdle();

    vkDestroyFence(device, firstDone, nullptr);
    vkDestroyFence(device, secondDone, nullptr);
    vkDestroySemaphore(device, gate, nullptr);
    vkDestroySemaphore(device, chain, nullptr);
}

TEST_CASE("RenderGraph standalone: optional rasterization features report what the device enabled",
          "[RenderGraph][Standalone]")
{
    ValidatedDevice fixture;
    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(fixture.device.GetPhysicalDevice(), &supported);
    INFO("supported: depthClamp=" << supported.features.depthClamp
                                  << ", fillModeNonSolid=" << supported.features.fillModeNonSolid
                                  << ", sampleRateShading=" << supported.features.sampleRateShading
                                  << ", independentBlend=" << supported.features.independentBlend << ", logicOp="
                                  << supported.features.logicOp << ", dualSrcBlend=" << supported.features.dualSrcBlend
                                  << ", depthBiasClamp=" << supported.features.depthBiasClamp);
    CHECK(fixture.device.IsDepthClampEnabled() == (supported.features.depthClamp == VK_TRUE));
    CHECK(fixture.device.IsFillModeNonSolidEnabled() == (supported.features.fillModeNonSolid == VK_TRUE));
    CHECK(fixture.device.IsSampleRateShadingEnabled() == (supported.features.sampleRateShading == VK_TRUE));
    CHECK(fixture.device.IsIndependentBlendEnabled() == (supported.features.independentBlend == VK_TRUE));
    CHECK(fixture.device.IsLogicOpEnabled() == (supported.features.logicOp == VK_TRUE));
    CHECK(fixture.device.IsDualSrcBlendEnabled() == (supported.features.dualSrcBlend == VK_TRUE));
    CHECK(fixture.device.IsDepthBiasClampEnabled() == (supported.features.depthBiasClamp == VK_TRUE));
}

TEST_CASE("RenderGraph standalone: an aliased transient waits for the previous slot occupant",
          "[RenderGraph][Standalone][Aliasing]")
{
    // #366. Two transients with disjoint live ranges are placed in one slot; the second's first use must
    // wait for the first's last use. Before the fix the first-use barrier sourced from TOP_OF_PIPE, whose
    // first synchronization scope is empty, so the two could overlap. A third, host-written transient must
    // not share a slot at all: host writes run before the submission's GPU work, so no device barrier can
    // order an earlier member's GPU use before a later member's host write.
    ValidatedGraphDevice standalone;
    REQUIRE(standalone.bAllocatorReady);
    REQUIRE(standalone.device.IsValidationLayerEnabled());
    REQUIRE(standalone.device.HasDebugMessenger());
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);

    RenderGraphBuilder builder(RenderGraphServices{.device = &standalone.device, .resourceAllocator = &graphAllocator});

    constexpr size_t kWordCount = 64;
    constexpr VkDeviceSize kCopySize = kWordCount * sizeof(uint32_t);
    constexpr VkBufferUsageFlags kUsage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    constexpr uint32_t kFirstFill = 0xA1A1A1A1u;
    constexpr uint32_t kSecondFill = 0xB2B2B2B2u;
    constexpr uint32_t kHostFill = 0xC3C3C3C3u;

    const auto transientDesc = BufferResourceDesc{.count = kWordCount,
                                                  .stride = sizeof(uint32_t),
                                                  .usage = kUsage,
                                                  .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                  .lifetime = ResourceLifetime::Transient};
    const auto sinkDesc = BufferResourceDesc{.count = kWordCount,
                                             .stride = sizeof(uint32_t),
                                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                             .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                             .lifetime = ResourceLifetime::Persistent};

    builder.AddResource("First", transientDesc);
    builder.AddResource("Second", transientDesc);
    builder.AddResource("HostTransient", transientDesc);
    builder.AddResource("FirstSink", sinkDesc);
    builder.AddResource("HostSink", sinkDesc);

    const auto use = [](const char* handle, ResourceIOType io, ResourceUsage usage)
    { return ResourceUse{.handle = ResourceHandle(handle), .io = io, .usage = usage, .kind = ResourceKind::BUFFER}; };

    // A's live range is [A_Fill, A_Read]; B's first use follows it. The names and the two dependencies make
    // the topological order deterministic: A_Fill, A_Read, B_Fill, C_HostWrite, C_Read.
    builder.AddNode({.nodeName = "A_Fill",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {use("First", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
                     .execute = [kCopySize, kFirstFill](RenderGraphNodeContext& context)
                     {
                         auto* pFirst = context.GetResource<IGraphBuffer>("First");
                         REQUIRE(pFirst != nullptr);
                         vkCmdFillBuffer(context.commandBuffer, pFirst->buffer(), 0, kCopySize, kFirstFill);
                     }});
    builder.AddNode({.nodeName = "A_Read",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {use("First", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                                      use("FirstSink", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
                     .execute = [kCopySize](RenderGraphNodeContext& context)
                     {
                         auto* pFirst = context.GetResource<IGraphBuffer>("First");
                         auto* pSink = context.GetResource<IGraphBuffer>("FirstSink");
                         REQUIRE(pFirst != nullptr);
                         REQUIRE(pSink != nullptr);
                         VkBufferCopy copy{};
                         copy.srcOffset = 0;
                         copy.dstOffset = 0;
                         copy.size = kCopySize;
                         vkCmdCopyBuffer(context.commandBuffer, pFirst->buffer(), pSink->buffer(), 1, &copy);
                     }});
    builder.AddNode({.nodeName = "B_Fill",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {use("Second", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
                     .execute = [kCopySize, kSecondFill](RenderGraphNodeContext& context)
                     {
                         auto* pSecond = context.GetResource<IGraphBuffer>("Second");
                         REQUIRE(pSecond != nullptr);
                         vkCmdFillBuffer(context.commandBuffer, pSecond->buffer(), 0, kCopySize, kSecondFill);
                     }});
    // C is host-written before any GPU work is submitted. Its slot must be its own, so A_Fill/B_Fill cannot
    // overwrite the bytes C_HostWrite wrote before C_Read reads them.
    builder.AddNode({.nodeName = "C_HostWrite",
                     .queueType = QueueType::CPU,
                     .resourceUses = {use("HostTransient", ResourceIOType::HOST_WRITE, ResourceUsage::STORAGE_BUFFER)},
                     .execute = [kHostFill, kWordCount](RenderGraphNodeContext& context)
                     {
                         auto* pHost = context.GetResource<IGraphBuffer>("HostTransient");
                         REQUIRE(pHost != nullptr);
                         auto* pWords = static_cast<uint32_t*>(pHost->Map());
                         REQUIRE(pWords != nullptr);
                         for (size_t i = 0; i < kWordCount; ++i)
                         {
                             pWords[i] = kHostFill;
                         }
                         pHost->Unmap();
                     }});
    builder.AddNode({.nodeName = "C_Read",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {use("HostTransient", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                                      use("HostSink", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
                     .execute = [kCopySize](RenderGraphNodeContext& context)
                     {
                         auto* pHost = context.GetResource<IGraphBuffer>("HostTransient");
                         auto* pSink = context.GetResource<IGraphBuffer>("HostSink");
                         REQUIRE(pHost != nullptr);
                         REQUIRE(pSink != nullptr);
                         VkBufferCopy copy{};
                         copy.srcOffset = 0;
                         copy.dstOffset = 0;
                         copy.size = kCopySize;
                         vkCmdCopyBuffer(context.commandBuffer, pHost->buffer(), pSink->buffer(), 1, &copy);
                     }});

    builder.AddDependency("A_Fill", "A_Read");
    builder.AddDependency("A_Read", "B_Fill");
    builder.AddDependency("C_HostWrite", "C_Read");

    REQUIRE(builder.GetExecutionOrder() ==
            std::vector<std::string>{"A_Fill", "A_Read", "B_Fill", "C_HostWrite", "C_Read"});

    RenderGraphTrace captured;
    bool bCaptured = false;
    builder.SetTraceSink(
        [&](RenderGraphTrace trace)
        {
            captured = std::move(trace);
            bCaptured = true;
        });
    builder.Build();

    // The planner must put First and Second at one offset and keep HostTransient out of that slot. Pre-fix
    // HostTransient was shareable too, so all three landed in one slot and B_Fill overwrote host content.
    const TransientMemoryPlan& plan = builder.GetTransientMemoryPlan();
    const auto slotOf = [](const TransientMemoryPlan& memoryPlan, const ResourceHandle& handle)
    {
        for (size_t block = 0; block < memoryPlan.blocks.size(); ++block)
        {
            for (size_t slot = 0; slot < memoryPlan.blocks[block].slots.size(); ++slot)
            {
                for (const ResourceHandle& member : memoryPlan.blocks[block].slots[slot].members)
                {
                    if (member == handle) return std::pair<size_t, size_t>(block, slot);
                }
            }
        }
        return std::pair<size_t, size_t>(memoryPlan.blocks.size(), memoryPlan.blocks.size());
    };
    const std::pair<size_t, size_t> firstSlot = slotOf(plan, "First");
    const std::pair<size_t, size_t> secondSlot = slotOf(plan, "Second");
    const std::pair<size_t, size_t> hostSlot = slotOf(plan, "HostTransient");
    REQUIRE(firstSlot.first < plan.blocks.size());
    CHECK(plan.SlotCount() == 2);
    CHECK(firstSlot == secondSlot);
    CHECK(hostSlot != firstSlot);
    CHECK(plan.blocks[firstSlot.first].slots[firstSlot.second].members.size() == 2);
    CHECK(plan.blocks[hostSlot.first].slots[hostSlot.second].members.size() == 1);
    INFO("First slot " << firstSlot.first << ":" << firstSlot.second << ", Second slot " << secondSlot.first << ":"
                       << secondSlot.second << ", HostTransient slot " << hostSlot.first << ":" << hostSlot.second);

    builder.Execute();
    builder.WaitIdle();
    REQUIRE(bCaptured);

    // Second's first-use barrier must name First's last use (the transfer read) in its source scope. A
    // TOP_OF_PIPE/NONE source is the pre-fix bug: the first synchronization scope is empty, so Second's fill
    // does not wait for First's read.
    const TraceBarrier* pSecondBarrier = nullptr;
    for (const TraceSegment& segment : captured.segments)
    {
        for (const TraceBarrier& barrier : segment.barriers)
        {
            if (barrier.resource == "Second" && barrier.dstAccess.find("TRANSFER_WRITE") != std::string::npos)
            {
                pSecondBarrier = &barrier;
            }
        }
    }
    REQUIRE(pSecondBarrier != nullptr);
    INFO("Second barrier source: " << pSecondBarrier->srcStage << " / " << pSecondBarrier->srcAccess);
    CHECK(pSecondBarrier->srcStage.find("TRANSFER") != std::string::npos);
    CHECK(pSecondBarrier->srcAccess.find("TRANSFER_READ") != std::string::npos);

    // Content: FirstSink holds First's fill (so First was read before B overwrote its bytes), Second holds its
    // own fill, and HostSink holds the host-written value (so HostTransient did not share First/Second's slot).
    const auto resolveBuffer = [&builder](const ResourceHandle& handle) -> IGraphBuffer*
    {
        // #369 made ResolveResource return a mutable resource for host upload/readback; no const_cast needed.
        IGraphResource* pResource = builder.ResolveResource(handle);
        REQUIRE(pResource != nullptr);
        REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
        return static_cast<IGraphBuffer*>(pResource);
    };
    const auto readBack = [kWordCount](IGraphBuffer& buffer)
    {
        auto* pWords = static_cast<uint32_t*>(buffer.Map());
        REQUIRE(pWords != nullptr);
        std::vector<uint32_t> words(kWordCount, 0);
        std::memcpy(words.data(), pWords, words.size() * sizeof(uint32_t));
        buffer.Unmap();
        return words;
    };

    for (const uint32_t value : readBack(*resolveBuffer("FirstSink")))
    {
        CHECK(value == kFirstFill);
    }
    for (const uint32_t value : readBack(*resolveBuffer("Second")))
    {
        CHECK(value == kSecondFill);
    }
    for (const uint32_t value : readBack(*resolveBuffer("HostSink")))
    {
        CHECK(value == kHostFill);
    }
}

TEST_CASE("RenderGraph standalone: a CPU node reading a GPU-written transient is rejected", "[RenderGraph][Standalone]")
{
    // #379: CPU nodes run host-side before any GPU segment is submitted, so a CPU read of a transient a
    // GPU node wrote would take whatever the memory happens to hold. The node names sort so the
    // topological order puts the GPU writer first - that is the order in which the broken read is
    // visible; in the other order the older check already names the read.
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &standalone.device, .resourceAllocator = &graphAllocator});

    builder.AddResource("GpuFillTransient", BufferResourceDesc{.count = 1,
                                                               .stride = sizeof(uint32_t),
                                                               .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                               .memoryProperties = GraphMemoryUsage::GpuOnly,
                                                               .lifetime = ResourceLifetime::Transient});
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "AComputeFill",
                                              .queueType = QueueType::COMPUTE,
                                              .resourceUses = {{.handle = ResourceHandle("GpuFillTransient"),
                                                                .io = ResourceIOType::WRITE,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER}},
                                              .execute = [](RenderGraphNodeContext&) {}});
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BHostRead",
                                              .queueType = QueueType::CPU,
                                              .resourceUses = {{.handle = ResourceHandle("GpuFillTransient"),
                                                                .io = ResourceIOType::READ,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER}},
                                              .execute = [](RenderGraphNodeContext&) {}});

    CHECK_THROWS_WITH(builder.Build(), Catch::Matchers::ContainsSubstring("Node 'BHostRead'") &&
                                           Catch::Matchers::ContainsSubstring("GpuFillTransient") &&
                                           Catch::Matchers::ContainsSubstring("after a GPU node wrote it"));
}

TEST_CASE("RenderGraph standalone: an imported use re-pointed to a different kind is rejected at Execute",
          "[RenderGraph][Standalone]")
{
    // #382: ImportResource may re-point a handle between Build and Execute without a rebuild (#83). The
    // compiled uses still declare the kind AddNode validated, and every Execute-time validator resolves
    // the handle through that declaration - a use declared as a buffer but re-pointed to an image would
    // inspect the wrong object or be skipped silently. The kind check runs before any of them.
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &standalone.device, .resourceAllocator = &graphAllocator});

    auto pBuffer =
        graphAllocator.CreateBuffer(sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, GraphMemoryUsage::CpuToGpu,
                                    "KindRepointedBuffer", GraphBufferPool::Default);
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {4, 4, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    auto pImage = graphAllocator.CreateImage(imageInfo, GraphMemoryUsage::GpuOnly, "KindRepointedImage");
    REQUIRE(pBuffer != nullptr);
    REQUIRE(pImage != nullptr);

    builder.ImportResource("KindRepointed", pBuffer.get());
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "KindSink",
                                              .queueType = QueueType::COMPUTE,
                                              .resourceUses = {{.handle = ResourceHandle("KindRepointed"),
                                                                .io = ResourceIOType::WRITE,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER}},
                                              .execute = [](RenderGraphNodeContext&) {}});
    REQUIRE_NOTHROW(builder.Build());

    // Re-point the handle to the image without rebuilding (#83): the compiled use still declares BUFFER.
    builder.ImportResource("KindRepointed", pImage.get());
    CHECK_THROWS_WITH(builder.Execute(RenderGraphExecuteInfo{}),
                      Catch::Matchers::ContainsSubstring("KindRepointed") &&
                          Catch::Matchers::ContainsSubstring("as a buffer") &&
                          Catch::Matchers::ContainsSubstring("imported as an image"));
}
