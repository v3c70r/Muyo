// Multisampled rendering, colour and depth resolves, pipeline sample-count matching and alpha-to-coverage
// (#144, M7).
//
// The graph renders a multisampled target, resolves it into a single-sampled target through the
// resolve-pairing API, and either reads the resolved target through a compute shader sampling it as a storage
// image or copies it back to the host. A 2x and 4x colour case, every depth resolve mode the device reports, a
// depth-only and a combined depth/stencil case, alpha-to-coverage and the named Build rejections are covered.
// A device without the needed format/sample or resolve-mode capability skips loudly and names the device.

#include <vulkan/vulkan.h>

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "DepthClearTestShaders.h"
#include "DescriptorHeapService.h"
#include "ImageSubresourceTestShaders.h"
#include "LibraryTestDevice.h"
#include "MSAATestShaders.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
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
constexpr uint32_t kVertexCount = 3;

/// One `Vertex` shape for the graph's GENERIC layout: position, normal and tangent (stride 40).
struct TestVertex
{
    float position[3];
    float normal[3];
    float tangent[4];
};
static_assert(sizeof(TestVertex) == 40, "the graph's GENERIC vertex layout is 40 bytes");

constexpr std::array<uint8_t, 4> kBlue{0, 0, 255, 255};
constexpr std::array<uint8_t, 4> kRed{255, 0, 0, 255};
constexpr std::array<uint8_t, 4> kRedAlphaZero{255, 0, 0, 0};

/// Build an enum value outside its enumerator range without an out-of-range enum cast, which clang-analyzer
/// flags even in a test that deliberately rejects such a value.
template <typename Enum>
Enum OutOfRangeEnum(uint32_t raw)
{
    Enum value{};
    if constexpr (sizeof(Enum) == sizeof(uint32_t))
    {
        std::memcpy(&value, &raw, sizeof(value));
    }
    else
    {
        const auto byte = static_cast<uint8_t>(raw);
        std::memcpy(&value, &byte, sizeof(value));
    }
    return value;
}

/// Skip a case loudly and name the device/reason, so a missing capability cannot pass as coverage.
void SkipMSAACase(const std::string& reason)
{
    std::cerr << "[msaa test] SKIP: " << reason << std::endl;
    SKIP(reason);
}

/// Serves the embedded SPIR-V the MSAA device cases use: one vertex shader, colour/depth fragment shaders
/// and the existing storage-image sampling compute shader.
class MSAAShaderSource final : public IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "msaa.vert") return WordsOf(Muyo::TestShaders::DepthClearVertexWords);
        if (shaderName == "msaa.red.frag") return WordsOf(Muyo::TestShaders::MSAAColorFragmentWords);
        if (shaderName == "msaa.alpha0.frag") return WordsOf(Muyo::TestShaders::MSAAAlphaZeroFragmentWords);
        if (shaderName == "msaa.depth.frag") return WordsOf(Muyo::TestShaders::MSAADepthOnlyFragmentWords);
        if (shaderName == "imageSampleMips") return WordsOf(Muyo::TestShaders::ImageSampleMipsWords);
        return std::nullopt;
    }
};

