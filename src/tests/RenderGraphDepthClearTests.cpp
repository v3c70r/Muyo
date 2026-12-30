// Depth/stencil clear values (#406, G1): a graph graphics node can clear depth to 0.0 for reversed-Z.
//
// The device cases draw a fullscreen triangle at clip depth 0.5 with CompareOp::GREATER and copy the
// colour target back to the host. A 0.0 depth clear lets the draw through (green); the historical 1.0
// default rejects it (the colour target stays at its blue clear value). CompareOp::LESS_EQUAL covers
// the opposite direction, so the pair proves the actual clear value rather than only one compare result.

#include <vulkan/vulkan.h>

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "DepthClearTestShaders.h"
#include "DescriptorHeapService.h"
#include "LibraryTestDevice.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/RenderGraphTrace.h"
#include "RenderGraph/ShaderSourceProvider.h"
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

constexpr uint32_t kExtent = 8;
constexpr uint32_t kPixelCount = kExtent * kExtent;
constexpr size_t kReadbackBytes = static_cast<size_t>(kPixelCount) * 4;
constexpr uint32_t kVertexCount = 3;

/// One `Vertex` shape for the graph's GENERIC layout: position, normal and tangent (stride 40).
struct TestVertex
{
    float position[3];
    float normal[3];
    float tangent[4];
};
static_assert(sizeof(TestVertex) == 40, "the graph's GENERIC vertex layout is 40 bytes");

/// The clear colour: opaque blue, distinct from the fragment shader's opaque green.
constexpr std::array<uint8_t, 4> kBlue{0, 0, 255, 255};
constexpr std::array<uint8_t, 4> kGreen{0, 255, 0, 255};

class DepthClearShaderSource final : public IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "depthClear.vert") return WordsOf(Muyo::TestShaders::DepthClearVertexWords);
        if (shaderName == "depthClear.frag") return WordsOf(Muyo::TestShaders::DepthClearFragmentWords);
        return std::nullopt;
    }
};

