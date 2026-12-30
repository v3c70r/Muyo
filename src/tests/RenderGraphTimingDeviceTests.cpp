// Device cases for GPU timings (#197, M2 timing half).
//
// The device-free half in `RenderGraphTimingTest.cpp` proves the interval assembly rules; these cases prove
// the mechanism against a real query pool and a real submission loop:
//
//  * the query-pool API reports availability without `VK_QUERY_RESULT_WAIT_BIT`, and calibration is
//    request-only;
//  * a graph with timing installed reads one execution's timings after its timeline completes while a later
//    execution is still in flight (the later execution is gated on a caller timeline, so a queue wait or a
//    slot wait in the poll would hang the case);
//  * traces arrive in execution order even when a later execution completes first;
//  * timing off keeps the synchronous structural trace with `capabilities.timings` false.
//
// The graph case uses raw test buffers and a placeholder allocator rather than `VkGraphResourceAllocator`, so
// it runs in the ray-tracing build on a device whose allocator pools cannot be created.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Debug.h"
#include "LibraryTestDevice.h"
#include "QueryPool.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphExecutionPlan.h"
#include "RenderGraph/RenderGraphResources.h"
#include "RenderGraph/RenderGraphTrace.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;

constexpr VkDeviceSize kRegionBytes = 512ULL * 1024ULL;
constexpr VkDeviceSize kTimingBufferBytes = 2ULL * kRegionBytes;

/// Prints a loud scope line and skips a case the selected device cannot run.
void SkipTimingCase(const std::string& reason)
{
    std::cerr << "[timing test] SKIP: " << reason << std::endl;
    SKIP(reason);
}

/// States the timestamp scope a timing case actually ran with, beside `[test device]`: whether calibration
/// was requested, the two families' valid bits and the clock-domain state are what make a green timing result
/// mean something.
void LogTimingScope(const VkRenderDevice& device)
{
    const TimestampCapabilities& capabilities = device.GetTimestampCapabilities();
    std::cerr << "[timing test] device=\"" << device.GetPhysicalDeviceName() << "\""
              << " timestampValidBits gfx=" << capabilities.validBitsGraphics
              << " compute=" << capabilities.validBitsCompute << ", period=" << capabilities.periodNs << " ns"
              << ", computeAndGraphics=" << (capabilities.bTimestampComputeAndGraphics ? "true" : "false")
              << ", calibrated="
              << (capabilities.bCalibratedTimestampsEnabled
                      ? "enabled"
                      : (capabilities.bCalibratedTimestampsSupported ? "supported/not-requested" : "unsupported"))
              << ", shared-clock=" << (capabilities.bSharedClockDomain ? "yes" : "no")
              << ", dedicated-compute=" << (device.IsComputeQueueDedicated() ? "yes" : "no") << std::endl;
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

VkFence CreateFence(VkDevice device)
{
    VkFenceCreateInfo createInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    VK_ASSERT(vkCreateFence(device, &createInfo, nullptr, &fence));
    return fence;
}

void WaitTimeline(VkDevice device, VkSemaphore semaphore, uint64_t value)
{
    VkSemaphoreWaitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    waitInfo.semaphoreCount = 1;
    waitInfo.pSemaphores = &semaphore;
    waitInfo.pValues = &value;
    VK_ASSERT(vkWaitSemaphores(device, &waitInfo, 5'000'000'000ULL));
}

/// A raw test buffer implementing just enough of `IGraphBuffer` for an imported, heap-free node.
class TestGraphBuffer final : public IGraphBuffer
{
public:
    TestGraphBuffer(VkPhysicalDevice physicalDevice, VkDevice device, VkDeviceSize size, VkBufferUsageFlags usage)
        : m_device(device), m_size(size), m_usage(usage)
    {
        VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferInfo.size = size;
        bufferInfo.usage = usage;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VK_ASSERT(vkCreateBuffer(device, &bufferInfo, nullptr, &m_buffer));

        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, m_buffer, &requirements);
        VkPhysicalDeviceMemoryProperties memoryProperties{};
        vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memoryProperties);
        uint32_t memoryType = UINT32_MAX;
        for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i)
        {
            if ((requirements.memoryTypeBits & (1U << i)) == 0) continue;
            if ((memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0)
            {
                memoryType = i;
                break;
            }
        }
        if (memoryType == UINT32_MAX)
        {
            for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i)
            {
                if ((requirements.memoryTypeBits & (1U << i)) != 0)
                {
                    memoryType = i;
                    break;
                }
            }
        }
        if (memoryType == UINT32_MAX)
        {
            throw std::runtime_error("TestGraphBuffer: no memory type satisfies the buffer requirements");
        }
        VkMemoryAllocateInfo allocateInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocateInfo.allocationSize = requirements.size;
        allocateInfo.memoryTypeIndex = memoryType;
        VK_ASSERT(vkAllocateMemory(device, &allocateInfo, nullptr, &m_memory));
        VK_ASSERT(vkBindBufferMemory(device, m_buffer, m_memory, 0));
    }

    ~TestGraphBuffer() override
    {
        if (m_memory != VK_NULL_HANDLE) vkFreeMemory(m_device, m_memory, nullptr);
        if (m_buffer != VK_NULL_HANDLE) vkDestroyBuffer(m_device, m_buffer, nullptr);
    }

    TestGraphBuffer(const TestGraphBuffer&) = delete;
    TestGraphBuffer& operator=(const TestGraphBuffer&) = delete;

    ResourceKind GetResourceKind() const override { return ResourceKind::BUFFER; }
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_BUFFER; }
    void SetDebugName(const std::string&) const override {}
    VkBuffer buffer() const override { return m_buffer; }
    size_t GetSize() const override { return static_cast<size_t>(m_size); }
    size_t GetCapacity() const override { return static_cast<size_t>(m_size); }
    VkBufferUsageFlags GetBufferUsage() const override { return m_usage; }
    GraphMemoryUsage GetMemoryUsage() const override { return GraphMemoryUsage::GpuOnly; }
    void* Map() override
    {
        void* pData = nullptr;
        return vkMapMemory(m_device, m_memory, 0, m_size, 0, &pData) == VK_SUCCESS ? pData : nullptr;
    }
    void Unmap() override { vkUnmapMemory(m_device, m_memory); }
    void SetData(const void* pData, size_t size) override
    {
        if (pData == nullptr || size == 0) return;
        void* pMapped = Map();
        if (pMapped != nullptr)
        {
            std::memcpy(pMapped, pData, std::min<size_t>(size, static_cast<size_t>(m_size)));
            Unmap();
        }
    }

