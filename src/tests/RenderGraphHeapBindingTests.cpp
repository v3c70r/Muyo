// B1b/B2: the graph node's descriptor-heap binding path (#321, restored from the moved
// `RenderGraphHeapTests.cpp`).
//
// These cases cover the graph-side heap contracts that the #318 split moved with the renderer suite:
// pipeline reuse across builds, a persistent builder rebuilding across rotating imports, per-execution
// re-pointing of imported bindings, root slice + push-data coverage, and the static descriptor content
// cache for buffers and images. The heap-hardening tests (#336, #337, #339, #340, #351, #352) live
// beside them in `RenderGraphHeapTests.cpp`.
//
// Every heap case needs a device with the descriptor heap enabled. `HeapTestDevice` requests it only
// when the selected physical device exposes both extensions and both features; otherwise each case
// skips loudly through `RequireHeap()` with the device name and missing capability in the reason.

#include <vulkan/vulkan.h>

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "Debug.h"
#include "DescriptorHeapService.h"
#include "LibraryTestDevice.h"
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

/// The GLSL `Push` block shared by the heap test shaders: two 32-bit heap indices.
struct HeapPush
{
    uint32_t inputIndex;
    uint32_t outputIndex;
};

/// The specialization-constant shader's push block: one heap index plus padding.
struct SpecConstantPush
{
    uint32_t outputIndex;
    uint32_t padding;
};

/// Records the two heap indices as the shader's push block and dispatches one workgroup.
RenderGraphNodeCallback MakeHeapCopyExecute(const ResourceHandle& inputHandle, const ResourceHandle& outputHandle)
{
    return [inputHandle, outputHandle](RenderGraphNodeContext& context)
    {
        const std::optional<uint32_t> inputIndex = context.GetHeapIndex(inputHandle, ResourceUsage::STORAGE_BUFFER);
        const std::optional<uint32_t> outputIndex = context.GetHeapIndex(outputHandle, ResourceUsage::STORAGE_BUFFER);
        REQUIRE(inputIndex.has_value());
        REQUIRE(outputIndex.has_value());
        const HeapPush push{*inputIndex, *outputIndex};
        context.PushData(0, std::as_bytes(std::span{&push, 1}));
        vkCmdDispatch(context.commandBuffer, 1, 1, 1);
    };
}

/// Records the output heap index as the specialization-constant shader's push block and dispatches one workgroup.
RenderGraphNodeCallback MakeSpecConstantExecute(const ResourceHandle& outputHandle)
{
    return [outputHandle](RenderGraphNodeContext& context)
    {
        const std::optional<uint32_t> outputIndex = context.GetHeapIndex(outputHandle, ResourceUsage::STORAGE_BUFFER);
        REQUIRE(outputIndex.has_value());
        const SpecConstantPush push{*outputIndex, 0};
        context.PushData(0, std::as_bytes(std::span{&push, 1}));
        vkCmdDispatch(context.commandBuffer, 1, 1, 1);
    };
}

/// A small persistent graph-owned buffer declaration for the descriptor cache cases.
BufferResourceDesc PersistentStorageBuffer(uint64_t count = 1, uint64_t stride = sizeof(uint32_t))
{
    return BufferResourceDesc{.count = count,
                              .stride = stride,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                              .memoryProperties = GraphMemoryUsage::CpuToGpu,
                              .lifetime = ResourceLifetime::Persistent};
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

/// Imported buffers for the heap cases always carry the device-address bit; the graph rejects one without it
/// (#337), and every shader here reads its heap indices through device addresses.
std::unique_ptr<IGraphBuffer> CreateImportedBuffer(VkGraphResourceAllocator& allocator, size_t size,
                                                   const std::string& name)
{
    return allocator.CreateBuffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                  GraphMemoryUsage::CpuToGpu, name, GraphBufferPool::Default);
}
}  // namespace

