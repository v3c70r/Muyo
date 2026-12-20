// Image subresource correctness for the graph (#404, M12a): whole-image barrier ranges, valid views for
// multi-layer images, and rejection of multi-mip or multi-layer attachment declarations.
//
// The device-free barrier ranges are asserted in RenderGraphBarrierTest; these cases prove the same
// properties through the builder and the validation layer. A multi-mip, multi-layer image is cleared or
// copied in a non-zero mip/layer: before the fix every barrier covered mip 0/layer 0 only, so the driver
// read that subresource in a layout the barrier never established and validation aborted. A multi-layer
// image also used to be given a 2D view with layerCount > 1, violating
// VUID-VkImageViewCreateInfo-imageViewType-04973.

#include <vulkan/vulkan.h>

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "DescriptorHeapService.h"
#include "ImageSubresourceTestShaders.h"
#include "LibraryTestDevice.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/RenderGraphResources.h"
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
constexpr uint32_t kReadbackBytes = 4 * 4 * 4;  // The 4x4 read-back covers mip 1 at 8x8, one layer.
constexpr std::array<uint8_t, 4> kRed{255, 0, 0, 255};

/// A validated graph device plus the VMA allocator the graph allocator needs. #287: the allocator
/// initializes on every device, including a non-RT one in an RT build, so this only states the fixture's
/// preconditions for the image-subresource device cases.
void RequireAllocator(const ValidatedGraphDevice& fixture)
{
    REQUIRE(fixture.bAllocatorReady);
    REQUIRE(fixture.device.IsValidationLayerEnabled());
    REQUIRE(fixture.device.HasDebugMessenger());
}

/// Clear one mip level and one array layer of a colour image in TRANSFER_DST_OPTIMAL.
void ClearMipLayer(VkCommandBuffer cmdBuf, VkImage image, uint32_t mipLevel, uint32_t arrayLayer)
{
    VkImageSubresourceRange range{};
    range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    range.baseMipLevel = mipLevel;
    range.levelCount = 1;
    range.baseArrayLayer = arrayLayer;
    range.layerCount = 1;
    VkClearColorValue color{};
    color.float32[0] = 1.0F;
    color.float32[1] = 0.0F;
    color.float32[2] = 0.0F;
    color.float32[3] = 1.0F;
    vkCmdClearColorImage(cmdBuf, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
}

/// A node callback that clears one mip/layer rectangle of an image to `color` through a TRANSFER_DEST use.
RenderGraphNodeCallback MakeClearExecute(const ResourceHandle& handle, uint32_t baseMip, uint32_t mipCount,
                                         uint32_t baseLayer, uint32_t layerCount, std::array<float, 4> color)
{
    return [handle, baseMip, mipCount, baseLayer, layerCount, color](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>(handle);
        REQUIRE(pImage != nullptr);
        VkImageSubresourceRange range{};
        range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        range.baseMipLevel = baseMip;
        range.levelCount = mipCount;
        range.baseArrayLayer = baseLayer;
        range.layerCount = layerCount;
        VkClearColorValue clear{};
        clear.float32[0] = color[0];
        clear.float32[1] = color[1];
        clear.float32[2] = color[2];
        clear.float32[3] = color[3];
        vkCmdClearColorImage(context.commandBuffer, pImage->getImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1,
                             &range);
    };
}

/// Copy one mip level and one array layer of a colour image in TRANSFER_SRC_OPTIMAL into a buffer.
void CopyMipLayerToBuffer(VkCommandBuffer cmdBuf, VkImage image, VkBuffer buffer, uint32_t mipLevel,
                          uint32_t arrayLayer, uint32_t extent)
{
    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = mipLevel;
    region.imageSubresource.baseArrayLayer = arrayLayer;
    region.imageSubresource.layerCount = 1;
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {extent, extent, 1};
    vkCmdCopyImageToBuffer(cmdBuf, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
}

/// A copy node callback that copies one mip/layer rectangle in TRANSFER_SRC_OPTIMAL into a buffer.
RenderGraphNodeCallback MakeCopyExecute(const ResourceHandle& imageHandle, const ResourceHandle& bufferHandle,
                                        uint32_t baseMip, uint32_t baseLayer, uint32_t extent)
{
    return [imageHandle, bufferHandle, baseMip, baseLayer, extent](RenderGraphNodeContext& context)
    {
        auto* pImage = context.GetResource<IGraphImage>(imageHandle);
        auto* pBuffer = context.GetResource<IGraphBuffer>(bufferHandle);
        REQUIRE(pImage != nullptr);
        REQUIRE(pBuffer != nullptr);
        CopyMipLayerToBuffer(context.commandBuffer, pImage->getImage(), pBuffer->buffer(), baseMip, baseLayer, extent);
    };
}

/// Map a read-back buffer and copy its first pixel out, unmapping before returning.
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

/// Assert the graph-owned view covers the image's whole extent and uses the view type its layer count needs.
void CheckWholeImageView(IGraphImage& image, VkImageViewType viewType, uint32_t mipLevels, uint32_t arrayLayers)
{
    const VkImageViewCreateInfo& viewInfo = image.GetImageViewCreateInfo();
    CHECK(viewInfo.viewType == viewType);
    CHECK(viewInfo.image == image.getImage());
    CHECK(viewInfo.subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT);
    CHECK(viewInfo.subresourceRange.baseMipLevel == 0);
    CHECK(viewInfo.subresourceRange.levelCount == mipLevels);
    CHECK(viewInfo.subresourceRange.baseArrayLayer == 0);
    CHECK(viewInfo.subresourceRange.layerCount == arrayLayers);
    CHECK(image.GetImageMipCount() == mipLevels);
    CHECK(image.GetImageLayerCount() == arrayLayers);
}

/// A graphics node attaching one image with the given role and a no-op callback.
RenderGraphNodeCreateInfo AttachmentNode(const std::string& nodeName, const std::string& handle, ResourceUsage usage)
{
    RenderGraphNodeCreateInfo info;
    info.nodeName = nodeName;
    info.queueType = QueueType::GRAPHICS;
    info.resourceUses = {
        {.handle = ResourceHandle(handle), .io = ResourceIOType::WRITE, .usage = usage, .kind = ResourceKind::IMAGE}};
    info.execute = [](RenderGraphNodeContext&) {};
    return info;
}

/// A graph-owned image description with the transfer roles both persistence cases use.
ImageResourceDesc TransferImageDesc(uint32_t mips, uint32_t layers, ResourceLifetime lifetime)
{
    return ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                             .extent = {kExtent, kExtent},
                             .mips = mips,
                             .layers = layers,
                             .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             .lifetime = lifetime};
}

BufferResourceDesc ReadbackBufferDesc(uint64_t nBytes = kReadbackBytes)
{
    return BufferResourceDesc{.count = nBytes,
                              .stride = 1,
                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              .memoryProperties = GraphMemoryUsage::CpuToGpu,
                              .lifetime = ResourceLifetime::Persistent};
}

/// A persistent, host-readable storage buffer the image-sampling shader writes two words into.
BufferResourceDesc SampleOutputBufferDesc()
{
    return BufferResourceDesc{.count = 2,
                              .stride = sizeof(uint32_t),
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              .memoryProperties = GraphMemoryUsage::CpuToGpu,
                              .lifetime = ResourceLifetime::Persistent};
}

/// The shader's push block for `ImageSampleMipsWords`: two image heap indices and the output buffer index.
struct ImageSamplePush
{
    uint32_t firstIndex;
    uint32_t secondIndex;
    uint32_t outputIndex;
    uint32_t padding;
};

/// A compute callback that samples two subresource ranges of one image and writes their red channels.
RenderGraphNodeCallback MakeImageSampleExecute(const ResourceHandle& imageHandle, const ResourceHandle& outputHandle,
                                               ImageSubresourceRange firstRange, ImageSubresourceRange secondRange)
{
    return [imageHandle, outputHandle, firstRange, secondRange](RenderGraphNodeContext& context)
    {
        const std::optional<uint32_t> firstIndex =
            context.GetHeapIndex(imageHandle, ResourceUsage::STORAGE_IMAGE, firstRange);
        const std::optional<uint32_t> secondIndex =
            context.GetHeapIndex(imageHandle, ResourceUsage::STORAGE_IMAGE, secondRange);
        const std::optional<uint32_t> outputIndex = context.GetHeapIndex(outputHandle, ResourceUsage::STORAGE_BUFFER);
        REQUIRE(firstIndex.has_value());
        REQUIRE(secondIndex.has_value());
        REQUIRE(outputIndex.has_value());
        // Two ranges of one image and role must resolve to two distinct per-subresource descriptors.
        CHECK(*firstIndex != *secondIndex);
        const ImageSamplePush push{*firstIndex, *secondIndex, *outputIndex, 0};
        context.PushData(0, std::as_bytes(std::span{&push, 1}));
        vkCmdDispatch(context.commandBuffer, 1, 1, 1);
    };
}

/// Read the two 32-bit words the sampling shader wrote.
std::array<uint32_t, 2> ReadTwoWords(RenderGraphBuilder& builder, const ResourceHandle& handle)
{
    IGraphResource* pResource = builder.ResolveResource(handle);
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
    auto* pBuffer = static_cast<IGraphBuffer*>(pResource);
    const auto* pWords = static_cast<const uint32_t*>(pBuffer->Map());
    REQUIRE(pWords != nullptr);
    std::array<uint32_t, 2> words{};
    std::memcpy(words.data(), pWords, sizeof(words));
    pBuffer->Unmap();
    return words;
}

/// One subresource rectangle of a graph-owned image, for readable test declarations.
ResourceUse ImageRangeUse(const ResourceHandle& handle, ResourceIOType io, ResourceUsage usage,
                          ImageSubresourceRange imageRange)
{
    return ResourceUse{
        .handle = handle, .io = io, .usage = usage, .kind = ResourceKind::IMAGE, .imageRange = imageRange};
}
}  // namespace

