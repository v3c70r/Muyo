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
#include <string>

#include "LibraryTestDevice.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/RenderGraphResources.h"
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

/// A validated graph device plus the VMA allocator the graph allocator needs. The ray-tracing allocator
/// cannot initialise without the RT extensions, so that build skips with a named reason on a device that
/// does not expose them; both device-free and device cases still cover the barrier ranges there.
void RequireAllocator(const ValidatedGraphDevice& fixture)
{
    if (!fixture.bAllocatorReady)
    {
        SKIP(
            "this ray-tracing build requires VK_KHR_ray_tracing_pipeline for the VMA allocator, and this device "
            "does not expose it; the image-subresource device cases did not run in this configuration");
    }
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

BufferResourceDesc ReadbackBufferDesc()
{
    return BufferResourceDesc{.count = kReadbackBytes,
                              .stride = 1,
                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              .memoryProperties = GraphMemoryUsage::CpuToGpu,
                              .lifetime = ResourceLifetime::Persistent};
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
