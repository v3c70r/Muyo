/// @file
/// @brief The `IResourceBarrier` interface and its `ImageResourceBarrier` image layout transition
///        (device layer).
#pragma once

#include <vulkan/vulkan.h>
namespace Muyo
{

/// A barrier that records itself into a command buffer, for `VkRenderDevice::AddResourceBarrier`.
///
/// `VkRenderDevice::AddResourceBarrier` takes a reference and forwards to `AddToCommandBuffer`;
/// `ImageResourceBarrier` is the implementation.
class IResourceBarrier
{
public:
    /// Records this barrier into `cmdBuf`.
    /// @param cmdBuf Command buffer being recorded; must be in the recording state.
    virtual void AddToCommandBuffer(VkCommandBuffer cmdBuf) = 0;
};

///\brief A single image layout transition recorded into a command buffer.
///
/// The Vulkan barrier structs in this header are filled field-by-field, never positionally: the
/// sync2 layouts interleave the stage and access masks differently from the pre-1.0 structs, so a
/// positional initializer copied from the legacy form silently swaps them. See
/// docs/CodingConventions.md.
///
/// It is a layout transition only: both queue-family indices are `VK_QUEUE_FAMILY_IGNORED`, so no
/// ownership moves between queue families.
class ImageResourceBarrier : public IResourceBarrier
{
public:
    /// Creates a barrier that moves `img` from `sourceLayout` to `targetLayout`.
    ///
    /// The access masks and pipeline stages are derived from the layout pair, so only the pairs the
    /// constructor knows are accepted: to `VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL`,
    /// `VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL`, `VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`
    /// or `VK_IMAGE_LAYOUT_GENERAL` from `VK_IMAGE_LAYOUT_UNDEFINED`, and to
    /// `VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL` from `VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL`,
    /// `VK_IMAGE_LAYOUT_GENERAL` or `VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`. The two pairs with
    /// `VK_IMAGE_LAYOUT_GENERAL` use `VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR` as a stage.
    ///
    /// The aspect mask is `VK_IMAGE_ASPECT_DEPTH_BIT` when `targetLayout` is
    /// `VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL` and `VK_IMAGE_ASPECT_COLOR_BIT` otherwise.
    /// The range starts at base mip level 0 and base array layer 0.
    ///
    /// @param img The image the barrier applies to. The handle is stored; the image is not owned.
    /// @param targetLayout The layout the image is in once the barrier has executed.
    /// @param sourceLayout The layout the image is in before the barrier. Defaults to
    ///        `VK_IMAGE_LAYOUT_UNDEFINED`, which discards the image's contents.
    /// @param nMipCount The number of mip levels the barrier covers, counted from base level 0.
    ///        Defaults to 1.
    /// @param nLayerCount The number of array layers the barrier covers, counted from base layer 0.
    ///        Defaults to 1.
    /// @throws std::invalid_argument if the layout pair is not one of the accepted transitions.
    ImageResourceBarrier(VkImage img, VkImageLayout targetLayout,
                         VkImageLayout sourceLayout = VK_IMAGE_LAYOUT_UNDEFINED, uint32_t nMipCount = 1,
                         uint32_t nLayerCount = 1);
    /// Records the transition into `cmdBuf` as one `VkImageMemoryBarrier2` in a `vkCmdPipelineBarrier2`.
    /// @param cmdBuf Command buffer being recorded; must be in the recording state.
    void AddToCommandBuffer(VkCommandBuffer cmdBuf) override;

protected:
    VkImageMemoryBarrier2 m_imageBarrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    VkPipelineStageFlags2 m_sourceStage = VK_PIPELINE_STAGE_2_NONE;
    VkPipelineStageFlags2 m_destinationStage = VK_PIPELINE_STAGE_2_NONE;
};

}  // namespace Muyo
