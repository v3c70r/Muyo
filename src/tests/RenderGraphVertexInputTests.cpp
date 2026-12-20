// Generic vertex input and the configurable dynamic-state list through the render graph (#405, M13b).
//
// The device cases render through a graph node and read the result back: a custom two-binding layout with
// its own strides, offsets and formats; the built-in UI layout; a dynamic vertex input the graph sets at
// BeginRendering; a callback overriding that dynamic vertex input; and a callback-owned dynamic state
// (cull mode). A device that does not enable the dynamic vertex input extension skips loudly and names the
// device. The negative cases create a node whose declaration is malformed or needs a feature the device did
// not enable and require a named Build error before any pipeline or module is created.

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

#include "DescriptorHeapService.h"
#include "LibraryTestDevice.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/ShaderSourceProvider.h"
#include "TestShaderSources.h"
#include "VertexInputTestShaders.h"
#include "VkExtFuncsLoader.h"
#include "VkGraphResourceAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

constexpr uint32_t kExtent = 8;
constexpr uint32_t kVertexCount = 3;

constexpr std::array<uint8_t, 4> kExpectedColor{64, 128, 192, 255};
// The single-binding layout's gap bytes are at offset 8 and the colour is at offset 12; a callback that
// overrides the vertex input to read the colour at offset 8 therefore reads this value instead.
constexpr std::array<uint8_t, 4> kGapColor{0, 0, 0, 255};

VkClearValue ClearColor(float red, float green, float blue, float alpha)
{
    VkClearValue value{};
    value.color.float32[0] = red;
    value.color.float32[1] = green;
    value.color.float32[2] = blue;
    value.color.float32[3] = alpha;
    return value;
}

/// Serves the embedded SPIR-V the vertex-input device cases use.
class VertexInputShaderSource final : public IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "vertexInput.vert") return WordsOf(Muyo::TestShaders::VertexInputVertexWords);
        if (shaderName == "vertexInput.frag") return WordsOf(Muyo::TestShaders::VertexInputFragmentWords);
        if (shaderName == "vertexInput.ui.vert") return WordsOf(Muyo::TestShaders::VertexInputUiVertexWords);
        return std::nullopt;
    }
};

/// One single-binding custom vertex: vec2 position at offset 0, four gap bytes, then RGBA8 colour at offset
/// 12; stride 16.
struct CustomVertex
{
    float position[2];
    uint8_t gap[4];
    uint8_t color[4];
};
static_assert(sizeof(CustomVertex) == 16, "the custom single-binding vertex layout is 16 bytes");

/// One position-only vertex for the two-binding custom layout: stride 8.
struct PositionVertex
{
    float position[2];
};
static_assert(sizeof(PositionVertex) == 8, "the custom position binding is 8 bytes");

/// One RGBA8 colour vertex for the two-binding custom layout: stride 4.
struct ColorVertex
{
    uint8_t color[4];
};
static_assert(sizeof(ColorVertex) == 4, "the custom colour binding is 4 bytes");

/// One UI-layout vertex: vec2 position at 0, vec2 texcoord at 8, RGBA8 colour at 16; stride 20.
struct UiVertex
{
    float position[2];
    float texCoord[2];
    uint8_t color[4];
};
static_assert(sizeof(UiVertex) == 20, "the graph's UI vertex layout is 20 bytes");

std::unique_ptr<IGraphBuffer> CreateVertexBuffer(VkGraphResourceAllocator& allocator, const char* name,
                                                 VkDeviceSize size)
{
    std::unique_ptr<IGraphBuffer> pBuffer = allocator.CreateBuffer(
        size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, GraphMemoryUsage::CpuToGpu, name, GraphBufferPool::Default);
    REQUIRE(pBuffer != nullptr);
    return pBuffer;
}