TEST_CASE(
    "RenderGraph image subresources: a persistent multi-mip, multi-layer image has a 2D-array view and "
    "full-extent barriers",
    "[RenderGraph][ImageSubresource]")
{
    ValidatedGraphDevice fixture;
    RequireAllocator(fixture);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});

    constexpr uint32_t kMips = 3;
    constexpr uint32_t kLayers = 2;
    builder.AddResource("Atlas", TransferImageDesc(kMips, kLayers, ResourceLifetime::Persistent));
    builder.AddResource("AtlasReadback", ReadbackBufferDesc());

    // Clear mip 1/layer 1 only. The graph's first-use barrier must transition every mip and layer out of
    // UNDEFINED, or the later copy reads that subresource in a layout the barrier never established.
    builder.AddNode({.nodeName = "ClearAtlas",
                     .queueType = QueueType::COPY,
                     .resourceUses = {{.handle = ResourceHandle("Atlas"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::IMAGE}},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pAtlas = context.GetResource<IGraphImage>("Atlas");
                         REQUIRE(pAtlas != nullptr);
                         ClearMipLayer(context.commandBuffer, pAtlas->getImage(), 1, 1);
                     }});
    builder.AddNode({.nodeName = "ReadAtlas",
                     .queueType = QueueType::COPY,
                     .resourceUses = {{.handle = ResourceHandle("Atlas"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::TRANSFER_SOURCE,
                                       .kind = ResourceKind::IMAGE},
                                      {.handle = ResourceHandle("AtlasReadback"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pAtlas = context.GetResource<IGraphImage>("Atlas");
                         auto* pReadback = context.GetResource<IGraphBuffer>("AtlasReadback");
                         REQUIRE(pAtlas != nullptr);
                         REQUIRE(pReadback != nullptr);
                         CopyMipLayerToBuffer(context.commandBuffer, pAtlas->getImage(), pReadback->buffer(), 1, 1, 4);
                     }});

    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    IGraphResource* pResource = builder.ResolveResource("Atlas");
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::IMAGE);
    auto* pAtlas = static_cast<IGraphImage*>(pResource);
    REQUIRE(pAtlas->getView() != VK_NULL_HANDLE);
    CheckWholeImageView(*pAtlas, VK_IMAGE_VIEW_TYPE_2D_ARRAY, kMips, kLayers);
    CHECK(ReadFirstPixel(builder, "AtlasReadback") == kRed);
}

TEST_CASE(
    "RenderGraph image subresources: a transient multi-mip, multi-layer image has a 2D-array view and "
    "full-extent barriers",
    "[RenderGraph][ImageSubresource]")
{
    ValidatedGraphDevice fixture;
    RequireAllocator(fixture);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});

    constexpr uint32_t kMips = 2;
    constexpr uint32_t kLayers = 3;
    // Transient, so Build() creates the unbound image, binds it into an aliasing block and only then creates
    // its view - the `TransientImageResource` path, whose view-type rule is the same as VkGraphImage's.
    builder.AddResource("TransientAtlas", TransferImageDesc(kMips, kLayers, ResourceLifetime::Transient));
    builder.AddResource("TransientReadback", ReadbackBufferDesc());

    builder.AddNode({.nodeName = "ClearTransientAtlas",
                     .queueType = QueueType::COPY,
                     .resourceUses = {{.handle = ResourceHandle("TransientAtlas"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::IMAGE}},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pAtlas = context.GetResource<IGraphImage>("TransientAtlas");
                         REQUIRE(pAtlas != nullptr);
                         ClearMipLayer(context.commandBuffer, pAtlas->getImage(), 1, 2);
                     }});
    builder.AddNode({.nodeName = "ReadTransientAtlas",
                     .queueType = QueueType::COPY,
                     .resourceUses = {{.handle = ResourceHandle("TransientAtlas"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::TRANSFER_SOURCE,
                                       .kind = ResourceKind::IMAGE},
                                      {.handle = ResourceHandle("TransientReadback"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pAtlas = context.GetResource<IGraphImage>("TransientAtlas");
                         auto* pReadback = context.GetResource<IGraphBuffer>("TransientReadback");
                         REQUIRE(pAtlas != nullptr);
                         REQUIRE(pReadback != nullptr);
                         CopyMipLayerToBuffer(context.commandBuffer, pAtlas->getImage(), pReadback->buffer(), 1, 2, 4);
                     }});

    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    IGraphResource* pResource = builder.ResolveResource("TransientAtlas");
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::IMAGE);
    auto* pAtlas = static_cast<IGraphImage*>(pResource);
    REQUIRE(pAtlas->getView() != VK_NULL_HANDLE);
    CheckWholeImageView(*pAtlas, VK_IMAGE_VIEW_TYPE_2D_ARRAY, kMips, kLayers);
    CHECK(ReadFirstPixel(builder, "TransientReadback") == kRed);
}

TEST_CASE("RenderGraph image subresources: an attachment with multiple mips or layers is rejected at AddNode by name",
          "[RenderGraph][ImageSubresource][Attachments]")
{
    ValidatedGraphDevice fixture;
    RequireAllocator(fixture);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const RenderGraphServices services{.device = &fixture.device, .resourceAllocator = &graphAllocator};

    const auto declaredImage = [](VkFormat format, uint32_t mips, uint32_t layers, VkImageUsageFlags usage)
    {
        ImageResourceDesc desc;
        desc.format = format;
        desc.extent = {kExtent, kExtent};
        desc.mips = mips;
        desc.layers = layers;
        desc.usage = usage;
        return desc;
    };
    const auto createImportedImage = [&graphAllocator](const char* name, uint32_t mips, uint32_t layers)
    {
        VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imageInfo.extent = {kExtent, kExtent, 1};
        imageInfo.mipLevels = mips;
        imageInfo.arrayLayers = layers;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        return graphAllocator.CreateImage(imageInfo, GraphMemoryUsage::GpuOnly, name);
    };

    SECTION("A declared multi-mip colour attachment is rejected with the VUID and the mip count")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MultiMipColor",
                            declaredImage(VK_FORMAT_R8G8B8A8_UNORM, 3, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        CHECK_THROWS_WITH(
            builder.AddNode(AttachmentNode("ColorMipAttachment", "MultiMipColor", ResourceUsage::COLOR_ATTACHMENT)),
            ContainsSubstring("Node 'ColorMipAttachment'") && ContainsSubstring("attaches image 'MultiMipColor'") &&
                ContainsSubstring("3 mip levels") &&
                ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-12486") && ContainsSubstring("#404"));
    }

    SECTION("A declared multi-mip depth attachment is rejected by the same rule")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MultiMipDepth",
                            declaredImage(VK_FORMAT_D32_SFLOAT, 2, 1, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
        CHECK_THROWS_WITH(builder.AddNode(AttachmentNode("DepthMipAttachment", "MultiMipDepth",
                                                         ResourceUsage::DEPTH_STENCIL_ATTACHMENT)),
                          ContainsSubstring("attaches image 'MultiMipDepth'") && ContainsSubstring("2 mip levels") &&
                              ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-12486"));
    }

    SECTION("A declared multi-mip present target is rejected because present attaches a view too")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MultiMipPresent",
                            declaredImage(VK_FORMAT_R8G8B8A8_UNORM, 2, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        CHECK_THROWS_WITH(
            builder.AddNode(AttachmentNode("PresentMipAttachment", "MultiMipPresent", ResourceUsage::PRESENT)),
            ContainsSubstring("attaches image 'MultiMipPresent'") && ContainsSubstring("2 mip levels") &&
                ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-12486"));
    }

    SECTION("A declared multi-layer colour attachment is rejected by name")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("MultiLayerColor",
                            declaredImage(VK_FORMAT_R8G8B8A8_UNORM, 1, 2, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        CHECK_THROWS_WITH(
            builder.AddNode(AttachmentNode("ColorLayerAttachment", "MultiLayerColor", ResourceUsage::COLOR_ATTACHMENT)),
            ContainsSubstring("attaches image 'MultiLayerColor'") && ContainsSubstring("2 array layers") &&
                ContainsSubstring("#404"));
    }

    SECTION("A valid single-mip, single-layer attachment declaration is accepted")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("SingleColor",
                            declaredImage(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        CHECK_NOTHROW(
            builder.AddNode(AttachmentNode("ValidColorAttachment", "SingleColor", ResourceUsage::COLOR_ATTACHMENT)));
    }

    SECTION("An imported multi-mip image is rejected at AddNode from its IGraphImage counts")
    {
        RenderGraphBuilder builder(services);
        std::unique_ptr<IGraphImage> pImported = createImportedImage("ImportedMultiMip", 2, 1);
        REQUIRE(pImported != nullptr);
        builder.ImportResource("ImportedMultiMip", pImported.get());
        CHECK_THROWS_WITH(builder.AddNode(AttachmentNode("ImportedMipAttachment", "ImportedMultiMip",
                                                         ResourceUsage::COLOR_ATTACHMENT)),
                          ContainsSubstring("attaches image 'ImportedMultiMip'") && ContainsSubstring("2 mip levels"));
    }

    SECTION("An imported multi-layer image is rejected at AddNode from its IGraphImage counts")
    {
        RenderGraphBuilder builder(services);
        std::unique_ptr<IGraphImage> pImported = createImportedImage("ImportedMultiLayer", 1, 2);
        REQUIRE(pImported != nullptr);
        builder.ImportResource("ImportedMultiLayer", pImported.get());
        CHECK_THROWS_WITH(
            builder.AddNode(
                AttachmentNode("ImportedLayerAttachment", "ImportedMultiLayer", ResourceUsage::COLOR_ATTACHMENT)),
            ContainsSubstring("attaches image 'ImportedMultiLayer'") && ContainsSubstring("2 array layers"));
    }

    SECTION("A re-pointed imported attachment is rejected at Build before anything is allocated")
    {
        RenderGraphBuilder builder(services);
        std::unique_ptr<IGraphImage> pSingle = createImportedImage("ImportedSingle", 1, 1);
        std::unique_ptr<IGraphImage> pMulti = createImportedImage("ImportedRepointMulti", 2, 1);
        REQUIRE(pSingle != nullptr);
        REQUIRE(pMulti != nullptr);
        builder.ImportResource("Repointed", pSingle.get());
        REQUIRE_NOTHROW(
            builder.AddNode(AttachmentNode("RepointedAttachment", "Repointed", ResourceUsage::COLOR_ATTACHMENT)));
        // Re-pointing an imported handle after AddNode is documented (#83); Build must not let the re-pointed
        // multi-mip image reach vkCmdBeginRendering.
        builder.ImportResource("Repointed", pMulti.get());
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("Node 'RepointedAttachment'") &&
                                               ContainsSubstring("attaches image 'Repointed'") &&
                                               ContainsSubstring("2 mip levels"));
    }

    SECTION("A re-pointed imported attachment is rejected at Execute when the re-point follows Build")
    {
        RenderGraphBuilder builder(services);
        std::unique_ptr<IGraphImage> pSingle = createImportedImage("ImportedSingleExecute", 1, 1);
        std::unique_ptr<IGraphImage> pMulti = createImportedImage("ImportedRepointMultiExecute", 2, 1);
        REQUIRE(pSingle != nullptr);
        REQUIRE(pMulti != nullptr);
        builder.ImportResource("RepointedExecute", pSingle.get());
        builder.AddNode(
            AttachmentNode("RepointedExecuteAttachment", "RepointedExecute", ResourceUsage::COLOR_ATTACHMENT));
        REQUIRE_NOTHROW(builder.Build());
        builder.ImportResource("RepointedExecute", pMulti.get());
        CHECK_THROWS_WITH(builder.Execute(), ContainsSubstring("Node 'RepointedExecuteAttachment'") &&
                                                 ContainsSubstring("attaches image 'RepointedExecute'") &&
                                                 ContainsSubstring("2 mip levels"));
    }
}

TEST_CASE(
    "RenderGraph image subresources: a multi-mip, multi-layer image crosses queue families with "
    "full-extent barriers",
    "[RenderGraph][ImageSubresource][Transfer]")
{
    ValidatedGraphDevice fixture;
    RequireAllocator(fixture);
    if (!fixture.device.IsComputeQueueDedicated())
    {
        SKIP(
            "this device has one queue family, so the graph takes the single-queue path and records no "
            "release/acquire handover; the device-free AppendReleaseTransfer/AppendAcquireTransfer cases cover "
            "the multi-mip/layer ranges");
    }
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});

    constexpr uint32_t kMips = 3;
    constexpr uint32_t kLayers = 2;
    builder.AddResource("CrossAtlas", TransferImageDesc(kMips, kLayers, ResourceLifetime::Persistent));
    builder.AddResource("CrossReadback", ReadbackBufferDesc());

    builder.AddNode({.nodeName = "CrossClear",
                     .queueType = QueueType::COMPUTE,
                     .async = true,
                     .resourceUses = {{.handle = ResourceHandle("CrossAtlas"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::IMAGE}},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pAtlas = context.GetResource<IGraphImage>("CrossAtlas");
                         REQUIRE(pAtlas != nullptr);
                         ClearMipLayer(context.commandBuffer, pAtlas->getImage(), 1, 1);
                     }});
    builder.AddNode({.nodeName = "CrossRead",
                     .queueType = QueueType::GRAPHICS,
                     .resourceUses = {{.handle = ResourceHandle("CrossAtlas"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::TRANSFER_SOURCE,
                                       .kind = ResourceKind::IMAGE},
                                      {.handle = ResourceHandle("CrossReadback"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* pAtlas = context.GetResource<IGraphImage>("CrossAtlas");
                         auto* pReadback = context.GetResource<IGraphBuffer>("CrossReadback");
                         REQUIRE(pAtlas != nullptr);
                         REQUIRE(pReadback != nullptr);
                         CopyMipLayerToBuffer(context.commandBuffer, pAtlas->getImage(), pReadback->buffer(), 1, 1, 4);
                     }});
    builder.AddDependency("CrossClear", "CrossRead");

    builder.Build();
    const RenderGraphExecutionPlan& plan = builder.GetExecutionPlan();
    REQUIRE(plan.GetTransferCount() == 1);
    CHECK(plan.transfers[0].handle == "CrossAtlas");
    builder.Execute();
    builder.WaitIdle();

    IGraphResource* pResource = builder.ResolveResource("CrossAtlas");
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::IMAGE);
    auto* pAtlas = static_cast<IGraphImage*>(pResource);
    REQUIRE(pAtlas->getView() != VK_NULL_HANDLE);
    CheckWholeImageView(*pAtlas, VK_IMAGE_VIEW_TYPE_2D_ARRAY, kMips, kLayers);
    CHECK(ReadFirstPixel(builder, "CrossReadback") == kRed);
}

namespace
{
/// A clear value for a colour attachment with the given RGBA floats.
VkClearValue ColorClearValue(float r, float g, float b, float a)
{
    VkClearValue value{};
    value.color.float32[0] = r;
    value.color.float32[1] = g;
    value.color.float32[2] = b;
    value.color.float32[3] = a;
    return value;
}

constexpr std::array<uint8_t, 4> kGreen{0, 255, 0, 255};
constexpr std::array<float, 4> kBlueFloat{0.0F, 0.0F, 1.0F, 1.0F};
constexpr std::array<float, 4> kRedFloat{1.0F, 0.0F, 0.0F, 1.0F};
constexpr std::array<float, 4> kGreenFloat{0.0F, 1.0F, 0.0F, 1.0F};

/// A node declaring one image use with an explicit subresource range.
RenderGraphNodeCreateInfo ImageRangeNode(
    const std::string& nodeName, const std::string& handle, ResourceIOType io, ResourceUsage usage,
    ImageSubresourceRange imageRange, QueueType queueType = QueueType::COPY,
    RenderGraphNodeCallback execute = [](RenderGraphNodeContext&) {})
{
    RenderGraphNodeCreateInfo info;
    info.nodeName = nodeName;
    info.queueType = queueType;
    info.resourceUses = {ImageRangeUse(handle, io, usage, imageRange)};
    info.execute = std::move(execute);
    return info;
}

/// Create an imported image with the given mips/layers for the validation cases.
std::unique_ptr<IGraphImage> CreateImportedImage(VkGraphResourceAllocator& allocator, const char* name, uint32_t mips,
                                                 uint32_t layers, VkImageUsageFlags usage)
{
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {kExtent, kExtent, 1};
    imageInfo.mipLevels = mips;
    imageInfo.arrayLayers = layers;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    // VkGraphImage creates a whole-image view for an imported image, which requires a view-capable usage.
    imageInfo.usage = usage | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return allocator.CreateImage(imageInfo, GraphMemoryUsage::GpuOnly, name);
}

/// Attach two different (mip, layer) cells of one multi-mip, multi-layer image and read both back.
void CheckAttachmentRangeViews(ValidatedGraphDevice& fixture, ResourceLifetime lifetime)
{
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});

    constexpr uint32_t kHalfExtent = kExtent / 2;
    builder.AddResource("AttachmentAtlas", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                             .extent = {kExtent, kExtent},
                                                             .mips = 2,
                                                             .layers = 2,
                                                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                                             .lifetime = lifetime});
    builder.AddResource("ReadbackMip0Layer1", ReadbackBufferDesc(static_cast<uint64_t>(kExtent) * kExtent * 4));
    builder.AddResource("ReadbackMip1Layer0", ReadbackBufferDesc(static_cast<uint64_t>(kHalfExtent) * kHalfExtent * 4));

    // Each attachment names one mip and one layer; the graph must attach a per-use 2D view for that cell.
    builder.AddNode(
        {.nodeName = "ClearMip0Layer1",
         .queueType = QueueType::GRAPHICS,
         .resourceUses = {ImageRangeUse("AttachmentAtlas", ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT,
                                        ImageSubresourceRange{0, 1, 1, 1})},
         .attachmentClearValues = {ColorClearValue(1.0F, 0.0F, 0.0F, 1.0F)},
         .execute = [](RenderGraphNodeContext&) {}});
    builder.AddNode(
        {.nodeName = "ClearMip1Layer0",
         .queueType = QueueType::GRAPHICS,
         .resourceUses = {ImageRangeUse("AttachmentAtlas", ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT,
                                        ImageSubresourceRange{1, 1, 0, 1})},
         .attachmentClearValues = {ColorClearValue(0.0F, 1.0F, 0.0F, 1.0F)},
         .execute = [](RenderGraphNodeContext&) {}});
    builder.AddNode({.nodeName = "ReadMip0Layer1",
                     .queueType = QueueType::COPY,
                     .resourceUses = {ImageRangeUse("AttachmentAtlas", ResourceIOType::READ,
                                                    ResourceUsage::TRANSFER_SOURCE, ImageSubresourceRange{0, 1, 1, 1}),
                                      {.handle = ResourceHandle("ReadbackMip0Layer1"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = MakeCopyExecute("AttachmentAtlas", "ReadbackMip0Layer1", 0, 1, kExtent)});
    builder.AddNode({.nodeName = "ReadMip1Layer0",
                     .queueType = QueueType::COPY,
                     .resourceUses = {ImageRangeUse("AttachmentAtlas", ResourceIOType::READ,
                                                    ResourceUsage::TRANSFER_SOURCE, ImageSubresourceRange{1, 1, 0, 1}),
                                      {.handle = ResourceHandle("ReadbackMip1Layer0"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = MakeCopyExecute("AttachmentAtlas", "ReadbackMip1Layer0", 1, 0, kHalfExtent)});
    builder.AddDependency("ClearMip0Layer1", "ReadMip0Layer1");
    builder.AddDependency("ClearMip1Layer0", "ReadMip1Layer0");

    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    CHECK(ReadFirstPixel(builder, "ReadbackMip0Layer1") == kRed);
    CHECK(ReadFirstPixel(builder, "ReadbackMip1Layer0") == kGreen);
}
}  // namespace

TEST_CASE("RenderGraph image subresources: per-mip sampling views and ranges upload mip 1 while mip 0 is sampled",
          "[RenderGraph][ImageSubresource][DescriptorHeap]")
{
    // #404 M12b acceptance. A 4-mip, 2-layer image: mip 0 (both layers) is filled blue and sampled; mip 1 is
    // then uploaded (layer 0 red, layer 1 green) and sampled; mip 1 layer 0 is copied back too. The two
    // sampling nodes each declare two STORAGE_IMAGE uses of the same image with different ranges, so the
    // shader reads through two distinct per-subresource heap descriptors: mip 1 layer 0 must read 255 and
    // mip 1 layer 1 must read 0, while a whole-image or wrong-layer view would read mip 0's blue (0) for both.
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const MemoryShaderSource shaderSource("imageSampleMips", WordsOf(Muyo::TestShaders::ImageSampleMipsWords));

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    RenderGraphTrace capturedTrace;
    bool bCapturedTrace = false;
    builder.SetTraceSink(
        [&](RenderGraphTrace trace)
        {
            capturedTrace = std::move(trace);
            bCapturedTrace = true;
        });

    constexpr uint32_t kMips = 4;
    constexpr uint32_t kLayers = 2;
    builder.AddResource("SampleAtlas",
                        ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                          .extent = {kExtent, kExtent},
                                          .mips = kMips,
                                          .layers = kLayers,
                                          .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                          .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("SampleMip0Out", SampleOutputBufferDesc());
    builder.AddResource("SampleMip1Out", SampleOutputBufferDesc());
    builder.AddResource("Mip1Readback", ReadbackBufferDesc(static_cast<uint64_t>(4 * 4 * 4)));

    const ImageSubresourceRange mip0Layer0{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1};
    const ImageSubresourceRange mip0Layer1{.baseMip = 0, .mipCount = 1, .baseLayer = 1, .layerCount = 1};
    const ImageSubresourceRange mip1Layer0{.baseMip = 1, .mipCount = 1, .baseLayer = 0, .layerCount = 1};
    const ImageSubresourceRange mip1Layer1{.baseMip = 1, .mipCount = 1, .baseLayer = 1, .layerCount = 1};

    // These transfer-role nodes use the GRAPHICS queue type, and the sampling nodes are non-async compute,
    // so every node in this case runs on the graphics family on every topology. That keeps the subject -
    // per-subresource tracking - independent of the queue topology; a cross-family hand-over deliberately
    // forces whole-image barriers and is covered by its own cases.
    builder.AddNode({.nodeName = "FillMip0",
                     .queueType = QueueType::GRAPHICS,
                     .resourceUses = {ImageRangeUse("SampleAtlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{0, 1, 0, 2})},
                     .execute = MakeClearExecute("SampleAtlas", 0, 1, 0, 2, kBlueFloat)});
    builder.AddNode({.nodeName = "SampleMip0",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {ImageRangeUse("SampleAtlas", ResourceIOType::READ_WRITE,
                                                    ResourceUsage::STORAGE_IMAGE, mip0Layer0),
                                      ImageRangeUse("SampleAtlas", ResourceIOType::READ_WRITE,
                                                    ResourceUsage::STORAGE_IMAGE, mip0Layer1),
                                      {.handle = ResourceHandle("SampleMip0Out"),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER}},
                     .shaderNames = {"imageSampleMips"},
                     .execute = MakeImageSampleExecute("SampleAtlas", "SampleMip0Out", mip0Layer0, mip0Layer1)});
    builder.AddNode({.nodeName = "UploadMip1Layer0",
                     .queueType = QueueType::GRAPHICS,
                     .resourceUses = {ImageRangeUse("SampleAtlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, mip1Layer0)},
                     .execute = MakeClearExecute("SampleAtlas", 1, 1, 0, 1, kRedFloat)});
    builder.AddNode({.nodeName = "UploadMip1Layer1",
                     .queueType = QueueType::GRAPHICS,
                     .resourceUses = {ImageRangeUse("SampleAtlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, mip1Layer1)},
                     .execute = MakeClearExecute("SampleAtlas", 1, 1, 1, 1, kGreenFloat)});
    builder.AddNode({.nodeName = "SampleMip1",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {ImageRangeUse("SampleAtlas", ResourceIOType::READ_WRITE,
                                                    ResourceUsage::STORAGE_IMAGE, mip1Layer0),
                                      ImageRangeUse("SampleAtlas", ResourceIOType::READ_WRITE,
                                                    ResourceUsage::STORAGE_IMAGE, mip1Layer1),
                                      {.handle = ResourceHandle("SampleMip1Out"),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER}},
                     .shaderNames = {"imageSampleMips"},
                     .execute = MakeImageSampleExecute("SampleAtlas", "SampleMip1Out", mip1Layer0, mip1Layer1)});
    builder.AddNode({.nodeName = "ReadbackMip1Layer0",
                     .queueType = QueueType::GRAPHICS,
                     .resourceUses = {ImageRangeUse("SampleAtlas", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE,
                                                    mip1Layer0),
                                      {.handle = ResourceHandle("Mip1Readback"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = MakeCopyExecute("SampleAtlas", "Mip1Readback", 1, 0, 4)});

    builder.AddDependency("FillMip0", "SampleMip0");
    builder.AddDependency("SampleMip0", "UploadMip1Layer0");
    builder.AddDependency("UploadMip1Layer0", "UploadMip1Layer1");
    builder.AddDependency("UploadMip1Layer1", "SampleMip1");
    builder.AddDependency("SampleMip1", "ReadbackMip1Layer0");

    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    CHECK(ReadTwoWords(builder, "SampleMip0Out") == std::array<uint32_t, 2>{0, 0});
    CHECK(ReadTwoWords(builder, "SampleMip1Out") == std::array<uint32_t, 2>{255, 0});
    CHECK(ReadFirstPixel(builder, "Mip1Readback") == kRed);

    // The recorded barriers must stay within one mip: no use ever addresses two mips, so no barrier may
    // cover mip 0 and mip 1 together, and the mip-1 upload's barrier is a mip-1 TRANSFER_DST transition.
    REQUIRE(bCapturedTrace);
    bool bSawMip1UploadBarrier = false;
    for (const TraceSegment& segment : capturedTrace.segments)
    {
        for (const TraceBarrier& barrier : segment.barriers)
        {
            if (barrier.resource != "SampleAtlas") continue;
            CHECK(barrier.kind == TraceBarrierKind::Image);
            CHECK(barrier.levelCount == 1);
            if (barrier.baseMipLevel == 1 && barrier.baseArrayLayer == 0 &&
                barrier.newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
                barrier.dstAccess.find("TRANSFER_WRITE") != std::string::npos)
            {
                bSawMip1UploadBarrier = true;
            }
        }
    }
    CHECK(bSawMip1UploadBarrier);
}

TEST_CASE("RenderGraph image subresources: a graph-owned image attaches per-mip and per-layer views",
          "[RenderGraph][ImageSubresource][Attachments]")
{
    ValidatedGraphDevice fixture;
    RequireAllocator(fixture);
    // Both graph-owned paths: a Persistent image (VkGraphImage) and a Transient image (TransientImageResource).
    // Each clear attaches a single-mip, single-layer view of one cell; both readbacks prove the cell selected.
    CheckAttachmentRangeViews(fixture, ResourceLifetime::Persistent);
    CheckAttachmentRangeViews(fixture, ResourceLifetime::Transient);
}

TEST_CASE("RenderGraph image subresources: image ranges are validated against declared and imported images",
          "[RenderGraph][ImageSubresource]")
{
    ValidatedGraphDevice fixture;
    RequireAllocator(fixture);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const RenderGraphServices services{.device = &fixture.device, .resourceAllocator = &graphAllocator};

    const auto rangeNode = [](const std::string& nodeName, const std::string& handle, ResourceIOType io,
                              ResourceUsage usage, ImageSubresourceRange range, QueueType queueType = QueueType::COPY)
    { return ImageRangeNode(nodeName, handle, io, usage, range, queueType); };
    const auto imageDesc = [](uint32_t mips, uint32_t layers, VkImageUsageFlags usage)
    {
        ImageResourceDesc desc;
        desc.format = VK_FORMAT_R8G8B8A8_UNORM;
        desc.extent = {kExtent, kExtent};
        desc.mips = mips;
        desc.layers = layers;
        desc.usage = usage;
        return desc;
    };

    SECTION("An imageRange on a buffer is rejected by name")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("Data", BufferResourceDesc{.count = 16,
                                                       .stride = 1,
                                                       .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                       .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                       .lifetime = ResourceLifetime::Persistent});
        RenderGraphNodeCreateInfo node;
        node.nodeName = "BufferWithRange";
        node.queueType = QueueType::COMPUTE;
        node.resourceUses = {{.handle = ResourceHandle("Data"),
                              .io = ResourceIOType::READ,
                              .usage = ResourceUsage::STORAGE_BUFFER,
                              .kind = ResourceKind::BUFFER,
                              .imageRange = ImageSubresourceRange{0, 1, 0, 1}}};
        node.execute = [](RenderGraphNodeContext&) {};
        CHECK_THROWS_WITH(builder.AddNode(node),
                          ContainsSubstring("Node 'BufferWithRange' sets imageRange on resource 'Data'") &&
                              ContainsSubstring("only images have mip levels and array layers"));
    }

    SECTION("An empty range is rejected at AddNode")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("Atlas", imageDesc(2, 2, VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        CHECK_THROWS_WITH(builder.AddNode(rangeNode("EmptyMipRange", "Atlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{0, 0, 0, 1})),
                          ContainsSubstring("empty imageRange") && ContainsSubstring("mipCount 0"));
        CHECK_THROWS_WITH(builder.AddNode(rangeNode("EmptyLayerRange", "Atlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{0, 1, 0, 0})),
                          ContainsSubstring("empty imageRange") && ContainsSubstring("layerCount 0"));
    }

    SECTION("A range past the declared mip or layer count is rejected at AddNode")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("Atlas", imageDesc(2, 2, VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        CHECK_THROWS_WITH(builder.AddNode(rangeNode("PastMip", "Atlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{2, 1, 0, 1})),
                          ContainsSubstring("imageRange mips [2, 3)") &&
                              ContainsSubstring("outside the image's 2 mip level(s) and 2 array layer(s)"));
        CHECK_THROWS_WITH(builder.AddNode(rangeNode("SpanMip", "Atlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{1, 2, 0, 1})),
                          ContainsSubstring("imageRange mips [1, 3)") &&
                              ContainsSubstring("outside the image's 2 mip level(s) and 2 array layer(s)"));
        CHECK_THROWS_WITH(builder.AddNode(rangeNode("SpanLayer", "Atlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{0, 1, 1, 2})),
                          ContainsSubstring("imageRange mips [0, 1) and layers [1, 3)") &&
                              ContainsSubstring("outside the image's 2 mip level(s) and 2 array layer(s)"));
        CHECK_NOTHROW(builder.AddNode(rangeNode("ValidRange", "Atlas", ResourceIOType::TRANSFER_WRITE,
                                                ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{1, 1, 1, 1})));
    }

    SECTION("An imported image's counts validate its range")
    {
        RenderGraphBuilder builder(services);
        std::unique_ptr<IGraphImage> pImage =
            CreateImportedImage(graphAllocator, "ImportedAtlas", 2, 2, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        REQUIRE(pImage != nullptr);
        builder.ImportResource("ImportedAtlas", pImage.get());
        CHECK_THROWS_WITH(builder.AddNode(rangeNode("ImportedPastMip", "ImportedAtlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{2, 1, 0, 1})),
                          ContainsSubstring("outside the image's 2 mip level(s) and 2 array layer(s)"));
        CHECK_NOTHROW(builder.AddNode(rangeNode("ImportedValid", "ImportedAtlas", ResourceIOType::TRANSFER_WRITE,
                                                ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{1, 1, 1, 1})));
    }

    SECTION("A changed declaration is rejected at Build before anything is allocated")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("Atlas", imageDesc(4, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        REQUIRE_NOTHROW(builder.AddNode(rangeNode("UsesMip3", "Atlas", ResourceIOType::TRANSFER_WRITE,
                                                  ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{3, 1, 0, 1})));
        // Re-declaring the same handle with fewer mips makes the stored use out of bounds.
        builder.AddResource("Atlas", imageDesc(2, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("Node 'UsesMip3'") &&
                                               ContainsSubstring("outside the image's 2 mip level(s)"));
    }

    SECTION("A re-pointed imported image is rejected at Build and at Execute")
    {
        std::unique_ptr<IGraphImage> pLarge =
            CreateImportedImage(graphAllocator, "ImportedLarge", 4, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        std::unique_ptr<IGraphImage> pSmall =
            CreateImportedImage(graphAllocator, "ImportedSmall", 2, 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        REQUIRE(pLarge != nullptr);
        REQUIRE(pSmall != nullptr);

        RenderGraphBuilder builder(services);
        builder.ImportResource("RepointedAtlas", pLarge.get());
        REQUIRE_NOTHROW(builder.AddNode(rangeNode("UsesImportedMip3", "RepointedAtlas", ResourceIOType::TRANSFER_WRITE,
                                                  ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{3, 1, 0, 1})));
        builder.ImportResource("RepointedAtlas", pSmall.get());
        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("Node 'UsesImportedMip3'") &&
                                               ContainsSubstring("outside the image's 2 mip level(s)"));

        RenderGraphBuilder executeBuilder(services);
        executeBuilder.ImportResource("RepointedExecute", pLarge.get());
        REQUIRE_NOTHROW(executeBuilder.AddNode(rangeNode("UsesImportedExecuteMip3", "RepointedExecute",
                                                         ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST,
                                                         ImageSubresourceRange{3, 1, 0, 1})));
        REQUIRE_NOTHROW(executeBuilder.Build());
        executeBuilder.ImportResource("RepointedExecute", pSmall.get());
        CHECK_THROWS_WITH(executeBuilder.Execute(), ContainsSubstring("Node 'UsesImportedExecuteMip3'") &&
                                                        ContainsSubstring("outside the image's 2 mip level(s)"));
    }

    SECTION("An attachment range covering several mips or layers is rejected by name")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("AttachmentAtlas", imageDesc(3, 2, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        CHECK_THROWS_WITH(
            builder.AddNode(rangeNode("MultiMipRangeAttachment", "AttachmentAtlas", ResourceIOType::WRITE,
                                      ResourceUsage::COLOR_ATTACHMENT, ImageSubresourceRange{0, 2, 0, 1},
                                      QueueType::GRAPHICS)),
            ContainsSubstring("Node 'MultiMipRangeAttachment'") && ContainsSubstring("imageRange mips [0, 2)") &&
                ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-12486") && ContainsSubstring("#404"));
        CHECK_THROWS_WITH(builder.AddNode(rangeNode("MultiLayerRangeAttachment", "AttachmentAtlas",
                                                    ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT,
                                                    ImageSubresourceRange{0, 1, 0, 2}, QueueType::GRAPHICS)),
                          ContainsSubstring("Node 'MultiLayerRangeAttachment'") &&
                              ContainsSubstring("imageRange layers [0, 2)") && ContainsSubstring("#404"));
    }

    SECTION("A single-mip range on a graph-owned multi-mip image is accepted as an attachment")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("AttachmentAtlas", imageDesc(2, 2, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
        CHECK_NOTHROW(builder.AddNode(rangeNode("SingleCellAttachment", "AttachmentAtlas", ResourceIOType::WRITE,
                                                ResourceUsage::COLOR_ATTACHMENT, ImageSubresourceRange{1, 1, 1, 1},
                                                QueueType::GRAPHICS)));
    }

    SECTION("A per-use attachment view on an imported multi-mip image is rejected by name")
    {
        RenderGraphBuilder builder(services);
        std::unique_ptr<IGraphImage> pImage =
            CreateImportedImage(graphAllocator, "ImportedAttachmentAtlas", 2, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        REQUIRE(pImage != nullptr);
        builder.ImportResource("ImportedAttachmentAtlas", pImage.get());
        CHECK_THROWS_WITH(builder.AddNode(rangeNode("ImportedRangeAttachment", "ImportedAttachmentAtlas",
                                                    ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT,
                                                    ImageSubresourceRange{1, 1, 0, 1}, QueueType::GRAPHICS)),
                          ContainsSubstring("imported image 'ImportedAttachmentAtlas'") &&
                              ContainsSubstring("does not create per-subresource views on caller-owned images") &&
                              ContainsSubstring("#404 follow-up"));
    }
}

TEST_CASE("RenderGraph image subresources: a ranged image handed between queues uses whole-image barriers",
          "[RenderGraph][ImageSubresource][Transfer]")
{
    ValidatedGraphDevice fixture;
    RequireAllocator(fixture);
    if (!fixture.device.IsComputeQueueDedicated())
    {
        SKIP(
            "this device has one queue family, so the graph takes the single-queue path and records no "
            "release/acquire handover; the device-free fallback cases cover whole-image queue-transfer barriers");
    }
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});

    constexpr uint32_t kMips = 3;
    constexpr uint32_t kLayers = 2;
    builder.AddResource("RangedCrossAtlas", TransferImageDesc(kMips, kLayers, ResourceLifetime::Persistent));
    builder.AddResource("RangedCrossReadback", ReadbackBufferDesc());
    RenderGraphTrace capturedTrace;
    bool bCapturedTrace = false;
    builder.SetTraceSink(
        [&](RenderGraphTrace trace)
        {
            capturedTrace = std::move(trace);
            bCapturedTrace = true;
        });

    // Both nodes address one cell of the image, but a queue-family hand-over is whole-resource: the builder must
    // put the image on the whole-image fallback so the release, acquire and use barriers all cover every mip
    // and layer rather than only the range the uses declare.
    const ImageSubresourceRange mip1Layer0{.baseMip = 1, .mipCount = 1, .baseLayer = 0, .layerCount = 1};
    builder.AddNode({.nodeName = "RangedCrossClear",
                     .queueType = QueueType::COMPUTE,
                     .async = true,
                     .resourceUses = {ImageRangeUse("RangedCrossAtlas", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, mip1Layer0)},
                     .execute = MakeClearExecute("RangedCrossAtlas", 1, 1, 0, 1, kRedFloat)});
    builder.AddNode({.nodeName = "RangedCrossRead",
                     .queueType = QueueType::GRAPHICS,
                     .resourceUses = {ImageRangeUse("RangedCrossAtlas", ResourceIOType::READ,
                                                    ResourceUsage::TRANSFER_SOURCE, mip1Layer0),
                                      {.handle = ResourceHandle("RangedCrossReadback"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = MakeCopyExecute("RangedCrossAtlas", "RangedCrossReadback", 1, 0, 4)});
    builder.AddDependency("RangedCrossClear", "RangedCrossRead");

    builder.Build();
    const RenderGraphExecutionPlan& plan = builder.GetExecutionPlan();
    REQUIRE(plan.GetTransferCount() == 1);
    CHECK(plan.transfers[0].handle == "RangedCrossAtlas");
    builder.Execute();
    builder.WaitIdle();

    CHECK(ReadFirstPixel(builder, "RangedCrossReadback") == kRed);
    REQUIRE(bCapturedTrace);
    std::size_t nAtlasBarriers = 0;
    for (const TraceSegment& segment : capturedTrace.segments)
    {
        for (const TraceBarrier& barrier : segment.barriers)
        {
            if (barrier.resource != "RangedCrossAtlas") continue;
            ++nAtlasBarriers;
            CHECK(barrier.kind == TraceBarrierKind::Image);
            CHECK(barrier.baseMipLevel == 0);
            CHECK(barrier.levelCount == kMips);
            CHECK(barrier.baseArrayLayer == 0);
            CHECK(barrier.layerCount == kLayers);
        }
    }
    CHECK(nAtlasBarriers > 0);
}

TEST_CASE("RenderGraph image subresources: ranged aliased transients use whole-image barriers",
          "[RenderGraph][ImageSubresource]")
{
    ValidatedGraphDevice fixture;
    RequireAllocator(fixture);
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator});

    constexpr uint32_t kMips = 2;
    constexpr uint32_t kLayers = 2;
    builder.AddResource("AliasFirst", TransferImageDesc(kMips, kLayers, ResourceLifetime::Transient));
    builder.AddResource("AliasSecond", TransferImageDesc(kMips, kLayers, ResourceLifetime::Transient));
    builder.AddResource("AliasFirstReadback", ReadbackBufferDesc(static_cast<uint64_t>(kExtent) * kExtent * 4));
    builder.AddResource("AliasSecondReadback", ReadbackBufferDesc(static_cast<uint64_t>(4) * 4 * 4));

    RenderGraphTrace capturedTrace;
    bool bCapturedTrace = false;
    builder.SetTraceSink(
        [&](RenderGraphTrace trace)
        {
            capturedTrace = std::move(trace);
            bCapturedTrace = true;
        });

    // Two same-class transients with non-overlapping live ranges share one slot. Both uses address one cell,
    // but memory reuse is whole-resource, so both slot members must stay on the whole-image fallback: the
    // predecessor's barriers cover the full image rather than its declared cell, and the successor waits for it.
    builder.AddNode({.nodeName = "AliasFirstFill",
                     .queueType = QueueType::COPY,
                     .resourceUses = {ImageRangeUse("AliasFirst", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{0, 1, 0, 1})},
                     .execute = MakeClearExecute("AliasFirst", 0, 1, 0, 1, kRedFloat)});
    builder.AddNode({.nodeName = "AliasFirstRead",
                     .queueType = QueueType::COPY,
                     .resourceUses = {ImageRangeUse("AliasFirst", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE,
                                                    ImageSubresourceRange{0, 1, 0, 1}),
                                      {.handle = ResourceHandle("AliasFirstReadback"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = MakeCopyExecute("AliasFirst", "AliasFirstReadback", 0, 0, kExtent)});
    builder.AddNode({.nodeName = "AliasSecondFill",
                     .queueType = QueueType::COPY,
                     .resourceUses = {ImageRangeUse("AliasSecond", ResourceIOType::TRANSFER_WRITE,
                                                    ResourceUsage::TRANSFER_DEST, ImageSubresourceRange{1, 1, 1, 1})},
                     .execute = MakeClearExecute("AliasSecond", 1, 1, 1, 1, kGreenFloat)});
    builder.AddNode({.nodeName = "AliasSecondRead",
                     .queueType = QueueType::COPY,
                     .resourceUses = {ImageRangeUse("AliasSecond", ResourceIOType::READ, ResourceUsage::TRANSFER_SOURCE,
                                                    ImageSubresourceRange{1, 1, 1, 1}),
                                      {.handle = ResourceHandle("AliasSecondReadback"),
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = MakeCopyExecute("AliasSecond", "AliasSecondReadback", 1, 1, 4)});
    builder.AddDependency("AliasFirstFill", "AliasFirstRead");
    builder.AddDependency("AliasFirstRead", "AliasSecondFill");
    builder.AddDependency("AliasSecondFill", "AliasSecondRead");

    builder.Build();
    const TransientMemoryPlan& memoryPlan = builder.GetTransientMemoryPlan();
    REQUIRE(memoryPlan.SlotCount() == 1);
    bool bFoundFirst = false;
    bool bFoundSecond = false;
    for (const TransientMemoryBlock& block : memoryPlan.blocks)
    {
        for (const TransientMemorySlot& slot : block.slots)
        {
            for (const ResourceHandle& member : slot.members)
            {
                if (member == "AliasFirst") bFoundFirst = true;
                if (member == "AliasSecond") bFoundSecond = true;
            }
        }
    }
    CHECK(bFoundFirst);
    CHECK(bFoundSecond);

    builder.Execute();
    builder.WaitIdle();

    CHECK(ReadFirstPixel(builder, "AliasFirstReadback") == kRed);
    CHECK(ReadFirstPixel(builder, "AliasSecondReadback") == kGreen);
    REQUIRE(bCapturedTrace);
    for (const TraceSegment& segment : capturedTrace.segments)
    {
        for (const TraceBarrier& barrier : segment.barriers)
        {
            if (barrier.resource != "AliasFirst" && barrier.resource != "AliasSecond") continue;
            CHECK(barrier.kind == TraceBarrierKind::Image);
            CHECK(barrier.baseMipLevel == 0);
            CHECK(barrier.levelCount == kMips);
            CHECK(barrier.baseArrayLayer == 0);
            CHECK(barrier.layerCount == kLayers);
        }
    }
}
