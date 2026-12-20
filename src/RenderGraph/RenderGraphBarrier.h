#pragma once
// Internal to muyo_rg: implementation detail, not part of the public surface. See docs/RenderGraph.md.
#include <vulkan/vulkan.h>

#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "RenderGraphNodeResource.h"

namespace Muyo::RenderGraph
{
/// Stage and access bits that describe host operations. They may appear in an in-family barrier, which orders
/// the host write against device work, but never in a queue-family transfer barrier: a barrier with distinct
/// families must not name HOST_BIT (VUID-VkBufferMemoryBarrier2-srcStageMask-03851, and
/// VUID-VkImageMemoryBarrier2-srcStageMask-03854 for images), and HOST_* access without that stage violates
/// VUID-VkBufferMemoryBarrier2-srcAccessMask-03917.
inline constexpr VkPipelineStageFlags2 kHostStageBits = VK_PIPELINE_STAGE_2_HOST_BIT;
inline constexpr VkAccessFlags2 kHostAccessBits = VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT;

/// What the graph has recorded about a resource's accesses in the current execution.
///
/// One of these is kept per resource for the duration of one `Execute`. It is a plain struct, and the
/// derivation below is a free function, so the barrier a sequence of uses produces can be checked without a
/// device - which is the only way to test that the *masks* are right rather than that a run happened to
/// validate.
///
/// `last*` describe the most recent use. The `writer*`/`reader*` pair is the history the next barrier is
/// derived from: the most recent write and the union of every reader since it. Keeping only the last use left
/// two holes (#359): a reader at a different stage from the previous reader was not ordered against the
/// write, and a write after several readers did not wait for the earlier ones. A write replaces the history;
/// a read joins the reader union. `performed*` is the union of every queue-family access in the current
/// domain, which is what a release barrier's first scope must cover; host accesses are excluded because a
/// cross-family release barrier cannot name HOST. `alias*` carries the previous occupant's last-use scope
/// when the resource aliases a slot the previous occupant used (#366).
struct BarrierPriorState
{
    bool bSeen = false;             ///< A GPU use of this resource has been recorded in this execution.
    VkAccessFlags2 lastAccess = 0;  ///< Access mask of the most recent use.
    VkPipelineStageFlags2 lastStages =
        VK_PIPELINE_STAGE_2_NONE;  ///< Its stages, filtered to the device's enabled stages.
    VkImageLayout lastLayout = VK_IMAGE_LAYOUT_UNDEFINED;         ///< The layout it left the resource in.
    ResourceIOType lastIo = ResourceIOType::READ;                 ///< Its direction, for the WAR/WAW test.
    bool bWrittenByHost = false;        ///< The last writer was a CPU node, so the write needs flushing.
    int32_t pendingAcquireFamily = -1;  ///< Producer queue family when an ownership handover is pending.

    /// @name History since the most recent write (or since the resource entered this queue family)
    /// A write replaces the history (and clears the reader union); a read is ORed into `reader*`. The history
    /// is the source scope for the next barrier: the pending write is the availability source for readers, and
    /// the reader union is the WAR/layout-ordering source for the next write. A hand-built state that leaves
    /// these fields empty is derived from `last*` instead.
    /// @{
    VkPipelineStageFlags2 writerStages = VK_PIPELINE_STAGE_2_NONE;  ///< The most recent write's stages.
    VkAccessFlags2 writerAccess = 0;                                ///< The most recent write's access mask.
    VkPipelineStageFlags2 readerStages = VK_PIPELINE_STAGE_2_NONE;  ///< Union of readers since that write.
    VkAccessFlags2 readerAccess = 0;                                ///< Union of those readers' access masks.
    /// @}

    /// Union of every queue-family access recorded in the current queue-family domain, with host stage/access
    /// bits excluded: a release barrier with distinct families must not name HOST, and host writes are ordered
    /// by queue submission and the in-family barrier before the next device use. A release barrier's first
    /// scope covers this union, not only the final use.
    VkPipelineStageFlags2 performedStages = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 performedAccess = 0;

