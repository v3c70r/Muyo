#pragma once
/// @file
/// @brief A node's declared use of a resource: `ResourceUse`, its IO type, and the names diagnostics print
///        (RenderGraph).

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>

#include "RenderGraphResourceHandle.h"
#include "vulkan/vulkan_core.h"

namespace Muyo::RenderGraph
{
/// Which executor / queue a node runs on. CPU is treated as a queue inside the graph.
///
/// A node with `QueueType::COMPUTE` **and** `RenderGraphNodeCreateInfo::async` set may be run
/// concurrently with the graphics queue; every other value is recorded on the graphics queue.
enum class QueueType : uint8_t
{
    GRAPHICS,  ///< Graphics queue.
    COMPUTE,   ///< Compute queue (async only when the node opts in).
    /// Transfer work. Runs on the device's selected transfer-capable queue (RADV family 1 queue 1, or a
    /// transfer-only family where one exists) and falls back to the graphics queue when the device has no
    /// asynchronous transfer queue. The resolved key a segment carries is still `COPY`; a fallback COPY
    /// node is scheduled under the `GRAPHICS` key and merges with graphics segments.
    COPY,
    RAY_TRACING,  ///< Ray tracing pipeline, dispatched on the graphics queue.
    CPU,          ///< Host-side node, executed inline while the graph runs.
    COUNT         ///< Number of queue types; not a valid value.
};

/// The concrete Vulkan object kind behind a resource handle.
enum class ResourceKind : uint8_t
{
    IMAGE,                   ///< A `VkImage` (render target / storage image).
    BUFFER,                  ///< A `VkBuffer`.
    ACCELERATION_STRUCTURE,  ///< A `VkAccelerationStructureKHR` (e.g. a TLAS).
    SAMPLER                  ///< A `VkSampler`.
};

/// Whether a node reads or writes a resource. Drives barrier generation.
enum class ResourceIOType : uint8_t
{
    READ,            ///< Read-only access.
    WRITE,           ///< Written by a shader (a storage buffer store, an attachment write).
    READ_WRITE,      ///< Read and write (e.g. an atomic counter).
    TRANSFER_WRITE,  ///< Written by a transfer operation (e.g. `vkCmdCopyBuffer`).
    /// Written by the **host** through a mapping, for example `BufferResource::SetData` or `Map()`/`memcpy`.
    ///
    /// Distinct from `WRITE` because the barrier has to be: a host write's source scope is
    /// `HOST`/`HOST_WRITE`, and a shader write's is the shader stages. Declaring one as the other leaves the
    /// barrier ordering a write that never happened - and the graph cannot infer it from the node's queue
    /// type, because a GPU node that maps a buffer is a documented pattern (`EnsureMappingsReleased` guards
    /// it). See #152.
    HOST_WRITE,
};

/// The semantic role of a resource within a node.
///
/// Together with `ResourceIOType` this selects a `UsagePolicy` (barrier stage/access/layout), and
/// for graphics nodes it also determines how the resource is bound (attachment, vertex buffer...).
enum class ResourceUsage : uint8_t
{
    // Images
    SAMPLED,                   ///< Sampled texture.
    STORAGE_IMAGE,             ///< Read/write storage image.
    COLOR_ATTACHMENT,          ///< Color render target.
    DEPTH_STENCIL_ATTACHMENT,  ///< Depth/stencil render target.
    INPUT_ATTACHMENT,          ///< Input attachment read.
                       /// Single-sampled target of a multisample resolve. A use with this role is the `target` of
                       /// exactly one `ResolveAttachment` on its node and must be declared `WRITE`; the graph validates
                       /// it against the source's sample count (source multisampled, target single-sampled), format,
                       /// extent and attachment usage, sets `VkRenderingAttachmentInfo::resolveImageView` and
                       /// `resolveImageLayout` on the source attachment, and tracks the target's write. A
                       /// `RESOLVE_ATTACHMENT` use with no pairing is rejected by name.
    RESOLVE_ATTACHMENT,
    PRESENT,  ///< Final image an external consumer (the presentation engine) reads.

