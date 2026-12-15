// #17, slice A/C: a pipeline cache shared across builders (#321, restored from the moved
// `RenderGraphPipelineCacheTests.cpp`).
//
// The builder's own cache is per-builder, so two builders compile the same declaration twice and a
// builder's teardown releases only its own entries. These cases cover the injected, caller-owned cache:
// both builders must borrow the same VkPipeline, destroying one must not invalidate the other, and a
// swapchain-style ReleaseCachedDeviceObjects() must leave the shared entries alone. The serialized-data
// case covers the driver cache round trip through a fresh PipelineCache.
//
// The device-free null-device constructor case lives in `RenderGraphCacheTests.cpp` in `tests`.

#include <vulkan/vulkan.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "DescriptorHeapService.h"
#include "LibraryTestDevice.h"
#include "RenderGraph/PipelineCache.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "TestShaderSources.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

/// A compute node that writes two uint32s through the heap; the specialization value selects the
/// pipeline key.
RenderGraphNodeCreateInfo MakeCacheNode(const std::string& name, const std::string& resource, uint32_t specValue)
{
    return RenderGraphNodeCreateInfo{.nodeName = name,
                                     .queueType = QueueType::COMPUTE,
                                     .resourceUses = {{.handle = ResourceHandle(resource),
                                                       .io = ResourceIOType::WRITE,
                                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                                       .kind = ResourceKind::BUFFER}},
                                     .shaderNames = {"heapSpecConstant"},
                                     .specializationConstants = {{.id = 0, .value = specValue}, {.id = 1, .value = 3}},
                                     .execute = [resource](RenderGraphNodeContext& ctx)
                                     {
                                         const std::optional<uint32_t> output =
                                             ctx.GetHeapIndex(ResourceHandle(resource), ResourceUsage::STORAGE_BUFFER);
                                         REQUIRE(output.has_value());
                                         struct Push
                                         {
                                             uint32_t x;
                                             uint32_t y;
                                         };
                                         const Push push{*output, 0};
                                         ctx.PushData(0, std::as_bytes(std::span{&push, 1}));
                                         vkCmdDispatch(ctx.commandBuffer, 1, 1, 1);
                                     }};
}

/// The compiled node with `name`, or `VK_NULL_HANDLE` when it is absent.
VkPipeline FindPipeline(RenderGraphBuilder& builder, const std::string& name)
{
    for (const CompiledRenderGraphNode& node : builder.GetCompiledGraph().GetNodes())
    {
        if (node.name == name) return node.pipeline;
    }
    return VK_NULL_HANDLE;
}

/// The imported output buffer the cached nodes write through their heap handle.
std::unique_ptr<IGraphBuffer> CreateCacheOutput(VkGraphResourceAllocator& allocator, const std::string& name)
{
    return allocator.CreateBuffer(2 * sizeof(uint32_t),
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                  GraphMemoryUsage::CpuToGpu, name, GraphBufferPool::Default);
}
}  // namespace

TEST_CASE("RenderGraphBuilder: two builders share one cached pipeline",
          "[RenderGraphBuilder][PipelineCache][DescriptorHeap]")
{
    // #17 acceptance: the same declaration from two builders returns the same VkPipeline, a different
    // declaration returns a different one, and destroying the first builder does not invalidate the
    // second's pipeline. The Execute() after the first builder's scope is the teeth: a pipeline the
    // first builder destroyed is an invalid-handle VUID, not a silent miss.
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    std::unique_ptr<IGraphBuffer> pOut = CreateCacheOutput(graphAllocator, "SharedCacheOut");
    REQUIRE(pOut != nullptr);

    // Declared before the builders so it outlives both: the cache owns every borrowed pipeline.
    PipelineCache cache(&fixture.device);
    CHECK(cache.GetDevice() == fixture.device.GetDevice());

    const std::string resource = "SharedCacheOut";
    const RenderGraphServices services{.device = &fixture.device,
                                       .resourceAllocator = &graphAllocator,
                                       .descriptorHeap = &heap,
                                       .pipelineCache = &cache,
                                       .shaderSource = &shaderSource};
    const RenderGraphNodeCreateInfo node = MakeCacheNode("SharedCacheNode", resource, 7);

    VkPipeline firstPipeline = VK_NULL_HANDLE;
    {
        RenderGraphBuilder firstBuilder(services);
        firstBuilder.ImportResource(resource, pOut.get());
        firstBuilder.AddNode(node);
        firstBuilder.Build();

        firstPipeline = FindPipeline(firstBuilder, "SharedCacheNode");
        REQUIRE(firstPipeline != VK_NULL_HANDLE);
        CHECK(firstBuilder.GetCompiledGraph().GetNodes().front().bOwnsPipeline == false);
        CHECK(cache.GetPipelineCount() == 1);
    }  // firstBuilder's destructor releases what it owns; the shared entry must survive.

    RenderGraphBuilder secondBuilder(services);
    secondBuilder.ImportResource(resource, pOut.get());
    secondBuilder.AddNode(node);
    secondBuilder.Build();
    CHECK(FindPipeline(secondBuilder, "SharedCacheNode") == firstPipeline);
    CHECK(cache.GetPipelineCount() == 1);

    // Still valid after the builder that first created it is gone. The debug callback aborts on an
    // invalid handle, so reaching the end of Execute() is the assertion that it was not destroyed.
    secondBuilder.Execute();

    // A swapchain recreation releases the builder's own device objects. The shared pipeline is not the
    // builder's, so it has to survive: another graph may still be recording with it.
    secondBuilder.ReleaseCachedDeviceObjects();
    secondBuilder.Execute();

    // A different specialization value is a different pipeline key, so it creates a second entry rather
    // than aliasing the first.
    secondBuilder.AddNode(MakeCacheNode("SharedCacheNode2", resource, 9));
    secondBuilder.Build();
    const VkPipeline secondPipeline = FindPipeline(secondBuilder, "SharedCacheNode2");
    REQUIRE(secondPipeline != VK_NULL_HANDLE);
    CHECK(secondPipeline != firstPipeline);
    CHECK(FindPipeline(secondBuilder, "SharedCacheNode") == firstPipeline);
    CHECK(cache.GetPipelineCount() == 2);

    // Executing the rebuild proves both borrowed handles are alive at once.
    secondBuilder.Execute();
}