private:
    VkDevice m_device = VK_NULL_HANDLE;
    VkDeviceSize m_size = 0;
    VkBufferUsageFlags m_usage = 0;
    VkBuffer m_buffer = VK_NULL_HANDLE;
    VkDeviceMemory m_memory = VK_NULL_HANDLE;
};

/// The graph requires a resource-allocator service; the timing cases declare no graph-owned resource, so
/// every allocation call is a test bug rather than something to implement.
class UnusedGraphAllocator final : public IGraphResourceAllocator
{
public:
    std::unique_ptr<IGraphBuffer> CreateBuffer(size_t, VkBufferUsageFlags, GraphMemoryUsage, const std::string&,
                                               GraphBufferPool) override
    {
        throw std::runtime_error(
            "UnusedGraphAllocator::CreateBuffer called by a timing test with no graph-owned "
            "resources");
    }
    std::unique_ptr<IGraphImage> CreateImage(const VkImageCreateInfo&, GraphMemoryUsage, const std::string&) override
    {
        throw std::runtime_error(
            "UnusedGraphAllocator::CreateImage called by a timing test with no graph-owned "
            "resources");
    }
    VkBuffer CreateUnboundBuffer(VkDeviceSize, VkBufferUsageFlags) override
    {
        throw std::runtime_error("UnusedGraphAllocator::CreateUnboundBuffer called by a timing test");
    }
    void DestroyUnboundBuffer(VkBuffer) override
    {
        throw std::runtime_error("UnusedGraphAllocator::DestroyUnboundBuffer called by a timing test");
    }
    VkMemoryRequirements QueryBufferRequirements(VkBuffer) const override
    {
        throw std::runtime_error("UnusedGraphAllocator::QueryBufferRequirements called by a timing test");
    }
    VkImage CreateUnboundImage(const VkImageCreateInfo&) override
    {
        throw std::runtime_error("UnusedGraphAllocator::CreateUnboundImage called by a timing test");
    }
    void DestroyUnboundImage(VkImage) override
    {
        throw std::runtime_error("UnusedGraphAllocator::DestroyUnboundImage called by a timing test");
    }
    VkMemoryRequirements QueryImageRequirements(VkImage) const override
    {
        throw std::runtime_error("UnusedGraphAllocator::QueryImageRequirements called by a timing test");
    }
    GraphMemoryBlock AllocateAliasingBlock(const VkMemoryRequirements&, GraphMemoryUsage) override
    {
        throw std::runtime_error("UnusedGraphAllocator::AllocateAliasingBlock called by a timing test");
    }
    void BindBufferToBlock(VkBuffer, GraphMemoryBlock, VkDeviceSize) override
    {
        throw std::runtime_error("UnusedGraphAllocator::BindBufferToBlock called by a timing test");
    }
    void BindImageToBlock(VkImage, GraphMemoryBlock, VkDeviceSize) override
    {
        throw std::runtime_error("UnusedGraphAllocator::BindImageToBlock called by a timing test");
    }
    void FreeAliasingBlock(GraphMemoryBlock&) override
    {
        throw std::runtime_error("UnusedGraphAllocator::FreeAliasingBlock called by a timing test");
    }
    void AllocateBuffer(size_t, VkBufferUsageFlags, GraphMemoryUsage, VkBuffer&, GraphMemoryBlock&) override
    {
        throw std::runtime_error("UnusedGraphAllocator::AllocateBuffer called by a timing test");
    }
    void FreeBuffer(VkBuffer&, GraphMemoryBlock&) override
    {
        throw std::runtime_error("UnusedGraphAllocator::FreeBuffer called by a timing test");
    }
    void* MapMemory(GraphMemoryBlock, VkDeviceSize) override
    {
        throw std::runtime_error("UnusedGraphAllocator::MapMemory called by a timing test");
    }
    void UnmapMemory(GraphMemoryBlock) override
    {
        throw std::runtime_error("UnusedGraphAllocator::UnmapMemory called by a timing test");
    }
    VkImageView CreateImageView(const VkImageViewCreateInfo&) override
    {
        throw std::runtime_error("UnusedGraphAllocator::CreateImageView called by a timing test");
    }
    void DestroyImageView(VkImageView) override
    {
        throw std::runtime_error("UnusedGraphAllocator::DestroyImageView called by a timing test");
    }
};