/// Render one fullscreen triangle through a graph graphics node and return the first colour pixel.
///
/// `bDeclaredZero` selects the declared reversed-Z clear; when false the node omits
/// `depthStencilClearValue`, so the graph's default 1.0 clear applies. `compareOp` is the pipeline's
/// depth compare, and the triangle sits at depth 0.5: GREATER passes only under a clear below 0.5,
/// LESS_EQUAL passes only under a clear above 0.5.
std::array<uint8_t, 4> RenderDepthClearCase(HeapTestDevice& fixture, DescriptorHeapService& heap, bool bDeclaredZero,
                                            CompareOp compareOp)
{
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);

    std::unique_ptr<IGraphBuffer> pVertices =
        graphAllocator.CreateBuffer(kVertexCount * sizeof(TestVertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                    GraphMemoryUsage::CpuToGpu, "DepthClearVertices", GraphBufferPool::Default);
    REQUIRE(pVertices != nullptr);
    auto* pVertexData = static_cast<TestVertex*>(pVertices->Map());
    REQUIRE(pVertexData != nullptr);
    constexpr float kPositions[kVertexCount][3] = {{-1.0F, -1.0F, 0.0F}, {3.0F, -1.0F, 0.0F}, {-1.0F, 3.0F, 0.0F}};
    for (uint32_t i = 0; i < kVertexCount; ++i)
    {
        TestVertex& vertex = pVertexData[i];
        std::memcpy(vertex.position, kPositions[i], sizeof(vertex.position));
        std::memset(vertex.normal, 0, sizeof(vertex.normal));
        std::memset(vertex.tangent, 0, sizeof(vertex.tangent));
    }
    pVertices->Unmap();

    const DepthClearShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("DepthClearVertices", pVertices.get());
    builder.AddResource("DepthClearColor", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                             .extent = {kExtent, kExtent},
                                                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                             .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("DepthClearDepth", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT,
                                                             .extent = {kExtent, kExtent},
                                                             .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                             .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("DepthClearReadback", BufferResourceDesc{.count = kReadbackBytes,
                                                                 .stride = 1,
                                                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                                 .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                 .lifetime = ResourceLifetime::Persistent});

    VkClearValue clearColor{};
    clearColor.color.float32[0] = 0.0F;
    clearColor.color.float32[1] = 0.0F;
    clearColor.color.float32[2] = 1.0F;
    clearColor.color.float32[3] = 1.0F;

    RenderGraphNodeCreateInfo graphics;
    graphics.nodeName = "DepthClearDraw";
    graphics.queueType = QueueType::GRAPHICS;
    graphics.resourceUses = {
        {.handle = ResourceHandle("DepthClearVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("DepthClearColor"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("DepthClearDepth"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    graphics.shaderNames = {"depthClear.vert", "depthClear.frag"};
    graphics.psoDesc.rasterState.cullMode = CullMode::NONE;
    graphics.psoDesc.depthStencilState = {
        .depthTestEnable = true, .depthWriteEnable = true, .depthCompare = compareOp, .stencilEnable = false};
    graphics.psoDesc.blendState.attachmentCount = 1;
    graphics.attachmentClearValues = {clearColor};
    if (bDeclaredZero) graphics.depthStencilClearValue = VkClearDepthStencilValue{.depth = 0.0F, .stencil = 0};
    graphics.execute = [](RenderGraphNodeContext& context)
    {
        auto* pVertexBuffer = context.GetResource<IGraphBuffer>("DepthClearVertices");
        REQUIRE(pVertexBuffer != nullptr);
        VkBuffer vertexBuffer = pVertexBuffer->buffer();
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(graphics);

    RenderGraphNodeCreateInfo readback;
    readback.nodeName = "DepthClearReadback";
    readback.queueType = QueueType::COPY;
    readback.resourceUses = {
        {.handle = ResourceHandle("DepthClearColor"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("DepthClearReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    readback.execute = [](RenderGraphNodeContext& context)
    {
        auto* pColor = context.GetResource<IGraphImage>("DepthClearColor");
        auto* pReadback = context.GetResource<IGraphBuffer>("DepthClearReadback");
        REQUIRE(pColor != nullptr);
        REQUIRE(pReadback != nullptr);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {kExtent, kExtent, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pColor->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pReadback->buffer(), 1, &region);
    };
    builder.AddNode(readback);

    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    IGraphResource* pResource = builder.ResolveResource("DepthClearReadback");
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
    auto* pBuffer = static_cast<IGraphBuffer*>(pResource);
    const auto* pPixels = static_cast<const uint8_t*>(pBuffer->Map());
    REQUIRE(pPixels != nullptr);
    std::array<uint8_t, 4> result{};
    std::memcpy(result.data(), pPixels, result.size());
    pBuffer->Unmap();
    return result;
}
}  // namespace

TEST_CASE("RenderGraph depth clear: a declared 0.0 clear passes a reversed-Z GREATER test",
          "[RenderGraphBuilder][DepthClear][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);

    // 0.5 > 0.0 passes: the triangle reaches the colour target and writes green.
    CHECK(RenderDepthClearCase(fixture, heap, true, CompareOp::GREATER) == kGreen);
    // 0.5 <= 0.0 fails: the same declared clear rejects the LESS_EQUAL test, so 0.0 is the value in use.
    CHECK(RenderDepthClearCase(fixture, heap, true, CompareOp::LESS_EQUAL) == kBlue);
}

TEST_CASE("RenderGraph depth clear: an omitted clear keeps the 1.0 default",
          "[RenderGraphBuilder][DepthClear][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);

    // 0.5 > 1.0 fails: the default clear is 1.0, so the draw leaves the blue clear colour.
    CHECK(RenderDepthClearCase(fixture, heap, false, CompareOp::GREATER) == kBlue);
    // 0.5 <= 1.0 passes: the default is 1.0 rather than 0.0, so the draw writes green.
    CHECK(RenderDepthClearCase(fixture, heap, false, CompareOp::LESS_EQUAL) == kGreen);
}

TEST_CASE("RenderGraph depth clear: a non-zero stencil clear requires a stencil format",
          "[RenderGraphBuilder][DepthClear]")
{
    StandaloneDevice standalone;
    VkGraphResourceAllocator graphAllocator(standalone.device, standalone.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &standalone.device, .resourceAllocator = &graphAllocator});

    builder.AddResource("DepthOnly", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT,
                                                       .extent = {kExtent, kExtent},
                                                       .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT});
    builder.AddResource("DepthStencil", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT_S8_UINT,
                                                          .extent = {kExtent, kExtent},
                                                          .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT});

    const auto depthNode = [](const std::string& name, const std::string& resource)
    {
        RenderGraphNodeCreateInfo info;
        info.nodeName = name;
        info.queueType = QueueType::GRAPHICS;
        info.resourceUses = {{.handle = ResourceHandle(resource),
                              .io = ResourceIOType::WRITE,
                              .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
                              .kind = ResourceKind::IMAGE}};
        info.execute = [](RenderGraphNodeContext&) {};
        info.depthStencilClearValue = VkClearDepthStencilValue{.depth = 0.0F, .stencil = 1};
        return info;
    };

    auto depthOnly = depthNode("DepthOnlyClear", "DepthOnly");
    CHECK_THROWS_WITH(builder.AddNode(depthOnly),
                      ContainsSubstring("depth-only format") && ContainsSubstring("no stencil aspect"));

    // The same declaration with a stencil-capable attachment is accepted.
    CHECK_NOTHROW(builder.AddNode(depthNode("DepthStencilClear", "DepthStencil")));
}

TEST_CASE("RenderGraph depth clear: a combined depth+stencil attachment clears both aspects",
          "[RenderGraphBuilder][DepthClear][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(
        RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator, .descriptorHeap = &heap});

    constexpr uint32_t kStencil = 0x5A;
    builder.AddResource("ClearDepthStencil", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT_S8_UINT,
                                                               .extent = {kExtent, kExtent},
                                                               .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                               .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("StencilReadback", BufferResourceDesc{.count = kPixelCount,
                                                              .stride = 1,
                                                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                              .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                              .lifetime = ResourceLifetime::Persistent});

    // A shaderless graphics node still opens and closes its rendering instance: it is enough to observe
    // the depth/stencil clear without a pipeline.
    RenderGraphNodeCreateInfo clear;
    clear.nodeName = "StencilClear";
    clear.queueType = QueueType::GRAPHICS;
    clear.resourceUses = {{.handle = ResourceHandle("ClearDepthStencil"),
                           .io = ResourceIOType::WRITE,
                           .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
                           .kind = ResourceKind::IMAGE}};
    clear.depthStencilClearValue = VkClearDepthStencilValue{.depth = 0.0F, .stencil = kStencil};
    clear.execute = [](RenderGraphNodeContext&) {};
    builder.AddNode(clear);

    RenderGraphNodeCreateInfo readback;
    readback.nodeName = "StencilReadback";
    readback.queueType = QueueType::COPY;
    readback.resourceUses = {
        {.handle = ResourceHandle("ClearDepthStencil"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("StencilReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    readback.execute = [](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>("ClearDepthStencil");
        auto* pReadback = context.GetResource<IGraphBuffer>("StencilReadback");
        REQUIRE(pImage != nullptr);
        REQUIRE(pReadback != nullptr);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {kExtent, kExtent, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pReadback->buffer(), 1, &region);
    };
    builder.AddNode(readback);

    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    IGraphResource* pResource = builder.ResolveResource("StencilReadback");
    REQUIRE(pResource != nullptr);
    auto* pBuffer = static_cast<IGraphBuffer*>(pResource);
    REQUIRE(pBuffer->GetSize() >= kPixelCount);
    const auto* pStencil = static_cast<const uint8_t*>(pBuffer->Map());
    REQUIRE(pStencil != nullptr);
    for (uint32_t i = 0; i < kPixelCount; ++i)
    {
        CHECK(pStencil[i] == kStencil);
    }
    pBuffer->Unmap();
}

TEST_CASE("RenderGraph depth clear: a READ_WRITE depth attachment barrier keeps both depth accesses",
          "[RenderGraphBuilder][DepthClear][Trace]")
{
    // #433 acceptance on a device: the first node clears the depth attachment, the second reads and
    // writes it, and the barrier that orders the second node after the first must carry both depth
    // access bits, not only the write. The nodes are shaderless, so no pipeline and no descriptor
    // heap is involved; `ValidatedGraphDevice` opts in to core validation (#58) only. The Batch 4
    // verification additionally ran this case with `VK_LAYER_VALIDATE_SYNC=1` (VVL 1.4.363), which
    // passed; the fixture itself does not enable synchronization validation.
    ValidatedGraphDevice fixture;
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});

    RenderGraphTrace captured;
    bool bCaptured = false;
    builder.SetTraceSink(
        [&](RenderGraphTrace trace)
        {
            captured = std::move(trace);
            bCaptured = true;
        });

    builder.AddResource("DepthChain", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT,
                                                        .extent = {kExtent, kExtent},
                                                        .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                        .lifetime = ResourceLifetime::Persistent});

    RenderGraphNodeCreateInfo clearNode;
    clearNode.nodeName = "DepthChainClear";
    clearNode.queueType = QueueType::GRAPHICS;
    clearNode.resourceUses = {{.handle = ResourceHandle("DepthChain"),
                               .io = ResourceIOType::WRITE,
                               .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
                               .kind = ResourceKind::IMAGE}};
    clearNode.depthStencilClearValue = VkClearDepthStencilValue{.depth = 0.0F, .stencil = 0};
    clearNode.execute = [](RenderGraphNodeContext&) {};
    builder.AddNode(clearNode);

    RenderGraphNodeCreateInfo readWriteNode;
    readWriteNode.nodeName = "DepthChainReadWrite";
    readWriteNode.queueType = QueueType::GRAPHICS;
    readWriteNode.resourceUses = {{.handle = ResourceHandle("DepthChain"),
                                   .io = ResourceIOType::READ_WRITE,
                                   .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
                                   .kind = ResourceKind::IMAGE}};
    readWriteNode.execute = [](RenderGraphNodeContext&) {};
    builder.AddNode(readWriteNode);

    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    REQUIRE(bCaptured);
    bool bFoundReadWriteBarrier = false;
    for (const TraceSegment& segment : captured.segments)
    {
        for (const TraceBarrier& barrier : segment.barriers)
        {
            if (barrier.resource != "DepthChain") continue;
            if (barrier.dstAccess.find("DEPTH_STENCIL_ATTACHMENT_READ") == std::string::npos) continue;
            CHECK(barrier.dstAccess.find("DEPTH_STENCIL_ATTACHMENT_WRITE") != std::string::npos);
            bFoundReadWriteBarrier = true;
        }
    }
    INFO("no READ_WRITE depth barrier in the captured trace");
    CHECK(bFoundReadWriteBarrier);
}