std::unique_ptr<IGraphBuffer> CreateFullscreenVertices(VkGraphResourceAllocator& allocator)
{
    std::unique_ptr<IGraphBuffer> pVertices =
        allocator.CreateBuffer(kVertexCount * sizeof(TestVertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                               GraphMemoryUsage::CpuToGpu, "MSAAVertices", GraphBufferPool::Default);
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

std::array<uint8_t, 4> ReadFirstPixel(RenderGraphBuilder& builder, const ResourceHandle& handle)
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

std::array<uint32_t, 2> ReadTwoWords(RenderGraphBuilder& builder, const ResourceHandle& handle)
{
    IGraphResource* pResource = builder.ResolveResource(handle);
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
    auto* pBuffer = static_cast<IGraphBuffer*>(pResource);
    const auto* pWords = static_cast<const uint32_t*>(pBuffer->Map());
    REQUIRE(pWords != nullptr);
    const std::array<uint32_t, 2> words{pWords[0], pWords[1]};
    pBuffer->Unmap();
    return words;
}

struct ImageSamplePush
{
    uint32_t firstIndex;
    uint32_t secondIndex;
    uint32_t outputIndex;
    uint32_t padding;
};

/// Add the compute node that samples the resolved colour target as a storage image and writes its red channel
/// into `outHandle`. The resolved target must be declared with STORAGE_IMAGE usage.
void AddResolvedSampleNode(RenderGraphBuilder& builder, const ResourceHandle& resolvedHandle,
                           const ResourceHandle& outHandle, const std::string& nodeName)
{
    RenderGraphNodeCreateInfo sample;
    sample.nodeName = nodeName;
    sample.queueType = QueueType::COMPUTE;
    // Run on the dedicated compute family when the device has one, so the resolved target crosses a queue
    // family (graphics resolve write -> compute read) and exercises the handover and ownership barriers.
    sample.async = true;
    sample.resourceUses = {
        {.handle = ResourceHandle(resolvedHandle),
         .io = ResourceIOType::READ_WRITE,
         .usage = ResourceUsage::STORAGE_IMAGE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle(outHandle),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::STORAGE_BUFFER,
         .kind = ResourceKind::BUFFER},
    };
    sample.shaderNames = {"imageSampleMips"};
    sample.execute = [resolvedHandle, outHandle](RenderGraphNodeContext& context)
    {
        const std::optional<uint32_t> imageIndex = context.GetHeapIndex(resolvedHandle, ResourceUsage::STORAGE_IMAGE);
        const std::optional<uint32_t> outputIndex = context.GetHeapIndex(outHandle, ResourceUsage::STORAGE_BUFFER);
        REQUIRE(imageIndex.has_value());
        REQUIRE(outputIndex.has_value());
        const ImageSamplePush push{*imageIndex, *imageIndex, *outputIndex, 0};
        context.PushData(0, std::as_bytes(std::span{&push, 1}));
        vkCmdDispatch(context.commandBuffer, 1, 1, 1);
    };
    builder.AddNode(sample);
}

struct ColourResolveResult
{
    std::array<uint8_t, 4> resolvedPixel{};
    std::array<uint32_t, 2> sampledWords{};
    VkSampleCountFlagBits sourceSampleCount = VK_SAMPLE_COUNT_1_BIT;
    VkSampleCountFlagBits targetSampleCount = VK_SAMPLE_COUNT_1_BIT;
};

/// Render one full-screen triangle into a multisampled colour target, resolve it into a single-sampled target,
/// sample the resolved target with a compute shader and copy it back to the host.
///
/// `fragmentShader` selects opaque red (`msaa.red.frag`) or red with alpha 0 (`msaa.alpha0.frag`); the latter
/// is used by the alpha-to-coverage case.
ColourResolveResult RunColourResolveCase(HeapTestDevice& fixture, VkSampleCountFlagBits samples,
                                         const std::string& fragmentShader, bool bAlphaToCoverage)
{
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pVertices = CreateFullscreenVertices(graphAllocator);
    const MSAAShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("MSAAColourVertices", pVertices.get());
    builder.AddResource("MSAAColourTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                              .extent = {kExtent, kExtent},
                                                              .sampleCount = samples,
                                                              .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                              .lifetime = ResourceLifetime::Transient});
    builder.AddResource("MSAAColourResolved",
                        ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                          .extent = {kExtent, kExtent},
                                          .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                          .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                          // Persistent so the colour-resolve case exercises the persistent
                                          // image path (`VkGraphImage`) alongside the transient source; the
                                          // imported-target case covers the third `IGraphImage` kind.
                                          .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("MSAAColourSampleOut", BufferResourceDesc{.count = 2,
                                                                  .stride = sizeof(uint32_t),
                                                                  .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                  .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                  .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("MSAAColourReadback", BufferResourceDesc{.count = static_cast<uint64_t>(kPixelCount) * 4,
                                                                 .stride = 1,
                                                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                                 .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                 .lifetime = ResourceLifetime::Persistent});

    VkClearValue clearBlue{};
    clearBlue.color.float32[0] = 0.0F;
    clearBlue.color.float32[1] = 0.0F;
    clearBlue.color.float32[2] = 1.0F;
    clearBlue.color.float32[3] = 1.0F;

    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "MSAAColourDraw";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("MSAAColourVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MSAAColourTarget"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAAColourResolved"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::RESOLVE_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.resolveAttachments = {ResolveAttachment{.source = "MSAAColourTarget",
                                                 .target = "MSAAColourResolved",
                                                 .mode = ResolveMode::AVERAGE,
                                                 .stencilMode = ResolveMode::NONE}};
    draw.shaderNames = {"msaa.vert", fragmentShader};
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.depthStencilState = {
        .depthTestEnable = false, .depthWriteEnable = false, .depthCompare = CompareOp::ALWAYS, .stencilEnable = false};
    draw.psoDesc.blendState.attachmentCount = 1;
    draw.psoDesc.multisampleState.sampleCount = SampleCountValue(samples);
    draw.psoDesc.multisampleState.alphaToCoverageEnable = bAlphaToCoverage;
    draw.attachmentClearValues = {clearBlue};
    draw.execute = [](RenderGraphNodeContext& context)
    {
        auto* pVertexBuffer = context.GetResource<IGraphBuffer>("MSAAColourVertices");
        REQUIRE(pVertexBuffer != nullptr);
        VkBuffer vertexBuffer = pVertexBuffer->buffer();
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(draw);
    AddResolvedSampleNode(builder, "MSAAColourResolved", "MSAAColourSampleOut", "MSAAColourSample");

    RenderGraphNodeCreateInfo readback;
    readback.nodeName = "MSAAColourReadback";
    readback.queueType = QueueType::COPY;
    readback.resourceUses = {
        {.handle = ResourceHandle("MSAAColourResolved"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAAColourReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    readback.execute = [](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>("MSAAColourResolved");
        auto* pReadback = context.GetResource<IGraphBuffer>("MSAAColourReadback");
        REQUIRE(pImage != nullptr);
        REQUIRE(pReadback != nullptr);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {kExtent, kExtent, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pReadback->buffer(), 1, &region);
    };
    builder.AddNode(readback);
    builder.AddDependency("MSAAColourDraw", "MSAAColourSample");
    builder.AddDependency("MSAAColourSample", "MSAAColourReadback");

    builder.Build();
    ColourResolveResult result;
    {
        auto* pSource = static_cast<IGraphImage*>(builder.ResolveResource("MSAAColourTarget"));
        auto* pTarget = static_cast<IGraphImage*>(builder.ResolveResource("MSAAColourResolved"));
        REQUIRE(pSource != nullptr);
        REQUIRE(pTarget != nullptr);
        result.sourceSampleCount = pSource->GetImageSampleCount();
        result.targetSampleCount = pTarget->GetImageSampleCount();
    }
    builder.Execute();
    builder.WaitIdle();
    result.sampledWords = ReadTwoWords(builder, "MSAAColourSampleOut");
    result.resolvedPixel = ReadFirstPixel(builder, "MSAAColourReadback");
    return result;
}

/// Query the colour format's sample support for the MSAA colour-resolve graph (source attachment + target
/// attachment/storage/transfer usage).
bool SupportsColourResolveSampleCount(VkPhysicalDevice physicalDevice, VkSampleCountFlagBits samples)
{
    const VkSampleCountFlags sourceCounts =
        QueryOptimalTilingImageSampleCounts(physicalDevice, VK_FORMAT_R8G8B8A8_UNORM,
                                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
    const VkSampleCountFlags targetCounts = QueryOptimalTilingImageSampleCounts(
        physicalDevice, VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    return (sourceCounts & samples) != 0 && (targetCounts & VK_SAMPLE_COUNT_1_BIT) != 0;
}

std::optional<VkFormat> ChooseDepthResolveFormat(VkPhysicalDevice physicalDevice, VkSampleCountFlagBits samples)
{
    // D32_SFLOAT first, then D16_UNORM, both queried rather than assumed; D24_UNORM_S8_UINT is deliberately absent
    // because RADV does not support it on any of the measured rows. A combined depth/stencil format is exercised
    // by the separate combined-resolve case, where both aspects' properties are available.
    for (const VkFormat format : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM})
    {
        const VkSampleCountFlags sourceCounts =
            QueryOptimalTilingImageSampleCounts(physicalDevice, format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        const VkSampleCountFlags targetCounts = QueryOptimalTilingImageSampleCounts(
            physicalDevice, format, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        if ((sourceCounts & samples) != 0 && (targetCounts & VK_SAMPLE_COUNT_1_BIT) != 0)
        {
            return format;
        }
    }
    return std::nullopt;
}

struct DepthResolveResult
{
    std::vector<float> depthValues;
    VkSampleCountFlagBits sourceSampleCount = VK_SAMPLE_COUNT_1_BIT;
    VkSampleCountFlagBits targetSampleCount = VK_SAMPLE_COUNT_1_BIT;
};

DepthResolveResult RunDepthResolveCase(HeapTestDevice& fixture, VkFormat format, VkSampleCountFlagBits samples,
                                       ResolveMode mode)
{
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pVertices = CreateFullscreenVertices(graphAllocator);
    const MSAAShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("MSAADepthVertices", pVertices.get());
    builder.AddResource("MSAADepthTarget", ImageResourceDesc{.format = format,
                                                             .extent = {kExtent, kExtent},
                                                             .sampleCount = samples,
                                                             .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                             .lifetime = ResourceLifetime::Transient});
    builder.AddResource("MSAADepthResolved", ImageResourceDesc{.format = format,
                                                               .extent = {kExtent, kExtent},
                                                               .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                                               .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                               .lifetime = ResourceLifetime::Transient});
    const uint32_t nDepthBytes =
        format == VK_FORMAT_D16_UNORM ? static_cast<uint32_t>(sizeof(uint16_t)) : static_cast<uint32_t>(sizeof(float));
    const uint64_t nReadbackBytes = static_cast<uint64_t>(kPixelCount) * nDepthBytes;
    builder.AddResource("MSAADepthReadback", BufferResourceDesc{.count = nReadbackBytes,
                                                                .stride = 1,
                                                                .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                                .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                .lifetime = ResourceLifetime::Persistent});

    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "MSAADepthDraw";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("MSAADepthVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MSAADepthTarget"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAADepthResolved"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::RESOLVE_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.resolveAttachments = {ResolveAttachment{
        .source = "MSAADepthTarget", .target = "MSAADepthResolved", .mode = mode, .stencilMode = ResolveMode::NONE}};
    draw.shaderNames = {"msaa.vert", "msaa.depth.frag"};
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.depthStencilState = {.depthTestEnable = true,
                                      .depthWriteEnable = true,
                                      .depthCompare = CompareOp::LESS_EQUAL,
                                      .stencilEnable = false};
    draw.psoDesc.blendState.attachmentCount = 0;
    draw.psoDesc.multisampleState.sampleCount = SampleCountValue(samples);
    draw.depthStencilClearValue = VkClearDepthStencilValue{.depth = 1.0F, .stencil = 0};
    draw.execute = [](RenderGraphNodeContext& context)
    {
        auto* pVertexBuffer = context.GetResource<IGraphBuffer>("MSAADepthVertices");
        REQUIRE(pVertexBuffer != nullptr);
        VkBuffer vertexBuffer = pVertexBuffer->buffer();
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(draw);

    RenderGraphNodeCreateInfo copy;
    copy.nodeName = "MSAADepthCopy";
    copy.queueType = QueueType::COPY;
    copy.resourceUses = {
        {.handle = ResourceHandle("MSAADepthResolved"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAADepthReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    copy.execute = [](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>("MSAADepthResolved");
        auto* pReadback = context.GetResource<IGraphBuffer>("MSAADepthReadback");
        REQUIRE(pImage != nullptr);
        REQUIRE(pReadback != nullptr);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {kExtent, kExtent, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pReadback->buffer(), 1, &region);
    };
    builder.AddNode(copy);
    builder.AddDependency("MSAADepthDraw", "MSAADepthCopy");

    builder.Build();
    DepthResolveResult result;
    {
        auto* pSource = static_cast<IGraphImage*>(builder.ResolveResource("MSAADepthTarget"));
        auto* pTarget = static_cast<IGraphImage*>(builder.ResolveResource("MSAADepthResolved"));
        REQUIRE(pSource != nullptr);
        REQUIRE(pTarget != nullptr);
        result.sourceSampleCount = pSource->GetImageSampleCount();
        result.targetSampleCount = pTarget->GetImageSampleCount();
    }
    builder.Execute();
    builder.WaitIdle();

    IGraphResource* pResource = builder.ResolveResource("MSAADepthReadback");
    REQUIRE(pResource != nullptr);
    auto* pBuffer = static_cast<IGraphBuffer*>(pResource);
    const auto* pBytes = static_cast<const uint8_t*>(pBuffer->Map());
    REQUIRE(pBytes != nullptr);
    result.depthValues.reserve(kPixelCount);
    for (uint32_t i = 0; i < kPixelCount; ++i)
    {
        if (format == VK_FORMAT_D16_UNORM)
        {
            uint16_t raw = 0;
            std::memcpy(&raw, pBytes + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(raw));
            result.depthValues.push_back(static_cast<float>(raw) / 65535.0F);
        }
        else
        {
            float raw = 0.0F;
            std::memcpy(&raw, pBytes + static_cast<size_t>(i) * sizeof(float), sizeof(raw));
            result.depthValues.push_back(raw);
        }
    }
    pBuffer->Unmap();
    return result;
}

/// Build a shaderless graphics node with one colour attachment for the negative sample-count tests.
RenderGraphNodeCreateInfo ShaderlessColourNode(const std::string& name, const char* resource,
                                               ResourceIOType io = ResourceIOType::WRITE)
{
    RenderGraphNodeCreateInfo info;
    info.nodeName = name;
    info.queueType = QueueType::GRAPHICS;
    info.resourceUses = {{.handle = ResourceHandle(resource),
                          .io = io,
                          .usage = ResourceUsage::COLOR_ATTACHMENT,
                          .kind = ResourceKind::IMAGE}};
    info.execute = [](RenderGraphNodeContext&) {};
    return info;
}

/// Build a shaderless graphics node that resolves one colour source into a target.
RenderGraphNodeCreateInfo ShaderlessResolveNode(const std::string& name, const char* source, const char* target,
                                                ResolveMode mode)
{
    RenderGraphNodeCreateInfo info;
    info.nodeName = name;
    info.queueType = QueueType::GRAPHICS;
    info.resourceUses = {
        {.handle = ResourceHandle(source),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle(target),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::RESOLVE_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    info.resolveAttachments = {
        ResolveAttachment{.source = source, .target = target, .mode = mode, .stencilMode = ResolveMode::NONE}};
    info.execute = [](RenderGraphNodeContext&) {};
    return info;
}
}  // namespace

TEST_CASE("RenderGraph MSAA: a 2x and 4x colour target resolves and the result is sampled and readable",
          "[RenderGraphBuilder][MSAA][Resolve][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    for (const VkSampleCountFlagBits samples : {VK_SAMPLE_COUNT_2_BIT, VK_SAMPLE_COUNT_4_BIT})
    {
        const uint32_t nSamples = SampleCountValue(samples);
        if (!SupportsColourResolveSampleCount(fixture.device.GetPhysicalDevice(), samples))
        {
            SkipMSAACase(std::string(fixture.properties.deviceName) + " does not support " + std::to_string(nSamples) +
                         "x RGBA8 colour attachment with storage and transfer use; the colour-resolve case did not "
                         "run");
        }
        const ColourResolveResult result = RunColourResolveCase(fixture, samples, "msaa.red.frag", false);
        CHECK(result.sourceSampleCount == samples);
        CHECK(result.targetSampleCount == VK_SAMPLE_COUNT_1_BIT);
        CHECK(result.resolvedPixel == kRed);
        CHECK(result.sampledWords == std::array<uint32_t, 2>{255, 255});
    }
}

TEST_CASE("RenderGraph MSAA: alpha-to-coverage changes the resolved colour",
          "[RenderGraphBuilder][MSAA][Resolve][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    constexpr VkSampleCountFlagBits kSamples = VK_SAMPLE_COUNT_4_BIT;
    if (!SupportsColourResolveSampleCount(fixture.device.GetPhysicalDevice(), kSamples))
    {
        SkipMSAACase(std::string(fixture.properties.deviceName) +
                     " does not support 4x RGBA8 colour attachment with storage and transfer use; the "
                     "alpha-to-coverage case did not run");
    }

    // The fragment shader writes red with alpha 0.0. With alpha-to-coverage disabled every sample is covered
    // and the resolved colour is red; with it enabled alpha 0.0 produces zero coverage, so every sample stays
    // at the blue clear colour and the resolved colour is blue. The red channel (255 vs 0) distinguishes them
    // through both the sampling shader and the readback.
    const ColourResolveResult withoutAlphaToCoverage =
        RunColourResolveCase(fixture, kSamples, "msaa.alpha0.frag", false);
    CHECK(withoutAlphaToCoverage.resolvedPixel == kRedAlphaZero);
    CHECK(withoutAlphaToCoverage.sampledWords == std::array<uint32_t, 2>{255, 255});

    const ColourResolveResult withAlphaToCoverage = RunColourResolveCase(fixture, kSamples, "msaa.alpha0.frag", true);
    CHECK(withAlphaToCoverage.resolvedPixel == kBlue);
    CHECK(withAlphaToCoverage.sampledWords == std::array<uint32_t, 2>{0, 0});
}

TEST_CASE("RenderGraph MSAA: an imported single-sampled image can be a resolve target",
          "[RenderGraphBuilder][MSAA][Resolve][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    constexpr VkSampleCountFlagBits kSamples = VK_SAMPLE_COUNT_4_BIT;
    const VkSampleCountFlags sourceCounts =
        QueryOptimalTilingImageSampleCounts(fixture.device.GetPhysicalDevice(), VK_FORMAT_R8G8B8A8_UNORM,
                                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
    if ((sourceCounts & kSamples) == 0)
    {
        SkipMSAACase(std::string(fixture.properties.deviceName) +
                     " does not support 4x RGBA8 colour attachment; the imported-target case did not run");
    }
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pVertices = CreateFullscreenVertices(graphAllocator);
    VkImageCreateInfo importedInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    importedInfo.imageType = VK_IMAGE_TYPE_2D;
    importedInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    importedInfo.extent = {kExtent, kExtent, 1};
    importedInfo.mipLevels = 1;
    importedInfo.arrayLayers = 1;
    importedInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    importedInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    importedInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    importedInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    importedInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::unique_ptr<IGraphImage> pImportedTarget =
        graphAllocator.CreateImage(importedInfo, GraphMemoryUsage::GpuOnly, "ImportedMSAAResolved");
    REQUIRE(pImportedTarget != nullptr);
    CHECK(pImportedTarget->GetImageSampleCount() == VK_SAMPLE_COUNT_1_BIT);

    const MSAAShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("MSAAImportedVertices", pVertices.get());
    builder.ImportResource("MSAAImportedResolved", pImportedTarget.get());
    builder.AddResource("MSAAImportedSource", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                .extent = {kExtent, kExtent},
                                                                .sampleCount = kSamples,
                                                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                                .lifetime = ResourceLifetime::Transient});
    builder.AddResource("MSAAImportedReadback", BufferResourceDesc{.count = static_cast<uint64_t>(kPixelCount) * 4,
                                                                   .stride = 1,
                                                                   .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                                   .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                   .lifetime = ResourceLifetime::Persistent});

    VkClearValue clearBlue{};
    clearBlue.color.float32[0] = 0.0F;
    clearBlue.color.float32[1] = 0.0F;
    clearBlue.color.float32[2] = 1.0F;
    clearBlue.color.float32[3] = 1.0F;
    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "MSAAImportedDraw";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("MSAAImportedVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MSAAImportedSource"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAAImportedResolved"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::RESOLVE_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.resolveAttachments = {ResolveAttachment{
        .source = "MSAAImportedSource", .target = "MSAAImportedResolved", .mode = ResolveMode::AVERAGE}};
    draw.shaderNames = {"msaa.vert", "msaa.red.frag"};
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.depthStencilState = {
        .depthTestEnable = false, .depthWriteEnable = false, .depthCompare = CompareOp::ALWAYS, .stencilEnable = false};
    draw.psoDesc.blendState.attachmentCount = 1;
    draw.psoDesc.multisampleState.sampleCount = SampleCountValue(kSamples);
    draw.attachmentClearValues = {clearBlue};
    draw.execute = [](RenderGraphNodeContext& context)
    {
        auto* pVertexBuffer = context.GetResource<IGraphBuffer>("MSAAImportedVertices");
        REQUIRE(pVertexBuffer != nullptr);
        VkBuffer vertexBuffer = pVertexBuffer->buffer();
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(draw);

    RenderGraphNodeCreateInfo readback;
    readback.nodeName = "MSAAImportedCopy";
    readback.queueType = QueueType::COPY;
    readback.resourceUses = {
        {.handle = ResourceHandle("MSAAImportedResolved"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAAImportedReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    readback.execute = [](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>("MSAAImportedResolved");
        auto* pReadback = context.GetResource<IGraphBuffer>("MSAAImportedReadback");
        REQUIRE(pImage != nullptr);
        REQUIRE(pReadback != nullptr);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {kExtent, kExtent, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pReadback->buffer(), 1, &region);
    };
    builder.AddNode(readback);
    builder.AddDependency("MSAAImportedDraw", "MSAAImportedCopy");

    builder.Build();
    CHECK(builder.ResolveResource("MSAAImportedResolved") == pImportedTarget.get());
    builder.Execute();
    builder.WaitIdle();
    CHECK(ReadFirstPixel(builder, "MSAAImportedReadback") == kRed);
}

TEST_CASE("RenderGraph MSAA: depth resolve works for every mode the device reports",
          "[RenderGraphBuilder][MSAA][Resolve][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    const VkPhysicalDeviceDepthStencilResolveProperties& properties = fixture.device.GetDepthStencilResolveProperties();
    std::vector<ResolveMode> modes;
    for (const ResolveMode mode : {ResolveMode::SAMPLE_ZERO, ResolveMode::AVERAGE, ResolveMode::MIN, ResolveMode::MAX})
    {
        if ((properties.supportedDepthResolveModes & ToVkResolveMode(mode)) != 0) modes.push_back(mode);
    }
    if (modes.empty())
    {
        SkipMSAACase(std::string(fixture.properties.deviceName) +
                     " reports no supportedDepthResolveModes; the depth-resolve case did not run");
    }
    constexpr VkSampleCountFlagBits kSamples = VK_SAMPLE_COUNT_4_BIT;
    const std::optional<VkFormat> format = ChooseDepthResolveFormat(fixture.device.GetPhysicalDevice(), kSamples);
    if (!format.has_value())
    {
        SkipMSAACase(std::string(fixture.properties.deviceName) +
                     " does not support a depth-only format at 4x depth attachment with a 1x depth resolve target; "
                     "the depth-resolve case did not run");
    }
    for (const ResolveMode mode : modes)
    {
        const DepthResolveResult result = RunDepthResolveCase(fixture, *format, kSamples, mode);
        CHECK(result.sourceSampleCount == kSamples);
        CHECK(result.targetSampleCount == VK_SAMPLE_COUNT_1_BIT);
        REQUIRE(result.depthValues.size() == kPixelCount);
        for (const float depth : result.depthValues)
        {
            CHECK(std::abs(depth - 0.5F) < 0.002F);
        }
    }
}

TEST_CASE("RenderGraph MSAA: a combined depth/stencil target resolves both aspects",
          "[RenderGraphBuilder][MSAA][Resolve][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    constexpr VkSampleCountFlagBits kSamples = VK_SAMPLE_COUNT_4_BIT;
    const VkPhysicalDeviceDepthStencilResolveProperties& properties = fixture.device.GetDepthStencilResolveProperties();
    std::optional<ResolveMode> commonMode;
    for (const ResolveMode mode : {ResolveMode::SAMPLE_ZERO, ResolveMode::AVERAGE, ResolveMode::MIN, ResolveMode::MAX})
    {
        if ((properties.supportedDepthResolveModes & ToVkResolveMode(mode)) != 0 &&
            (properties.supportedStencilResolveModes & ToVkResolveMode(mode)) != 0)
        {
            commonMode = mode;
            break;
        }
    }
    if (!commonMode.has_value())
    {
        SkipMSAACase(std::string(fixture.properties.deviceName) +
                     " reports no resolve mode common to depth and stencil; the combined-resolve case did not run");
    }
    const VkSampleCountFlags sourceCounts = QueryOptimalTilingImageSampleCounts(
        fixture.device.GetPhysicalDevice(), VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    const VkSampleCountFlags targetCounts = QueryOptimalTilingImageSampleCounts(
        fixture.device.GetPhysicalDevice(), VK_FORMAT_D32_SFLOAT_S8_UINT,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    if ((sourceCounts & kSamples) == 0 || (targetCounts & VK_SAMPLE_COUNT_1_BIT) == 0)
    {
        SkipMSAACase(std::string(fixture.properties.deviceName) +
                     " does not support D32_SFLOAT_S8_UINT at 4x depth/stencil attachment with a 1x resolve "
                     "target; the combined-resolve case did not run");
    }

    constexpr VkFormat kFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    constexpr uint8_t kStencilClear = 0x5A;
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pVertices = CreateFullscreenVertices(graphAllocator);
    const MSAAShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("MSAACombinedVertices", pVertices.get());
    builder.AddResource("MSAACombinedTarget", ImageResourceDesc{.format = kFormat,
                                                                .extent = {kExtent, kExtent},
                                                                .sampleCount = kSamples,
                                                                .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                                .lifetime = ResourceLifetime::Transient});
    builder.AddResource("MSAACombinedResolved", ImageResourceDesc{.format = kFormat,
                                                                  .extent = {kExtent, kExtent},
                                                                  .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                                                  .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                                  .lifetime = ResourceLifetime::Transient});
    builder.AddResource("MSAACombinedDepthReadback", BufferResourceDesc{.count = kPixelCount * sizeof(float),
                                                                        .stride = 1,
                                                                        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                                        .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                        .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("MSAACombinedStencilReadback",
                        BufferResourceDesc{.count = kPixelCount,
                                           .stride = 1,
                                           .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                           .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                           .lifetime = ResourceLifetime::Persistent});

    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "MSAACombinedDraw";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("MSAACombinedVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MSAACombinedTarget"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAACombinedResolved"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::RESOLVE_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.resolveAttachments = {ResolveAttachment{.source = "MSAACombinedTarget",
                                                 .target = "MSAACombinedResolved",
                                                 .mode = *commonMode,
                                                 .stencilMode = *commonMode}};
    draw.shaderNames = {"msaa.vert", "msaa.depth.frag"};
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.depthStencilState = {.depthTestEnable = true,
                                      .depthWriteEnable = true,
                                      .depthCompare = CompareOp::LESS_EQUAL,
                                      .stencilEnable = false};
    draw.psoDesc.blendState.attachmentCount = 0;
    draw.psoDesc.multisampleState.sampleCount = SampleCountValue(kSamples);
    draw.depthStencilClearValue = VkClearDepthStencilValue{.depth = 1.0F, .stencil = kStencilClear};
    draw.execute = [](RenderGraphNodeContext& context)
    {
        auto* pVertexBuffer = context.GetResource<IGraphBuffer>("MSAACombinedVertices");
        REQUIRE(pVertexBuffer != nullptr);
        VkBuffer vertexBuffer = pVertexBuffer->buffer();
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(context.commandBuffer, 0, 1, &vertexBuffer, &offset);
        vkCmdDraw(context.commandBuffer, kVertexCount, 1, 0, 0);
    };
    builder.AddNode(draw);

    RenderGraphNodeCreateInfo copy;
    copy.nodeName = "MSAACombinedCopy";
    copy.queueType = QueueType::COPY;
    copy.resourceUses = {
        {.handle = ResourceHandle("MSAACombinedResolved"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAACombinedDepthReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MSAACombinedStencilReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    copy.execute = [](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>("MSAACombinedResolved");
        auto* pDepth = context.GetResource<IGraphBuffer>("MSAACombinedDepthReadback");
        auto* pStencil = context.GetResource<IGraphBuffer>("MSAACombinedStencilReadback");
        REQUIRE(pImage != nullptr);
        REQUIRE(pDepth != nullptr);
        REQUIRE(pStencil != nullptr);
        VkBufferImageCopy depthRegion{};
        depthRegion.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        depthRegion.imageSubresource.layerCount = 1;
        depthRegion.imageExtent = {kExtent, kExtent, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pDepth->buffer(), 1, &depthRegion);
        VkBufferImageCopy stencilRegion{};
        stencilRegion.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        stencilRegion.imageSubresource.layerCount = 1;
        stencilRegion.imageExtent = {kExtent, kExtent, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pImage->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pStencil->buffer(), 1, &stencilRegion);
    };
    builder.AddNode(copy);
    builder.AddDependency("MSAACombinedDraw", "MSAACombinedCopy");

    builder.Build();
    {
        auto* pSource = static_cast<IGraphImage*>(builder.ResolveResource("MSAACombinedTarget"));
        auto* pTarget = static_cast<IGraphImage*>(builder.ResolveResource("MSAACombinedResolved"));
        REQUIRE(pSource != nullptr);
        REQUIRE(pTarget != nullptr);
        CHECK(pSource->GetImageSampleCount() == kSamples);
        CHECK(pTarget->GetImageSampleCount() == VK_SAMPLE_COUNT_1_BIT);
    }
    builder.Execute();
    builder.WaitIdle();

    IGraphResource* pDepthResource = builder.ResolveResource("MSAACombinedDepthReadback");
    IGraphResource* pStencilResource = builder.ResolveResource("MSAACombinedStencilReadback");
    REQUIRE(pDepthResource != nullptr);
    REQUIRE(pStencilResource != nullptr);
    auto* pDepthBuffer = static_cast<IGraphBuffer*>(pDepthResource);
    auto* pStencilBuffer = static_cast<IGraphBuffer*>(pStencilResource);
    const auto* pDepthBytes = static_cast<const uint8_t*>(pDepthBuffer->Map());
    const auto* pStencilBytes = static_cast<const uint8_t*>(pStencilBuffer->Map());
    REQUIRE(pDepthBytes != nullptr);
    REQUIRE(pStencilBytes != nullptr);
    for (uint32_t i = 0; i < kPixelCount; ++i)
    {
        float depth = 0.0F;
        std::memcpy(&depth, pDepthBytes + static_cast<size_t>(i) * sizeof(float), sizeof(depth));
        CHECK(std::abs(depth - 0.5F) < 0.002F);
        CHECK(pStencilBytes[i] == kStencilClear);
    }
    pDepthBuffer->Unmap();
    pStencilBuffer->Unmap();
}

TEST_CASE("RenderGraph MSAA: a combined depth/stencil resolve uses the queried stencil mode mask",
          "[RenderGraphBuilder][MSAA][Resolve][Device]")
{
    ValidatedGraphDevice fixture;
    REQUIRE(fixture.bAllocatorReady);
    const VkPhysicalDeviceDepthStencilResolveProperties& properties = fixture.device.GetDepthStencilResolveProperties();
    if ((properties.supportedDepthResolveModes & VK_RESOLVE_MODE_AVERAGE_BIT) == 0 ||
        (properties.supportedStencilResolveModes & VK_RESOLVE_MODE_AVERAGE_BIT) != 0)
    {
        SkipMSAACase(
            "the device supports (or does not distinguish) AVERAGE for both depth and stencil resolve; the "
            "queried-mask rejection case did not run");
    }
    const VkSampleCountFlags sourceCounts = QueryOptimalTilingImageSampleCounts(
        fixture.device.GetPhysicalDevice(), VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    if ((sourceCounts & VK_SAMPLE_COUNT_4_BIT) == 0)
    {
        VkPhysicalDeviceProperties deviceProperties{};
        vkGetPhysicalDeviceProperties(fixture.device.GetPhysicalDevice(), &deviceProperties);
        SkipMSAACase(std::string(deviceProperties.deviceName) +
                     " does not support D32_SFLOAT_S8_UINT at 4x; the queried stencil-mode rejection case did not "
                     "run");
    }
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});
    builder.AddResource("MSAAStencilMaskSource", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT_S8_UINT,
                                                                   .extent = {kExtent, kExtent},
                                                                   .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                                   .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                                   .lifetime = ResourceLifetime::Transient});
    builder.AddResource("MSAAStencilMaskTarget", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT_S8_UINT,
                                                                   .extent = {kExtent, kExtent},
                                                                   .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                                   .lifetime = ResourceLifetime::Transient});
    RenderGraphNodeCreateInfo resolve;
    resolve.nodeName = "MSAAStencilMaskNode";
    resolve.queueType = QueueType::GRAPHICS;
    resolve.resourceUses = {
        {.handle = ResourceHandle("MSAAStencilMaskSource"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAAStencilMaskTarget"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::RESOLVE_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    resolve.resolveAttachments = {ResolveAttachment{.source = "MSAAStencilMaskSource",
                                                    .target = "MSAAStencilMaskTarget",
                                                    .mode = ResolveMode::AVERAGE,
                                                    .stencilMode = ResolveMode::AVERAGE}};
    resolve.execute = [](RenderGraphNodeContext&) {};
    REQUIRE_NOTHROW(builder.AddNode(resolve));
    CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("MSAAStencilMaskNode") &&
                                           ContainsSubstring("stencil resolve mode AVERAGE") &&
                                           ContainsSubstring("supportedStencilResolveModes") &&
                                           ContainsSubstring("VUID-VkRenderingInfo-pStencilAttachment-06103"));
}

TEST_CASE("RenderGraph MSAA: a mismatched pipeline sample count fails at Build naming node, image and pipeline",
          "[RenderGraphBuilder][MSAA][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pVertices = CreateFullscreenVertices(graphAllocator);
    const MSAAShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("MSAABadVertices", pVertices.get());
    builder.AddResource("MSAABadColour", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                           .extent = {kExtent, kExtent},
                                                           .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                           .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                           .lifetime = ResourceLifetime::Transient});
    builder.AddResource("MSAABadResolved", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                             .extent = {kExtent, kExtent},
                                                             .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                             .lifetime = ResourceLifetime::Transient});
    RenderGraphNodeCreateInfo draw;
    draw.nodeName = "MSAABadPipeline";
    draw.queueType = QueueType::GRAPHICS;
    draw.resourceUses = {
        {.handle = ResourceHandle("MSAABadVertices"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::VERTEX_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MSAABadColour"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAABadResolved"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::RESOLVE_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    draw.resolveAttachments = {
        ResolveAttachment{.source = "MSAABadColour", .target = "MSAABadResolved", .mode = ResolveMode::AVERAGE}};
    draw.shaderNames = {"msaa.vert", "msaa.red.frag"};
    draw.psoDesc.rasterState.cullMode = CullMode::NONE;
    draw.psoDesc.depthStencilState = {
        .depthTestEnable = false, .depthWriteEnable = false, .depthCompare = CompareOp::ALWAYS, .stencilEnable = false};
    draw.psoDesc.blendState.attachmentCount = 1;
    draw.psoDesc.multisampleState.sampleCount = 1;  // Mismatch: attachments are 4x.
    draw.execute = [](RenderGraphNodeContext&) {};
    REQUIRE_NOTHROW(builder.AddNode(draw));

    CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("MSAABadPipeline") && ContainsSubstring("MSAABadColour") &&
                                           ContainsSubstring("PSODesc::multisampleState.sampleCount = 1") &&
                                           ContainsSubstring("sampleCount 4") && ContainsSubstring("07285"));
}

TEST_CASE("RenderGraph MSAA: mismatched attachment sample counts fail at Build", "[RenderGraphBuilder][MSAA][Device]")
{
    ValidatedGraphDevice fixture;
    REQUIRE(fixture.bAllocatorReady);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});
    builder.AddResource("MSAAColour4x", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                          .extent = {kExtent, kExtent},
                                                          .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                          .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                          .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("MSAADepth1x", ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT,
                                                         .extent = {kExtent, kExtent},
                                                         .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                                         .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                         .lifetime = ResourceLifetime::Persistent});
    RenderGraphNodeCreateInfo clear;
    clear.nodeName = "MSAAMixedSamples";
    clear.queueType = QueueType::GRAPHICS;
    clear.resourceUses = {
        {.handle = ResourceHandle("MSAAColour4x"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAADepth1x"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    clear.execute = [](RenderGraphNodeContext&) {};
    REQUIRE_NOTHROW(builder.AddNode(clear));
    CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("MSAAMixedSamples") && ContainsSubstring("MSAAColour4x") &&
                                           ContainsSubstring("MSAADepth1x") && ContainsSubstring("sampleCount 4") &&
                                           ContainsSubstring("sampleCount 1") && ContainsSubstring("06857"));
}

TEST_CASE("RenderGraph MSAA: resolve compatibility rejections name the pair",
          "[RenderGraphBuilder][MSAA][Resolve][Device]")
{
    ValidatedGraphDevice fixture;
    REQUIRE(fixture.bAllocatorReady);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const RenderGraphServices services{.device = &fixture.device, .resourceAllocator = &graphAllocator};

    SECTION("A single-sampled source is rejected at Build")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MSAASingle", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                            .extent = {kExtent, kExtent},
                                                            .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        builder.AddResource("MSAAResolvedFromSingle", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                        .extent = {kExtent, kExtent},
                                                                        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        REQUIRE_NOTHROW(builder.AddNode(
            ShaderlessResolveNode("BadSource", "MSAASingle", "MSAAResolvedFromSingle", ResolveMode::AVERAGE)));
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("BadSource") && ContainsSubstring("'MSAASingle'") &&
                                               ContainsSubstring("'MSAAResolvedFromSingle'") &&
                                               ContainsSubstring("sampleCount 1") &&
                                               ContainsSubstring("must be multisampled"));
    }

    SECTION("A multisampled target is rejected at Build naming both counts")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MSAAFour", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                          .extent = {kExtent, kExtent},
                                                          .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                          .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        builder.AddResource("MSAATargetFour", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                .extent = {kExtent, kExtent},
                                                                .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        REQUIRE_NOTHROW(builder.AddNode(
            ShaderlessResolveNode("BadTargetCount", "MSAAFour", "MSAATargetFour", ResolveMode::AVERAGE)));
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("BadTargetCount") &&
                                               ContainsSubstring("source 'MSAAFour' has sampleCount 4") &&
                                               ContainsSubstring("target 'MSAATargetFour' has sampleCount 4") &&
                                               ContainsSubstring("must be single-sampled") &&
                                               ContainsSubstring("06864"));
    }

    SECTION("A format mismatch is rejected at Build")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MSAAFormatA", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                             .extent = {kExtent, kExtent},
                                                             .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        builder.AddResource("MSAAFormatB", ImageResourceDesc{.format = VK_FORMAT_B8G8R8A8_UNORM,
                                                             .extent = {kExtent, kExtent},
                                                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        REQUIRE_NOTHROW(builder.AddNode(
            ShaderlessResolveNode("BadResolveFormat", "MSAAFormatA", "MSAAFormatB", ResolveMode::AVERAGE)));
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("BadResolveFormat") && ContainsSubstring("same format") &&
                                               ContainsSubstring("06865"));
    }

    SECTION("A target declared without colour-attachment usage is rejected at Build")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MSAAUsageSource", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                 .extent = {kExtent, kExtent},
                                                                 .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        builder.AddResource("MSAAUsageTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                 .extent = {kExtent, kExtent},
                                                                 .usage = VK_IMAGE_USAGE_SAMPLED_BIT});
        REQUIRE_NOTHROW(builder.AddNode(
            ShaderlessResolveNode("BadTargetUsage", "MSAAUsageSource", "MSAAUsageTarget", ResolveMode::AVERAGE)));
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("BadTargetUsage") &&
                                               ContainsSubstring("without VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT") &&
                                               ContainsSubstring("09476"));
    }

    SECTION("An integer colour format with AVERAGE is rejected at Build")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MSAAUintSource", ImageResourceDesc{.format = VK_FORMAT_R32_UINT,
                                                                .extent = {kExtent, kExtent},
                                                                .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        builder.AddResource("MSAAUintTarget", ImageResourceDesc{.format = VK_FORMAT_R32_UINT,
                                                                .extent = {kExtent, kExtent},
                                                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        REQUIRE_NOTHROW(builder.AddNode(
            ShaderlessResolveNode("IntegerAverage", "MSAAUintSource", "MSAAUintTarget", ResolveMode::AVERAGE)));
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("IntegerAverage") &&
                                               ContainsSubstring("integer colour format") &&
                                               ContainsSubstring("only colour resolve mode is SAMPLE_ZERO") &&
                                               ContainsSubstring("06130"));
    }

    SECTION("A stencil mode on a depth-only format is rejected at Build")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MSAADepthOnlySource",
                            ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT,
                                              .extent = {kExtent, kExtent},
                                              .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                              .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT});
        builder.AddResource("MSAADepthOnlyTarget",
                            ImageResourceDesc{.format = VK_FORMAT_D32_SFLOAT,
                                              .extent = {kExtent, kExtent},
                                              .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT});
        RenderGraphNodeCreateInfo resolve;
        resolve.nodeName = "DepthOnlyStencil";
        resolve.queueType = QueueType::GRAPHICS;
        resolve.resourceUses = {
            {.handle = ResourceHandle("MSAADepthOnlySource"),
             .io = ResourceIOType::WRITE,
             .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
             .kind = ResourceKind::IMAGE},
            {.handle = ResourceHandle("MSAADepthOnlyTarget"),
             .io = ResourceIOType::WRITE,
             .usage = ResourceUsage::RESOLVE_ATTACHMENT,
             .kind = ResourceKind::IMAGE},
        };
        resolve.resolveAttachments = {ResolveAttachment{.source = "MSAADepthOnlySource",
                                                        .target = "MSAADepthOnlyTarget",
                                                        .mode = ResolveMode::AVERAGE,
                                                        .stencilMode = ResolveMode::SAMPLE_ZERO}};
        resolve.execute = [](RenderGraphNodeContext&) {};
        REQUIRE_NOTHROW(builder.AddNode(resolve));
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("DepthOnlyStencil") &&
                                               ContainsSubstring("depth-only format") &&
                                               ContainsSubstring("no stencil aspect"));
    }
}

TEST_CASE("RenderGraph MSAA: invalid sample declarations and unsupported format/sample pairs are rejected by name",
          "[RenderGraphBuilder][MSAA][Device]")
{
    ValidatedGraphDevice fixture;
    REQUIRE(fixture.bAllocatorReady);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const RenderGraphServices services{.device = &fixture.device, .resourceAllocator = &graphAllocator};

    {
        RenderGraphBuilder builder(services);
        CHECK_THROWS_WITH(builder.AddResource("BadSampleValue",
                                              ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                .extent = {kExtent, kExtent},
                                                                .sampleCount = OutOfRangeEnum<VkSampleCountFlagBits>(0),
                                                                .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT}),
                          ContainsSubstring("BadSampleValue") && ContainsSubstring("invalid sampleCount value 0"));
    }
    {
        RenderGraphBuilder builder(services);
        CHECK_THROWS_WITH(
            builder.AddResource(
                "MultiSampleBad",
                ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                  .extent = {kExtent, kExtent},
                                  .sampleCount = OutOfRangeEnum<VkSampleCountFlagBits>(
                                      static_cast<uint32_t>(VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT)),
                                  .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT}),
            ContainsSubstring("MultiSampleBad") && ContainsSubstring("invalid sampleCount value 6"));
    }
    {
        RenderGraphBuilder builder(services);
        CHECK_THROWS_WITH(
            builder.AddResource("MultisampledMips", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                      .extent = {kExtent, kExtent},
                                                                      .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                                      .mips = 2,
                                                                      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT}),
            ContainsSubstring("MultisampledMips") && ContainsSubstring("mips == 1") && ContainsSubstring("02257"));
    }

    // Derive an unsupported format/sample pair from the device rather than assuming one vendor's gap.
    constexpr std::array<VkFormat, 5> kCandidateFormats{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT,
                                                        VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32_UINT,
                                                        VK_FORMAT_R32G32_UINT};
    constexpr std::array<VkSampleCountFlagBits, 4> kCandidateCounts{VK_SAMPLE_COUNT_64_BIT, VK_SAMPLE_COUNT_32_BIT,
                                                                    VK_SAMPLE_COUNT_16_BIT, VK_SAMPLE_COUNT_8_BIT};
    std::optional<VkFormat> unsupportedFormat;
    std::optional<VkSampleCountFlagBits> unsupportedCount;
    for (const VkFormat format : kCandidateFormats)
    {
        const VkSampleCountFlags supported = QueryOptimalTilingImageSampleCounts(
            fixture.device.GetPhysicalDevice(), format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
        if ((supported & VK_SAMPLE_COUNT_1_BIT) == 0) continue;
        for (const VkSampleCountFlagBits count : kCandidateCounts)
        {
            if ((supported & count) == 0)
            {
                unsupportedFormat = format;
                unsupportedCount = count;
                break;
            }
        }
        if (unsupportedFormat.has_value()) break;
    }
    if (!unsupportedFormat.has_value())
    {
        VkPhysicalDeviceProperties deviceProperties{};
        vkGetPhysicalDeviceProperties(fixture.device.GetPhysicalDevice(), &deviceProperties);
        SkipMSAACase(std::string(deviceProperties.deviceName) +
                     " supports every candidate colour format at 1x, 8x, 16x, 32x and 64x; no unsupported "
                     "format/sample pair was available to test");
    }
    RenderGraphBuilder builder(services);
    builder.AddResource("MSAAUnsupportedPair", ImageResourceDesc{.format = *unsupportedFormat,
                                                                 .extent = {kExtent, kExtent},
                                                                 .sampleCount = *unsupportedCount,
                                                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                                 .lifetime = ResourceLifetime::Transient});
    REQUIRE_NOTHROW(builder.AddNode(ShaderlessColourNode("UnsupportedPairNode", "MSAAUnsupportedPair")));
    CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("MSAAUnsupportedPair") &&
                                           ContainsSubstring(std::to_string(static_cast<int>(*unsupportedFormat))) &&
                                           ContainsSubstring("does not support sampleCount") &&
                                           ContainsSubstring(std::to_string(SampleCountValue(*unsupportedCount))));
}

TEST_CASE("RenderGraph: a transient buffer with an Auto* memory usage is rejected by name",
          "[RenderGraphBuilder][Device]")
{
    ValidatedGraphDevice fixture;
    REQUIRE(fixture.bAllocatorReady);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const RenderGraphServices services{.device = &fixture.device, .resourceAllocator = &graphAllocator};

    for (GraphMemoryUsage memoryUsage :
         {GraphMemoryUsage::Auto, GraphMemoryUsage::AutoPreferDevice, GraphMemoryUsage::AutoPreferHost})
    {
        RenderGraphBuilder builder(services);
        CHECK_THROWS_WITH(
            builder.AddResource("TransientAuto", BufferResourceDesc{.count = 1,
                                                                    .stride = sizeof(uint32_t),
                                                                    .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                    .memoryProperties = memoryUsage,
                                                                    .lifetime = ResourceLifetime::Transient}),
            ContainsSubstring("TransientAuto") && ContainsSubstring("transient buffer") && ContainsSubstring("Auto*"));
    }
    {
        RenderGraphBuilder builder(services);
        CHECK_NOTHROW(
            builder.AddResource("PersistentAuto", BufferResourceDesc{.count = 1,
                                                                     .stride = sizeof(uint32_t),
                                                                     .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                     .memoryProperties = GraphMemoryUsage::Auto,
                                                                     .lifetime = ResourceLifetime::Persistent}));
    }
}

TEST_CASE("RenderGraph MSAA: a multi-mip or multi-layer resolve target needs a single-cell range",
          "[RenderGraphBuilder][MSAA][Resolve][Device]")
{
    ValidatedGraphDevice fixture;
    REQUIRE(fixture.bAllocatorReady);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const RenderGraphServices services{.device = &fixture.device, .resourceAllocator = &graphAllocator};

    const auto makeResolveNode =
        [](const char* name, const ResourceHandle& target, std::optional<ImageSubresourceRange> range)
    {
        RenderGraphNodeCreateInfo info;
        info.nodeName = name;
        info.queueType = QueueType::GRAPHICS;
        info.resourceUses = {
            {.handle = ResourceHandle("MSAARangeSource"),
             .io = ResourceIOType::WRITE,
             .usage = ResourceUsage::COLOR_ATTACHMENT,
             .kind = ResourceKind::IMAGE},
            {.handle = target,
             .io = ResourceIOType::WRITE,
             .usage = ResourceUsage::RESOLVE_ATTACHMENT,
             .kind = ResourceKind::IMAGE,
             .imageRange = range},
        };
        info.resolveAttachments = {
            ResolveAttachment{.source = "MSAARangeSource", .target = target, .mode = ResolveMode::AVERAGE}};
        info.execute = [](RenderGraphNodeContext&) {};
        return info;
    };

    SECTION("A multi-mip resolve target without an imageRange is rejected at AddNode")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MSAARangeSource", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                 .extent = {kExtent, kExtent},
                                                                 .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        builder.AddResource("MSAARangeTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                 .extent = {kExtent, kExtent},
                                                                 .mips = 2,
                                                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        CHECK_THROWS_WITH(builder.AddNode(makeResolveNode("MultiMipResolveTarget", "MSAARangeTarget", std::nullopt)),
                          ContainsSubstring("MultiMipResolveTarget") &&
                              ContainsSubstring("as RESOLVE_ATTACHMENT, but the image has 2 mip levels") &&
                              ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-12486") &&
                              ContainsSubstring("#404"));
    }

    SECTION("A multi-layer resolve target without an imageRange is rejected at AddNode")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MSAARangeSource", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                 .extent = {kExtent, kExtent},
                                                                 .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        builder.AddResource("MSAARangeTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                 .extent = {kExtent, kExtent},
                                                                 .layers = 2,
                                                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        CHECK_THROWS_WITH(builder.AddNode(makeResolveNode("MultiLayerResolveTarget", "MSAARangeTarget", std::nullopt)),
                          ContainsSubstring("MultiLayerResolveTarget") &&
                              ContainsSubstring("as RESOLVE_ATTACHMENT, but the image has 2 array layers") &&
                              ContainsSubstring("#404"));
    }

    SECTION("A single-mip, single-layer range on a multi-mip target builds and resolves")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MSAARangeSource", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                 .extent = {kExtent, kExtent},
                                                                 .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                                 .lifetime = ResourceLifetime::Transient});
        builder.AddResource("MSAARangeTarget", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                 .extent = {kExtent, kExtent},
                                                                 .mips = 2,
                                                                 .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                                 .lifetime = ResourceLifetime::Transient});
        REQUIRE_NOTHROW(builder.AddNode(
            makeResolveNode("RangedResolveTarget", "MSAARangeTarget",
                            ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1})));
        REQUIRE_NOTHROW(builder.Build());
        auto* pTarget = static_cast<IGraphImage*>(builder.ResolveResource("MSAARangeTarget"));
        REQUIRE(pTarget != nullptr);
        CHECK(pTarget->GetImageMipCount() == 2);
        CHECK(pTarget->GetImageSampleCount() == VK_SAMPLE_COUNT_1_BIT);
        REQUIRE_NOTHROW(builder.Execute());
        builder.WaitIdle();
    }
}

TEST_CASE("RenderGraph MSAA: re-pointing an imported attachment's sample count is rejected at Execute",
          "[RenderGraphBuilder][MSAA][Device]")
{
    ValidatedGraphDevice fixture;
    REQUIRE(fixture.bAllocatorReady);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const auto createImage = [&graphAllocator](VkSampleCountFlagBits samples)
    {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.extent = {kExtent, kExtent, 1};
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = samples;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        return graphAllocator.CreateImage(info, GraphMemoryUsage::GpuOnly, "ImportedMSAA");
    };
    std::unique_ptr<IGraphImage> pSource4x = createImage(VK_SAMPLE_COUNT_4_BIT);
    std::unique_ptr<IGraphImage> pSource1x = createImage(VK_SAMPLE_COUNT_1_BIT);
    std::unique_ptr<IGraphImage> pTarget1x = createImage(VK_SAMPLE_COUNT_1_BIT);
    REQUIRE(pSource4x != nullptr);
    REQUIRE(pSource1x != nullptr);
    REQUIRE(pTarget1x != nullptr);

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});
    builder.ImportResource("MSAAImportedAttachment", pSource4x.get());
    builder.ImportResource("MSAAImportedAttachmentTarget", pTarget1x.get());
    RenderGraphNodeCreateInfo resolve;
    resolve.nodeName = "MSAAImportedAttachmentResolve";
    resolve.queueType = QueueType::GRAPHICS;
    resolve.resourceUses = {
        {.handle = ResourceHandle("MSAAImportedAttachment"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MSAAImportedAttachmentTarget"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::RESOLVE_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
    resolve.resolveAttachments = {ResolveAttachment{
        .source = "MSAAImportedAttachment", .target = "MSAAImportedAttachmentTarget", .mode = ResolveMode::AVERAGE}};
    resolve.execute = [](RenderGraphNodeContext&) {};
    REQUIRE_NOTHROW(builder.AddNode(resolve));
    REQUIRE_NOTHROW(builder.Build());

    builder.ImportResource("MSAAImportedAttachment", pSource1x.get());
    CHECK_THROWS_WITH(builder.Execute(), ContainsSubstring("MSAAImportedAttachmentResolve") &&
                                             ContainsSubstring("compiled for 4x") &&
                                             ContainsSubstring("now report sampleCount 1"));
}

TEST_CASE("RenderGraph MSAA: transients with different sample counts get separate aliasing blocks",
          "[RenderGraphBuilder][MSAA][Device]")
{
    ValidatedGraphDevice fixture;
    REQUIRE(fixture.bAllocatorReady);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});
    builder.AddResource("MSAATransient1x", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                             .extent = {kExtent, kExtent},
                                                             .sampleCount = VK_SAMPLE_COUNT_1_BIT,
                                                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                             .lifetime = ResourceLifetime::Transient});
    builder.AddResource("MSAATransient4x", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                             .extent = {kExtent, kExtent},
                                                             .sampleCount = VK_SAMPLE_COUNT_4_BIT,
                                                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                             .lifetime = ResourceLifetime::Transient});
    builder.AddNode(ShaderlessColourNode("Clear1x", "MSAATransient1x"));
    builder.AddNode(ShaderlessColourNode("Clear4x", "MSAATransient4x"));
    builder.AddDependency("Clear1x", "Clear4x");

    builder.Build();
    const TransientMemoryPlan& plan = builder.GetTransientMemoryPlan();
    CHECK(plan.blocks.size() == 2);
    CHECK(plan.SlotCount() == 2);
    CHECK_FALSE(plan.SharesMemory());
    auto* pSingle = static_cast<IGraphImage*>(builder.ResolveResource("MSAATransient1x"));
    auto* pQuad = static_cast<IGraphImage*>(builder.ResolveResource("MSAATransient4x"));
    REQUIRE(pSingle != nullptr);
    REQUIRE(pQuad != nullptr);
    CHECK(pSingle->GetImageSampleCount() == VK_SAMPLE_COUNT_1_BIT);
    CHECK(pQuad->GetImageSampleCount() == VK_SAMPLE_COUNT_4_BIT);
}