    // Buffers
    UNIFORM_BUFFER,       ///< Uniform buffer.
    STORAGE_BUFFER,       ///< Storage buffer.
    VERTEX_BUFFER,        ///< Vertex buffer.
    INDEX_BUFFER,         ///< Index buffer.
    INDIRECT_BUFFER,      ///< Indirect draw/dispatch buffer.
    DRAW_COMMAND_BUFFER,  ///< Draw/draw-count command buffer (written by compute, read by draws).

    // Transfer / clear
    /// Copy source (`vkCmdCopyImageToBuffer`, `vkCmdCopyBufferToImage`, `vkCmdCopyBuffer`...).
    /// Images are moved to `VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL`.
    TRANSFER_SOURCE,
    /// Copy, upload, clear or fill destination (`vkCmdCopy*`, `vkCmdClear*Image`, `vkCmdFillBuffer`).
    ///
    /// One role covers all four because the barrier they need is the same one: the transfer stage,
    /// `VK_ACCESS_2_TRANSFER_WRITE_BIT`, and `VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL` for an image - a
    /// clear is a transfer write in the specification's own terms, not a colour-attachment one. Which
    /// command the node records is its own business; the graph only needs the access.
    TRANSFER_DEST,

    // RT / Mesh / Work Graph
    ACCEL_STRUCTURE,  ///< Top-level acceleration structure (TLAS).
    TASK_PAYLOAD,     ///< Mesh shader task payload.
    MESH_PAYLOAD,     ///< Mesh shader output payload.
    WORKGRAPH_NODE,   ///< GPU work graph node record.