/// Add the two-node graph the timing cases run: a graphics fill followed by an async compute copy that reads
/// the first buffer. Both nodes write disjoint per-execution regions so two in-flight executions do not race.
/// @param builder Graph to add the nodes to; the two buffers must already be imported as "First" and "Second".
/// @param first Source buffer.
/// @param second Destination buffer.
/// @param nextRegion Per-execution region counter for the fill node.
/// @param currentRegion Region recorded by the fill node, read by the copy node in the same execution.
void AddFillAndCopyNodes(RenderGraphBuilder& builder, VkBuffer first, VkBuffer second, uint32_t& nextRegion,
                         uint32_t& currentRegion)
{
    const auto bufferUse = [](const char* handle, ResourceIOType io, ResourceUsage usage) -> ResourceUse
    { return ResourceUse{.handle = ResourceHandle(handle), .io = io, .usage = usage, .kind = ResourceKind::BUFFER}; };

    builder.AddNode(RenderGraphNodeCreateInfo{
        .nodeName = "Fill",
        .queueType = QueueType::GRAPHICS,
        .resourceUses = {bufferUse("First", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
        .execute = [first, &nextRegion, &currentRegion](RenderGraphNodeContext& context)
        {
            const uint32_t region = nextRegion++ % 2U;
            currentRegion = region;
            vkCmdFillBuffer(context.commandBuffer, first, region * kRegionBytes, kRegionBytes, 0x5A5A5A5AU);
        }});
    builder.AddNode(RenderGraphNodeCreateInfo{
        .nodeName = "Copy",
        .queueType = QueueType::COMPUTE,
        .async = true,
        .resourceUses = {bufferUse("First", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE),
                         bufferUse("Second", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST)},
        .execute = [first, second, &currentRegion](RenderGraphNodeContext& context)
        {
            const VkDeviceSize offset = currentRegion * kRegionBytes;
            VkBufferCopy copy{};
            copy.srcOffset = offset;
            copy.dstOffset = offset;
            copy.size = kRegionBytes;
            vkCmdCopyBuffer(context.commandBuffer, first, second, 1, &copy);
        }});
    builder.AddDependency("Fill", "Copy");
}

/// @return The timing trace node named `name`.
const TraceNode& NodeNamed(const RenderGraphTrace& trace, std::string_view name)
{
    for (const TraceNode& node : trace.nodes)
    {
        if (node.name == name) return node;
    }
    FAIL("no node named " << name);
    return trace.nodes.front();
}

/// @return The whole-queue interval for `queueType`.
const TraceQueueInterval& QueueOf(const RenderGraphTrace& trace, QueueType queueType)
{
    for (const TraceQueueInterval& queue : trace.queues)
    {
        if (queue.queueType == queueType) return queue;
    }
    FAIL("no queue entry for " << NameOf(queueType));
    return trace.queues.front();
}

/// Check the structural and temporal shape the timing cases expect from one execution trace.
/// @param trace Timing trace to inspect.
/// @param capabilities Device timestamp capabilities.
/// @param bDedicatedCompute True when graphics and compute run on separate queue families.
/// @param expectedExecution Execution counter the trace must carry.
void CheckTimedTrace(const RenderGraphTrace& trace, const TimestampCapabilities& capabilities, bool bDedicatedCompute,
                     uint64_t expectedExecution)
{
    CHECK(trace.execution == expectedExecution);
    REQUIRE(trace.segments.size() == 2);
    REQUIRE(trace.queues.size() == 2);
    REQUIRE(trace.nodes.size() == 2);

    const auto expectedValidity = [](uint32_t validBits) { return validBits != 0; };
    const bool bGraphicsTimed = expectedValidity(capabilities.validBitsGraphics);
    const bool bComputeTimed = expectedValidity(capabilities.validBitsCompute);

    CHECK(trace.scope.timestamps.bKnown);
    CHECK(trace.scope.timestamps.validBitsGraphics == capabilities.validBitsGraphics);
    CHECK(trace.scope.timestamps.validBitsCompute == capabilities.validBitsCompute);
    CHECK(trace.scope.timestamps.validBitsTransfer == capabilities.validBitsTransfer);
    CHECK(trace.scope.timestamps.periodNs == capabilities.periodNs);
    CHECK(trace.scope.timestamps.bCalibrated == capabilities.bCalibratedTimestampsEnabled);
    CHECK(trace.scope.timestamps.bSharedDomain ==
          ((!bDedicatedCompute && trace.scope.transferFamily == trace.scope.graphicsFamily) ||
           trace.scope.timestamps.bCalibrated));

    CHECK(trace.segments[0].gpu.valid == bGraphicsTimed);
    CHECK(trace.segments[1].gpu.valid == bComputeTimed);
    CHECK(NodeNamed(trace, "Fill").gpu.valid == bGraphicsTimed);
    CHECK(NodeNamed(trace, "Copy").gpu.valid == bComputeTimed);
    CHECK(QueueOf(trace, QueueType::GRAPHICS).gpu.valid == bGraphicsTimed);
    CHECK(QueueOf(trace, QueueType::COMPUTE).gpu.valid == bComputeTimed);

    if (bGraphicsTimed)
    {
        const TraceNode& fill = NodeNamed(trace, "Fill");
        CHECK(fill.gpu.endNs > fill.gpu.beginNs);
        CHECK(trace.segments[0].gpu.endNs > trace.segments[0].gpu.beginNs);
        CHECK(QueueOf(trace, QueueType::GRAPHICS).gpu.endNs > QueueOf(trace, QueueType::GRAPHICS).gpu.beginNs);
    }
    if (bComputeTimed)
    {
        const TraceNode& copy = NodeNamed(trace, "Copy");
        CHECK(copy.gpu.endNs > copy.gpu.beginNs);
        CHECK(trace.segments[1].gpu.endNs > trace.segments[1].gpu.beginNs);
        CHECK(QueueOf(trace, QueueType::COMPUTE).gpu.endNs > QueueOf(trace, QueueType::COMPUTE).gpu.beginNs);
    }

    const std::string json = ToJson(trace);
    CHECK(json.find("\"timings\":true") != std::string::npos);
    const std::string text = ToText(trace);
    CHECK(text.find("timings=measured") != std::string::npos);
    CHECK(text.find("calibrated=") != std::string::npos);
    CHECK(text.find("node Fill  gpu") != std::string::npos);
    CHECK(text.find("queue   gfx family=") != std::string::npos);
}
}  // namespace

TEST_CASE("Device timestamps: capabilities, calibrated sampling and availability-aware readback", "[Device][Timing]")
{
    ValidatedDevice fixture(/*bRequestCalibratedTimestamps=*/true);
    VkRenderDevice& device = fixture.device;
    REQUIRE(device.IsValidationLayerEnabled());
    REQUIRE(device.HasDebugMessenger());

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device.GetPhysicalDevice(), &properties);
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(device.GetPhysicalDevice(), &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(device.GetPhysicalDevice(), &familyCount, families.data());

    const TimestampCapabilities& capabilities = device.GetTimestampCapabilities();
    LogTimingScope(device);
    CHECK(capabilities.validBitsGraphics == families[device.GetGraphicsQueueFamily()].timestampValidBits);
    CHECK(capabilities.validBitsCompute == families[device.GetComputeQueueFamily()].timestampValidBits);
    CHECK(capabilities.validBitsTransfer == (device.GetTransferQueueMode() == TransferQueueMode::TransferOnlyFamily
                                                 ? 0U
                                                 : families[device.GetTransferQueueFamily()].timestampValidBits));
    CHECK(capabilities.periodNs == static_cast<double>(properties.limits.timestampPeriod));
    CHECK(capabilities.periodNs > 0.0);
    CHECK(capabilities.bTimestampComputeAndGraphics == (properties.limits.timestampComputeAndGraphics == VK_TRUE));
    const char* calibrationExtension = FindCalibratedTimestampsExtension(device.GetPhysicalDevice());
    CHECK(capabilities.bCalibratedTimestampsSupported == (calibrationExtension != nullptr));
    if (calibrationExtension != nullptr)
    {
        CHECK(capabilities.bCalibratedTimestampsEnabled);
    }
    else
    {
        CHECK_FALSE(capabilities.bCalibratedTimestampsEnabled);
    }
    CHECK(capabilities.bSharedClockDomain ==
          (!device.IsComputeQueueDedicated() || capabilities.bCalibratedTimestampsEnabled));

    if (capabilities.bCalibratedTimestampsEnabled)
    {
        TimestampCalibration calibration;
        REQUIRE(device.SampleCalibratedTimestamps(calibration));
        CHECK(calibration.deviceTicks > 0);
        CHECK(calibration.hostNs > 0);
        CHECK(calibration.maxDeviationNs > 0);
        CHECK(calibration.hostDomain != VK_TIME_DOMAIN_MAX_ENUM_KHR);
    }

    if (capabilities.validBitsGraphics == 0)
    {
        SkipTimingCase("the graphics family reports timestampValidBits 0 on " + std::string(properties.deviceName));
    }

    TimestampQueryPool pool(device, 2);
    CHECK(pool.GetQueryCount() == 2);
    CHECK_THROWS_AS(TimestampQueryPool(device, 0), std::invalid_argument);
    CHECK_THROWS_AS(pool.Reset(VK_NULL_HANDLE, 0, 0), std::invalid_argument);
    CHECK_THROWS_AS(pool.Reset(VK_NULL_HANDLE, 1, 5), std::invalid_argument);
    CHECK_THROWS_AS(pool.WriteTimestamp(VK_NULL_HANDLE, 9, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT), std::invalid_argument);
    CHECK_THROWS_AS(pool.WriteTimestamp(VK_NULL_HANDLE, 0,
                                        VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT),
                    std::invalid_argument);
    std::span<TimestampQueryResult> emptyResults;
    CHECK_THROWS_AS(pool.Read(emptyResults), std::invalid_argument);

    VkDevice vkDevice = device.GetDevice();
    VkFence done = CreateFence(vkDevice);
    VkCommandBuffer commandBuffer = device.AllocateReusablePrimaryCommandbuffer();

    const auto submit = [&](VkSemaphore waitSemaphore, uint64_t waitValue)
    {
        VkSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        VkCommandBufferSubmitInfo commandBufferInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        commandBufferInfo.commandBuffer = commandBuffer;
        VkSubmitInfo2 submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        submitInfo.commandBufferInfoCount = 1;
        submitInfo.pCommandBufferInfos = &commandBufferInfo;
        if (waitSemaphore != VK_NULL_HANDLE)
        {
            waitInfo.semaphore = waitSemaphore;
            waitInfo.value = waitValue;
            waitInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            submitInfo.waitSemaphoreInfoCount = 1;
            submitInfo.pWaitSemaphoreInfos = &waitInfo;
        }
        VK_ASSERT(vkQueueSubmit2(device.GetGraphicsQueue(), 1, &submitInfo, done));
    };

    // First submission only resets the queries, and is waited for: a query is uninitialized until its first
    // reset has executed, and reading before that would be invalid usage.
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_ASSERT(vkBeginCommandBuffer(commandBuffer, &beginInfo));
    pool.Reset(commandBuffer);
    VK_ASSERT(vkEndCommandBuffer(commandBuffer));
    submit(VK_NULL_HANDLE, 0);
    VK_ASSERT(vkWaitForFences(vkDevice, 1, &done, VK_TRUE, 5'000'000'000ULL));
    VK_ASSERT(vkResetFences(vkDevice, 1, &done));

    // After the reset executed and before any timestamp is written, both queries are initialized and
    // unavailable. `Read` passes no WAIT_BIT and reports that availability instead of waiting for a write.
    // (Some software drivers block a query read while a write to the same pool is pending, so the pending
    // case is deliberately not exercised here; the graph never reads a pool before its execution completed.)
    std::vector<TimestampQueryResult> results(2);
    CHECK_FALSE(pool.Read(results));
    CHECK_FALSE(results[0].bAvailable);
    CHECK_FALSE(results[1].bAvailable);

    // A second submission writes the timestamps; once its fence signals, the results are available.
    VK_ASSERT(vkBeginCommandBuffer(commandBuffer, &beginInfo));
    pool.WriteTimestamp(commandBuffer, 0, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    pool.WriteTimestamp(commandBuffer, 1, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
    VK_ASSERT(vkEndCommandBuffer(commandBuffer));
    submit(VK_NULL_HANDLE, 0);
    VK_ASSERT(vkWaitForFences(vkDevice, 1, &done, VK_TRUE, 5'000'000'000ULL));

    CHECK(pool.Read(results));
    CHECK(results[0].bAvailable);
    CHECK(results[1].bAvailable);
    CHECK(results[1].ticks >= results[0].ticks);

    device.FreeReusablePrimaryCommandbuffer(commandBuffer);
    vkDestroyFence(vkDevice, done, nullptr);
}

TEST_CASE("Device timestamps: calibration is request-only", "[Device][Timing]")
{
    ValidatedDevice fixture(/*bRequestCalibratedTimestamps=*/false);
    const TimestampCapabilities& capabilities = fixture.device.GetTimestampCapabilities();
    const char* calibrationExtension = FindCalibratedTimestampsExtension(fixture.device.GetPhysicalDevice());
    CHECK(capabilities.bCalibratedTimestampsSupported == (calibrationExtension != nullptr));
    CHECK_FALSE(capabilities.bCalibratedTimestampsEnabled);
    CHECK(capabilities.bSharedClockDomain == !fixture.device.IsComputeQueueDedicated());

    TimestampCalibration calibration;
    calibration.deviceTicks = 123;
    calibration.hostNs = 456;
    CHECK_FALSE(fixture.device.SampleCalibratedTimestamps(calibration));
    CHECK(calibration.deviceTicks == 0);
    CHECK(calibration.hostNs == 0);
}

TEST_CASE("RenderGraph timings: async readback delivers in order while later work is in flight",
          "[RenderGraph][Timing]")
{
    ValidatedDevice fixture(/*bRequestCalibratedTimestamps=*/true);
    VkRenderDevice& device = fixture.device;
    REQUIRE(device.IsValidationLayerEnabled());
    REQUIRE(device.HasDebugMessenger());

    const TimestampCapabilities capabilities = device.GetTimestampCapabilities();
    LogTimingScope(device);
    if (capabilities.validBitsGraphics == 0)
    {
        SkipTimingCase("the graphics family reports timestampValidBits 0 on " +
                       std::string(device.GetPhysicalDeviceName()));
    }
    const bool bDedicatedCompute = device.IsComputeQueueDedicated();
    if (capabilities.validBitsCompute == 0)
    {
        std::cerr << "[timing test] compute family reports timestampValidBits 0; compute intervals will stay invalid"
                  << std::endl;
    }

    TestGraphBuffer first(device.GetPhysicalDevice(), device.GetDevice(), kTimingBufferBytes,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    TestGraphBuffer second(device.GetPhysicalDevice(), device.GetDevice(), kTimingBufferBytes,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    UnusedGraphAllocator allocator;
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &allocator},
                               /*inFlightCount=*/2);
    builder.ImportResource("First", &first);
    builder.ImportResource("Second", &second);
    uint32_t nextRegion = 0;
    uint32_t currentRegion = 0;
    AddFillAndCopyNodes(builder, first.buffer(), second.buffer(), nextRegion, currentRegion);

    std::vector<RenderGraphTrace> structural;
    std::vector<RenderGraphTrace> timed;
    builder.SetTraceSink([&structural](RenderGraphTrace trace) { structural.push_back(std::move(trace)); });
    builder.SetTimingSink([&timed](RenderGraphTrace trace) { timed.push_back(std::move(trace)); });
    builder.Build();
    REQUIRE(builder.GetExecutionPlan().GetSegmentCount() == 2);
    CHECK(builder.GetExecutionPlan().segments[0].queueType == QueueType::GRAPHICS);
    CHECK(builder.GetExecutionPlan().segments[1].queueType == QueueType::COMPUTE);

    VkDevice vkDevice = device.GetDevice();
    VkSemaphore gateA = CreateTimeline(vkDevice, 0);
    VkSemaphore gateB = CreateTimeline(vkDevice, 0);
    VkSemaphore done = CreateTimeline(vkDevice, 0);
    VkFence cDone = CreateFence(vkDevice);

    // Execution A and B are submitted back to back, both gated, with B behind a gate that stays closed.
    builder.Execute(
        RenderGraphExecuteInfo{.waitSemaphore = gateA, .waitValue = 1, .signalSemaphore = done, .signalValue = 1});
    builder.Execute(
        RenderGraphExecuteInfo{.waitSemaphore = gateB, .waitValue = 1, .signalSemaphore = done, .signalValue = 2});
    REQUIRE(structural.size() == 2);
    CHECK(structural[0].execution == 0);
    CHECK(structural[1].execution == 1);
    for (const RenderGraphTrace& trace : structural)
    {
        CHECK_FALSE(trace.scope.timestamps.bKnown);
        CHECK_FALSE(trace.scope.timestamps.bCalibrated);
        CHECK(trace.scope.timestamps.validBitsGraphics == capabilities.validBitsGraphics);
        CHECK(ToJson(trace).find("\"timings\":false") != std::string::npos);
        for (const TraceNode& node : trace.nodes) CHECK_FALSE(node.gpu.valid);
        for (const TraceSegment& segment : trace.segments) CHECK_FALSE(segment.gpu.valid);
        for (const TraceQueueInterval& queue : trace.queues) CHECK_FALSE(queue.gpu.valid);
    }
    // Nothing has been read back yet, so the timing sink has received nothing.
    CHECK(timed.empty());

    // Release only A. Its timeline reaches 1; B is still blocked on gateB.
    VkSemaphoreSignalInfo signalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    signalInfo.semaphore = gateA;
    signalInfo.value = 1;
    VK_ASSERT(vkSignalSemaphore(vkDevice, &signalInfo));
    WaitTimeline(vkDevice, done, 1);
    uint64_t doneValue = 0;
    VK_ASSERT(vkGetSemaphoreCounterValue(vkDevice, done, &doneValue));
    CHECK(doneValue == 1);
    CHECK(timed.empty());

    if (bDedicatedCompute)
    {
        // The poll reads A's query pool and delivers A while B is still gated, so it proves the read waits on
        // neither the queue nor the slot. A queue wait or a slot wait here would not return until gateB is
        // released below.
        CHECK(builder.PollTimings() == 1);
        REQUIRE(timed.size() == 1);
        CheckTimedTrace(timed[0], capabilities, bDedicatedCompute, 0);

        // Release B and wait for it. Its result is delivered on the next poll.
        signalInfo.semaphore = gateB;
        signalInfo.value = 1;
        VK_ASSERT(vkSignalSemaphore(vkDevice, &signalInfo));
        WaitTimeline(vkDevice, done, 2);
        CHECK(builder.PollTimings() == 1);
        REQUIRE(timed.size() == 2);
        CheckTimedTrace(timed[1], capabilities, bDedicatedCompute, 1);
    }
    else
    {
        // Single-family topology: graphics and compute share one queue, so later work is queued behind B's
        // gate. lavapipe's vkGetQueryPoolResults calls vkDeviceWaitIdle internally (Mesa lvp_GetQueryPoolResults),
        // which would block a host read until B is released; the graph itself issues no wait. Release B first,
        // then read both executions in order.
        std::cerr << "[timing test] single-family topology: both gated executions are released before readback "
                  << "because the software driver serialises query reads with pending queue work; the in-flight "
                  << "poll is asserted on a dedicated-compute device" << std::endl;
        signalInfo.semaphore = gateB;
        signalInfo.value = 1;
        VK_ASSERT(vkSignalSemaphore(vkDevice, &signalInfo));
        WaitTimeline(vkDevice, done, 2);
        CHECK(builder.PollTimings() == 2);
        REQUIRE(timed.size() == 2);
        CheckTimedTrace(timed[0], capabilities, bDedicatedCompute, 0);
        CheckTimedTrace(timed[1], capabilities, bDedicatedCompute, 1);
    }

    // A third execution reuses A's slot after its results were read: its query range is reset before the new
    // timestamps are written, and its trace is delivered with its own intervals.
    builder.Execute(RenderGraphExecuteInfo{.signalFence = cDone});

    VK_ASSERT(vkWaitForFences(vkDevice, 1, &cDone, VK_TRUE, 5'000'000'000ULL));
    CHECK(builder.PollTimings() == 1);
    REQUIRE(timed.size() == 3);
    CheckTimedTrace(timed[2], capabilities, bDedicatedCompute, 2);

    builder.WaitIdle();
    CHECK(builder.PollTimings() == 0);
    CHECK(structural.size() == 3);

    vkDestroyFence(vkDevice, cDone, nullptr);
    vkDestroySemaphore(vkDevice, gateA, nullptr);
    vkDestroySemaphore(vkDevice, gateB, nullptr);
    vkDestroySemaphore(vkDevice, done, nullptr);
}

TEST_CASE("RenderGraph timings: timing off keeps the synchronous structural trace", "[RenderGraph][Timing]")
{
    ValidatedDevice fixture;
    VkRenderDevice& device = fixture.device;
    REQUIRE(device.IsValidationLayerEnabled());
    REQUIRE(device.HasDebugMessenger());

    const TimestampCapabilities capabilities = device.GetTimestampCapabilities();
    TestGraphBuffer first(device.GetPhysicalDevice(), device.GetDevice(), kTimingBufferBytes,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    TestGraphBuffer second(device.GetPhysicalDevice(), device.GetDevice(), kTimingBufferBytes,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    UnusedGraphAllocator allocator;
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &allocator},
                               /*inFlightCount=*/1);
    builder.ImportResource("First", &first);
    builder.ImportResource("Second", &second);
    uint32_t nextRegion = 0;
    uint32_t currentRegion = 0;
    AddFillAndCopyNodes(builder, first.buffer(), second.buffer(), nextRegion, currentRegion);

    std::vector<RenderGraphTrace> structural;
    builder.SetTraceSink([&structural](RenderGraphTrace trace) { structural.push_back(std::move(trace)); });
    builder.Build();

    builder.Execute();
    REQUIRE(structural.size() == 1);
    const RenderGraphTrace& trace = structural.front();
    CHECK_FALSE(trace.scope.timestamps.bKnown);
    CHECK_FALSE(trace.scope.timestamps.bCalibrated);
    CHECK(trace.scope.timestamps.validBitsGraphics == capabilities.validBitsGraphics);
    CHECK(trace.scope.timestamps.validBitsCompute == capabilities.validBitsCompute);
    CHECK(trace.scope.timestamps.periodNs == capabilities.periodNs);
    CHECK(ToJson(trace).find("\"timings\":false") != std::string::npos);
    CHECK(ToText(trace).find("timings=unavailable") != std::string::npos);
    for (const TraceNode& node : trace.nodes) CHECK_FALSE(node.gpu.valid);
    for (const TraceSegment& segment : trace.segments) CHECK_FALSE(segment.gpu.valid);
    for (const TraceQueueInterval& queue : trace.queues) CHECK_FALSE(queue.gpu.valid);
}

TEST_CASE("RenderGraph timings: dedicated compute without calibration does not claim a shared domain",
          "[RenderGraph][Timing]")
{
    // A dedicated-compute device with timestampComputeAndGraphics==true but no calibrated-timestamps
    // extension requested: both lanes are timed, but timestampComputeAndGraphics says only that the queues
    // support timestamps, not that their clocks agree. The trace must report per-queue intervals with
    // shared_domain false rather than presenting one timeline.
    ValidatedDevice fixture(/*bRequestCalibratedTimestamps=*/false);
    VkRenderDevice& device = fixture.device;
    REQUIRE(device.IsValidationLayerEnabled());
    REQUIRE(device.HasDebugMessenger());
    const TimestampCapabilities capabilities = device.GetTimestampCapabilities();
    LogTimingScope(device);
    INFO("timestampComputeAndGraphics=" << capabilities.bTimestampComputeAndGraphics);

    if (capabilities.validBitsGraphics == 0 || capabilities.validBitsCompute == 0)
    {
        SkipTimingCase(
            "this device cannot time both lanes (graphics=" + std::to_string(capabilities.validBitsGraphics) +
            ", compute=" + std::to_string(capabilities.validBitsCompute) + ")");
    }
    if (!device.IsComputeQueueDedicated())
    {
        SkipTimingCase("this device has one queue family, so there is no cross-family clock-domain claim to test");
    }

    TestGraphBuffer first(device.GetPhysicalDevice(), device.GetDevice(), kTimingBufferBytes,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    TestGraphBuffer second(device.GetPhysicalDevice(), device.GetDevice(), kTimingBufferBytes,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    UnusedGraphAllocator allocator;
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &allocator},
                               /*inFlightCount=*/1);
    builder.ImportResource("First", &first);
    builder.ImportResource("Second", &second);
    uint32_t nextRegion = 0;
    uint32_t currentRegion = 0;
    AddFillAndCopyNodes(builder, first.buffer(), second.buffer(), nextRegion, currentRegion);

    std::vector<RenderGraphTrace> timed;
    builder.SetTimingSink([&timed](RenderGraphTrace trace) { timed.push_back(std::move(trace)); });
    builder.Build();
    builder.Execute();
    REQUIRE(timed.size() == 1);

    const RenderGraphTrace& trace = timed.front();
    CHECK_FALSE(trace.scope.timestamps.bCalibrated);
    CHECK_FALSE(trace.scope.timestamps.bSharedDomain);
    REQUIRE(NodeNamed(trace, "Fill").gpu.valid);
    REQUIRE(NodeNamed(trace, "Copy").gpu.valid);
    CheckTimedTrace(trace, capabilities, /*bDedicatedCompute=*/true, 0);
}

TEST_CASE("RenderGraph timings: analysis and summaries derive from a measured device trace", "[RenderGraph][Timing]")
{
    // The #197 analysis half against a real query pool: one measured execution must yield lane
    // occupancy, bubble geometry consistent with the trace, a critical path whose availability
    // follows the clock-domain rule, and summaries that reproduce the trace's own intervals.
    ValidatedDevice fixture(/*bRequestCalibratedTimestamps=*/true);
    VkRenderDevice& device = fixture.device;
    REQUIRE(device.IsValidationLayerEnabled());
    REQUIRE(device.HasDebugMessenger());

    const TimestampCapabilities capabilities = device.GetTimestampCapabilities();
    LogTimingScope(device);
    if (capabilities.validBitsGraphics == 0)
    {
        SkipTimingCase("the graphics family reports timestampValidBits 0 on " +
                       std::string(device.GetPhysicalDeviceName()));
    }

    TestGraphBuffer first(device.GetPhysicalDevice(), device.GetDevice(), kTimingBufferBytes,
                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    TestGraphBuffer second(device.GetPhysicalDevice(), device.GetDevice(), kTimingBufferBytes,
                           VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    UnusedGraphAllocator allocator;
    RenderGraphBuilder builder(RenderGraphServices{.device = &device, .resourceAllocator = &allocator},
                               /*inFlightCount=*/1);
    builder.ImportResource("First", &first);
    builder.ImportResource("Second", &second);
    uint32_t nextRegion = 0;
    uint32_t currentRegion = 0;
    AddFillAndCopyNodes(builder, first.buffer(), second.buffer(), nextRegion, currentRegion);

    std::vector<RenderGraphTrace> timed;
    builder.SetTimingSink([&timed](RenderGraphTrace trace) { timed.push_back(std::move(trace)); });
    builder.Build();
    builder.Execute();
    REQUIRE(timed.size() == 1);

    const RenderGraphTrace& trace = timed.front();
    const TraceAnalysis analysis = Analyse(trace);

    // Lane occupancy: a lane with a valid segment is reported, and its busy time never exceeds its span.
    REQUIRE(!analysis.lanes.empty());
    for (const TraceLaneOccupancy& lane : analysis.lanes)
    {
        CHECK(lane.busyNs <= lane.spanNs);
    }

    // Bubbles: every gap is a positive span, and a blocking edge names a producer whose measured end
    // falls strictly inside it.
    for (const TraceBubble& bubble : analysis.bubbles)
    {
        CHECK(bubble.durationNs == bubble.endNs - bubble.beginNs);
        CHECK(bubble.endNs > bubble.beginNs);
        if (bubble.bHasBlockingEdge)
        {
            CHECK(bubble.bAttributable);
            const TraceSegment& producer = trace.segments[bubble.blockingEdge.from];
            CHECK(producer.gpu.valid);
            CHECK(producer.gpu.endNs > bubble.beginNs);
            CHECK(producer.gpu.endNs <= bubble.endNs);
        }
    }

    // The critical path is available exactly when the clocks are comparable and every segment is
    // measured; its edges here always run from a lower to a higher segment index.
    const bool bAllMeasured = std::all_of(trace.segments.begin(), trace.segments.end(),
                                          [](const TraceSegment& segment) { return segment.gpu.valid; });
    const bool bAnyMeasured = std::any_of(trace.segments.begin(), trace.segments.end(),
                                          [](const TraceSegment& segment) { return segment.gpu.valid; });
    if (trace.scope.timestamps.bSharedDomain && bAllMeasured)
    {
        REQUIRE(analysis.criticalPath.bAvailable);
        CHECK(analysis.criticalPath.totalNs > 0);
        CHECK(!analysis.criticalPath.segments.empty());
    }
    else
    {
        CHECK_FALSE(analysis.criticalPath.bAvailable);
    }

    // Summaries of one trace: per-node percentiles reproduce the node's own interval, and the
    // execution-span totals are valid under a shared clock domain with at least one measured segment.
    const std::vector<RenderGraphTrace> traces{trace};
    const TraceSummary summary = Summarise(traces);
    CHECK(summary.bTopologyMatch);
    REQUIRE(summary.nodes.size() == trace.nodes.size());
    for (std::size_t i = 0; i < trace.nodes.size(); ++i)
    {
        const TraceNode& node = trace.nodes[i];
        const TraceNodeSummary& nodeSummary = summary.nodes[i];
        CHECK(nodeSummary.node == i);
        CHECK(nodeSummary.name == node.name);
        if (node.gpu.valid)
        {
            CHECK(nodeSummary.samples == 1);
            CHECK(nodeSummary.p50Ns == node.gpu.endNs - node.gpu.beginNs);
            CHECK(nodeSummary.p95Ns == nodeSummary.p50Ns);
        }
        else
        {
            CHECK(nodeSummary.samples == 0);
        }
    }
    // Summarise needs a shared domain and at least one measured segment: its span is the earliest valid
    // begin to the latest valid end, so a trace with some unmeasured segments still reports valid totals.
    if (trace.scope.timestamps.bSharedDomain && bAnyMeasured)
    {
        CHECK(summary.bTotalsValid);
        CHECK(summary.samples == 1);
        uint64_t earliest = UINT64_MAX;
        uint64_t latest = 0;
        for (const TraceSegment& segment : trace.segments)
        {
            if (!segment.gpu.valid)
            {
                continue;
            }
            earliest = std::min(earliest, segment.gpu.beginNs);
            latest = std::max(latest, segment.gpu.endNs);
        }
        CHECK(summary.p50Ns == latest - earliest);
        CHECK(summary.minNs == summary.p50Ns);
        CHECK(summary.maxNs == summary.p50Ns);
    }
    else
    {
        CHECK_FALSE(summary.bTotalsValid);
        CHECK(summary.samples == 0);
    }

    // A diff of one summary against itself is all zeroes, with the totals validity carried through.
    const TraceDiff diff = Diff(summary, summary);
    CHECK(diff.bTopologyMatch);
    CHECK(diff.bTotalsValid == summary.bTotalsValid);
    CHECK(diff.spanDeltaNs == 0);
    for (const TraceNodeDelta& delta : diff.nodes)
    {
        CHECK(delta.p50DeltaNs == 0);
        CHECK(delta.p95DeltaNs == 0);
    }
}
