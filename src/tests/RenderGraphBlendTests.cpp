// Blend state, logic operations and dynamic depth bias through the graph (#405, M13a).
//
// The device cases render through a graph node and read the result back: independent per-attachment blend
// state with blend constants (static and dynamic), a logic operation, and a depth bias set from the
// declaration at BeginRendering (static and dynamic) and overridden by a node callback. A device that does
// not enable the feature a case needs skips loudly and names the device, so a skipped row cannot pass as
// coverage.

#include <vulkan/vulkan.h>

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "BlendTestShaders.h"
#include "DepthClearTestShaders.h"
#include "DescriptorHeapService.h"
#include "LibraryTestDevice.h"
#include "MSAATestShaders.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/ShaderSourceProvider.h"
#include "TestShaderSources.h"
#include "VkGraphResourceAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;

constexpr uint32_t kExtent = 8;
constexpr uint32_t kVertexCount = 3;

/// One `Vertex` shape for the graph's GENERIC layout: position, normal and tangent (stride 40).
struct TestVertex
{
    float position[3];
    float normal[3];
    float tangent[4];
};
static_assert(sizeof(TestVertex) == 40, "the graph's GENERIC vertex layout is 40 bytes");

VkClearValue ClearColor(float red, float green, float blue, float alpha)
{
    VkClearValue value{};
    value.color.float32[0] = red;
    value.color.float32[1] = green;
    value.color.float32[2] = blue;
    value.color.float32[3] = alpha;
    return value;
}

/// Skip a case loudly and name the device/reason, so a missing capability cannot pass as coverage.
void SkipBlendCase(const std::string& reason)
{
    std::cerr << "[blend test] SKIP: " << reason << std::endl;
    SKIP(reason);
}

/// Serves the embedded SPIR-V the blend device cases use: the fullscreen triangle at clip depth 0.5, a
/// two-output red fragment shader and the single-output red and depth-only fragment shaders.
class BlendShaderSource final : public IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "blend.vert") return WordsOf(Muyo::TestShaders::DepthClearVertexWords);
        if (shaderName == "blend.dual_red.frag") return WordsOf(Muyo::TestShaders::BlendDualRedFragmentWords);
        if (shaderName == "blend.red.frag") return WordsOf(Muyo::TestShaders::MSAAColorFragmentWords);
        if (shaderName == "blend.depth.frag") return WordsOf(Muyo::TestShaders::MSAADepthOnlyFragmentWords);
        return std::nullopt;
    }
};