TEST_CASE("RenderGraphBuilder: a repeated build reuses the compiled pipeline", "[RenderGraphBuilder][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    std::unique_ptr<IGraphBuffer> pOut = CreateImportedBuffer(graphAllocator, 2 * sizeof(uint32_t), "PipelineCacheOut");
    REQUIRE(pOut != nullptr);
    const uint32_t initial[2] = {0, 0};
    pOut->SetData(initial, sizeof(initial));

    const RenderGraphServices services{.device = &fixture.device,
                                       .resourceAllocator = &graphAllocator,
                                       .descriptorHeap = &heap,
                                       .shaderSource = &shaderSource};
    RenderGraphBuilder builder(services);
    builder.ImportResource("PipelineCacheOut", pOut.get());
    RenderGraphNodeCreateInfo node{
        .nodeName = "PipelineCacheNode",
        .queueType = QueueType::COMPUTE,
        .resourceUses = {{.handle = ResourceHandle("PipelineCacheOut"),
                          .io = ResourceIOType::WRITE,
                          .usage = ResourceUsage::STORAGE_BUFFER,
                          .kind = ResourceKind::BUFFER}},
        .shaderNames = {"heapSpecConstant"},
        .specializationConstants = {{.id = 0, .value = 7}, {.id = 1, .value = 3}},
        .execute = MakeSpecConstantExecute("PipelineCacheOut"),
    };
    builder.AddNode(node);
    builder.Build();
    const VkPipeline first = FindPipeline(builder, "PipelineCacheNode");
    REQUIRE(first != VK_NULL_HANDLE);

    // Unchanged declaration: the same pipeline handle, still owned by the cache.
    builder.Build();
    CHECK(FindPipeline(builder, "PipelineCacheNode") == first);

    // Execute the cached pipeline. If the second Build destroyed it and the cache returned a dangling
    // handle, the debug callback aborts here on the invalid handle.
    builder.Execute();
    CHECK(FindPipeline(builder, "PipelineCacheNode") == first);

    // A different specialization value is a different pipeline; the original node keeps the cached one.
    RenderGraphNodeCreateInfo other = node;
    other.nodeName = "PipelineCacheNode2";
    other.specializationConstants[0].value = 9;
    builder.AddNode(other);
    builder.Build();
    const VkPipeline otherPipeline = FindPipeline(builder, "PipelineCacheNode2");
    REQUIRE(otherPipeline != VK_NULL_HANDLE);
    CHECK(otherPipeline != first);
    CHECK(FindPipeline(builder, "PipelineCacheNode") == first);
}

TEST_CASE("RenderGraphBuilder: a persistent builder rebuilds across rotating imports",
          "[RenderGraphBuilder][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    std::array<std::unique_ptr<IGraphBuffer>, 3> inputs{};
    for (int i = 0; i < 3; ++i)
    {
        inputs[static_cast<size_t>(i)] =
            CreateImportedBuffer(graphAllocator, sizeof(uint32_t), "RotatingInput" + std::to_string(i));
        REQUIRE(inputs[static_cast<size_t>(i)] != nullptr);
        const uint32_t value = static_cast<uint32_t>(10 * (i + 1));
        inputs[static_cast<size_t>(i)]->SetData(&value, sizeof(value));
    }
    std::unique_ptr<IGraphBuffer> pOutput = CreateImportedBuffer(graphAllocator, sizeof(uint32_t), "RotatingOutput");
    REQUIRE(pOutput != nullptr);

    // Two slots so the per-frame rebuild is the real rotating-import pattern, not a serialised one.
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource},
                               2);
    builder.ImportResource("RotatingInput", inputs[0].get());
    builder.ImportResource("RotatingOutput", pOutput.get());
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "RotatingCopy",
                                              .queueType = QueueType::COMPUTE,
                                              .resourceUses = {{.handle = ResourceHandle("RotatingInput"),
                                                                .io = ResourceIOType::READ,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER},
                                                               {.handle = ResourceHandle("RotatingOutput"),
                                                                .io = ResourceIOType::WRITE,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER}},
                                              .shaderNames = {"heapCopy"},
                                              .execute = MakeHeapCopyExecute("RotatingInput", "RotatingOutput")});

    VkPipeline firstPipeline = VK_NULL_HANDLE;
    for (int frame = 0; frame < 6; ++frame)
    {
        const size_t inputIndex = static_cast<size_t>(frame % 3);
        builder.ImportResource("RotatingInput", inputs[inputIndex].get());
        builder.Build();
        const VkPipeline pipeline = FindPipeline(builder, "RotatingCopy");
        if (frame == 0) firstPipeline = pipeline;
        CHECK(pipeline == firstPipeline);
        builder.Execute();

        const auto* pMapped = static_cast<const uint32_t*>(pOutput->Map());
        REQUIRE(pMapped != nullptr);
        CHECK(*pMapped == static_cast<uint32_t>(10 * (frame % 3 + 1) + 1));
        pOutput->Unmap();
    }
}