TEST_CASE("PipelineCache: serialized data round-trips through a fresh cache",
          "[RenderGraphBuilder][PipelineCache][DescriptorHeap]")
{
    // #17 slice C: the driver cache is saveable and loadable, and the graph's key path is stable across
    // the process boundary it models. A fresh PipelineCache starts with the driver data loaded and no
    // VkPipeline handles (they are process-local); building the same declaration inserts one entry and a
    // second Build hits it rather than inserting a second.
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    std::unique_ptr<IGraphBuffer> pOut = CreateCacheOutput(graphAllocator, "SerializedCacheOut");
    REQUIRE(pOut != nullptr);

    const std::string resource = "SerializedCacheOut";
    const RenderGraphNodeCreateInfo node = MakeCacheNode("SerializedCacheNode", resource, 7);
    const auto servicesFor = [&](PipelineCache* cache) -> RenderGraphServices
    {
        return RenderGraphServices{.device = &fixture.device,
                                   .resourceAllocator = &graphAllocator,
                                   .descriptorHeap = &heap,
                                   .pipelineCache = cache,
                                   .shaderSource = &shaderSource};
    };

    std::vector<std::uint8_t> saved;
    {
        PipelineCache cache(&fixture.device);
        CHECK(cache.GetVkPipelineCache() != VK_NULL_HANDLE);

        RenderGraphBuilder builder(servicesFor(&cache));
        builder.ImportResource(resource, pOut.get());
        builder.AddNode(node);
        builder.Build();
        CHECK(cache.GetPipelineCount() == 1);
        const VkPipeline pipeline = FindPipeline(builder, "SerializedCacheNode");
        REQUIRE(pipeline != VK_NULL_HANDLE);
        builder.Execute();

        // The same key path in the same cache: a second Build reuses the entry instead of inserting.
        builder.Build();
        CHECK(cache.GetPipelineCount() == 1);
        CHECK(FindPipeline(builder, "SerializedCacheNode") == pipeline);

        saved = cache.GetSerializedData();
        REQUIRE(!saved.empty());
    }

    // A fresh cache from the saved bytes: the driver's data is loaded, our handle map is empty.
    PipelineCache loaded(&fixture.device, std::span<const std::uint8_t>(saved.data(), saved.size()));
    CHECK(loaded.GetVkPipelineCache() != VK_NULL_HANDLE);
    CHECK(loaded.GetPipelineCount() == 0);

    RenderGraphBuilder builder(servicesFor(&loaded));
    builder.ImportResource(resource, pOut.get());
    builder.AddNode(node);
    builder.Build();
    CHECK(loaded.GetPipelineCount() == 1);
    const VkPipeline firstPipeline = FindPipeline(builder, "SerializedCacheNode");
    REQUIRE(firstPipeline != VK_NULL_HANDLE);

    // Same declaration again: one entry, so the key path did not change when the cache was reloaded.
    builder.Build();
    CHECK(loaded.GetPipelineCount() == 1);
    CHECK(FindPipeline(builder, "SerializedCacheNode") == firstPipeline);
    builder.Execute();

    const std::vector<std::uint8_t> savedAgain = loaded.GetSerializedData();
    REQUIRE(!savedAgain.empty());

    // The re-saved bytes are accepted by a third cache and the graph still builds and runs.
    PipelineCache reloaded(&fixture.device, std::span<const std::uint8_t>(savedAgain.data(), savedAgain.size()));
    RenderGraphBuilder third(servicesFor(&reloaded));
    third.ImportResource(resource, pOut.get());
    third.AddNode(node);
    third.Build();
    CHECK(reloaded.GetPipelineCount() == 1);
    REQUIRE(FindPipeline(third, "SerializedCacheNode") != VK_NULL_HANDLE);
    third.Execute();
}