std::unique_ptr<IGraphBuffer> CreateFullscreenVertices(VkGraphResourceAllocator& allocator)
{
    std::unique_ptr<IGraphBuffer> pVertices =
        allocator.CreateBuffer(kVertexCount * sizeof(TestVertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                               GraphMemoryUsage::CpuToGpu, "BlendVertices", GraphBufferPool::Default);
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
    return pVertices;
}

std::array<uint8_t, 4> ReadPixel(RenderGraphBuilder& builder, const ResourceHandle& handle)
{
    IGraphResource* pResource = builder.ResolveResource(handle);
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
    auto* pBuffer = static_cast<IGraphBuffer*>(pResource);
    const auto* pBytes = static_cast<const uint8_t*>(pBuffer->Map());
    REQUIRE(pBytes != nullptr);
    std::array<uint8_t, 4> pixel{};
    std::memcpy(pixel.data(), pBytes, pixel.size());
    pBuffer->Unmap();
    return pixel;
}

float ReadDepth(RenderGraphBuilder& builder, const ResourceHandle& handle)
{
    IGraphResource* pResource = builder.ResolveResource(handle);
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
    auto* pBuffer = static_cast<IGraphBuffer*>(pResource);
    const auto* pBytes = static_cast<const uint8_t*>(pBuffer->Map());
    REQUIRE(pBytes != nullptr);
    float depth = 0.0F;
    std::memcpy(&depth, pBytes, sizeof(depth));
    pBuffer->Unmap();
    return depth;
}

void CheckPixelNear(const std::array<uint8_t, 4>& actual, const std::array<uint8_t, 4>& expected, int tolerance)
{
    for (size_t i = 0; i < actual.size(); ++i)
    {
        INFO("channel " << i << ": actual " << static_cast<int>(actual[i]) << " expected "
                        << static_cast<int>(expected[i]));
        const int delta = static_cast<int>(actual[i]) - static_cast<int>(expected[i]);
        CHECK(delta >= -tolerance);
        CHECK(delta <= tolerance);
    }
}

struct IndependentBlendResult
{
    std::array<uint8_t, 4> attachment0{};
    std::array<uint8_t, 4> attachment1{};
};

/// Render a fullscreen triangle into two colour attachments with different per-attachment blend states and
/// shared blend constants. Attachment 0 uses `CONSTANT_COLOR`/`ONE_MINUS_CONSTANT_COLOR` over a blue clear;
/// attachment 1 adds red to a green clear. `bDynamicConstants` selects whether the constants are set through
/// `vkCmdSetBlendConstants` at `BeginRendering` or baked into the pipeline.
IndependentBlendResult RunIndependentBlendCase(HeapTestDevice& fixture, bool bDynamicConstants)
{
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pVertices = CreateFullscreenVertices(graphAllocator);
    const BlendShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("BlendVertices", pVertices.get());
    for (const char* target : {"BlendTarget0", "BlendTarget1"})
    {
        builder.AddResource(
            target, ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                      .extent = {kExtent, kExtent},
                                      .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                      .lifetime = ResourceLifetime::Transient});
    }
    for (const char* readback : {"BlendReadback0", "BlendReadback1"})
    {
        builder.AddResource(readback, BufferResourceDesc{.count = 4,
                                                         .stride = 1,
                                                         .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                         .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                         .lifetime = ResourceLifetime::Persistent});
    }

    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "BlendDraw";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("BlendVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("BlendTarget0"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("BlendTarget1"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.shaderNames = {"blend.vert", "blend.dual_red.frag"};
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.depthStencilState = {
        .depthTestEnable = false, .depthWriteEnable = false, .depthCompare = CompareOp::ALWAYS, .stencilEnable = false};
    draw.psoDesc.multisampleState.sampleCount = 1;
    draw.psoDesc.blendState.attachmentCount = 2;
    draw.psoDesc.blendState.independentBlendEnable = true;
    draw.psoDesc.blendState.blendConstants = {0.5F, 0.25F, 0.75F, 0.5F};
    draw.psoDesc.blendState.dynamicBlendConstants = bDynamicConstants;
    draw.psoDesc.blendState.attachments[0] =
        ColorBlendAttachment{.blendEnable = true,
                             .srcColor = BlendFactor::CONSTANT_COLOR,
                             .dstColor = BlendFactor::ONE_MINUS_CONSTANT_COLOR,
                             .colorOp = BlendOp::ADD,
                             .srcAlpha = BlendFactor::CONSTANT_ALPHA,
                             .dstAlpha = BlendFactor::ONE_MINUS_CONSTANT_ALPHA,
                             .alphaOp = BlendOp::ADD,
                             .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
    draw.psoDesc.blendState.attachments[1] =
        ColorBlendAttachment{.blendEnable = true,
                             .srcColor = BlendFactor::ONE,
                             .dstColor = BlendFactor::ONE,
                             .colorOp = BlendOp::ADD,
                             .srcAlpha = BlendFactor::ONE,
                             .dstAlpha = BlendFactor::ZERO,
                             .alphaOp = BlendOp::ADD,
                             .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
    draw.attachmentClearValues = {ClearColor(0.0F, 0.0F, 1.0F, 1.0F), ClearColor(0.0F, 1.0F, 0.0F, 1.0F)};
    draw.execute = [](RenderGraphNodeContext& context)
    {
        auto* pVertexBuffer = context.GetResource<IGraphBuffer>("BlendVertices");
        REQUIRE(pVertexBuffer != nullptr);
        VkBuffer vertexBuffer = pVertexBuffer->buffer();
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(draw);

    RenderGraphNodeCreateInfo copy;
    copy.nodeName = "BlendReadback";
    copy.queueType = QueueType::COPY;
    copy.resourceUses = {
        {.handle = ResourceHandle("BlendTarget0"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("BlendTarget1"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("BlendReadback0"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("BlendReadback1"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    copy.execute = [](RenderGraphNodeContext& context)
    {
        auto* pImage0 = context.GetResource<IGraphImage>("BlendTarget0");
        auto* pImage1 = context.GetResource<IGraphImage>("BlendTarget1");
        auto* pBuffer0 = context.GetResource<IGraphBuffer>("BlendReadback0");
        auto* pBuffer1 = context.GetResource<IGraphBuffer>("BlendReadback1");
        REQUIRE(pImage0 != nullptr);
        REQUIRE(pImage1 != nullptr);
        REQUIRE(pBuffer0 != nullptr);
        REQUIRE(pBuffer1 != nullptr);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {1, 1, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage0->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pBuffer0->buffer(), 1, &region);
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage1->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pBuffer1->buffer(), 1, &region);
    };
    builder.AddNode(copy);
    builder.AddDependency("BlendDraw", "BlendReadback");

    builder.Build();
    builder.Execute();
    builder.WaitIdle();
    return IndependentBlendResult{.attachment0 = ReadPixel(builder, "BlendReadback0"),
                                  .attachment1 = ReadPixel(builder, "BlendReadback1")};
}

/// Render a fullscreen red triangle over a black clear with the XOR logic operation enabled.
std::array<uint8_t, 4> RunLogicOpCase(HeapTestDevice& fixture)
{
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pVertices = CreateFullscreenVertices(graphAllocator);
    const BlendShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("LogicVertices", pVertices.get());
    builder.AddResource(
        "LogicTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                         .extent = {kExtent, kExtent},
                                         .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                         .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                         .lifetime = ResourceLifetime::Transient});
    builder.AddResource("LogicReadback", BufferResourceDesc{.count = 4,
                                                            .stride = 1,
                                                            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                            .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                            .lifetime = ResourceLifetime::Persistent});

    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "LogicDraw";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("LogicVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("LogicTarget"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.shaderNames = {"blend.vert", "blend.red.frag"};
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.depthStencilState = {
        .depthTestEnable = false, .depthWriteEnable = false, .depthCompare = CompareOp::ALWAYS, .stencilEnable = false};
    draw.psoDesc.multisampleState.sampleCount = 1;
    draw.psoDesc.blendState.attachmentCount = 1;
    draw.psoDesc.blendState.attachments[0].blendEnable = false;
    draw.psoDesc.blendState.logicOpEnable = true;
    draw.psoDesc.blendState.logicOp = LogicOp::XOR;
    // Clear to black with alpha 1 (bytes 0, 0, 0, 255). XOR with red (255, 0, 0, 255) gives (255, 0, 0, 0);
    // if the logic operation did not apply, the draw would write red with alpha 255, and if the draw did not
    // happen the pixel would stay black. Both are separated by the alpha channel.
    draw.attachmentClearValues = {ClearColor(0.0F, 0.0F, 0.0F, 1.0F)};
    draw.execute = [](RenderGraphNodeContext& context)
    {
        auto* pVertexBuffer = context.GetResource<IGraphBuffer>("LogicVertices");
        REQUIRE(pVertexBuffer != nullptr);
        VkBuffer vertexBuffer = pVertexBuffer->buffer();
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(draw);

    RenderGraphNodeCreateInfo copy;
    copy.nodeName = "LogicReadback";
    copy.queueType = QueueType::COPY;
    copy.resourceUses = {
        {.handle = ResourceHandle("LogicTarget"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("LogicReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    copy.execute = [](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>("LogicTarget");
        auto* pReadback = context.GetResource<IGraphBuffer>("LogicReadback");
        REQUIRE(pImage != nullptr);
        REQUIRE(pReadback != nullptr);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {1, 1, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pReadback->buffer(), 1, &region);
    };
    builder.AddNode(copy);
    builder.AddDependency("LogicDraw", "LogicReadback");

    builder.Build();
    builder.Execute();
    builder.WaitIdle();
    return ReadPixel(builder, "LogicReadback");
}

/// Render the fullscreen triangle at clip depth 0.5 into a D32_SFLOAT depth attachment and return the depth
/// written at pixel (0, 0). `bDepthBias` enables bias with the given constant and clamp; `bDynamicDepthBias`
/// declares the dynamic state (the graph sets it at `BeginRendering`); `bCallbackOverride` overrides it from
/// the node callback with a huge constant and the same clamp.
float RunDepthBiasCase(HeapTestDevice& fixture, bool bDepthBias, bool bDynamicDepthBias, float biasConstant,
                       float biasClamp, bool bCallbackOverride)
{
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pVertices = CreateFullscreenVertices(graphAllocator);
    const BlendShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("BiasVertices", pVertices.get());
    builder.AddResource("BiasDepth", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT,
                                                       .extent = {kExtent, kExtent},
                                                       .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                                       .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                       .lifetime = ResourceLifetime::Transient});
    builder.AddResource("BiasReadback", BufferResourceDesc{.count = 4,
                                                           .stride = 1,
                                                           .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                           .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                           .lifetime = ResourceLifetime::Persistent});

    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "BiasDraw";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("BiasVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("BiasDepth"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.shaderNames = {"blend.vert", "blend.depth.frag"};
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.rasterState.depthBias = bDepthBias;
    draw.psoDesc.rasterState.depthBiasConstant = biasConstant;
    draw.psoDesc.rasterState.depthBiasClamp = biasClamp;
    draw.psoDesc.rasterState.depthBiasSlope = 0.0F;
    draw.psoDesc.rasterState.dynamicDepthBias = bDynamicDepthBias;
    draw.psoDesc.depthStencilState = {
        .depthTestEnable = true, .depthWriteEnable = true, .depthCompare = CompareOp::LESS, .stencilEnable = false};
    draw.psoDesc.blendState.attachmentCount = 0;
    draw.psoDesc.multisampleState.sampleCount = 1;
    draw.depthStencilClearValue = VkClearDepthStencilValue{.depth = 1.0F, .stencil = 0};
    draw.execute = [bCallbackOverride](RenderGraphNodeContext& context)
    {
        // The callback runs after the graph's BeginRendering: it may override the dynamic bias the graph
        // set from PSODesc before issuing its draw.
        if (bCallbackOverride) vkCmdSetDepthBias(context.commandBuffer, 1.0e9F, 0.1F, 0.0F);
        auto* pVertexBuffer = context.GetResource<IGraphBuffer>("BiasVertices");
        REQUIRE(pVertexBuffer != nullptr);
        VkBuffer vertexBuffer = pVertexBuffer->buffer();
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(draw);

    RenderGraphNodeCreateInfo copy;
    copy.nodeName = "BiasReadback";
    copy.queueType = QueueType::COPY;
    copy.resourceUses = {
        {.handle = ResourceHandle("BiasDepth"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("BiasReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    copy.execute = [](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>("BiasDepth");
        auto* pReadback = context.GetResource<IGraphBuffer>("BiasReadback");
        REQUIRE(pImage != nullptr);
        REQUIRE(pReadback != nullptr);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {1, 1, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pReadback->buffer(), 1, &region);
    };
    builder.AddNode(copy);
    builder.AddDependency("BiasDraw", "BiasReadback");

    builder.Build();
    builder.Execute();
    builder.WaitIdle();
    return ReadDepth(builder, "BiasReadback");
}

void CheckDepthNear(float actual, float expected)
{
    INFO("depth: actual " << actual << " expected " << expected);
    CHECK(std::fabs(actual - expected) <= 0.02F);
}
}  // namespace

TEST_CASE("RenderGraph blend: independent per-attachment states and blend constants render the expected colours",
          "[RenderGraphBuilder][Blend][Device]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    if (!fixture.device.IsIndependentBlendEnabled())
    {
        SkipBlendCase(std::string(fixture.properties.deviceName) +
                      " did not enable the independentBlend feature; the per-attachment blend case did not run");
    }

    for (const bool bDynamicConstants : {false, true})
    {
        const char* scenario = bDynamicConstants ? "blend constants set dynamically at BeginRendering"
                                                 : "blend constants baked into the pipeline";
        INFO(scenario);
        const IndependentBlendResult result = RunIndependentBlendCase(fixture, bDynamicConstants);
        // Attachment 0: red(1,0,0) * (0.5,0.25,0.75) + blue(0,0,1) * (0.5,0.75,0.25) = (0.5, 0, 0.25).
        CheckPixelNear(result.attachment0, {128, 0, 64, 255}, 1);
        // Attachment 1: red + green = yellow, alpha from source.
        CheckPixelNear(result.attachment1, {255, 255, 0, 255}, 1);
    }
}

TEST_CASE("RenderGraph blend: a logic operation replaces blending and produces the expected pixel",
          "[RenderGraphBuilder][Blend][Device]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    if (!fixture.device.IsLogicOpEnabled())
    {
        SkipBlendCase(std::string(fixture.properties.deviceName) +
                      " did not enable the logicOp feature; the logic-operation case did not run");
    }
    // Clear black with alpha 1, draw red with alpha 1 through XOR: (0^255, 0^0, 0^0, 255^255).
    CheckPixelNear(RunLogicOpCase(fixture), {255, 0, 0, 0}, 0);
}

TEST_CASE("RenderGraph depth bias: static, dynamic and callback-overridden bias clamp the written depth",
          "[RenderGraphBuilder][Blend][DepthBias][Device]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    if (!fixture.device.IsDepthBiasClampEnabled())
    {
        SkipBlendCase(std::string(fixture.properties.deviceName) +
                      " did not enable the depthBiasClamp feature; the depth-bias case did not run");
    }
    // Every case draws the fullscreen triangle at clip depth 0.5 into a clear depth of 1.0, with a LESS
    // depth test and depth writes on. The written value distinguishes "no bias" (0.5), "bias applied and
    // clamped to +0.1 / -0.1" (0.6 / 0.4) from "bias ignored" or "unclamped huge bias" (0.5 / 1.0 / 0.0).
    // The clamp is a signed bound (Vulkan's dbclamp rule): a positive value bounds positive bias, a
    // negative value bounds negative bias.
    constexpr float kHugeBias = 1.0e9F;
    constexpr float kClamp = 0.1F;

    CheckDepthNear(RunDepthBiasCase(fixture, false, false, 0.0F, 0.0F, false), 0.5F);
    CheckDepthNear(RunDepthBiasCase(fixture, true, false, kHugeBias, kClamp, false), 0.6F);
    CheckDepthNear(RunDepthBiasCase(fixture, true, true, kHugeBias, kClamp, false), 0.6F);
    CheckDepthNear(RunDepthBiasCase(fixture, true, true, -kHugeBias, -kClamp, false), 0.4F);
    // The graph sets zero bias at BeginRendering; the callback overrides it before the draw. The +0.1 clamp
    // means the result matches the dynamically declared case rather than the unbounded 1.0.
    CheckDepthNear(RunDepthBiasCase(fixture, true, true, 0.0F, kClamp, true), 0.6F);
}