TEST_CASE("RenderGraphBuilder: an imported binding can be re-pointed per execution",
          "[RenderGraphBuilder][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    std::unique_ptr<IGraphBuffer> pInput = CreateImportedBuffer(graphAllocator, sizeof(uint32_t), "PerExecutionInput");
    std::unique_ptr<IGraphBuffer> pOutput0 =
        CreateImportedBuffer(graphAllocator, sizeof(uint32_t), "PerExecutionOutput0");
    std::unique_ptr<IGraphBuffer> pOutput1 =
        CreateImportedBuffer(graphAllocator, sizeof(uint32_t), "PerExecutionOutput1");
    REQUIRE(pInput != nullptr);
    REQUIRE(pOutput0 != nullptr);
    REQUIRE(pOutput1 != nullptr);
    const uint32_t inputValue = 42;
    pInput->SetData(&inputValue, sizeof(inputValue));
    const uint32_t zero = 0;
    pOutput0->SetData(&zero, sizeof(zero));
    pOutput1->SetData(&zero, sizeof(zero));

    // Two slots so the second execution is recorded and submitted while the first is in flight.
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource},
                               2);
    builder.ImportResource("PerExecutionInput", pInput.get());
    builder.ImportResource("PerExecutionOutput", pOutput0.get());
    builder.AddNode(
        RenderGraphNodeCreateInfo{.nodeName = "PerExecutionCopy",
                                  .queueType = QueueType::COMPUTE,
                                  .resourceUses = {{.handle = ResourceHandle("PerExecutionInput"),
                                                    .io = ResourceIOType::READ,
                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                    .kind = ResourceKind::BUFFER},
                                                   {.handle = ResourceHandle("PerExecutionOutput"),
                                                    .io = ResourceIOType::WRITE,
                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                    .kind = ResourceKind::BUFFER}},
                                  .shaderNames = {"heapCopy"},
                                  .execute = MakeHeapCopyExecute("PerExecutionInput", "PerExecutionOutput")});
    builder.Build();

    builder.Execute(RenderGraphExecuteInfo{});
    // No Build: re-point the imported handle and execute it again.
    builder.ImportResource("PerExecutionOutput", pOutput1.get());
    builder.Execute(RenderGraphExecuteInfo{});
    builder.WaitIdle();

    const auto readOutput = [](IGraphBuffer* pBuffer)
    {
        const auto* pMapped = static_cast<const uint32_t*>(pBuffer->Map());
        const uint32_t value = pMapped != nullptr ? *pMapped : 0;
        pBuffer->Unmap();
        return value;
    };
    CHECK(readOutput(pOutput0.get()) == inputValue + 1);
    CHECK(readOutput(pOutput1.get()) == inputValue + 1);
}

