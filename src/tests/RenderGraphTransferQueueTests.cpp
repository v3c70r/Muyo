// M11 (#403): transfer-capable upload/readback queue and topology.
//
// Device cases for the transfer queue selected by queue flags: the topology report, COPY work on the
// selected queue, a streaming upload that runs while graphics work is gated, the same-family execution-order
// wait between compute and transfer queues, cross-execution ownership, and the topology-specific rows
// (dedicated transfer-only family, single-family fallback) that skip loudly when the machine does not
// provide them.

#include <algorithm>
#include <array>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "Debug.h"
#include "LibraryTestDevice.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphExecutionPlan.h"
#include "RenderGraph/RenderGraphExecutor.h"
#include "RenderGraph/RenderGraphTrace.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;

/// A buffer use for a transfer-role buffer.
ResourceUse BufferUse(const char* handle, ResourceIOType io, ResourceUsage usage)
{
    return ResourceUse{.handle = ResourceHandle(handle), .io = io, .usage = usage, .kind = ResourceKind::BUFFER};
}

/// A graph-owned host-visible buffer declaration.
BufferResourceDesc HostBufferDesc(VkDeviceSize bytes, VkBufferUsageFlags extraUsage = 0)
{
    return BufferResourceDesc{.count = bytes / sizeof(uint32_t),
                              .stride = sizeof(uint32_t),
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | extraUsage,
                              .memoryProperties = GraphMemoryUsage::CpuToGpu,
                              .lifetime = ResourceLifetime::Persistent};
}

/// A graph-owned device-local buffer declaration.
BufferResourceDesc DeviceBufferDesc(VkDeviceSize bytes)
{
    return BufferResourceDesc{.count = bytes / sizeof(uint32_t),
                              .stride = sizeof(uint32_t),
                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              .memoryProperties = GraphMemoryUsage::GpuOnly,
                              .lifetime = ResourceLifetime::Persistent};
}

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

void SignalTimeline(VkDevice device, VkSemaphore semaphore, uint64_t value)
{
    VkSemaphoreSignalInfo signalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    signalInfo.semaphore = semaphore;
    signalInfo.value = value;
    VK_ASSERT(vkSignalSemaphore(device, &signalInfo));
}

/// Polls a mapped uint32 until it equals `expected`, or returns false at the timeout.
bool WaitForMappedValue(const volatile uint32_t* pWords, std::size_t count, uint32_t expected,
                        std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        bool bAllMatch = true;
        for (std::size_t i = 0; i < count; ++i)
        {
            if (pWords[i] != expected)
            {
                bAllMatch = false;
                break;
            }
        }
        if (bAllMatch) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

/// @return The segment containing compiled node `nodeName`.
const RenderGraphQueueSegment* SegmentForNode(const RenderGraphBuilder& builder, const std::string& nodeName)
{
    const std::vector<CompiledRenderGraphNode>& nodes = builder.GetCompiledGraph().GetNodes();
    const auto it = std::find_if(nodes.begin(), nodes.end(),
                                 [&nodeName](const CompiledRenderGraphNode& node) { return node.name == nodeName; });
    if (it == nodes.end()) return nullptr;
    const std::size_t index = static_cast<std::size_t>(std::distance(nodes.begin(), it));
    for (const RenderGraphQueueSegment& segment : builder.GetExecutionPlan().segments)
    {
        if (index >= segment.begin && index < segment.end) return &segment;
    }
    return nullptr;
}

/// @return True when the barrier is a release/acquire for `handle` between the two given families.
bool HasFamilyTransferBarrier(const RenderGraphTrace& trace, const ResourceHandle& handle, uint32_t srcFamily,
                              uint32_t dstFamily)
{
    for (const TraceSegment& segment : trace.segments)
    {
        for (const TraceBarrier& barrier : segment.barriers)
        {
            if (barrier.resource == handle && barrier.srcFamily == srcFamily && barrier.dstFamily == dstFamily)
            {
                return true;
            }
        }
    }
    return false;
}

/// @return True when any barrier in `segmentIndex` for `handle` names a queue-family handover.
bool SegmentHasFamilyBarrierFor(const RenderGraphTrace& trace, std::size_t segmentIndex, const ResourceHandle& handle)
{
    if (segmentIndex >= trace.segments.size()) return false;
    for (const TraceBarrier& barrier : trace.segments[segmentIndex].barriers)
    {
        if (barrier.resource == handle &&
            (barrier.srcFamily != VK_QUEUE_FAMILY_IGNORED || barrier.dstFamily != VK_QUEUE_FAMILY_IGNORED))
        {
            return true;
        }
    }
    return false;
}

/// @return True when `segmentIndex` records a barrier for `handle` with exactly the given family pair.
bool SegmentHasBarrierFromTo(const RenderGraphTrace& trace, std::size_t segmentIndex, const ResourceHandle& handle,
                             uint32_t srcFamily, uint32_t dstFamily)
{
    if (segmentIndex >= trace.segments.size()) return false;
    for (const TraceBarrier& barrier : trace.segments[segmentIndex].barriers)
    {
        if (barrier.resource == handle && barrier.srcFamily == srcFamily && barrier.dstFamily == dstFamily)
        {
            return true;
        }
    }
    return false;
}
}  // namespace