    /// @name Aliasing hand-over
    /// The previous slot occupant's last-use scope, seeded at the start of an execution for a resource the
    /// planner placed after another in the same slot. It is consulted only when this resource has not been
    /// seen yet (or was host-written before its first GPU use), and it only contributes to the first
    /// barrier's source scope: `lastLayout`/`bSeen` stay this resource's own, so an aliased image still
    /// transitions from its own `UNDEFINED` layout. `RecordAccess` clears it after the first use.
    /// @{
    VkPipelineStageFlags2 aliasStages = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 aliasAccess = 0;
    /// @}
};

/// The masks, layouts and queue-family indices one barrier between two uses needs.
///
/// Produced by `DeriveBarrierMasks`; consumed by `RenderGraphBuilder::RecordBarriers`, which only has
/// to turn it into a `VkImageMemoryBarrier2` or a `VkBufferMemoryBarrier2`.
struct BarrierMasks
{
    VkPipelineStageFlags2 srcStage = VK_PIPELINE_STAGE_2_NONE;  ///< Stage scope to wait on.
    VkPipelineStageFlags2 dstStage = VK_PIPELINE_STAGE_2_NONE;  ///< Stage scope to block until done.
    VkAccessFlags2 srcAccess = 0;                               ///< Access scope to make visible.
    VkAccessFlags2 dstAccess = 0;                               ///< Access scope the consumer declares.
    VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;        ///< Layout the resource is in.
    VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;        ///< Layout the consumer needs.
    bool bNeeded = false;                                       ///< Whether a barrier has to be recorded at all.
    uint32_t srcQueueFamily = VK_QUEUE_FAMILY_IGNORED;          ///< Producer family for an ownership acquire.
    uint32_t dstQueueFamily = VK_QUEUE_FAMILY_IGNORED;          ///< Consumer family for an ownership acquire.
};

/// Build the subresource range a whole-image barrier covers.
///
/// M12a tracks image layout and access per image rather than per subresource, so every barrier a use
/// derives covers the image's whole mip and array-layer extent. Using the real counts matters: a range
/// hard-coded to mip 0 and layer 0 left every other mip and layer in its previous layout, so a transfer or
/// shader touching one of them used it in the wrong layout (#404). M12b adds optional per-use ranges and
/// will replace this whole-image range where a use states one.
///
/// @param aspect      Aspect mask for the image's format.
/// @param mipLevels   Mip level count the image was created with; at least 1.
/// @param arrayLayers Array layer count the image was created with; at least 1.
/// @return The range from mip 0 and array layer 0 covering every level and layer.
/// @throws std::runtime_error if `mipLevels` or `arrayLayers` is 0: a barrier over no subresources would
///         transition nothing and leave the whole image untouched.
inline VkImageSubresourceRange WholeImageSubresourceRange(VkImageAspectFlags aspect, uint32_t mipLevels,
                                                          uint32_t arrayLayers)
{
    if (mipLevels == 0 || arrayLayers == 0)
    {
        throw std::runtime_error(
            "Whole-image subresource range needs at least one mip level and one array layer, "
            "but got " +
            std::to_string(mipLevels) + " mip level(s) and " + std::to_string(arrayLayers) + " array layer(s).");
    }
    return VkImageSubresourceRange{.aspectMask = aspect,
                                   .baseMipLevel = 0,
                                   .levelCount = mipLevels,
                                   .baseArrayLayer = 0,
                                   .layerCount = arrayLayers};
}

/// Derive the barrier between a resource's last recorded access and the next use.
///
/// The stage masks come from the uses themselves: `ResolvedResourceUse::stages` is the destination scope,
/// and the recorded history since the previous write is the source scope - the pending write unioned with
/// every reader since it. That is the whole point of the table in `ResourceUseResolver.h` - a colour
/// attachment write is ordered at `COLOR_ATTACHMENT_OUTPUT` and a vertex-buffer read at `VERTEX_INPUT`,
/// rather than both at `ALL_COMMANDS`. The three cases where the recorded stages are not known or are not
/// the source are handled explicitly:
///
/// - **First use in an execution.** The contents are discarded (the image goes from `UNDEFINED`), so
///   there is nothing to wait for: `TOP_OF_PIPE`, no source access. If the resource aliases a slot an earlier
///   transient occupied, the previous occupant's last-use scope is the source instead: the new resource's
///   bytes are only free after that use completes, while its own layout transition still starts from
///   `UNDEFINED`.
/// - **Last written by a CPU node.** The write happened on the host, so the source is `HOST` and the
///   access is `HOST_WRITE` - which is also what the destination-stage VUIDs require of a mask that
///   includes `HOST_WRITE`. An aliasing hand-over source, if seeded, is unioned into that source for the
///   resource's first GPU use.
/// - **Ownership handover pending.** The producing queue's stages are not recorded in this execution
///   (the release barrier carried them), so the acquire waits on `ALL_COMMANDS`. A host-side first use in
///   the consumer family has no valid acquire barrier - HOST cannot appear in a cross-family barrier - and is
///   reported instead of emitted.
///
/// A barrier is recorded when any of the following is true, and skipped otherwise: the first use, a
/// pending acquire, a host write to flush, a pending write for a reader, a change of stage mask, a change of
/// access mask, a change of layout, or a write on either side (a WAW or WAR hazard remains even when the
/// masks are identical).
///
/// A reader with a pending write gets its own barrier even when an earlier reader's barrier would already
/// cover it under the specification's second synchronization scope. That scope does cover every later command
/// submitted to the queue, so one barrier after the write would be sufficient there; but #344's RTX 3090 run
/// is exactly a write followed by three readers relying on that reach and observing stale data, so the graph
/// does not depend on one barrier's second scope extending past the intervening nodes. The redundant barrier
/// is legal Vulkan and keeps the dependency adjacent to each reader. Hardware verification is pending on the
/// review machine.
///
/// Stage bits are also masked against the stages the device actually enables. The table names a union of
/// the stages that can touch a resource, and a stage bit whose feature is not enabled may not appear in a
/// mask at all (`VUID-VkImageMemoryBarrier2-dstStageMask-07946` for the ray tracing stage): a build
/// without ray tracing would otherwise emit `RAY_TRACING_SHADER` in every sampled-texture barrier. A use
/// whose *only* stage is masked out is a declaration the device cannot honour - an acceleration structure
/// on a device without ray tracing - and is reported rather than silently emitting an empty mask.
///
/// @param prior           What the graph recorded for this resource, or a default-constructed value when
///                        it has not been used.
/// @param use             The use about to be recorded.
/// @param queueFamily     Family of the queue the use is being recorded on; used for the acquire's
///                        destination.
/// @param supportedStages Stage bits this device enables; see `RenderGraphBuilder::SupportedStages()`.
/// @return The masks and layouts of the barrier, and whether one is needed.
/// @throws std::runtime_error if every stage the use needs is one this device does not enable, or if a
///         pending handover's first use in the consumer family is host-side.
inline BarrierMasks DeriveBarrierMasks(const BarrierPriorState& prior, const ResolvedResourceUse& use,
                                       uint32_t queueFamily,
                                       VkPipelineStageFlags2 supportedStages = ~VkPipelineStageFlags2{0})
{
    BarrierMasks masks{};

    const bool bAcquire = prior.pendingAcquireFamily >= 0;
    const bool bCrossFamilyAcquire = bAcquire && prior.pendingAcquireFamily != static_cast<int32_t>(queueFamily);
    if (bCrossFamilyAcquire && ((use.stages & kHostStageBits) != 0 || (use.access & kHostAccessBits) != 0))
    {
        throw std::runtime_error(
            "Queue handover of '" + use.handle +
            "' starts with a host-side use in the consumer family. A cross-family barrier cannot name the HOST "
            "stage or host access (VUID-VkBufferMemoryBarrier2-srcStageMask-03851, "
            "VUID-VkImageMemoryBarrier2-srcStageMask-03854, and the access-mask VUIDs); order a device use "
            "first or keep the resource in one family.");
    }
    // A state recorded by the execution carries the history; a state built by hand with only the legacy
    // `last*` fields carries none and derives from those instead.
    const bool bHasHistory = prior.writerStages != VK_PIPELINE_STAGE_2_NONE ||
                             prior.readerStages != VK_PIPELINE_STAGE_2_NONE ||
                             prior.performedStages != VK_PIPELINE_STAGE_2_NONE;
    // An alias hand-over source applies only to the resource's first GPU use. `RecordAccess` clears it after
    // that barrier; a fresh resource, or one host-written before its first GPU use, is still unseen here.
    const VkPipelineStageFlags2 aliasStages = prior.aliasStages & supportedStages;
    const bool bAliasHandover = aliasStages != VK_PIPELINE_STAGE_2_NONE && (!prior.bSeen || prior.bWrittenByHost);

    if (bAcquire)
    {
        // The producer recorded its own stages in the release barrier; this side only knows that
        // whatever it was has to finish before the consumer starts.
        masks.srcStage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        masks.srcAccess = 0;
    }
    else if (prior.bWrittenByHost)
    {
        masks.srcStage = VK_PIPELINE_STAGE_2_HOST_BIT;
        masks.srcAccess = VK_ACCESS_2_HOST_WRITE_BIT;
        if (bAliasHandover)
        {
            // The host write is this resource's own first use; the previous occupant's last use must also
            // finish before the first GPU use that consumes both.
            masks.srcStage |= aliasStages;
            masks.srcAccess |= prior.aliasAccess;
        }
    }
    else if (prior.bSeen)
    {
        if (bHasHistory)
        {
            // The pending write is the availability source; the readers since it must also finish before this
            // use (and before a layout transition). Both are in the first scope.
            masks.srcStage = prior.writerStages | prior.readerStages;
            masks.srcAccess = prior.writerAccess | prior.readerAccess;
        }
        else
        {
            masks.srcStage = prior.lastStages;
            masks.srcAccess = prior.lastAccess;
        }
    }
    else if (bAliasHandover)
    {
        // The previous occupant's last use is the explicit execution dependency for this first use. The
        // layout below still starts from this resource's own previous layout (UNDEFINED for a fresh image),
        // so the old occupant's layout is not inherited.
        masks.srcStage = aliasStages;
        masks.srcAccess = prior.aliasAccess;
    }
    else
    {
        // Nothing has touched the resource yet, so its contents are not a dependency.
        masks.srcStage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        masks.srcAccess = 0;
    }

    masks.srcStage &= supportedStages;
    masks.dstStage = use.stages & supportedStages;
    masks.dstAccess = use.access;

    if (masks.dstStage == VK_PIPELINE_STAGE_2_NONE && masks.dstAccess != 0)
    {
        throw std::runtime_error("Resource '" + use.handle +
                                 "' is used at a pipeline stage this device does not enable (usage " +
                                 NameOf(use.usage) +
                                 "). A ray tracing use on a build without ray tracing "
                                 "cannot be synchronised.");
    }

    masks.oldLayout = prior.bSeen ? prior.lastLayout : VK_IMAGE_LAYOUT_UNDEFINED;
    masks.newLayout = use.imageLayout;

    masks.srcQueueFamily = bAcquire ? static_cast<uint32_t>(prior.pendingAcquireFamily) : VK_QUEUE_FAMILY_IGNORED;
    masks.dstQueueFamily = bAcquire ? queueFamily : VK_QUEUE_FAMILY_IGNORED;

    // A write on either side leaves a hazard even when the access and layout are unchanged. A reader with a
    // pending write gets its own barrier (#344, see the doc comment), and a stage change is a barrier even
    // without a write because the previous barrier's destination scope named the previous reader's stages
    // only (#359). `masks.dstStage` is already filtered, and so are the stored stages, so a stage the device
    // does not enable cannot make this comparison fire.
    const bool bWriteOnEitherSide = prior.lastIo != ResourceIOType::READ || use.io != ResourceIOType::READ;
    const bool bWriterPending = bHasHistory && prior.writerStages != VK_PIPELINE_STAGE_2_NONE;
    const bool bStageChanged = prior.lastStages != masks.dstStage;
    masks.bNeeded = bAcquire || prior.bWrittenByHost || !prior.bSeen || bWriterPending || bWriteOnEitherSide ||
                    (prior.lastAccess != use.access) || bStageChanged || (prior.lastLayout != use.imageLayout);

    return masks;
}

/// The barrier lists one queue-family handover contributes to.
///
/// A handover produces at most one barrier, but which list it belongs in depends on the resource kind, so the
/// emitter appends rather than returns, and the caller records both lists in one `vkCmdPipelineBarrier2`.
struct QueueTransferBarriers
{
    std::vector<VkImageMemoryBarrier2> images;    ///< Image handovers.
    std::vector<VkBufferMemoryBarrier2> buffers;  ///< Buffer and acceleration-structure handovers.
};

/// Append the release half of a handover: the producer's own stages and access, an empty destination scope,
/// and both queue-family indices.
///
/// The destination scope is empty because the acquire barrier on the consumer side names it; waiting on
/// `ALL_COMMANDS` on both sides would make the handover wait for work neither side has.
///
/// The source scope covers every access recorded in the producer's queue-family domain (`performed*`), not
/// only the most recent use: the release operation is what makes the source queue's writes available to the
/// destination family, so an earlier write or reader dropped from that scope would not be ordered by the
/// handover (#359). It names only queue-family ("device") accesses: HOST stage/access are stripped because a
/// release barrier with distinct families must not name them (VUID-VkBufferMemoryBarrier2-srcStageMask-03851 /
/// -srcAccessMask-03917). Host writes are ordered by queue submission and by the in-family barrier before the
/// next device use, so a host-only producer releases with an empty source scope. A state built by hand
/// without the history falls back to its last use, filtered the same way.
///
/// Free and device-free so the recorded barrier can be asserted without a device - the same reason
/// `DeriveBarrierMasks` is. Nothing here reads the handle: a test may pass `VK_NULL_HANDLE` and check the
/// masks and indices, which are the part that regressed in #153.
///
/// @param out       Lists to append to.
/// @param handle    The resource's name, for the diagnostic.
/// @param kind      Resource kind; decides the list, and an unexpressible kind is reported.
/// @param image     The image handle, when `kind` is `IMAGE`.
/// @param buffer    The buffer handle, or an acceleration structure's backing buffer.
/// @param aspect    Image aspect mask, when `kind` is `IMAGE`.
/// @param mipLevels Mip level count of the image; at least 1. Ignored for other kinds.
/// @param arrayLayers Array layer count of the image; at least 1. Ignored for other kinds.
/// @param prior     What the graph recorded for the resource.
/// @param srcFamily Producing queue family.
/// @param dstFamily Consuming queue family.
/// @throws std::runtime_error if the kind has no barrier to express a handover, or an image range has a
///         zero mip-level or array-layer count.
inline void AppendReleaseTransfer(QueueTransferBarriers& out, const std::string& handle, ResourceKind kind,
                                  VkImage image, VkBuffer buffer, VkImageAspectFlags aspect, uint32_t mipLevels,
                                  uint32_t arrayLayers, const BarrierPriorState& prior, uint32_t srcFamily,
                                  uint32_t dstFamily)
{
    const bool bHasHistory = prior.performedStages != VK_PIPELINE_STAGE_2_NONE || prior.performedAccess != 0;
    // `performed*` already excludes host accesses; masking the fallback as well covers a hand-built state whose
    // `last*` fields carried them, and keeps this function's output valid regardless of how the state was made.
    const VkPipelineStageFlags2 srcStage = (bHasHistory ? prior.performedStages : prior.lastStages) & ~kHostStageBits;
    const VkAccessFlags2 srcAccess = (bHasHistory ? prior.performedAccess : prior.lastAccess) & ~kHostAccessBits;

    switch (kind)
    {
        case ResourceKind::IMAGE:
        {
            VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            barrier.srcStageMask = srcStage;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
            barrier.srcAccessMask = srcAccess;
            barrier.dstAccessMask = 0;
            barrier.oldLayout = prior.lastLayout;
            barrier.newLayout = prior.lastLayout;
            barrier.srcQueueFamilyIndex = srcFamily;
            barrier.dstQueueFamilyIndex = dstFamily;
            barrier.image = image;
            barrier.subresourceRange = WholeImageSubresourceRange(aspect, mipLevels, arrayLayers);
            out.images.push_back(barrier);
            return;
        }
        case ResourceKind::BUFFER:
        case ResourceKind::ACCELERATION_STRUCTURE:
        {
            VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            barrier.srcStageMask = srcStage;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
            barrier.srcAccessMask = srcAccess;
            barrier.dstAccessMask = 0;
            barrier.srcQueueFamilyIndex = srcFamily;
            barrier.dstQueueFamilyIndex = dstFamily;
            barrier.buffer = buffer;
            barrier.offset = 0;
            barrier.size = VK_WHOLE_SIZE;
            out.buffers.push_back(barrier);
            return;
        }
        case ResourceKind::SAMPLER:
            break;
    }

    // Silently skipping a transfer is how an acceleration structure's handover went missing for two releases
    // (#153): the chain matched images and buffers and said nothing about anything else.
    throw std::runtime_error("Queue handover of '" + handle + "' is scheduled, but a " + std::string(NameOf(kind)) +
                             " has no barrier to express it.");
}

/// Append the acquire half of a handover: an empty source scope, the consumer's stages and access, and both
/// queue-family indices.
///
/// @param out    Lists to append to.
/// @param handle The resource's name, for the diagnostic.
/// @param kind   Resource kind; decides the list, and an unexpressible kind is reported.
/// @param image  The image handle, when `kind` is `IMAGE`.
/// @param buffer The buffer handle, or an acceleration structure's backing buffer.
/// @param aspect Image aspect mask, when `kind` is `IMAGE`.
/// @param mipLevels Mip level count of the image; at least 1. Ignored for other kinds.
/// @param arrayLayers Array layer count of the image; at least 1. Ignored for other kinds.
/// @param masks  The masks `DeriveBarrierMasks` produced for the first use in the consumer family; its
///               `srcQueueFamily`/`dstQueueFamily` are the indices recorded here.
/// @throws std::runtime_error if no handover is pending, the kind has no barrier to express one, or an
///         image range has a zero mip-level or array-layer count.
inline void AppendAcquireTransfer(QueueTransferBarriers& out, const std::string& handle, ResourceKind kind,
                                  VkImage image, VkBuffer buffer, VkImageAspectFlags aspect, uint32_t mipLevels,
                                  uint32_t arrayLayers, const BarrierMasks& masks)
{
    if (masks.srcQueueFamily == VK_QUEUE_FAMILY_IGNORED)
    {
        throw std::runtime_error("An acquire barrier was requested for '" + handle +
                                 "', but no handover is pending for it.");
    }

    switch (kind)
    {
        case ResourceKind::IMAGE:
        {
            VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            barrier.srcStageMask = masks.srcStage;
            barrier.dstStageMask = masks.dstStage;
            barrier.srcAccessMask = masks.srcAccess;
            barrier.dstAccessMask = masks.dstAccess;
            barrier.oldLayout = masks.oldLayout;
            barrier.newLayout = masks.newLayout;
            barrier.srcQueueFamilyIndex = masks.srcQueueFamily;
            barrier.dstQueueFamilyIndex = masks.dstQueueFamily;
            barrier.image = image;
            barrier.subresourceRange = WholeImageSubresourceRange(aspect, mipLevels, arrayLayers);
            out.images.push_back(barrier);
            return;
        }
        case ResourceKind::BUFFER:
        case ResourceKind::ACCELERATION_STRUCTURE:
        {
            if (buffer == VK_NULL_HANDLE)
            {
                throw std::runtime_error(
                    "A queue handover is pending for '" + handle +
                    "', but it did not resolve to a structure with a backing buffer - which is the only way to "
                    "express it. Recording a family-less memory barrier instead would consume the handover and "
                    "perform nothing (#153).");
            }
            VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            barrier.srcStageMask = masks.srcStage;
            barrier.dstStageMask = masks.dstStage;
            barrier.srcAccessMask = masks.srcAccess;
            barrier.dstAccessMask = masks.dstAccess;
            barrier.srcQueueFamilyIndex = masks.srcQueueFamily;
            barrier.dstQueueFamilyIndex = masks.dstQueueFamily;
            barrier.buffer = buffer;
            barrier.offset = 0;
            barrier.size = VK_WHOLE_SIZE;
            out.buffers.push_back(barrier);
            return;
        }
        case ResourceKind::SAMPLER:
            break;
    }

    throw std::runtime_error("A queue handover is pending for '" + handle + "', but a " + std::string(NameOf(kind)) +
                             " has no barrier to express it.");
}

/// The barrier(s) one use needs: image and buffer lists, plus the device-wide memory barrier an in-family
/// acceleration-structure use takes.
struct UseBarriers
{
    QueueTransferBarriers barriers;          ///< Image and buffer barrier lists.
    std::optional<VkMemoryBarrier2> memory;  ///< Set for an in-family acceleration-structure use.
};

/// Build the barrier(s) a use needs, **including which kind of barrier it takes**.
///
/// The routing is the point. An acceleration structure with a queue handover pending has to be a buffer barrier
/// on its backing buffer - a memory barrier has no field for the family indices - while an in-family use is the
/// device-wide memory barrier. That decision used to live inline in `RecordBarriers`, where no test could observe
/// it: the emission was asserted after #156 and the routing was not, and falsifying it left the suite green
/// (#158).
///
/// Free and device-free like `DeriveBarrierMasks`, so both the choice and the barrier it produces can be
/// asserted without a device. The handles are only copied into the barrier, never dereferenced.
///
/// @param use    The resolved use; its kind selects the barrier.
/// @param masks  The masks `DeriveBarrierMasks` produced for it.
/// @param image  The image handle, when `use.kind` is `IMAGE`.
/// @param buffer The buffer handle, or an acceleration structure's backing buffer.
/// @param aspect Image aspect mask, when `use.kind` is `IMAGE`.
/// @param mipLevels Mip level count of the image; at least 1. Ignored for other kinds.
/// @param arrayLayers Array layer count of the image; at least 1. Ignored for other kinds.
/// @return The barriers; every list empty for a kind that has none.
/// @throws std::runtime_error if a handover is pending for an acceleration structure that did not resolve to a
///         structure with a backing buffer - the only way to express it - forwarded from
///         `AppendAcquireTransfer`; or an image range has a zero mip-level or array-layer count.
inline UseBarriers DeriveUseBarriers(const ResolvedResourceUse& use, const BarrierMasks& masks, VkImage image,
                                     VkBuffer buffer, VkImageAspectFlags aspect, uint32_t mipLevels,
                                     uint32_t arrayLayers)
{
    UseBarriers out;

    switch (use.kind)
    {
        case ResourceKind::IMAGE:
        {
            VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            barrier.srcStageMask = masks.srcStage;
            barrier.dstStageMask = masks.dstStage;
            barrier.srcAccessMask = masks.srcAccess;
            barrier.dstAccessMask = masks.dstAccess;
            barrier.oldLayout = masks.oldLayout;
            barrier.newLayout = masks.newLayout;
            barrier.srcQueueFamilyIndex = masks.srcQueueFamily;
            barrier.dstQueueFamilyIndex = masks.dstQueueFamily;
            barrier.image = image;
            barrier.subresourceRange = WholeImageSubresourceRange(aspect, mipLevels, arrayLayers);
            out.barriers.images.push_back(barrier);
            return out;
        }
        case ResourceKind::BUFFER:
        {
            VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            barrier.srcStageMask = masks.srcStage;
            barrier.dstStageMask = masks.dstStage;
            barrier.srcAccessMask = masks.srcAccess;
            barrier.dstAccessMask = masks.dstAccess;
            barrier.srcQueueFamilyIndex = masks.srcQueueFamily;
            barrier.dstQueueFamilyIndex = masks.dstQueueFamily;
            barrier.buffer = buffer;
            barrier.offset = 0;
            barrier.size = VK_WHOLE_SIZE;
            out.barriers.buffers.push_back(barrier);
            return out;
        }
        case ResourceKind::ACCELERATION_STRUCTURE:
        {
            if (masks.srcQueueFamily != VK_QUEUE_FAMILY_IGNORED)
            {
                // A handover needs the two family indices, which only a buffer barrier can carry.
                AppendAcquireTransfer(out.barriers, use.handle, use.kind, VK_NULL_HANDLE, buffer,
                                      VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, masks);
                return out;
            }

            // No handle to address in-family: the barrier is a memory barrier and the masks name the AS bits.
            VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            barrier.srcStageMask = masks.srcStage;
            barrier.srcAccessMask = masks.srcAccess;
            barrier.dstStageMask = masks.dstStage;
            barrier.dstAccessMask = masks.dstAccess;
            out.memory = barrier;
            return out;
        }
        case ResourceKind::SAMPLER:
            return out;
    }
    return out;
}

/// Build the post-node transition to `PRESENT_SRC_KHR` for one present target.
///
/// Present is the one layout whose consumer is outside the graph, so its barrier cannot be emitted at the
/// start of a consumer the way every other use's is; `Execute` records it after the node's render pass.
/// The barrier addresses the image's whole mip and array-layer extent, for the same reason every other
/// image barrier does: the graph tracks one layout and one access state per image.
///
/// Free and device-free like `DeriveBarrierMasks`, so the range it covers can be asserted without a device.
///
/// @param image       The present target's image, or a sentinel in a device-free test.
/// @param aspect      Aspect mask for the image's format.
/// @param mipLevels   Mip level count the image was created with; at least 1.
/// @param arrayLayers Array layer count the image was created with; at least 1.
/// @return The barrier from `COLOR_ATTACHMENT_OPTIMAL` to `PRESENT_SRC_KHR`: source
///         `COLOR_ATTACHMENT_OUTPUT`/`COLOR_ATTACHMENT_WRITE` and an empty destination scope, because present
///         reads through no pipeline.
/// @throws std::runtime_error if `mipLevels` or `arrayLayers` is 0.
inline VkImageMemoryBarrier2 DerivePresentTransitionBarrier(VkImage image, VkImageAspectFlags aspect,
                                                            uint32_t mipLevels, uint32_t arrayLayers)
{
    VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    // Present does not read through a pipeline, so it has no stage or access of its own.
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
    barrier.dstAccessMask = 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = WholeImageSubresourceRange(aspect, mipLevels, arrayLayers);
    return barrier;
}

/// Record a CPU node's writes in the access state.
///
/// A CPU node runs host-side and has no command buffer, so its writes are host writes: the resource is marked as
/// written by the host and *unseen*, which makes the next GPU use derive its source scope from `HOST` rather than
/// from whatever the previous GPU use left behind (#152). Free and device-free so the transition is assertable -
/// the loop used to be three lines inline in `Execute`, where deleting the flag left the suite green (#155).
///
/// An aliasing hand-over source seeded on the resource is deliberately left in place: the first GPU use still
/// has to wait for the previous slot occupant as well as for the host write.
///
/// @param uses   The CPU node's uses, in declaration order.
/// @param states The recorded access state per resource, updated in place.
inline void ApplyHostWrites(const std::vector<ResolvedResourceUse>& uses,
                            std::unordered_map<ResourceHandle, BarrierPriorState>& states)
{
    for (const auto& use : uses)
    {
        if (!IsWrite(use.io)) continue;
        BarrierPriorState& state = states[use.handle];
        state.bWrittenByHost = true;
        state.bSeen = false;
        // The host write is the pending writer: the first GPU use takes the `bWrittenByHost` branch, and a
        // later reader after that first use still needs a barrier whose source names the host. Prior GPU
        // history belongs to content the host write has just overwritten.
        state.writerStages = VK_PIPELINE_STAGE_2_HOST_BIT;
        state.writerAccess = VK_ACCESS_2_HOST_WRITE_BIT;
        state.readerStages = VK_PIPELINE_STAGE_2_NONE;
        state.readerAccess = 0;
        state.performedStages = VK_PIPELINE_STAGE_2_NONE;
        state.performedAccess = 0;
    }
}

/// Seed the aliasing hand-over source for a resource whose bytes a previous slot member occupied.
///
/// The source is the previous occupant's last-use scope. It is used only for this resource's first GPU use -
/// `RecordAccess` clears it after that barrier - and it never marks the resource seen or changes `lastLayout`,
/// so a fresh image still transitions from its own `UNDEFINED` layout rather than inheriting the old
/// occupant's (#366). Free and device-free so the derivation can be asserted without a device.
///
/// @param state  The access state to seed.
/// @param stages The previous occupant's last-use stages.
/// @param access The previous occupant's last-use access mask.
inline void SeedAliasHandover(BarrierPriorState& state, VkPipelineStageFlags2 stages, VkAccessFlags2 access)
{
    state.aliasStages = stages;
    state.aliasAccess = access;
}

/// Seed the access state for an imported image whose layout the caller stated at `ImportResource`.
///
/// An imported image's content predates the execution, so its first GPU use must not transition it out of
/// `VK_IMAGE_LAYOUT_UNDEFINED` - that transition discards the content the caller is handing the graph. The
/// seed makes `DeriveBarrierMasks` use the stated layout as the first barrier's old layout instead.
///
/// The source *access* is empty and the source *stages* are `ALL_COMMANDS`: the writes happened outside this
/// execution, so nothing here can name their scope. The caller's external wait (a semaphore or fence) is
/// what orders those writes, and this barrier only changes the layout when one is needed. `lastIo` is READ
/// so the first use is judged on its own access/layout, not against a fabricated write.
///
/// @param state         The access state to seed.
/// @param currentLayout The layout the image is in when the execution begins; not `UNDEFINED`.
inline void SeedImportedImageLayout(BarrierPriorState& state, VkImageLayout currentLayout)
{
    state.bSeen = true;
    state.lastAccess = 0;
    state.lastStages = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    state.lastLayout = currentLayout;
    state.lastIo = ResourceIOType::READ;
    state.bWrittenByHost = false;
    state.pendingAcquireFamily = -1;
    // The content predates the execution, so treat its producer as a pending write whose availability the
    // caller's external wait supplied: every reader gets a barrier sourced from ALL_COMMANDS/0, and the
    // stated layout is the first barrier's old layout.
    state.writerStages = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    state.writerAccess = 0;
    state.readerStages = VK_PIPELINE_STAGE_2_NONE;
    state.readerAccess = 0;
    state.performedStages = VK_PIPELINE_STAGE_2_NONE;
    state.performedAccess = 0;
}

/// Record a use as the resource's new prior state.
///
/// The stages are stored **filtered**, with the same set the barrier used. Storing the raw table stages would
/// put a bit the device does not enable into the next barrier's source scope - a release barrier that names
/// `RAY_TRACING_SHADER` on a build without ray tracing, which is the VUID class the filter exists to prevent.
/// An aliasing hand-over source seeded for the resource is consumed and cleared: it belongs to the first
/// barrier only.
///
/// @param prior           The state to update.
/// @param use             The use just recorded.
/// @param supportedStages Stage bits this device enables; the default keeps everything, for tests and for
///                        callers that have no device.
/// @return The state the next barrier for this resource is derived from.
inline BarrierPriorState RecordAccess(BarrierPriorState prior, const ResolvedResourceUse& use,
                                      VkPipelineStageFlags2 supportedStages = ~VkPipelineStageFlags2{0})
{
    const VkPipelineStageFlags2 stages = use.stages & supportedStages;

    // A use that consumes a pending acquire starts a new history on the consumer family: the producer's
    // accesses were handed over by the release/acquire pair, and this family's release barrier must cover
    // only what happened here.
    const bool bConsumedAcquire = prior.pendingAcquireFamily >= 0;
    if (bConsumedAcquire)
    {
        prior.writerStages = VK_PIPELINE_STAGE_2_NONE;
        prior.writerAccess = 0;
        prior.readerStages = VK_PIPELINE_STAGE_2_NONE;
        prior.readerAccess = 0;
        prior.performedStages = VK_PIPELINE_STAGE_2_NONE;
        prior.performedAccess = 0;
    }

    prior.bSeen = true;
    prior.lastAccess = use.access;
    prior.lastStages = stages;
    prior.lastLayout = use.imageLayout;
    prior.lastIo = use.io;
    prior.bWrittenByHost = false;
    prior.pendingAcquireFamily = -1;

    // A release barrier's source scope is the queue-family accesses only: a cross-family barrier must not name
    // the HOST stage or HOST access (VUID-VkBufferMemoryBarrier2-srcStageMask-03851 / -srcAccessMask-03917).
    // A host write is ordered by queue submission and by the in-family barrier before the next device use.
    prior.performedStages |= stages & ~kHostStageBits;
    prior.performedAccess |= use.access & ~kHostAccessBits;

    if (IsWrite(use.io))
    {
        // The new write is the availability source for readers, and this barrier's first scope already
        // covered every prior reader; the reader union starts again from this write.
        prior.writerStages = stages;
        prior.writerAccess = use.access;
        prior.readerStages = VK_PIPELINE_STAGE_2_NONE;
        prior.readerAccess = 0;
    }
    else
    {
        // A reader joins the union since the last write. The pending writer (if any) stays the availability
        // source; the union is the WAR/layout-ordering source for the next write or transition.
        if (bConsumedAcquire)
        {
            // The write whose content this reader consumed came through the acquire, not from this family.
            // Keep it as the pending writer, with the imported seed's ALL_COMMANDS/0 marker, so every later
            // reader on this family still gets a barrier whose source names that content (#344).
            prior.writerStages = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            prior.writerAccess = 0;
        }
        prior.readerStages |= stages;
        prior.readerAccess |= use.access;
    }
    // The hand-over dependency was expressed in this use's barrier; later uses source from this resource's own
    // history. Clearing it is also what makes a hand-built state with only the alias fields a one-use seed.
    prior.aliasStages = VK_PIPELINE_STAGE_2_NONE;
    prior.aliasAccess = 0;
    return prior;
}
/// The barriers one node's uses add up to.
struct BarrierBatch
{
    std::vector<VkImageMemoryBarrier2> images;    ///< Image barriers, one per use that needs one.
    std::vector<VkBufferMemoryBarrier2> buffers;  ///< Buffer and acceleration-structure barriers.
    std::optional<VkMemoryBarrier2> memory;       ///< The merged in-family acceleration-structure barrier.
};

/// What a use needs to address its resource. The graph resolves the handle; a test supplies sentinels.
struct BarrierTarget
{
    VkImage image = VK_NULL_HANDLE;                         ///< Set for an image use.
    VkBuffer buffer = VK_NULL_HANDLE;                       ///< Set for a buffer, or an AS's backing buffer.
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;  ///< Set for an image use.
    uint32_t mipLevels = 1;                                 ///< Mip level count for an image use.
    uint32_t arrayLayers = 1;                               ///< Array layer count for an image use.
};

/// Receives each use's barriers as they are derived, with the resource name they belong to.
///
/// The batch keeps no names - a `VkImageMemoryBarrier2` addresses a handle, not a name - so anything that needs to
/// say *which resource* a barrier is for (a trace, a diagnostic) has to be told where the decision is made, rather
/// than reconstructing it afterwards from the batch order. That reconstruction is exactly the fragile step #160
/// removed from barrier assembly, and there is no reason to reintroduce it one layer up.
///
/// A pointer rather than a `std::function` so that "no observer" costs one null check per use and no allocation,
/// which matters because this runs per node per execution.
class BarrierObserver
{
public:
    /// @brief Required for correct destruction through the interface pointer.
    virtual ~BarrierObserver() = default;
    /// @param handle   Resource the barriers address.
    /// @param barriers The barriers derived for that use, already resolved.
    virtual void OnUseBarriers(const ResourceHandle& handle, const UseBarriers& barriers) = 0;
};

/// Build the barriers a node's uses need, and advance the recorded access state.
///
/// This is the whole of `RecordBarriers` except resolving the handles and calling `vkCmdPipelineBarrier2` - so
/// the assembly is observable without a device, which is what #160 asked for: dropping an append used to leave the
/// suite green, because nothing looked at the batch that was about to be recorded.
///
/// @tparam ResolveTarget Callable `BarrierTarget(const ResourceHandle&)`; the graph passes a resolver over the
///         resource table, a test passes one returning sentinel handles.
/// @param uses            The node's uses, in declaration order.
/// @param states          The recorded access state per resource, updated in place.
/// @param queueFamily     Queue family the node is being recorded on.
/// @param supportedStages Stage bits this device enables.
/// @param resolveTarget   Maps a handle to the handles its barrier addresses.
/// @param pObserver       Optional observer told about each use's barriers, with the resource name they belong to.
/// @return The barriers, with one memory barrier carrying the union of the in-family AS uses.
template <typename ResolveTarget>
BarrierBatch DeriveBarrierBatch(const std::vector<ResolvedResourceUse>& uses,
                                std::unordered_map<ResourceHandle, BarrierPriorState>& states, uint32_t queueFamily,
                                VkPipelineStageFlags2 supportedStages, ResolveTarget resolveTarget,
                                BarrierObserver* pObserver = nullptr)
{
    BarrierBatch batch;

    for (const auto& use : uses)
    {
        BarrierPriorState& prior = states[use.handle];
        const BarrierMasks masks = DeriveBarrierMasks(prior, use, queueFamily, supportedStages);

        if (masks.bNeeded)
        {
            const BarrierTarget target = resolveTarget(use.handle);
            const UseBarriers useBarriers = DeriveUseBarriers(use, masks, target.image, target.buffer, target.aspect,
                                                              target.mipLevels, target.arrayLayers);

            // Reported before being merged into the batch: the batch has no names and the memory barrier is a
            // union, so a consumer that wants "this resource needed this barrier" has to be told here.
            if (pObserver != nullptr)
            {
                pObserver->OnUseBarriers(use.handle, useBarriers);
            }

            batch.images.insert(batch.images.end(), useBarriers.barriers.images.begin(),
                                useBarriers.barriers.images.end());
            batch.buffers.insert(batch.buffers.end(), useBarriers.barriers.buffers.begin(),
                                 useBarriers.barriers.buffers.end());

            if (useBarriers.memory.has_value())
            {
                // One memory barrier per batch carries the union: it is device-wide already, so merging changes
                // nothing it orders.
                if (!batch.memory.has_value())
                {
                    batch.memory = VkMemoryBarrier2{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                }
                batch.memory->srcStageMask |= useBarriers.memory->srcStageMask;
                batch.memory->srcAccessMask |= useBarriers.memory->srcAccessMask;
                batch.memory->dstStageMask |= useBarriers.memory->dstStageMask;
                batch.memory->dstAccessMask |= useBarriers.memory->dstAccessMask;
            }
        }

        prior = RecordAccess(prior, use, supportedStages);
    }

    return batch;
}

}  // namespace Muyo::RenderGraph