TEST_CASE("RenderGraphBuilder: a compute node uses the descriptor heap with no layout",
          "[RenderGraphBuilder][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    std::unique_ptr<IGraphBuffer> pInput = CreateImportedBuffer(graphAllocator, sizeof(uint32_t), "GraphHeapInput");
    std::unique_ptr<IGraphBuffer> pOutput = CreateImportedBuffer(graphAllocator, sizeof(uint32_t), "GraphHeapOutput");
    REQUIRE(pInput != nullptr);
    REQUIRE(pOutput != nullptr);
    const uint32_t inputValue = 41;
    pInput->SetData(&inputValue, sizeof(inputValue));
    const uint32_t outputValue = 0;
    pOutput->SetData(&outputValue, sizeof(outputValue));

    const RenderGraphServices services{.device = &fixture.device,
                                       .resourceAllocator = &graphAllocator,
                                       .descriptorHeap = &heap,
                                       .shaderSource = &shaderSource};
    RenderGraphBuilder builder(services);
    builder.ImportResource("GraphHeapInput", pInput.get());
    builder.ImportResource("GraphHeapOutput", pOutput.get());

    RenderGraphNodeCreateInfo node{.nodeName = "HeapCopy",
                                   .queueType = QueueType::COMPUTE,
                                   .resourceUses =
                                       {
                                           {.handle = ResourceHandle("GraphHeapInput"),
                                            .io = ResourceIOType::READ,
                                            .usage = ResourceUsage::STORAGE_BUFFER,
                                            .kind = ResourceKind::BUFFER},
                                           {.handle = ResourceHandle("GraphHeapOutput"),
                                            .io = ResourceIOType::WRITE,
                                            .usage = ResourceUsage::STORAGE_BUFFER,
                                            .kind = ResourceKind::BUFFER},
                                       },
                                   .shaderNames = {"heapCopy"},
                                   .execute = [](RenderGraphNodeContext& context)
                                   {
                                       const std::optional<uint32_t> inputIndex =
                                           context.GetHeapIndex("GraphHeapInput", ResourceUsage::STORAGE_BUFFER);
                                       const std::optional<uint32_t> outputIndex =
                                           context.GetHeapIndex("GraphHeapOutput", ResourceUsage::STORAGE_BUFFER);
                                       REQUIRE(inputIndex.has_value());
                                       REQUIRE(outputIndex.has_value());
                                       RenderGraphRootSlice root = context.AllocateRoot(16, 8);
                                       REQUIRE(root.host != nullptr);
                                       CHECK(root.deviceAddress % 8 == 0);
                                       context.WriteRootIndex(root, 0, *inputIndex);
                                       context.FlushRoot();
                                       const HeapPush push{*inputIndex, *outputIndex};
                                       context.PushData(0, std::as_bytes(std::span{&push, 1}));
                                       vkCmdDispatch(context.commandBuffer, 1, 1, 1);
                                   }};

    builder.AddNode(node);
    builder.Build();
    builder.Execute();
    const auto* pMapped = static_cast<const uint32_t*>(pOutput->Map());
    REQUIRE(pMapped != nullptr);
    CHECK(*pMapped == inputValue + 1);
    pOutput->Unmap();

    // A heap node whose shader declares a push block but whose callback never pushes it is a named
    // record-time error, not an undefined read at dispatch (#226).
    RenderGraphBuilder badBuilder(services);
    badBuilder.ImportResource("GraphHeapInput", pInput.get());
    badBuilder.ImportResource("GraphHeapOutput", pOutput.get());
    RenderGraphNodeCreateInfo badNode = node;
    badNode.nodeName = "HeapCopyNoPush";
    badNode.execute = [](RenderGraphNodeContext&) {};
    badBuilder.AddNode(badNode);
    badBuilder.Build();
    CHECK_THROWS_WITH(badBuilder.Execute(), Catch::Matchers::ContainsSubstring("not covered by PushData"));
}