    // Special
    PUSH_CONSTANTS,  ///< Push constants (not resolved as a resource).
};

/// Monotonic version counter used to track resource writes across nodes.
using ResourceVersion = uint64_t;

/// @param io An IO type.
/// @return Whether the access writes the resource.
///
/// One place instead of five: every check that asks "is this a write" has to answer the same way, and adding
/// `HOST_WRITE` (#152) is the demonstration - the transient-lifetime validation counted writes by listing the
/// enumerators, so a host write stopped being a write the moment a new one appeared.
constexpr bool IsWrite(ResourceIOType io) { return io != ResourceIOType::READ; }

/// Names an IO type, for diagnostics.
/// @param io The IO type to name.
/// @return The name used in diagnostics.
///
/// A switch with no default on purpose: adding a value becomes a warning here rather than a message
/// that prints a number.
constexpr const char* NameOf(ResourceIOType io)
{
    switch (io)
    {
        case ResourceIOType::READ:
            return "READ";
        case ResourceIOType::WRITE:
            return "WRITE";
        case ResourceIOType::READ_WRITE:
            return "READ_WRITE";
        case ResourceIOType::TRANSFER_WRITE:
            return "TRANSFER_WRITE";
        case ResourceIOType::HOST_WRITE:
            return "HOST_WRITE";
    }
    return "(unknown IO type)";
}

/// Names a resource kind, for diagnostics.
/// @param kind A resource kind.
/// @return Its lower-case name, for diagnostics.
///
/// An overload of `NameOf` rather than a second `NameOfKind`, because every diagnostic that names a kind wants
/// the same word and the existing overloads already cover a usage and an IO type.
inline const char* NameOf(ResourceKind kind)
{
    switch (kind)
    {
        case ResourceKind::IMAGE:
            return "image";
        case ResourceKind::BUFFER:
            return "buffer";
        case ResourceKind::ACCELERATION_STRUCTURE:
            return "acceleration structure";
        case ResourceKind::SAMPLER:
            return "sampler";
    }
    return "(unknown kind)";
}

/// Names a resource usage, for diagnostics.
/// @param usage The usage to name.
/// @return The name used in diagnostics.
constexpr const char* NameOf(ResourceUsage usage)
{
    switch (usage)
    {
        case ResourceUsage::SAMPLED:
            return "SAMPLED";
        case ResourceUsage::STORAGE_IMAGE:
            return "STORAGE_IMAGE";
        case ResourceUsage::COLOR_ATTACHMENT:
            return "COLOR_ATTACHMENT";
        case ResourceUsage::DEPTH_STENCIL_ATTACHMENT:
            return "DEPTH_STENCIL_ATTACHMENT";
        case ResourceUsage::INPUT_ATTACHMENT:
            return "INPUT_ATTACHMENT";
        case ResourceUsage::RESOLVE_ATTACHMENT:
            return "RESOLVE_ATTACHMENT";
        case ResourceUsage::PRESENT:
            return "PRESENT";
        case ResourceUsage::UNIFORM_BUFFER:
            return "UNIFORM_BUFFER";
        case ResourceUsage::STORAGE_BUFFER:
            return "STORAGE_BUFFER";
        case ResourceUsage::VERTEX_BUFFER:
            return "VERTEX_BUFFER";
        case ResourceUsage::INDEX_BUFFER:
            return "INDEX_BUFFER";
        case ResourceUsage::INDIRECT_BUFFER:
            return "INDIRECT_BUFFER";
        case ResourceUsage::DRAW_COMMAND_BUFFER:
            return "DRAW_COMMAND_BUFFER";
        case ResourceUsage::TRANSFER_SOURCE:
            return "TRANSFER_SOURCE";
        case ResourceUsage::TRANSFER_DEST:
            return "TRANSFER_DEST";
        case ResourceUsage::ACCEL_STRUCTURE:
            return "ACCEL_STRUCTURE";
        case ResourceUsage::TASK_PAYLOAD:
            return "TASK_PAYLOAD";
        case ResourceUsage::MESH_PAYLOAD:
            return "MESH_PAYLOAD";
        case ResourceUsage::WORKGRAPH_NODE:
            return "WORKGRAPH_NODE";
        case ResourceUsage::PUSH_CONSTANTS:
            return "PUSH_CONSTANTS";
    }
    return "(unknown usage)";
}

/// A byte range inside a buffer resource - a view of part of it.
///
/// Declared on a `ResourceUse` to bind only `[offset, offset + size)`, which is what one tensor of a
/// packed weights buffer or a row of a KV cache needs. Without it the whole buffer is bound, which is
/// what every existing caller gets.
///
/// The range is resolved and validated at `Build()` against the buffer's size, this device's
/// descriptor-offset alignment and the device's descriptor range limit, and is written into the heap
/// descriptor once, so changing it means rebuilding the graph. A base that is only known per execution is
/// a different mechanism, not a different value of this one - see issue #81.
struct BufferRange
{
    uint64_t offset = 0;  ///< Byte offset from the start of the buffer.
    uint64_t size = 0;    ///< Byte length of the range. Must not be zero.
};

/// Validate a declared byte range against the buffer it addresses and a device alignment limit.
///
/// Free, and taking the alignment as an argument, for two reasons. It has to be callable from both
/// places a buffer is bound into a descriptor, which are different classes. And the failure modes are
/// worth testing on any machine: how much alignment a driver demands is a property of *that* device
/// (`minStorageBufferOffsetAlignment` may be far larger than the 4 bytes this machine requires), while
/// a free function with the limit passed in tests the rule without needing the device that exhibits
/// it.
///
/// Both checks exist because neither is caught where the mistake is made: an out-of-range range reads
/// or writes the wrong bytes, and a misaligned one is a validation error at bind time, far from the
/// line that declared it.
///
/// @param nodeName          Node that declared the range; named in the message.
/// @param handle            Buffer handle; named in the message.
/// @param range             The declared range.
/// @param bufferSize        Size of the addressed buffer, in bytes.
/// @param requiredAlignment Device limit for the binding's descriptor type. 1 disables the check.
/// @throws std::runtime_error if the range is zero-sized, out of bounds, or misaligned.
inline void ValidateBufferRange(const ResourceHandle& nodeName, const ResourceHandle& handle, const BufferRange& range,
                                uint64_t bufferSize, uint64_t requiredAlignment)
{
    if (range.size == 0)
    {
        throw std::runtime_error("Node '" + nodeName + "' binds buffer '" + handle +
                                 "' with a zero-sized range. Leave bufferRange unset to bind the whole buffer.");
    }
    if (range.offset > bufferSize || range.size > bufferSize - range.offset)
    {
        throw std::runtime_error("Node '" + nodeName + "' binds buffer '" + handle + "' at [" +
                                 std::to_string(range.offset) + ", " + std::to_string(range.offset + range.size) +
                                 ") which is outside the buffer's " + std::to_string(bufferSize) + " bytes.");
    }
    if (requiredAlignment > 1 && (range.offset % requiredAlignment) != 0)
    {
        throw std::runtime_error("Node '" + nodeName + "' binds buffer '" + handle + "' at offset " +
                                 std::to_string(range.offset) + ", which is not a multiple of this device's " +
                                 std::to_string(requiredAlignment) +
                                 "-byte descriptor offset alignment for that descriptor type.");
    }
}

/// A mip-level and array-layer rectangle within an image resource.
///
/// Attach one to `ResourceUse::imageRange` to make a use address only part of an image - sampling one mip
/// while another is uploaded, attaching one layer of a 2D array, or transitioning a subresource range. The
/// aspect is implied by the image's format rather than stated here: a colour image uses the colour aspect and
/// a depth/stencil image moves its depth and stencil aspects together, including under
/// `separateDepthStencilLayouts`, where the graph still uses combined depth/stencil layouts and barriers.
///
/// An absent range addresses the whole image, which keeps every whole-image declaration working unchanged.
struct ImageSubresourceRange
{
    uint32_t baseMip = 0;     ///< First mip level covered; 0 is the largest level.
    uint32_t mipCount = 1;    ///< Number of mip levels covered; at least 1.
    uint32_t baseLayer = 0;   ///< First array layer covered.
    uint32_t layerCount = 1;  ///< Number of array layers covered; at least 1.
};

/// Validate a declared image subresource range against the image's mip-level and array-layer counts.
///
/// Free and device-free, like `ValidateBufferRange`, so the bounds rule is testable on any machine. Called
/// from `AddNode()` at the declaration, and again at `Build()` and `Execute()` against the counts the
/// resource, or a re-pointed import, currently reports.
///
/// @param nodeName    Node that declared the range; named in the message.
/// @param handle      Image handle; named in the message.
/// @param range       The declared range.
/// @param mipLevels   Mip level count the image was created with; at least 1.
/// @param arrayLayers Array layer count the image was created with; at least 1.
/// @throws std::runtime_error if the range covers no mip levels or array layers, or extends past the image's
///         mip-level or array-layer count.
inline void ValidateImageSubresourceRange(const ResourceHandle& nodeName, const ResourceHandle& handle,
                                          const ImageSubresourceRange& range, uint32_t mipLevels, uint32_t arrayLayers)
{
    if (range.mipCount == 0 || range.layerCount == 0)
    {
        throw std::runtime_error("Node '" + nodeName + "' binds image '" + handle +
                                 "' with an empty imageRange: mipCount " + std::to_string(range.mipCount) +
                                 " and layerCount " + std::to_string(range.layerCount) +
                                 ". Both must be at least 1; leave imageRange unset to address the whole image.");
    }
    const uint64_t nBaseMip = range.baseMip;
    const uint64_t nMipEnd = nBaseMip + range.mipCount;
    const uint64_t nBaseLayer = range.baseLayer;
    const uint64_t nLayerEnd = nBaseLayer + range.layerCount;
    if (nBaseMip >= mipLevels || nMipEnd > mipLevels || nBaseLayer >= arrayLayers || nLayerEnd > arrayLayers)
    {
        throw std::runtime_error("Node '" + nodeName + "' binds image '" + handle + "' with imageRange mips [" +
                                 std::to_string(nBaseMip) + ", " + std::to_string(nMipEnd) + ") and layers [" +
                                 std::to_string(nBaseLayer) + ", " + std::to_string(nLayerEnd) +
                                 "), which is outside the image's " + std::to_string(mipLevels) + " mip level(s) and " +
                                 std::to_string(arrayLayers) + " array layer(s).");
    }
}

/// How a graphics node's multisample resolve combines the samples of its source attachment.
///
/// The graph maps this to `VkResolveModeFlagBits`. A colour source accepts only `AVERAGE` (non-integer colour
/// formats) or `SAMPLE_ZERO` (integer colour formats); a depth/stencil source accepts any mode the device
/// reports in `VkPhysicalDeviceDepthStencilResolveProperties::supportedDepthResolveModes` or
/// `supportedStencilResolveModes`. `MIN` and `MAX` are depth/stencil modes and are rejected for colour by name.
enum class ResolveMode : uint8_t
{
    NONE,         ///< No resolve; legal only for one aspect of a combined depth/stencil source.
    SAMPLE_ZERO,  ///< The resolved value is sample 0; the only colour mode for an integer format.
    AVERAGE,      ///< The average of all samples; the only colour mode for a non-integer format.
    MIN,          ///< The minimum sample value; depth/stencil only.
    MAX,          ///< The maximum sample value; depth/stencil only.
    COUNT         ///< Number of values; not a valid value, only the bound for the conversion table.
};

/// Names a resolve mode, for diagnostics.
/// @param mode The resolve mode to name.
/// @return The name used in diagnostics.
constexpr const char* NameOf(ResolveMode mode)
{
    switch (mode)
    {
        case ResolveMode::NONE:
            return "NONE";
        case ResolveMode::SAMPLE_ZERO:
            return "SAMPLE_ZERO";
        case ResolveMode::AVERAGE:
            return "AVERAGE";
        case ResolveMode::MIN:
            return "MIN";
        case ResolveMode::MAX:
            return "MAX";
        case ResolveMode::COUNT:
            return "(invalid resolve mode)";
    }
    return "(unknown resolve mode)";
}

/// Maps a `ResolveMode` to the Vulkan resolve-mode bit it names.
/// @param mode The graph's resolve mode.
/// @return The `VkResolveModeFlagBits` for that mode.
/// @throws std::invalid_argument when `mode` is not one of the enumerators.
constexpr VkResolveModeFlagBits ToVkResolveMode(ResolveMode mode)
{
    switch (mode)
    {
        case ResolveMode::NONE:
            return VK_RESOLVE_MODE_NONE;
        case ResolveMode::SAMPLE_ZERO:
            return VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        case ResolveMode::AVERAGE:
            return VK_RESOLVE_MODE_AVERAGE_BIT;
        case ResolveMode::MIN:
            return VK_RESOLVE_MODE_MIN_BIT;
        case ResolveMode::MAX:
            return VK_RESOLVE_MODE_MAX_BIT;
        case ResolveMode::COUNT:
            break;
    }
    throw std::invalid_argument("ResolveMode value " + std::to_string(static_cast<int>(mode)) +
                                " is not one of its enumerators, so it has no Vulkan mapping.");
}

/// A node's declaration that it uses a resource (the interface passed to RenderGraphBuilder).
struct ResourceUse
{
    ResourceHandle handle;  ///< Name of the resource.
    ResourceIOType io;      ///< Read / write / read-write.
    ResourceUsage usage;    ///< Semantic role.
    ResourceKind kind;      ///< Concrete resource kind.
    /// Optional byte range of a buffer resource to bind. Absent binds the whole buffer.
    std::optional<BufferRange> bufferRange = std::nullopt;
    /// Optional mip-level and array-layer rectangle of an image resource to address. Absent addresses the
    /// whole image. Validated against the declared or imported counts at `AddNode()`, `Build()` and
    /// `Execute()`; setting it on a non-image is rejected. A rendered attachment with an explicit range
    /// attaches a per-use view of that single mip and single layer (graph-owned images only); an imported
    /// image still needs a single-mip, single-layer attachment.
    std::optional<ImageSubresourceRange> imageRange = std::nullopt;
};

/// One multisample resolve a graphics node performs in its dynamic-rendering instance.
///
/// `source` names the node's multisampled `COLOR_ATTACHMENT`, `PRESENT` or `DEPTH_STENCIL_ATTACHMENT` use;
/// `target` names its single-sampled `RESOLVE_ATTACHMENT` use. Both are ordinary `resourceUses` entries, so
/// their barriers, lifetimes and queue transfers come from the same machinery as every other use; the graph
/// sets `VkRenderingAttachmentInfo::resolveMode`, `resolveImageView` and `resolveImageLayout` on the source
/// attachment from this pairing.
///
/// A colour source resolves with `mode` only (`stencilMode` must be `NONE`): `AVERAGE` for a non-integer
/// colour format or `SAMPLE_ZERO` for an integer one (`VUID-VkRenderingAttachmentInfo-imageView-06129` and
/// `-06130`). A depth-only source resolves with `mode` from the device's `supportedDepthResolveModes` and must
/// leave `stencilMode` as `NONE`. A combined depth/stencil source resolves with `mode` for depth and/or
/// `stencilMode` for stencil; the device's `independentResolve` and `independentResolveNone` properties decide
/// whether the two aspects may use different or partially empty modes (`VUID-VkRenderingInfo-pDepthAttachment-06104`
/// and `-06105`).
struct ResolveAttachment
{
    ResourceHandle source;  ///< Multisampled rendered attachment use on this node.
    ResourceHandle target;  ///< Single-sampled resolve target use on this node; `RESOLVE_ATTACHMENT`, `WRITE`.
    ResolveMode mode = ResolveMode::AVERAGE;  ///< Colour resolve mode, or the depth resolve mode for a depth source.
    ResolveMode stencilMode = ResolveMode::NONE;  ///< Stencil resolve mode for a combined depth/stencil source.
};

/// A `ResourceUse` after the graph has resolved it to concrete barrier state.
///
/// Produced by `ResolveResourceUse()`; mostly consumed internally by `RenderGraphBuilder`.
struct ResolvedResourceUse
{
    ResourceHandle handle;        ///< Name of the resource.
    ResourceVersion version = 0;  ///< Write version this use refers to.