std::unique_ptr<IGraphBuffer> CreateCustomVertexBuffer(VkGraphResourceAllocator& allocator)
{
    std::unique_ptr<IGraphBuffer> pVertices =
        CreateVertexBuffer(allocator, "VertexInputVertices", kVertexCount * sizeof(CustomVertex));
    auto* pData = static_cast<CustomVertex*>(pVertices->Map());
    REQUIRE(pData != nullptr);
    constexpr float kPositions[kVertexCount][2] = {{-1.0F, -1.0F}, {3.0F, -1.0F}, {-1.0F, 3.0F}};
    for (uint32_t i = 0; i < kVertexCount; ++i)
    {
        std::memcpy(pData[i].position, kPositions[i], sizeof(pData[i].position));
        std::memcpy(pData[i].gap, kGapColor.data(), kGapColor.size());
        std::memcpy(pData[i].color, kExpectedColor.data(), kExpectedColor.size());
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

enum class VertexInputCase
{
    MultiBindingStatic,       ///< Custom two-binding layout with separate position and colour buffers.
    DynamicGraphSet,          ///< Dynamic vertex input set by BeginRendering from the declaration.
    DynamicCallbackOverride,  ///< Dynamic vertex input set by BeginRendering, then overridden by the callback.
    CallbackCullMode,         ///< Callback-owned CULL_MODE dynamic state; static cull would cull the triangle.
};

/// Add the colour attachment, readback buffer and copy node shared by the rendering cases, then build and
/// execute the graph and return the pixel at (0, 0).
void AddColorTargetAndReadback(RenderGraphBuilder& builder)
{
    builder.AddResource("VertexInputTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                               .extent = {kExtent, kExtent},
                                                               .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                                               .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                               .lifetime = ResourceLifetime::Transient});
    builder.AddResource("VertexInputReadback", BufferResourceDesc{.count = 4,
                                                                  .stride = 1,
                                                                  .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                                  .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                  .lifetime = ResourceLifetime::Persistent});

    RenderGraphNodeCreateInfo readback;
    readback.nodeName = "VertexInputReadbackNode";
    readback.queueType = QueueType::COPY;
    readback.resourceUses = {
        {.handle = ResourceHandle("VertexInputTarget"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("VertexInputReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    readback.execute = [](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>("VertexInputTarget");
        auto* pReadback = context.GetResource<IGraphBuffer>("VertexInputReadback");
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
    builder.AddNode(readback);
}

std::array<uint8_t, 4> RunCustomVertexCase(HeapTestDevice& fixture, VertexInputCase vertexCase)
{
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const VertexInputShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});

    std::unique_ptr<IGraphBuffer> pPositions;
    std::unique_ptr<IGraphBuffer> pColors;
    std::unique_ptr<IGraphBuffer> pCustomVertices;
    if (vertexCase == VertexInputCase::MultiBindingStatic)
    {
        pPositions = CreateVertexBuffer(graphAllocator, "VertexInputPositions", kVertexCount * sizeof(PositionVertex));
        auto* pPositionData = static_cast<PositionVertex*>(pPositions->Map());
        REQUIRE(pPositionData != nullptr);
        constexpr float kPositions[kVertexCount][2] = {{-1.0F, -1.0F}, {3.0F, -1.0F}, {-1.0F, 3.0F}};
        for (uint32_t i = 0; i < kVertexCount; ++i)
        {
            std::memcpy(pPositionData[i].position, kPositions[i], sizeof(pPositionData[i].position));
        }
        pPositions->Unmap();

        pColors = CreateVertexBuffer(graphAllocator, "VertexInputColors", kVertexCount * sizeof(ColorVertex));
        auto* pColorData = static_cast<ColorVertex*>(pColors->Map());
        REQUIRE(pColorData != nullptr);
        for (uint32_t i = 0; i < kVertexCount; ++i)
        {
            std::memcpy(pColorData[i].color, kExpectedColor.data(), kExpectedColor.size());
        }
        pColors->Unmap();
        builder.ImportResource("VertexInputPositions", pPositions.get());
        builder.ImportResource("VertexInputColors", pColors.get());
    }
    else
    {
        pCustomVertices = CreateCustomVertexBuffer(graphAllocator);
        builder.ImportResource("VertexInputVertices", pCustomVertices.get());
    }
    AddColorTargetAndReadback(builder);

    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "VertexInputDraw";
    draw.queueType = QueueType::GRAPHICS;
    draw.shaderNames = {"vertexInput.vert", "vertexInput.frag"};
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.depthStencilState = {
        .depthTestEnable = false, .depthWriteEnable = false, .depthCompare = CompareOp::ALWAYS, .stencilEnable = false};
    draw.psoDesc.blendState.attachmentCount = 1;
    draw.psoDesc.blendState.attachments[0].blendEnable = false;
    draw.psoDesc.multisampleState.sampleCount = 1;
    draw.attachmentClearValues = {ClearColor(0.0F, 1.0F, 0.0F, 1.0F)};
    draw.psoDesc.vertexInputMode = VertexInputMode::CUSTOM;
    if (vertexCase == VertexInputCase::MultiBindingStatic)
    {
        draw.resourceUses = {
            {.handle = ResourceHandle("VertexInputPositions"),
             .io = ResourceIOType::READ,
             .usage = ResourceUsage::VERTEX_BUFFER,
             .kind = ResourceKind::BUFFER},
            {.handle = ResourceHandle("VertexInputColors"),
             .io = ResourceIOType::READ,
             .usage = ResourceUsage::VERTEX_BUFFER,
             .kind = ResourceKind::BUFFER},
            {.handle = ResourceHandle("VertexInputTarget"),
             .io = ResourceIOType::WRITE,
             .usage = ResourceUsage::COLOR_ATTACHMENT,
             .kind = ResourceKind::IMAGE},
        };
        draw.psoDesc.vertexInput.bindings = {
            VkVertexInputBindingDescription{.binding = 0, .stride = 8, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
            VkVertexInputBindingDescription{.binding = 1, .stride = 4, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
        };
        draw.psoDesc.vertexInput.attributes = {
            VkVertexInputAttributeDescription{
                .location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 0},
            VkVertexInputAttributeDescription{
                .location = 1, .binding = 1, .format = VK_FORMAT_R8G8B8A8_UNORM, .offset = 0},
        };
    }
    else
    {
        draw.resourceUses = {
            {.handle = ResourceHandle("VertexInputVertices"),
             .io = ResourceIOType::READ,
             .usage = ResourceUsage::VERTEX_BUFFER,
             .kind = ResourceKind::BUFFER},
            {.handle = ResourceHandle("VertexInputTarget"),
             .io = ResourceIOType::WRITE,
             .usage = ResourceUsage::COLOR_ATTACHMENT,
             .kind = ResourceKind::IMAGE},
        };
        draw.psoDesc.vertexInput.bindings = {
            VkVertexInputBindingDescription{.binding = 0, .stride = 16, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
        };
        draw.psoDesc.vertexInput.attributes = {
            VkVertexInputAttributeDescription{
                .location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 0},
            VkVertexInputAttributeDescription{
                .location = 1, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UNORM, .offset = 12},
        };
    }
    if (vertexCase == VertexInputCase::DynamicGraphSet || vertexCase == VertexInputCase::DynamicCallbackOverride)
    {
        draw.psoDesc.dynamicStates.push_back(DynamicState::VERTEX_INPUT);
    }
    if (vertexCase == VertexInputCase::CallbackCullMode)
    {
        // The triangle is CCW in NDC (CW in framebuffer coordinates), so with frontFace = CCW and cullMode =
        // BACK it is back-facing and would be culled unless the callback sets the dynamic cull mode to NONE.
        draw.psoDesc.rasterState.cullMode = CullMode::BACK;
        draw.psoDesc.rasterState.frontFace = FrontFace::CCW;
        draw.psoDesc.dynamicStates.push_back(DynamicState::CULL_MODE);
    }
    draw.execute = [vertexCase](RenderGraphNodeContext& context)
    {
        if (vertexCase == VertexInputCase::MultiBindingStatic)
        {
            auto* pPositions = context.GetResource<IGraphBuffer>("VertexInputPositions");
            auto* pColors = context.GetResource<IGraphBuffer>("VertexInputColors");
            REQUIRE(pPositions != nullptr);
            REQUIRE(pColors != nullptr);
            const VkBuffer buffers[2] = {pPositions->buffer(), pColors->buffer()};
            const VkDeviceSize offsets[2] = {0, 0};
            vkCmdBindVertexBuffers(context.commandBuffer, 0, 2, buffers, offsets);
        }
        else
        {
            auto* pVertices = context.GetResource<IGraphBuffer>("VertexInputVertices");
            REQUIRE(pVertices != nullptr);
            if (vertexCase == VertexInputCase::DynamicCallbackOverride)
            {
                REQUIRE(VkExt::vkCmdSetVertexInputEXT != nullptr);
                // Override the graph-set layout (colour at offset 12) with one whose colour is at offset 8;
                // the vertex data puts the gap colour there, so a working override reads black.
                VkVertexInputBindingDescription2EXT binding{};
                binding.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT;
                binding.binding = 0;
                binding.stride = 16;
                binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
                binding.divisor = 1;
                std::array<VkVertexInputAttributeDescription2EXT, 2> attributes{};
                attributes[0].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT;
                attributes[0].location = 0;
                attributes[0].binding = 0;
                attributes[0].format = VK_FORMAT_R32G32_SFLOAT;
                attributes[0].offset = 0;
                attributes[1].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT;
                attributes[1].location = 1;
                attributes[1].binding = 0;
                attributes[1].format = VK_FORMAT_R8G8B8A8_UNORM;
                attributes[1].offset = 8;
                VkExt::vkCmdSetVertexInputEXT(context.commandBuffer, 1, &binding,
                                              static_cast<uint32_t>(attributes.size()), attributes.data());
            }
            if (vertexCase == VertexInputCase::CallbackCullMode)
            {
                vkCmdSetCullMode(context.commandBuffer, VK_CULL_MODE_NONE);
            }
            VkBuffer vertexBuffer = pVertices->buffer();
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        }
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(draw);
    builder.AddDependency("VertexInputDraw", "VertexInputReadbackNode");
    builder.Build();
    builder.Execute();
    builder.WaitIdle();
    return ReadPixel(builder, "VertexInputReadback");
}

/// Render a UI-shaped vertex buffer through the built-in `VertexType::UI` layout, which is unchanged by
/// M13b.
std::array<uint8_t, 4> RunUiLayoutCase(HeapTestDevice& fixture)
{
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    constexpr std::array<uint8_t, 4> kUiColor{32, 64, 128, 255};
    std::unique_ptr<IGraphBuffer> pVertices =
        graphAllocator.CreateBuffer(kVertexCount * sizeof(UiVertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                    GraphMemoryUsage::CpuToGpu, "UiVertices", GraphBufferPool::Default);
    REQUIRE(pVertices != nullptr);
    auto* pData = static_cast<UiVertex*>(pVertices->Map());
    REQUIRE(pData != nullptr);
    constexpr float kPositions[kVertexCount][2] = {{-1.0F, -1.0F}, {3.0F, -1.0F}, {-1.0F, 3.0F}};
    for (uint32_t i = 0; i < kVertexCount; ++i)
    {
        std::memcpy(pData[i].position, kPositions[i], sizeof(pData[i].position));
        pData[i].texCoord[0] = 0.0F;
        pData[i].texCoord[1] = 0.0F;
        std::memcpy(pData[i].color, kUiColor.data(), kUiColor.size());
    }
    pVertices->Unmap();

    const VertexInputShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("UiVertices", pVertices.get());
    AddColorTargetAndReadback(builder);

    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "UiLayoutDraw";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("UiVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("VertexInputTarget"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.shaderNames = {"vertexInput.ui.vert", "vertexInput.frag"};
    draw.psoDesc.vertexType = VertexType::UI;
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.depthStencilState = {
        .depthTestEnable = false, .depthWriteEnable = false, .depthCompare = CompareOp::ALWAYS, .stencilEnable = false};
    draw.psoDesc.blendState.attachmentCount = 1;
    draw.psoDesc.blendState.attachments[0].blendEnable = false;
    draw.psoDesc.multisampleState.sampleCount = 1;
    draw.attachmentClearValues = {ClearColor(0.0F, 1.0F, 0.0F, 1.0F)};
    draw.execute = [](RenderGraphNodeContext& context)
    {
        auto* pBuffer = context.GetResource<IGraphBuffer>("UiVertices");
        REQUIRE(pBuffer != nullptr);
        VkBuffer vertexBuffer = pBuffer->buffer();
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(draw);
    builder.AddDependency("UiLayoutDraw", "VertexInputReadbackNode");
    builder.Build();
    builder.Execute();
    builder.WaitIdle();
    return ReadPixel(builder, "VertexInputReadback");
}
}  // namespace

TEST_CASE("RenderGraph vertex input: custom layouts render through the graph and built-in UI still works",
          "[RenderGraphBuilder][VertexInput][Device]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();

    // Two bindings with separate position and colour buffers: an arbitrary layout alongside GENERIC/UI.
    CheckPixelNear(RunCustomVertexCase(fixture, VertexInputCase::MultiBindingStatic), kExpectedColor, 1);
    // The built-in UI layout (stride 20, three attributes) still maps and renders unchanged.
    CheckPixelNear(RunUiLayoutCase(fixture), {32, 64, 128, 255}, 1);
}

TEST_CASE("RenderGraph vertex input: dynamic vertex input is set by the graph and can be overridden by a callback",
          "[RenderGraphBuilder][VertexInput][DynamicState][Device]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    fixture.RequireVertexInputDynamicState();

    // The graph sets the declared layout at BeginRendering; the pipeline carries no static vertex input, so
    // a missing vkCmdSetVertexInputEXT would be a validation error rather than a silent pass.
    CheckPixelNear(RunCustomVertexCase(fixture, VertexInputCase::DynamicGraphSet), kExpectedColor, 1);
    // The callback overrides the graph-set layout with one reading the colour at offset 8; the pixel turns
    // to the gap colour, proving the override reached Vulkan.
    CheckPixelNear(RunCustomVertexCase(fixture, VertexInputCase::DynamicCallbackOverride), kGapColor, 1);
}

TEST_CASE("RenderGraph vertex input: a callback-owned dynamic state is set by the node callback",
          "[RenderGraphBuilder][VertexInput][DynamicState][Device]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();

    // Static cullMode BACK/frontFace CCW would cull this triangle; the callback sets the dynamic cull mode
    // to NONE before its draw, which is the documented ownership for a callback-owned state.
    CheckPixelNear(RunCustomVertexCase(fixture, VertexInputCase::CallbackCullMode), kExpectedColor, 1);
}

TEST_CASE("RenderGraph vertex input: a node with no vertex-input feature fails by name before pipeline creation",
          "[RenderGraphBuilder][VertexInput][DynamicState][DescriptorHeap]")
{
    HeapTestDevice fixture(HeapDeviceFeatureRequest{.bMeshShader = true, .bVertexInputDynamicState = false});
    fixture.RequireHeap();
    REQUIRE_FALSE(fixture.device.IsVertexInputDynamicStateEnabled());
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const VertexInputShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.AddResource("VertexInputTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                               .extent = {kExtent, kExtent},
                                                               .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
    builder.AddResource("VertexInputVertices", BufferResourceDesc{.count = kVertexCount * sizeof(CustomVertex),
                                                                  .stride = 1,
                                                                  .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                                                  .lifetime = ResourceLifetime::Persistent});

    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "DynamicVertexNoFeature";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("VertexInputVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("VertexInputTarget"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.shaderNames = {"vertexInput.vert", "vertexInput.frag"};
    draw.psoDesc.vertexInputMode = VertexInputMode::CUSTOM;
    draw.psoDesc.vertexInput.bindings = {
        VkVertexInputBindingDescription{.binding = 0, .stride = 16, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
    };
    draw.psoDesc.vertexInput.attributes = {
        VkVertexInputAttributeDescription{.location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 0},
    };
    draw.psoDesc.dynamicStates.push_back(DynamicState::VERTEX_INPUT);
    draw.psoDesc.blendState.attachmentCount = 1;
    draw.psoDesc.blendState.attachments[0].blendEnable = false;
    draw.execute = [](RenderGraphNodeContext&) {};
    builder.AddNode(draw);

    CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("DynamicVertexNoFeature") &&
                                           ContainsSubstring("DynamicState::VERTEX_INPUT") &&
                                           ContainsSubstring("vertexInputDynamicState") &&
                                           ContainsSubstring("VK_EXT_vertex_input_dynamic_state"));
}

TEST_CASE("RenderGraph vertex input: malformed layouts and vertex-buffer counts fail at Build by name",
          "[RenderGraphBuilder][VertexInput][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const VertexInputShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.AddResource("VertexInputTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                               .extent = {kExtent, kExtent},
                                                               .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
    builder.AddResource("VertexInputVertices", BufferResourceDesc{.count = kVertexCount * sizeof(CustomVertex),
                                                                  .stride = 1,
                                                                  .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                                                  .lifetime = ResourceLifetime::Persistent});

    const auto makeDraw = [](const char* name)
    {
        RenderGraphNodeCreateInfo draw;
        draw.nodeName = name;
        draw.queueType = QueueType::GRAPHICS;
        draw.resourceUses = {
            {.handle = ResourceHandle("VertexInputVertices"),
             .io = ResourceIOType::READ,
             .usage = ResourceUsage::VERTEX_BUFFER,
             .kind = ResourceKind::BUFFER},
            {.handle = ResourceHandle("VertexInputTarget"),
             .io = ResourceIOType::WRITE,
             .usage = ResourceUsage::COLOR_ATTACHMENT,
             .kind = ResourceKind::IMAGE},
        };
        draw.shaderNames = {"vertexInput.vert", "vertexInput.frag"};
        draw.psoDesc.vertexInputMode = VertexInputMode::CUSTOM;
        draw.psoDesc.blendState.attachmentCount = 1;
        draw.psoDesc.blendState.attachments[0].blendEnable = false;
        draw.execute = [](RenderGraphNodeContext&) {};
        return draw;
    };

    // Two declared bindings but one VERTEX_BUFFER use: the count mismatch is named at Build.
    {
        RenderGraphNodeCreateInfo draw = makeDraw("VertexBufferCountMismatch");
        draw.psoDesc.vertexInput.bindings = {
            VkVertexInputBindingDescription{.binding = 0, .stride = 8, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
            VkVertexInputBindingDescription{.binding = 1, .stride = 4, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
        };
        draw.psoDesc.vertexInput.attributes = {
            VkVertexInputAttributeDescription{
                .location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 0},
            VkVertexInputAttributeDescription{
                .location = 1, .binding = 1, .format = VK_FORMAT_R8G8B8A8_UNORM, .offset = 0},
        };
        builder.AddNode(draw);
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("VertexBufferCountMismatch") &&
                                               ContainsSubstring("1 VERTEX_BUFFER use(s)") &&
                                               ContainsSubstring("2 binding(s)"));
    }

    // A format that is not a vertex-buffer format on this device is rejected naming the attribute and VUID.
    {
        RenderGraphBuilder formatBuilder(RenderGraphServices{.device = &fixture.device,
                                                             .resourceAllocator = &graphAllocator,
                                                             .descriptorHeap = &heap,
                                                             .shaderSource = &shaderSource});
        formatBuilder.AddResource("VertexInputTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                         .extent = {kExtent, kExtent},
                                                                         .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        formatBuilder.AddResource("VertexInputVertices",
                                  BufferResourceDesc{.count = kVertexCount * sizeof(CustomVertex),
                                                     .stride = 1,
                                                     .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                                     .lifetime = ResourceLifetime::Persistent});
        RenderGraphNodeCreateInfo draw = makeDraw("VertexAttributeBadFormat");
        draw.psoDesc.vertexInput.bindings = {
            VkVertexInputBindingDescription{.binding = 0, .stride = 16, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
        };
        draw.psoDesc.vertexInput.attributes = {
            VkVertexInputAttributeDescription{.location = 0, .binding = 0, .format = VK_FORMAT_D32_SFLOAT, .offset = 0},
        };
        formatBuilder.AddNode(draw);
        CHECK_THROWS_WITH(formatBuilder.Build(), ContainsSubstring("VertexAttributeBadFormat") &&
                                                     ContainsSubstring("VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT") &&
                                                     ContainsSubstring("00623"));
    }
}