TEST_CASE("RenderGraphBuilder: repeated builds reuse descriptor slots", "[RenderGraphBuilder][DescriptorHeap]")
{
    // B2b-2. Build() acquires a static heap slot per resource use, and before the content cache every
    // build took two new slots. The buffer region has 256 static slots, so an unchanged graph exhausted
    // it after 128 builds - which is the per-frame Build case B2 exists to make cheap. The cache keys on
    // the descriptor's content, so 140 builds of the same declaration must stay at two slots.
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    // Graph-owned, not imported: imported descriptors are bound per execution from the ring (B2d-1),
    // and this test is specifically the static content cache.
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.AddResource("BuildCacheInput", PersistentStorageBuffer());
    builder.AddResource("BuildCacheOutput", PersistentStorageBuffer());
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BuildCacheCopy",
                                              .queueType = QueueType::COMPUTE,
                                              .resourceUses = {{.handle = ResourceHandle("BuildCacheInput"),
                                                                .io = ResourceIOType::READ,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER},
                                                               {.handle = ResourceHandle("BuildCacheOutput"),
                                                                .io = ResourceIOType::WRITE,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER}},
                                              .shaderNames = {"heapCopy"},
                                              .execute = [](RenderGraphNodeContext&) {}});

    int nBuilt = 0;
    std::string failure;
    for (; nBuilt < 140; ++nBuilt)
    {
        try
        {
            builder.Build();
        }
        catch (const std::exception& error)
        {
            failure = error.what();
            break;
        }
    }
    INFO("build " << nBuilt << " failed: " << failure);
    CHECK(nBuilt == 140);
}

TEST_CASE("RenderGraphBuilder: a recreated resource releases its descriptor slots",
          "[RenderGraphBuilder][DescriptorHeap]")
{
    // The other half of the cache: a graph-owned resource whose declaration changes is recreated by
    // B2a's path, and the slot that named the old resource must be released with it. Without the
    // release, a resize per frame leaks one buffer slot per frame and exhausts the 256-slot region.
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    const auto declare = [&builder](uint64_t count)
    {
        builder.AddResource("RecreatedBuffer", BufferResourceDesc{.count = count,
                                                                  .stride = sizeof(uint32_t),
                                                                  .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                                           VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                                                  .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                  .lifetime = ResourceLifetime::Persistent});
    };
    declare(4);
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "RecreatedCopy",
                                              .queueType = QueueType::COMPUTE,
                                              .resourceUses = {{.handle = ResourceHandle("RecreatedBuffer"),
                                                                .io = ResourceIOType::READ,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER}},
                                              .shaderNames = {"heapCopy"},
                                              .execute = [](RenderGraphNodeContext&) {}});

    int nBuilt = 0;
    std::string failure;
    for (; nBuilt < 300; ++nBuilt)
    {
        declare(4 + static_cast<uint64_t>(nBuilt));
        try
        {
            builder.Build();
        }
        catch (const std::exception& error)
        {
            failure = error.what();
            break;
        }
    }
    INFO("build " << nBuilt << " failed: " << failure);
    CHECK(nBuilt == 300);
}

TEST_CASE("RenderGraphBuilder: repeated builds reuse image descriptor slots", "[RenderGraphBuilder][DescriptorHeap]")
{
    // The image half of the content key: view handle, format, extent/view type, subresources and layout.
    // The image region has 256 static slots, so 300 builds of one unchanged storage image would exhaust
    // it without the cache.
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.AddResource("BuildCacheImage",
                        ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                          .extent = {16, 16},
                                          .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                          .lifetime = ResourceLifetime::Persistent});
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BuildCacheFill",
                                              .queueType = QueueType::COMPUTE,
                                              .resourceUses = {{.handle = ResourceHandle("BuildCacheImage"),
                                                                .io = ResourceIOType::READ_WRITE,
                                                                .usage = ResourceUsage::STORAGE_IMAGE,
                                                                .kind = ResourceKind::IMAGE}},
                                              .shaderNames = {"heapImageFill"},
                                              .execute = [](RenderGraphNodeContext&) {}});

    int nBuilt = 0;
    std::string failure;
    for (; nBuilt < 300; ++nBuilt)
    {
        try
        {
            builder.Build();
        }
        catch (const std::exception& error)
        {
            failure = error.what();
            break;
        }
    }
    INFO("build " << nBuilt << " failed: " << failure);
    CHECK(nBuilt == 300);
}