    ResourceKind kind;  ///< Concrete resource kind.

    ResourceIOType io;    ///< Read / write / read-write.
    ResourceUsage usage;  ///< Semantic role.

    VkPipelineStageFlags2 stages;  ///< Pipeline stages that access the resource.
    VkAccessFlags2 access;         ///< Access mask for the resource.

    // Optional, depends on kind
    VkImageLayout imageLayout;  ///< Image layout (images only).
    VkFormat format;            ///< Optional format (validation / pipeline creation).
    VkExtent3D extent;          ///< Optional extent (validation / trace dispatch).
    /// Image sample count, for images; `VK_SAMPLE_COUNT_1_BIT` for everything else. Used to match the
    /// graphics pipeline's `PSODesc::multisampleState.sampleCount` and to validate a resolve pairing.
    VkSampleCountFlagBits sampleCount = VK_SAMPLE_COUNT_1_BIT;

    /// Byte range of a buffer resource bound by the heap descriptor, carried through from the
    /// declaration. The barrier path deliberately ignores it - a range is a *binding* claim, not a
    /// claim that two uses touch disjoint bytes, so hazards stay per-resource and conservative.
    std::optional<BufferRange> bufferRange = std::nullopt;
    /// Mip-level and array-layer rectangle of an image resource, carried through from the declaration.
    /// Unlike `bufferRange`, the barrier path *does* track state per subresource for it: uses that address
    /// disjoint mip/layer rectangles do not order each other, and adjacent subresources in the same state
    /// coalesce into one barrier range. A whole-image fallback applies where disjoint tracking is unsafe;
    /// `docs/RenderGraph.md`, "Image subresource ranges", lists the rules.
    std::optional<ImageSubresourceRange> imageRange = std::nullopt;
};

}  // namespace Muyo::RenderGraph