TEST_CASE("Device topology: all queue families and the selected transfer queue are reported",
          "[Device][Transfer][Topology]")
{
    ValidatedDevice fixture;
    VkRenderDevice& device = fixture.device;
    const std::vector<QueueFamilyTopology>& families = device.GetQueueFamilyTopology();
    REQUIRE_FALSE(families.empty());
    for (std::size_t i = 0; i < families.size(); ++i)
    {
        CHECK(families[i].index == i);
        CHECK(families[i].queueCount > 0);
    }

    const uint32_t graphicsFamily = device.GetGraphicsQueueFamily();
    REQUIRE(graphicsFamily < families.size());
    CHECK((families[graphicsFamily].flags & VK_QUEUE_GRAPHICS_BIT) != 0);
    if (device.IsComputeQueueDedicated())
    {
        const uint32_t computeFamily = device.GetComputeQueueFamily();
        REQUIRE(computeFamily < families.size());
        CHECK((families[computeFamily].flags & VK_QUEUE_COMPUTE_BIT) != 0);
        CHECK(computeFamily != graphicsFamily);
    }

    const uint32_t transferFamily = device.GetTransferQueueFamily();
    REQUIRE(transferFamily < families.size());
    CHECK((families[transferFamily].flags & VK_QUEUE_TRANSFER_BIT) != 0);
    const TransferQueueMode mode = device.GetTransferQueueMode();
    std::cerr << "[transfer queue] mode=" << TransferQueueModeName(mode) << " family=" << transferFamily
              << " queue=" << device.GetTransferQueueIndex() << " (graphics=" << graphicsFamily
              << ", transfer-family-graphics=" << ((families[transferFamily].flags & VK_QUEUE_GRAPHICS_BIT) != 0)
              << ", transfer-family-compute=" << ((families[transferFamily].flags & VK_QUEUE_COMPUTE_BIT) != 0)
              << ", timestampValidBits=" << families[transferFamily].timestampValidBits << ")" << std::endl;
    if (mode == TransferQueueMode::GraphicsFallback)
    {
        CHECK_FALSE(device.HasAsyncTransferQueue());
        CHECK(device.GetTransferQueue() == device.GetGraphicsQueue());
        CHECK(transferFamily == graphicsFamily);
        CHECK(device.GetTransferQueueIndex() == 0);
        CHECK_FALSE(device.IsTransferQueueDedicated());
    }
    else
    {
        CHECK(device.HasAsyncTransferQueue());
        CHECK(device.GetTransferQueue() != VK_NULL_HANDLE);
        CHECK(device.GetTransferQueue() != device.GetGraphicsQueue());
        CHECK(transferFamily != graphicsFamily);
        if (mode == TransferQueueMode::NonGraphicsQueue)
        {
            CHECK((families[transferFamily].flags & VK_QUEUE_GRAPHICS_BIT) == 0);
            CHECK(families[transferFamily].queueCount >= 2);
            CHECK(device.GetTransferQueueIndex() == 1);
            CHECK_FALSE(device.IsTransferQueueDedicated());
        }
        else
        {
            REQUIRE(mode == TransferQueueMode::TransferOnlyFamily);
            CHECK((families[transferFamily].flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == 0);
            CHECK(device.GetTransferQueueIndex() == 0);
            CHECK(device.IsTransferQueueDedicated());
        }
    }

    const TimestampCapabilities capabilities = device.GetTimestampCapabilities();
    // A transfer-only family cannot execute query-pool commands, so its transfer lane is unmeasurable (0)
    // even though its `timestampValidBits` may be non-zero.
    if (mode == TransferQueueMode::TransferOnlyFamily)
    {
        CHECK(capabilities.validBitsTransfer == 0);
    }
    else
    {
        CHECK(capabilities.validBitsTransfer == families[transferFamily].timestampValidBits);
    }

    // The transfer pool exists and allocates a usable command buffer; Free* leaves the caller's handle null.
    VkCommandBuffer transferCmd = device.AllocateTransferCommandBuffer();
    REQUIRE(transferCmd != VK_NULL_HANDLE);
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_ASSERT(vkBeginCommandBuffer(transferCmd, &beginInfo));
    VK_ASSERT(vkEndCommandBuffer(transferCmd));
    device.FreeTransferCommandBuffer(transferCmd);
    CHECK(transferCmd == VK_NULL_HANDLE);
}

TEST_CASE("RenderGraph transfer queue: COPY nodes run on the selected queue and the plan names it",
          "[RenderGraph][Transfer][DescriptorHeap]")
{
    ValidatedGraphDevice fixture;
    VkRenderDevice& device = fixture.device;
    VkGraphResourceAllocator graphAllocator(device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator});

    builder.AddResource("Staging", HostBufferDesc(16));
    builder.AddResource("UploadDest", HostBufferDesc(16));
    builder.AddResource("FillTarget", DeviceBufferDesc(16));

    static constexpr std::array<uint32_t, 4> kUploaded{0x11111111U, 0x22222222U, 0x33333333U, 0x44444444U};

    builder.AddNode({.nodeName = "Stage",
                     .queueType = QueueType::CPU,
                     .resourceUses = {BufferUse("Staging", ResourceIOType::HOST_WRITE, ResourceUsage::STORAGE_BUFFER)},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pStaging = context.GetResource<IGraphBuffer>("Staging");
                         REQUIRE(pStaging != nullptr);
                         auto* pWords = static_cast<uint32_t*>(pStaging->Map());
                         REQUIRE(pWords != nullptr);
                         std::memcpy(pWords, kUploaded.data(), sizeof(kUploaded));
                         pStaging->Unmap();
                     }});
    builder.AddNode(
        {.nodeName = "GraphicsFill",
         .queueType = QueueType::GRAPHICS,
         .resourceUses = {BufferUse("FillTarget", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pTarget = context.GetResource<IGraphBuffer>("FillTarget");
             REQUIRE(pTarget != nullptr);
             vkCmdFillBuffer(context.commandBuffer, pTarget->buffer(), 0, VK_WHOLE_SIZE, 0xCAFEBABEU);
         }});
    builder.AddNode(
        {.nodeName = "Upload",
         .queueType = QueueType::COPY,
         .resourceUses = {BufferUse("Staging", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                          BufferUse("UploadDest", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pStaging = context.GetResource<IGraphBuffer>("Staging");
             auto* pDest = context.GetResource<IGraphBuffer>("UploadDest");
             REQUIRE(pStaging != nullptr);
             REQUIRE(pDest != nullptr);
             VkBufferCopy copy{};
             copy.size = sizeof(kUploaded);
             vkCmdCopyBuffer(context.commandBuffer, pStaging->buffer(), pDest->buffer(), 1, &copy);
         }});
    builder.AddDependency("GraphicsFill", "Upload");

    RenderGraphTrace capturedTrace;
    bool bCaptured = false;
    builder.SetTraceSink(
        [&capturedTrace, &bCaptured](RenderGraphTrace trace)
        {
            capturedTrace = std::move(trace);
            bCaptured = true;
        });
    builder.Build();

    const RenderGraphExecutionPlan& plan = builder.GetExecutionPlan();
    const RenderGraphQueueSegment* pUploadSegment = SegmentForNode(builder, "Upload");
    REQUIRE(pUploadSegment != nullptr);
    if (device.HasAsyncTransferQueue())
    {
        CHECK(pUploadSegment->queueType == QueueType::COPY);
        CHECK(GetQueueFamilyForQueueType(pUploadSegment->queueType,
                                         RenderGraphQueueFamilies{.graphics = device.GetGraphicsQueueFamily(),
                                                                  .compute = device.GetComputeQueueFamily(),
                                                                  .transfer = device.GetTransferQueueFamily()}) ==
              device.GetTransferQueueFamily());
        const RenderGraphQueueSegment* pGraphicsSegment = SegmentForNode(builder, "GraphicsFill");
        REQUIRE(pGraphicsSegment != nullptr);
        CHECK(pGraphicsSegment->queueType == QueueType::GRAPHICS);
        CHECK(pGraphicsSegment->queueType != pUploadSegment->queueType);
    }
    else
    {
        // Single-family fallback: COPY stays on the graphics queue key, as before M11. A CPU node in the
        // topological order can split two graphics segments, so assert every segment is GRAPHICS rather than
        // that both nodes share one segment.
        CHECK(pUploadSegment->queueType == QueueType::GRAPHICS);
        for (const RenderGraphQueueSegment& segment : plan.segments)
        {
            CHECK(segment.queueType == QueueType::GRAPHICS);
        }
    }
    CHECK(plan.GetTransferCount() == 0);
    CHECK(plan.GetDependencyCount() == 0);
    CHECK(plan.GetCrossExecutionCount() == 0);

    builder.Execute();
    builder.WaitIdle();

    REQUIRE(bCaptured);
    CHECK(capturedTrace.segments.size() == plan.segments.size());
    CHECK(capturedTrace.scope.transferFamily == device.GetTransferQueueFamily());
    if (device.HasAsyncTransferQueue())
    {
        REQUIRE(capturedTrace.segments.size() >= 2);
        const std::size_t uploadIndex = static_cast<std::size_t>(pUploadSegment - plan.segments.data());
        REQUIRE(uploadIndex < capturedTrace.segments.size());
        CHECK(capturedTrace.segments[uploadIndex].queueType == QueueType::COPY);
        CHECK(capturedTrace.segments[uploadIndex].family == device.GetTransferQueueFamily());
        CHECK(std::any_of(capturedTrace.queues.begin(), capturedTrace.queues.end(),
                          [](const TraceQueueInterval& queue) { return queue.queueType == QueueType::COPY; }));
    }

    auto* pDest = static_cast<IGraphBuffer*>(builder.ResolveResource("UploadDest"));
    REQUIRE(pDest != nullptr);
    const auto* pWords = static_cast<const uint32_t*>(pDest->Map());
    REQUIRE(pWords != nullptr);
    for (std::size_t i = 0; i < kUploaded.size(); ++i) CHECK(pWords[i] == kUploaded[i]);
    pDest->Unmap();
}

TEST_CASE("RenderGraph transfer queue: a graphics write read back on the transfer queue is handed over",
          "[RenderGraph][Transfer][DescriptorHeap]")
{
    ValidatedGraphDevice fixture;
    VkRenderDevice& device = fixture.device;
    VkGraphResourceAllocator graphAllocator(device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator});

    builder.AddResource("FrameData", DeviceBufferDesc(16));
    builder.AddResource("Readback", HostBufferDesc(16));

    static constexpr std::array<uint32_t, 4> kFrame{0xAAAA0001U, 0xAAAA0002U, 0xAAAA0003U, 0xAAAA0004U};

    builder.AddNode(
        {.nodeName = "WriteFrame",
         .queueType = QueueType::GRAPHICS,
         .resourceUses = {BufferUse("FrameData", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pFrame = context.GetResource<IGraphBuffer>("FrameData");
             REQUIRE(pFrame != nullptr);
             vkCmdUpdateBuffer(context.commandBuffer, pFrame->buffer(), 0, sizeof(kFrame), kFrame.data());
         }});
    builder.AddNode(
        {.nodeName = "Readback",
         .queueType = QueueType::COPY,
         .resourceUses = {BufferUse("FrameData", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                          BufferUse("Readback", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pFrame = context.GetResource<IGraphBuffer>("FrameData");
             auto* pReadback = context.GetResource<IGraphBuffer>("Readback");
             REQUIRE(pFrame != nullptr);
             REQUIRE(pReadback != nullptr);
             VkBufferCopy copy{};
             copy.size = sizeof(kFrame);
             vkCmdCopyBuffer(context.commandBuffer, pFrame->buffer(), pReadback->buffer(), 1, &copy);
         }});
    builder.AddDependency("WriteFrame", "Readback");

    RenderGraphTrace capturedTrace;
    bool bCaptured = false;
    builder.SetTraceSink(
        [&capturedTrace, &bCaptured](RenderGraphTrace trace)
        {
            capturedTrace = std::move(trace);
            bCaptured = true;
        });
    builder.Build();

    const RenderGraphExecutionPlan& plan = builder.GetExecutionPlan();
    if (device.HasAsyncTransferQueue())
    {
        // FrameData crosses from the graphics family to the transfer family inside this execution, and its
        // first and last families differ, so the next execution also acquires it from the transfer family.
        CHECK(plan.GetTransferCount() == 1);
        CHECK(plan.transfers[0].handle == "FrameData");
        CHECK(plan.transfers[0].producerFamily == device.GetGraphicsQueueFamily());
        CHECK(plan.transfers[0].consumerFamily == device.GetTransferQueueFamily());
        CHECK(plan.GetCrossExecutionCount() == 1);
        CHECK(plan.crossExecution[0].handle == "FrameData");
    }
    else
    {
        CHECK(plan.GetTransferCount() == 0);
        CHECK(plan.GetCrossExecutionCount() == 0);
    }

    // Readback uses the non-stalling submission: signal a caller fence and wait on it, then read the mapped
    // result. The graph never calls a queue wait on this path.
    VkFence readbackDone = VK_NULL_HANDLE;
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_ASSERT(vkCreateFence(device.GetDevice(), &fenceInfo, nullptr, &readbackDone));
    builder.Execute(RenderGraphExecuteInfo{.signalFence = readbackDone});
    VK_ASSERT(vkWaitForFences(device.GetDevice(), 1, &readbackDone, VK_TRUE, UINT64_MAX));
    vkDestroyFence(device.GetDevice(), readbackDone, nullptr);

    auto* pReadback = static_cast<IGraphBuffer*>(builder.ResolveResource("Readback"));
    REQUIRE(pReadback != nullptr);
    const auto* pWords = static_cast<const uint32_t*>(pReadback->Map());
    REQUIRE(pWords != nullptr);
    for (std::size_t i = 0; i < kFrame.size(); ++i) CHECK(pWords[i] == kFrame[i]);
    pReadback->Unmap();

    REQUIRE(bCaptured);
    if (device.HasAsyncTransferQueue())
    {
        CHECK(HasFamilyTransferBarrier(capturedTrace, "FrameData", device.GetGraphicsQueueFamily(),
                                       device.GetTransferQueueFamily()));
        CHECK(HasFamilyTransferBarrier(capturedTrace, "FrameData", device.GetTransferQueueFamily(),
                                       device.GetGraphicsQueueFamily()));
    }
    else
    {
        CHECK_FALSE(SegmentHasFamilyBarrierFor(capturedTrace, 0, "FrameData"));
    }
}

TEST_CASE("RenderGraph transfer queue: a streaming upload runs while graphics work is gated, without stalling",
          "[RenderGraph][Transfer][DescriptorHeap]")
{
    ValidatedGraphDevice fixture;
    VkRenderDevice& device = fixture.device;
    VkGraphResourceAllocator graphAllocator(device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator});

    constexpr std::size_t kWords = 1024;
    constexpr VkDeviceSize kBytes = kWords * sizeof(uint32_t);
    static constexpr uint32_t kSentinel = 0xDEADBEEFU;
    static constexpr uint32_t kUploaded = 0xA5A5A5A5U;
    static constexpr uint32_t kGraphicsValue = 0x5A5A5A5AU;

    builder.AddResource("Staging", HostBufferDesc(kBytes));
    builder.AddResource("UploadDest", HostBufferDesc(kBytes));
    builder.AddResource("GraphicsTarget", DeviceBufferDesc(kBytes));

    builder.AddNode({.nodeName = "Stage",
                     .queueType = QueueType::CPU,
                     .resourceUses = {BufferUse("Staging", ResourceIOType::HOST_WRITE, ResourceUsage::STORAGE_BUFFER)},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pStaging = context.GetResource<IGraphBuffer>("Staging");
                         REQUIRE(pStaging != nullptr);
                         auto* pWords = static_cast<uint32_t*>(pStaging->Map());
                         REQUIRE(pWords != nullptr);
                         std::fill(pWords, pWords + kWords, kUploaded);
                         pStaging->Unmap();
                     }});
    builder.AddNode(
        {.nodeName = "GraphicsWork",
         .queueType = QueueType::GRAPHICS,
         .resourceUses = {BufferUse("GraphicsTarget", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pTarget = context.GetResource<IGraphBuffer>("GraphicsTarget");
             REQUIRE(pTarget != nullptr);
             vkCmdFillBuffer(context.commandBuffer, pTarget->buffer(), 0, VK_WHOLE_SIZE, kGraphicsValue);
         }});
    builder.AddNode(
        {.nodeName = "StreamUpload",
         .queueType = QueueType::COPY,
         .resourceUses = {BufferUse("Staging", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                          BufferUse("UploadDest", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pStaging = context.GetResource<IGraphBuffer>("Staging");
             auto* pDest = context.GetResource<IGraphBuffer>("UploadDest");
             REQUIRE(pStaging != nullptr);
             REQUIRE(pDest != nullptr);
             VkBufferCopy copy{};
             copy.size = kBytes;
             vkCmdCopyBuffer(context.commandBuffer, pStaging->buffer(), pDest->buffer(), 1, &copy);
         }});
    // The dependency fixes execution order (graphics segment first, upload second) without creating a data
    // dependency: the resources are disjoint, so the plan records no transfer, dependency or hand-over.
    builder.AddDependency("GraphicsWork", "StreamUpload");

    RenderGraphTrace capturedTrace;
    bool bCaptured = false;
    builder.SetTraceSink(
        [&capturedTrace, &bCaptured](RenderGraphTrace trace)
        {
            capturedTrace = std::move(trace);
            bCaptured = true;
        });
    builder.Build();

    const RenderGraphExecutionPlan& plan = builder.GetExecutionPlan();
    CHECK(plan.GetTransferCount() == 0);
    CHECK(plan.GetDependencyCount() == 0);
    CHECK(plan.GetCrossExecutionCount() == 0);

    auto* pDest = static_cast<IGraphBuffer*>(builder.ResolveResource("UploadDest"));
    REQUIRE(pDest != nullptr);
    auto* pMapped = static_cast<volatile uint32_t*>(pDest->Map());
    REQUIRE(pMapped != nullptr);
    for (std::size_t i = 0; i < kWords; ++i) pMapped[i] = kSentinel;

    if (!device.HasAsyncTransferQueue())
    {
        // Single-family fallback: COPY is on the graphics queue, so it cannot overlap the gated graphics
        // node; the graph still uploads correctly and records no cross-queue machinery.
        WARN("this device has no asynchronous transfer queue; the upload runs serialised on the graphics queue");
        builder.Execute();
        builder.WaitIdle();
        CHECK(WaitForMappedValue(pMapped, kWords, kUploaded, std::chrono::milliseconds(1)));
        pDest->Unmap();
        return;
    }

    REQUIRE(plan.GetSegmentCount() == 2);
    CHECK(plan.segments[0].queueType == QueueType::GRAPHICS);
    CHECK(plan.segments[1].queueType == QueueType::COPY);

    const VkDevice vkDevice = device.GetDevice();
    VkSemaphore gate = CreateTimeline(vkDevice, 0);
    RenderGraphExecuteInfo info{};
    info.waitSemaphore = gate;
    info.waitValue = 1;

    // The graphics segment waits on the caller's unsignalled gate; the upload segment has no wait edge to it.
    // If the upload ran, its values appear in host-visible memory while the graphics work is still blocked.
    builder.Execute(info);
    const bool bUploaded = WaitForMappedValue(pMapped, kWords, kUploaded, std::chrono::milliseconds(3000));
    if (!bUploaded)
    {
        // Release the gate before failing so the builder's destructor can drain without hanging.
        SignalTimeline(vkDevice, gate, 1);
        builder.WaitIdle();
        vkDestroySemaphore(vkDevice, gate, nullptr);
        pDest->Unmap();
        FAIL(
            "the COPY upload did not complete while graphics work was gated: it was serialised behind the "
            "graphics segment instead of running on the transfer queue");
    }
    SignalTimeline(vkDevice, gate, 1);
    builder.WaitIdle();
    vkDestroySemaphore(vkDevice, gate, nullptr);

    // The full upload is visible once the execution has drained.
    CHECK(WaitForMappedValue(pMapped, kWords, kUploaded, std::chrono::milliseconds(1)));
    pDest->Unmap();

    REQUIRE(bCaptured);
    REQUIRE(capturedTrace.segments.size() == 2);
    CHECK(capturedTrace.segments[1].queueType == QueueType::COPY);
    // No dependency edge between the graphics and upload segments: they are independent.
    CHECK(capturedTrace.segments[1].dependsOn.empty());
}

TEST_CASE("RenderGraph transfer queue: compute and transfer queues in one family wait on each other",
          "[RenderGraph][Transfer][DescriptorHeap]")
{
    ValidatedGraphDevice fixture;
    VkRenderDevice& device = fixture.device;
    if (!device.HasAsyncTransferQueue() || device.GetTransferQueueFamily() != device.GetComputeQueueFamily())
    {
        SKIP(
            "this device does not place the compute and transfer queues in one family (RADV family 1 does: "
            "compute queue 0, transfer queue 1), so there is no same-family cross-queue dependency to exercise");
    }

    VkGraphResourceAllocator graphAllocator(device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator});

    builder.AddResource("Shared", DeviceBufferDesc(16));
    builder.AddResource("SharedReadback", HostBufferDesc(16));
    constexpr uint32_t kPattern = 0x12345678U;

    // A shaderless async compute node can record a fill: the queue type is what this case schedules.
    builder.AddNode(
        {.nodeName = "ComputeFill",
         .queueType = QueueType::COMPUTE,
         .async = true,
         .resourceUses = {BufferUse("Shared", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pShared = context.GetResource<IGraphBuffer>("Shared");
             REQUIRE(pShared != nullptr);
             VkDeviceSize offset = 0;
             for (int i = 0; i < 4; ++i)
             {
                 vkCmdFillBuffer(context.commandBuffer, pShared->buffer(), offset, sizeof(uint32_t), kPattern);
                 offset += sizeof(uint32_t);
             }
         }});
    builder.AddNode(
        {.nodeName = "CopyReadback",
         .queueType = QueueType::COPY,
         .resourceUses = {BufferUse("Shared", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                          BufferUse("SharedReadback", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pShared = context.GetResource<IGraphBuffer>("Shared");
             auto* pReadback = context.GetResource<IGraphBuffer>("SharedReadback");
             REQUIRE(pShared != nullptr);
             REQUIRE(pReadback != nullptr);
             VkBufferCopy copy{};
             copy.size = 16;
             vkCmdCopyBuffer(context.commandBuffer, pShared->buffer(), pReadback->buffer(), 1, &copy);
         }});
    builder.AddDependency("ComputeFill", "CopyReadback");
    builder.Build();

    const RenderGraphExecutionPlan& plan = builder.GetExecutionPlan();
    REQUIRE(plan.GetSegmentCount() == 2);
    CHECK(plan.segments[0].queueType == QueueType::COMPUTE);
    CHECK(plan.segments[1].queueType == QueueType::COPY);
    // Same family: no ownership transfer, but the consume must wait on the producer's timeline.
    CHECK(plan.GetTransferCount() == 0);
    REQUIRE(plan.GetDependencyCount() == 1);
    CHECK(plan.dependencies[0].producer == 0);
    CHECK(plan.dependencies[0].consumer == 1);
    CHECK(plan.dependencies[0].handle == "Shared");
    CHECK(plan.dependencies[0].family == device.GetComputeQueueFamily());
    CHECK(plan.GetCrossExecutionCount() == 0);

    builder.Execute();
    builder.WaitIdle();
    auto* pReadback = static_cast<IGraphBuffer*>(builder.ResolveResource("SharedReadback"));
    REQUIRE(pReadback != nullptr);
    const auto* pWords = static_cast<const uint32_t*>(pReadback->Map());
    REQUIRE(pWords != nullptr);
    for (int i = 0; i < 4; ++i) CHECK(pWords[i] == kPattern);
    pReadback->Unmap();

    // Deterministic teeth for the same-family wait: submit a hand-built plan whose first segment waits on an
    // unsignalled gate and whose second segment (COPY, same family) has a dependency on it. If the wait edge
    // were missing, the COPY would run immediately and change the target while the producer is still gated.
    {
        auto pTarget =
            graphAllocator.CreateBuffer(sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_DST_BIT, GraphMemoryUsage::CpuToGpu,
                                        "SameFamilyWaitTarget", GraphBufferPool::Default);
        REQUIRE(pTarget != nullptr);
        void* pMappedRaw = pTarget->Map();
        REQUIRE(pMappedRaw != nullptr);
        auto* pMapped = static_cast<volatile uint32_t*>(pMappedRaw);
        constexpr uint32_t kSentinel = 0xFEEDFACEU;
        constexpr uint32_t kFillValue = 0x0BADF00DU;
        // Initialize through the mapping rather than SetData: host writes do not establish queue ownership,
        // so the transfer queue's first use of this fresh buffer needs no ownership transfer.
        *pMapped = kSentinel;

        RenderGraphExecutionPlan waitPlan;
        waitPlan.segments = {{QueueType::COMPUTE, 0, 1}, {QueueType::COPY, 1, 2}};
        waitPlan.dependencies = {
            {.producer = 0, .consumer = 1, .handle = "SameFamilyWait", .family = device.GetComputeQueueFamily()}};

        RenderGraphExecutor executor(&device, /*inFlightCount=*/2);
        REQUIRE(executor.GetQueueForType(QueueType::COPY) == device.GetTransferQueue());
        REQUIRE(executor.GetQueueForType(QueueType::COMPUTE) == device.GetComputeQueue());
        const RenderGraphExecutor::ExecutionSlot slot = executor.AcquireSlot(waitPlan);
        REQUIRE(slot.segmentCommandBuffers.size() == 2);
        for (std::size_t s = 0; s < 2; ++s)
        {
            VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            VK_ASSERT(vkBeginCommandBuffer(slot.segmentCommandBuffers[s], &beginInfo));
        }
        vkCmdFillBuffer(slot.segmentCommandBuffers[1], pTarget->buffer(), 0, sizeof(uint32_t), kFillValue);
        for (std::size_t s = 0; s < 2; ++s) VK_ASSERT(vkEndCommandBuffer(slot.segmentCommandBuffers[s]));

        const VkDevice vkDevice = device.GetDevice();
        VkSemaphore gate = CreateTimeline(vkDevice, 0);
        executor.Submit(waitPlan, slot, RenderGraphExecuteInfo{.waitSemaphore = gate, .waitValue = 1});
        // The producer segment cannot finish until the gate is signalled, so a correct same-family wait keeps
        // the COPY segment blocked too. Give the GPU ample time to demonstrate either behaviour.
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const uint32_t observedWhileGated = *pMapped;
        const bool bRanEarly = observedWhileGated != kSentinel;
        SignalTimeline(vkDevice, gate, 1);
        executor.WaitIdle();
        const uint32_t observedAfterGate = *pMapped;
        vkDestroySemaphore(vkDevice, gate, nullptr);
        pTarget->Unmap();

        INFO("same-family wait target while gated: " << std::hex << observedWhileGated);
        CHECK_FALSE(bRanEarly);
        CHECK(observedAfterGate == kFillValue);
    }
}

TEST_CASE("RenderGraph transfer queue: ownership is tracked across repeated executions",
          "[RenderGraph][Transfer][DescriptorHeap]")
{
    ValidatedGraphDevice fixture;
    VkRenderDevice& device = fixture.device;
    VkGraphResourceAllocator graphAllocator(device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator});

    builder.AddResource("Staging", HostBufferDesc(16));
    builder.AddResource("FrameData", DeviceBufferDesc(16));
    builder.AddResource("Result", HostBufferDesc(16));

    uint32_t nextFrame = 1;
    builder.AddNode({.nodeName = "Stage",
                     .queueType = QueueType::CPU,
                     .resourceUses = {BufferUse("Staging", ResourceIOType::HOST_WRITE, ResourceUsage::STORAGE_BUFFER)},
                     .execute = [&nextFrame](RenderGraphNodeContext& context)
                     {
                         auto* pStaging = context.GetResource<IGraphBuffer>("Staging");
                         REQUIRE(pStaging != nullptr);
                         auto* pWords = static_cast<uint32_t*>(pStaging->Map());
                         REQUIRE(pWords != nullptr);
                         for (uint32_t i = 0; i < 4; ++i) pWords[i] = (nextFrame << 16) | i;
                         pStaging->Unmap();
                     }});
    builder.AddNode(
        {.nodeName = "Upload",
         .queueType = QueueType::COPY,
         .resourceUses = {BufferUse("Staging", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                          BufferUse("FrameData", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pStaging = context.GetResource<IGraphBuffer>("Staging");
             auto* pFrame = context.GetResource<IGraphBuffer>("FrameData");
             REQUIRE(pStaging != nullptr);
             REQUIRE(pFrame != nullptr);
             VkBufferCopy copy{};
             copy.size = 16;
             vkCmdCopyBuffer(context.commandBuffer, pStaging->buffer(), pFrame->buffer(), 1, &copy);
         }});
    builder.AddNode(
        {.nodeName = "UseUpload",
         .queueType = QueueType::GRAPHICS,
         .resourceUses = {BufferUse("FrameData", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                          BufferUse("Result", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pFrame = context.GetResource<IGraphBuffer>("FrameData");
             auto* pResult = context.GetResource<IGraphBuffer>("Result");
             REQUIRE(pFrame != nullptr);
             REQUIRE(pResult != nullptr);
             VkBufferCopy copy{};
             copy.size = 16;
             vkCmdCopyBuffer(context.commandBuffer, pFrame->buffer(), pResult->buffer(), 1, &copy);
         }});
    builder.AddDependency("Upload", "UseUpload");

    std::vector<RenderGraphTrace> traces;
    builder.SetTraceSink([&traces](RenderGraphTrace trace) { traces.push_back(std::move(trace)); });
    builder.Build();

    const RenderGraphExecutionPlan& plan = builder.GetExecutionPlan();
    const bool bAsyncTransfer = device.HasAsyncTransferQueue();
    if (bAsyncTransfer)
    {
        REQUIRE(plan.GetSegmentCount() == 2);
        CHECK(plan.segments[0].queueType == QueueType::COPY);
        CHECK(plan.segments[1].queueType == QueueType::GRAPHICS);
        // FrameData starts in the transfer family and ends in the graphics family; Staging and Result each
        // stay in one family and need no cross-execution acquire.
        CHECK(plan.GetTransferCount() == 1);
        CHECK(plan.transfers[0].handle == "FrameData");
        REQUIRE(plan.GetCrossExecutionCount() == 1);
        CHECK(plan.crossExecution[0].handle == "FrameData");
        CHECK(plan.crossExecution[0].firstFamily == device.GetTransferQueueFamily());
        CHECK(plan.crossExecution[0].lastFamily == device.GetGraphicsQueueFamily());
    }
    else
    {
        CHECK(plan.GetTransferCount() == 0);
        CHECK(plan.GetCrossExecutionCount() == 0);
    }

    auto* pResult = static_cast<IGraphBuffer*>(builder.ResolveResource("Result"));
    REQUIRE(pResult != nullptr);
    for (uint32_t frame = 1; frame <= 2; ++frame)
    {
        nextFrame = frame;
        builder.Execute();
        builder.WaitIdle();
        REQUIRE(traces.size() == frame);

        const auto* pWords = static_cast<const uint32_t*>(pResult->Map());
        REQUIRE(pWords != nullptr);
        for (uint32_t i = 0; i < 4; ++i) CHECK(pWords[i] == ((frame << 16) | i));
        pResult->Unmap();

        if (bAsyncTransfer)
        {
            const RenderGraphTrace& trace = traces.back();
            REQUIRE(trace.segments.size() == 2);
            // Execution 1's first use of FrameData is fresh, so its COPY segment needs no acquire. Execution 2
            // starts owning FrameData in the graphics family (where it ended execution 1) and must acquire it
            // from there before the transfer queue writes it again.
            if (frame == 1)
            {
                // Execution 1's COPY segment records the intra-execution release 1->0, but no acquire from
                // the graphics family: the buffer was fresh at its first use.
                CHECK(SegmentHasBarrierFromTo(trace, 0, "FrameData", device.GetTransferQueueFamily(),
                                              device.GetGraphicsQueueFamily()));
                CHECK_FALSE(SegmentHasBarrierFromTo(trace, 0, "FrameData", device.GetGraphicsQueueFamily(),
                                                    device.GetTransferQueueFamily()));
            }
            else
            {
                // Execution 2 acquires FrameData from the graphics family - where execution 1 ended its
                // ownership - before the transfer queue rewrites it.
                CHECK(SegmentHasBarrierFromTo(trace, 0, "FrameData", device.GetGraphicsQueueFamily(),
                                              device.GetTransferQueueFamily()));
            }
        }
    }
}

TEST_CASE("RenderGraph transfer queue: a transfer segment is timed on its own lane",
          "[RenderGraph][Transfer][Timing][DescriptorHeap]")
{
    ValidatedGraphDevice fixture;
    VkRenderDevice& device = fixture.device;
    if (!device.HasAsyncTransferQueue())
    {
        SKIP(
            "this device has no asynchronous transfer queue, so COPY segments merge into the graphics lane and "
            "there is no separate transfer timestamp lane to time");
    }
    const TimestampCapabilities capabilities = device.GetTimestampCapabilities();
    if (capabilities.validBitsGraphics == 0 || capabilities.validBitsTransfer == 0)
    {
        SKIP("this device cannot time both the graphics and transfer lanes (graphics=" +
             std::to_string(capabilities.validBitsGraphics) +
             ", transfer=" + std::to_string(capabilities.validBitsTransfer) + ")");
    }

    VkGraphResourceAllocator graphAllocator(device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator});
    builder.AddResource("TimedStaging", HostBufferDesc(64));
    builder.AddResource("TimedUpload", HostBufferDesc(64));
    builder.AddResource("TimedFill", DeviceBufferDesc(64));

    builder.AddNode(
        {.nodeName = "StageTimed",
         .queueType = QueueType::CPU,
         .resourceUses = {BufferUse("TimedStaging", ResourceIOType::HOST_WRITE, ResourceUsage::STORAGE_BUFFER)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pStaging = context.GetResource<IGraphBuffer>("TimedStaging");
             REQUIRE(pStaging != nullptr);
             auto* pWords = static_cast<uint32_t*>(pStaging->Map());
             REQUIRE(pWords != nullptr);
             for (uint32_t i = 0; i < 16; ++i) pWords[i] = 0x7000U + i;
             pStaging->Unmap();
         }});
    builder.AddNode(
        {.nodeName = "FillTimed",
         .queueType = QueueType::GRAPHICS,
         .resourceUses = {BufferUse("TimedFill", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pFill = context.GetResource<IGraphBuffer>("TimedFill");
             REQUIRE(pFill != nullptr);
             vkCmdFillBuffer(context.commandBuffer, pFill->buffer(), 0, VK_WHOLE_SIZE, 0x7117U);
         }});
    builder.AddNode(
        {.nodeName = "UploadTimed",
         .queueType = QueueType::COPY,
         .resourceUses = {BufferUse("TimedStaging", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                          BufferUse("TimedUpload", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pStaging = context.GetResource<IGraphBuffer>("TimedStaging");
             auto* pDest = context.GetResource<IGraphBuffer>("TimedUpload");
             REQUIRE(pStaging != nullptr);
             REQUIRE(pDest != nullptr);
             VkBufferCopy copy{};
             copy.size = 64;
             vkCmdCopyBuffer(context.commandBuffer, pStaging->buffer(), pDest->buffer(), 1, &copy);
         }});
    builder.AddDependency("FillTimed", "UploadTimed");

    std::vector<RenderGraphTrace> timed;
    builder.SetTimingSink([&timed](RenderGraphTrace trace) { timed.push_back(std::move(trace)); });
    builder.Build();
    builder.Execute();
    builder.WaitIdle();
    REQUIRE(timed.size() == 1);
    const RenderGraphTrace& trace = timed.front();

    CHECK(trace.scope.transferFamily == device.GetTransferQueueFamily());
    CHECK(trace.scope.timestamps.validBitsTransfer == capabilities.validBitsTransfer);
    // RADV puts the transfer queue on family 1 while graphics is family 0: per-queue intervals are valid but
    // the clock domains are not comparable without a calibration sample.
    CHECK(trace.scope.timestamps.bSharedDomain ==
          (device.GetTransferQueueFamily() == device.GetGraphicsQueueFamily() && !device.IsComputeQueueDedicated()));
    CHECK(trace.scope.timestamps.bKnown);

    // Find the segment that ran UploadTimed through the trace node order.
    const std::vector<CompiledRenderGraphNode>& compiled = builder.GetCompiledGraph().GetNodes();
    const auto uploadNodeIt = std::find_if(compiled.begin(), compiled.end(), [](const CompiledRenderGraphNode& node)
                                           { return node.name == "UploadTimed"; });
    REQUIRE(uploadNodeIt != compiled.end());
    const std::size_t uploadNode = static_cast<std::size_t>(std::distance(compiled.begin(), uploadNodeIt));
    const TraceSegment* pUploadSegment = nullptr;
    for (const TraceSegment& segment : trace.segments)
    {
        if (uploadNode >= segment.begin && uploadNode < segment.end) pUploadSegment = &segment;
    }
    REQUIRE(pUploadSegment != nullptr);
    CHECK(pUploadSegment->queueType == QueueType::COPY);
    CHECK(pUploadSegment->family == device.GetTransferQueueFamily());
    CHECK(pUploadSegment->gpu.valid);
    CHECK(pUploadSegment->gpu.endNs > pUploadSegment->gpu.beginNs);

    const auto queueIt = std::find_if(trace.queues.begin(), trace.queues.end(), [](const TraceQueueInterval& queue)
                                      { return queue.queueType == QueueType::COPY; });
    REQUIRE(queueIt != trace.queues.end());
    CHECK(queueIt->family == device.GetTransferQueueFamily());
    CHECK(queueIt->gpu.valid);

    auto* pDest = static_cast<IGraphBuffer*>(builder.ResolveResource("TimedUpload"));
    REQUIRE(pDest != nullptr);
    const auto* pWords = static_cast<const uint32_t*>(pDest->Map());
    REQUIRE(pWords != nullptr);
    for (uint32_t i = 0; i < 16; ++i) CHECK(pWords[i] == 0x7000U + i);
    pDest->Unmap();
}

TEST_CASE("RenderGraph transfer queue: a dedicated transfer-only family row skips loudly when absent",
          "[RenderGraph][Transfer][DescriptorHeap]")
{
    ValidatedGraphDevice fixture;
    VkRenderDevice& device = fixture.device;
    if (device.GetTransferQueueMode() != TransferQueueMode::TransferOnlyFamily)
    {
        SKIP(
            "this device exposes no transfer-only queue family: RADV's non-graphics family is compute+transfer "
            "and llvmpipe is single-family. The dedicated-transfer-only row runs on a host that provides one "
            "(AMDVLK exposes a transfer-only family); skipped loudly so a green RADV run is not read as evidence "
            "for that mode");
    }
    REQUIRE(device.IsTransferQueueDedicated());
    REQUIRE(device.HasAsyncTransferQueue());
    const std::vector<QueueFamilyTopology>& families = device.GetQueueFamilyTopology();
    REQUIRE(device.GetTransferQueueFamily() < families.size());
    CHECK((families[device.GetTransferQueueFamily()].flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == 0);

    VkGraphResourceAllocator graphAllocator(device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator});
    builder.AddResource("DedicatedStaging", HostBufferDesc(16));
    builder.AddResource("DedicatedDest", HostBufferDesc(16));
    static constexpr std::array<uint32_t, 4> kData{0xD00D0001U, 0xD00D0002U, 0xD00D0003U, 0xD00D0004U};

    builder.AddNode(
        {.nodeName = "StageDedicated",
         .queueType = QueueType::CPU,
         .resourceUses = {BufferUse("DedicatedStaging", ResourceIOType::HOST_WRITE, ResourceUsage::STORAGE_BUFFER)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pStaging = context.GetResource<IGraphBuffer>("DedicatedStaging");
             REQUIRE(pStaging != nullptr);
             auto* pWords = static_cast<uint32_t*>(pStaging->Map());
             REQUIRE(pWords != nullptr);
             std::memcpy(pWords, kData.data(), sizeof(kData));
             pStaging->Unmap();
         }});
    builder.AddNode(
        {.nodeName = "CopyDedicated",
         .queueType = QueueType::COPY,
         .resourceUses = {BufferUse("DedicatedStaging", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                          BufferUse("DedicatedDest", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pStaging = context.GetResource<IGraphBuffer>("DedicatedStaging");
             auto* pDest = context.GetResource<IGraphBuffer>("DedicatedDest");
             REQUIRE(pStaging != nullptr);
             REQUIRE(pDest != nullptr);
             VkBufferCopy copy{};
             copy.size = sizeof(kData);
             vkCmdCopyBuffer(context.commandBuffer, pStaging->buffer(), pDest->buffer(), 1, &copy);
         }});
    builder.Build();

    const RenderGraphQueueSegment* pSegment = SegmentForNode(builder, "CopyDedicated");
    REQUIRE(pSegment != nullptr);
    CHECK(pSegment->queueType == QueueType::COPY);
    CHECK(GetQueueFamilyForQueueType(pSegment->queueType,
                                     RenderGraphQueueFamilies{.graphics = device.GetGraphicsQueueFamily(),
                                                              .compute = device.GetComputeQueueFamily(),
                                                              .transfer = device.GetTransferQueueFamily()}) ==
          device.GetTransferQueueFamily());

    builder.Execute();
    builder.WaitIdle();
    auto* pDest = static_cast<IGraphBuffer*>(builder.ResolveResource("DedicatedDest"));
    REQUIRE(pDest != nullptr);
    const auto* pWords = static_cast<const uint32_t*>(pDest->Map());
    REQUIRE(pWords != nullptr);
    for (std::size_t i = 0; i < kData.size(); ++i) CHECK(pWords[i] == kData[i]);
    pDest->Unmap();
}

TEST_CASE("RenderGraph transfer queue: a depth-aspect copy stays on the graphics queue without maintenance10",
          "[RenderGraph][Transfer][DescriptorHeap]")
{
    ValidatedGraphDevice fixture;
    VkRenderDevice& device = fixture.device;
    VkGraphResourceAllocator graphAllocator(device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator});

    builder.AddResource("DepthTarget", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT,
                                                         .extent = {8, 8},
                                                         .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                                  VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                         .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("DepthReadback", HostBufferDesc(256));
    builder.AddNode({.nodeName = "CopyDepthAspect",
                     .queueType = QueueType::COPY,
                     .resourceUses = {{.handle = ResourceHandle("DepthTarget"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::TRANSFER_SOURCE,
                                       .kind = ResourceKind::IMAGE},
                                      {.handle = ResourceHandle("DepthReadback"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pDepth = context.GetResource<IGraphImage>("DepthTarget");
                         auto* pReadback = context.GetResource<IGraphBuffer>("DepthReadback");
                         REQUIRE(pDepth != nullptr);
                         REQUIRE(pReadback != nullptr);
                         VkBufferImageCopy region{};
                         region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                         region.imageSubresource.layerCount = 1;
                         region.imageExtent = {8, 8, 1};
                         vkCmdCopyImageToBuffer(context.commandBuffer, pDepth->getImage(),
                                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, pReadback->buffer(), 1, &region);
                     }});
    builder.Build();

    const RenderGraphQueueSegment* pSegment = SegmentForNode(builder, "CopyDepthAspect");
    REQUIRE(pSegment != nullptr);
    // A non-graphics transfer queue cannot copy a depth/stencil aspect without maintenance10; the plan
    // keeps that node on the graphics queue. On RADV (maintenance10 enabled) it stays on the transfer queue,
    // on AMDVLK (no maintenance10) it falls back, and on llvmpipe the fallback is already the graphics queue.
    const bool bExpectedTransfer = device.HasAsyncTransferQueue() && device.IsMaintenance10Enabled();
    INFO("maintenance10=" << device.IsMaintenance10Enabled()
                          << " transferMode=" << TransferQueueModeName(device.GetTransferQueueMode()));
    CHECK(pSegment->queueType == (bExpectedTransfer ? QueueType::COPY : QueueType::GRAPHICS));

    builder.Execute();
    builder.WaitIdle();
}

TEST_CASE("RenderGraph transfer queue: single-family fallback runs COPY on the graphics queue",
          "[RenderGraph][Transfer][DescriptorHeap]")
{
    ValidatedGraphDevice fixture;
    VkRenderDevice& device = fixture.device;
    if (device.GetTransferQueueMode() != TransferQueueMode::GraphicsFallback)
    {
        SKIP(
            "this device has an asynchronous transfer queue (RADV family 1 queue 1); the single-family fallback "
            "row requires a one-family device such as llvmpipe, and is skipped loudly so a green RADV run is not "
            "read as evidence for the fallback");
    }
    REQUIRE_FALSE(device.HasAsyncTransferQueue());
    CHECK(device.GetTransferQueue() == device.GetGraphicsQueue());
    CHECK(device.GetTransferQueueFamily() == device.GetGraphicsQueueFamily());

    VkGraphResourceAllocator graphAllocator(device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator});
    builder.AddResource("FallbackStaging", HostBufferDesc(16));
    builder.AddResource("FallbackDest", HostBufferDesc(16));
    builder.AddResource("FallbackFill", DeviceBufferDesc(16));
    static constexpr std::array<uint32_t, 4> kData{0xFA11BACCU, 0x00000002U, 0x00000003U, 0x00000004U};

    builder.AddNode(
        {.nodeName = "StageFallback",
         .queueType = QueueType::CPU,
         .resourceUses = {BufferUse("FallbackStaging", ResourceIOType::HOST_WRITE, ResourceUsage::STORAGE_BUFFER)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pStaging = context.GetResource<IGraphBuffer>("FallbackStaging");
             REQUIRE(pStaging != nullptr);
             auto* pWords = static_cast<uint32_t*>(pStaging->Map());
             REQUIRE(pWords != nullptr);
             std::memcpy(pWords, kData.data(), sizeof(kData));
             pStaging->Unmap();
         }});
    builder.AddNode(
        {.nodeName = "FillFallback",
         .queueType = QueueType::GRAPHICS,
         .resourceUses = {BufferUse("FallbackFill", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pFill = context.GetResource<IGraphBuffer>("FallbackFill");
             REQUIRE(pFill != nullptr);
             vkCmdFillBuffer(context.commandBuffer, pFill->buffer(), 0, VK_WHOLE_SIZE, 0xF111U);
         }});
    builder.AddNode(
        {.nodeName = "CopyFallback",
         .queueType = QueueType::COPY,
         .resourceUses = {BufferUse("FallbackStaging", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                          BufferUse("FallbackDest", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
         .execute = [](RenderGraphNodeContext& context)
         {
             auto* pStaging = context.GetResource<IGraphBuffer>("FallbackStaging");
             auto* pDest = context.GetResource<IGraphBuffer>("FallbackDest");
             REQUIRE(pStaging != nullptr);
             REQUIRE(pDest != nullptr);
             VkBufferCopy copy{};
             copy.size = sizeof(kData);
             vkCmdCopyBuffer(context.commandBuffer, pStaging->buffer(), pDest->buffer(), 1, &copy);
         }});
    builder.Build();

    const RenderGraphExecutionPlan& plan = builder.GetExecutionPlan();
    for (const RenderGraphQueueSegment& segment : plan.segments)
    {
        CHECK(segment.queueType == QueueType::GRAPHICS);
    }
    CHECK(plan.GetTransferCount() == 0);
    CHECK(plan.GetDependencyCount() == 0);
    CHECK(plan.GetCrossExecutionCount() == 0);

    builder.Execute();
    builder.WaitIdle();
    auto* pDest = static_cast<IGraphBuffer*>(builder.ResolveResource("FallbackDest"));
    REQUIRE(pDest != nullptr);
    const auto* pWords = static_cast<const uint32_t*>(pDest->Map());
    REQUIRE(pWords != nullptr);
    for (std::size_t i = 0; i < kData.size(); ++i) CHECK(pWords[i] == kData[i]);
    pDest->Unmap();
}
