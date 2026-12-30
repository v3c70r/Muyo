#pragma once
// Internal to muyo_rg: implementation detail, not part of the public surface. See docs/RenderGraph.md.
#include <vulkan/vulkan.h>

#include <stdexcept>

#include "RenderGraphNodeResource.h"
#include "RenderGraphResources.h"
//// ResourceUse public interface
// struct ResourceUse
//{
//     ResourceHandle handle;
//     ResourceIOType io;
//     ResourceUsage usage;
// };
//// Resolved ResourceUse used within RenderGraph
// struct ResolvedResourceUse
//{
//     ResourceHandle handle;
//     ResourceVersion version = 0;
//
//     ResourceKind kind;
//
//     ResourceIOType io;    // read / write / rw
//     ResourceUsage usage;  // semantic role
//
//     VkPipelineStageFlags2 stages;
//     VkAccessFlags2 access;
//
//     // Optional, depends on kind
//     VkImageLayout imageLayout;  // if image
//     VkFormat format;            // optional validation
//     VkExtent3D extent;          // optional
// };

namespace Muyo::RenderGraph
{
/// @param format An image format.
/// @return True when the format has a depth or stencil aspect.
inline bool IsDepthStencilFormat(VkFormat format)
{
    switch (format)
    {
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return true;
        default:
            return false;
    }
}

/// @param format An image format.
/// @return True when the format carries a stencil aspect.
inline bool HasStencilAspect(VkFormat format)
{
    switch (format)
    {
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return true;
        default:
            return false;
    }
}

/// @param format An image format.
/// @return True when the format's components are integer-typed. A colour resolve on an integer format must use
///         `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT` (`VUID-VkRenderingAttachmentInfo-imageView-06130`); a
///         non-integer colour format must use `VK_RESOLVE_MODE_AVERAGE_BIT` (`-06129`).
inline bool IsIntegerColorFormat(VkFormat format)
{
    switch (format)
    {
        case VK_FORMAT_A2B10G10R10_SINT_PACK32:
        case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        case VK_FORMAT_A2R10G10B10_SINT_PACK32:
        case VK_FORMAT_A2R10G10B10_UINT_PACK32:
        case VK_FORMAT_A8B8G8R8_SINT_PACK32:
        case VK_FORMAT_A8B8G8R8_UINT_PACK32:
        case VK_FORMAT_B8G8R8A8_SINT:
        case VK_FORMAT_B8G8R8A8_UINT:
        case VK_FORMAT_B8G8R8_SINT:
        case VK_FORMAT_B8G8R8_UINT:
        case VK_FORMAT_R10X6G10X6B10X6A10X6_UINT_4PACK16_ARM:
        case VK_FORMAT_R10X6G10X6_UINT_2PACK16_ARM:
        case VK_FORMAT_R10X6_UINT_PACK16_ARM:
        case VK_FORMAT_R12X4G12X4B12X4A12X4_UINT_4PACK16_ARM:
        case VK_FORMAT_R12X4G12X4_UINT_2PACK16_ARM:
        case VK_FORMAT_R12X4_UINT_PACK16_ARM:
        case VK_FORMAT_R14X2G14X2B14X2A14X2_UINT_4PACK16_ARM:
        case VK_FORMAT_R14X2G14X2_UINT_2PACK16_ARM:
        case VK_FORMAT_R14X2_UINT_PACK16_ARM:
        case VK_FORMAT_R16G16B16A16_SINT:
        case VK_FORMAT_R16G16B16A16_UINT:
        case VK_FORMAT_R16G16B16_SINT:
        case VK_FORMAT_R16G16B16_UINT:
        case VK_FORMAT_R16G16_SINT:
        case VK_FORMAT_R16G16_UINT:
        case VK_FORMAT_R16_SINT:
        case VK_FORMAT_R16_UINT:
        case VK_FORMAT_R32G32B32A32_SINT:
        case VK_FORMAT_R32G32B32A32_UINT:
        case VK_FORMAT_R32G32B32_SINT:
        case VK_FORMAT_R32G32B32_UINT:
        case VK_FORMAT_R32G32_SINT:
        case VK_FORMAT_R32G32_UINT:
        case VK_FORMAT_R32_SINT:
        case VK_FORMAT_R32_UINT:
        case VK_FORMAT_R64G64B64A64_SINT:
        case VK_FORMAT_R64G64B64A64_UINT:
        case VK_FORMAT_R64G64B64_SINT:
        case VK_FORMAT_R64G64B64_UINT:
        case VK_FORMAT_R64G64_SINT:
        case VK_FORMAT_R64G64_UINT:
        case VK_FORMAT_R64_SINT:
        case VK_FORMAT_R64_UINT:
        case VK_FORMAT_R8G8B8A8_SINT:
        case VK_FORMAT_R8G8B8A8_UINT:
        case VK_FORMAT_R8G8B8_SINT:
        case VK_FORMAT_R8G8B8_UINT:
        case VK_FORMAT_R8G8_SINT:
        case VK_FORMAT_R8G8_UINT:
        case VK_FORMAT_R8_SINT:
        case VK_FORMAT_R8_UINT:
            return true;
        default:
            return false;
    }
}

/// Lookup key for the barrier policy table.
struct UsageKey
{
    ResourceUsage usage;  ///< Semantic usage.
    ResourceIOType io;    ///< Read/write direction.

    constexpr bool operator==(const UsageKey&) const = default;  ///< Equality for table lookup.
};

/// Barrier policy (stages/access/layout) for a (usage, io) pair.
struct UsagePolicy
{
    VkPipelineStageFlags2 stages;  ///< Destination pipeline stages.
    VkAccessFlags2 access;         ///< Destination access mask.
    VkImageLayout layout;          ///< Target image layout (ignored for buffers / AS / push constants).
};

/// Barrier policy table: maps every supported (`ResourceUsage`, `ResourceIOType`) pair to the
/// pipeline stages, access mask and image layout the graph uses when a node touches it.
///
/// This is the authoritative reference for how the graph synchronises resources; a use with no
/// entry here is rejected by `ResolvePolicy`.
inline constexpr std::pair<UsageKey, UsagePolicy> K_USAGE_POLICIES[] = {
    // ───────────── Images ─────────────
    // Every stage that can sample, not only the ones this engine's shaders happen to use: sampling from a
    // mesh, vertex, geometry or tessellation stage is legal Vulkan, and a read ordered only at the fragment
    // stage is ordered against nothing when it happens earlier. The stages the device does not enable are
    // removed by `VkRenderDevice::EnabledPipelineStages`, so naming them here cannot emit an illegal bit.
    {{ResourceUsage::SAMPLED, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT |
          VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
          VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT |
          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
          VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR,
      VK_ACCESS_2_SHADER_READ_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
    {{ResourceUsage::STORAGE_IMAGE, ResourceIOType::READ_WRITE},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
      VK_IMAGE_LAYOUT_GENERAL}},
    {{ResourceUsage::COLOR_ATTACHMENT, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}},
    {{ResourceUsage::COLOR_ATTACHMENT, ResourceIOType::READ_WRITE},
     {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}},
    {{ResourceUsage::DEPTH_STENCIL_ATTACHMENT, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}},
    // #433: a depth/stencil attachment read and written in one node - a depth test reading the stored
    // value alongside a stencil write, or a preserve-then-write - declares READ_WRITE, the same
    // direction the colour row above covers. Both fragment-test stages and both access bits; the layout
    // is the one the WRITE row already targets.
    {{ResourceUsage::DEPTH_STENCIL_ATTACHMENT, ResourceIOType::READ_WRITE},
     {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
      VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}},
    {{ResourceUsage::INPUT_ATTACHMENT, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}},
    // Fixed-function multisample resolve (colour and depth/stencil alike) executes in COLOR_ATTACHMENT_OUTPUT
    // with COLOR_ATTACHMENT_READ/WRITE access (Vulkan specification, "Render Pass Multisample Resolve
    // Operations"). The layout here is the colour-target layout; `AddNode` moves a depth/stencil resolve
    // target to DEPTH_STENCIL_ATTACHMENT_OPTIMAL, which is the layout its `resolveImageLayout` requires.
    {{ResourceUsage::RESOLVE_ATTACHMENT, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}},
    // Rendered as a colour attachment, then transitioned to PRESENT_SRC after the node by
    // `RecordPresentTransition`: the presentation engine is the consumer and it is not a node, so the
    // barrier cannot be emitted at the start of a consumer the way every other layout is.
    {{ResourceUsage::PRESENT, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}},

    // ───────────── Buffers ─────────────
    {{ResourceUsage::UNIFORM_BUFFER, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_UNIFORM_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // A shader store. `HOST_WRITE` is the host-side write and lives in its own row below; the two are separate
    // because their barriers are, and a node's queue type cannot decide which one a declaration meant (#152).
    {{ResourceUsage::UNIFORM_BUFFER, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::STORAGE_BUFFER, ResourceIOType::READ_WRITE},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
      VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::STORAGE_BUFFER, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // A shader store. `HOST_WRITE` is the host-side write and lives in its own row below; the two are separate
    // because their barriers are, and a node's queue type cannot decide which one a declaration meant (#152).
    {{ResourceUsage::STORAGE_BUFFER, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::VERTEX_BUFFER, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // A shader store. `HOST_WRITE` is the host-side write and lives in its own row below; the two are separate
    // because their barriers are, and a node's queue type cannot decide which one a declaration meant (#152).
    {{ResourceUsage::VERTEX_BUFFER, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::INDEX_BUFFER, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // A shader store. `HOST_WRITE` is the host-side write and lives in its own row below; the two are separate
    // because their barriers are, and a node's queue type cannot decide which one a declaration meant (#152).
    {{ResourceUsage::INDEX_BUFFER, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::INDIRECT_BUFFER, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // A shader store. `HOST_WRITE` is the host-side write and lives in its own row below; the two are separate
    // because their barriers are, and a node's queue type cannot decide which one a declaration meant (#152).
    {{ResourceUsage::INDIRECT_BUFFER, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::UNIFORM_BUFFER, ResourceIOType::HOST_WRITE},
     {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::STORAGE_BUFFER, ResourceIOType::HOST_WRITE},
     {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::VERTEX_BUFFER, ResourceIOType::HOST_WRITE},
     {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::INDEX_BUFFER, ResourceIOType::HOST_WRITE},
     {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::INDIRECT_BUFFER, ResourceIOType::HOST_WRITE},
     {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // ───────────── Draw Command / Indirect Buffers ─────────────
    // The Read case
    {{ResourceUsage::DRAW_COMMAND_BUFFER, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // GPU Write case (e.g., a Compute shader generating draw calls)
    {{ResourceUsage::DRAW_COMMAND_BUFFER, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // GPU read-write case (e.g., an atomic draw/command counter also read by the same pass)
    {{ResourceUsage::DRAW_COMMAND_BUFFER, ResourceIOType::READ_WRITE},
     {VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
      VK_IMAGE_LAYOUT_UNDEFINED}},
    // Transfer/CPU Write case (e.g., vkCmdCopyBuffer or Host mapping)
    {{ResourceUsage::DRAW_COMMAND_BUFFER, ResourceIOType::TRANSFER_WRITE},
     {VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // A CPU node filling the draw list through a mapping - the Mazda scene's fixture does exactly this.
    {{ResourceUsage::DRAW_COMMAND_BUFFER, ResourceIOType::HOST_WRITE},
     {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED}},
    // ───────────── Transfer / clear ─────────────
    // The transfer stage rather than ALL_COMMANDS: a copy or an upload is only ordered against other
    // transfer work and against whatever reads the result, so saying so lets the graph overlap it with a
    // running shader phase instead of stalling both.
    {{ResourceUsage::TRANSFER_SOURCE, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL}},
    // TRANSFER_WRITE and not WRITE: `WRITE` is a shader store in this table and `HOST_WRITE` is a host
    // write, so a copy destination has to say it is a transfer. A clear needs the same access, which is
    // why one role covers it.
    {{ResourceUsage::TRANSFER_DEST, ResourceIOType::TRANSFER_WRITE},
     {VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL}},
    // ───────────── Ray Tracing / Mesh / Work Graph ─────────────
    // The two ACCEL_STRUCTURE rows name the trace/build scopes. `ResolveResourceUse` overrides the read
    // stage per node queue - compute for a ray-query node, the ray-tracing stage for a trace node, the
    // graphics shader stages for a graphics ray-query node - because the legal stage depends on what the
    // node does with the structure (VUIDs 03927/06256). The access masks and the build stage stay here.
    {{ResourceUsage::ACCEL_STRUCTURE, ResourceIOType::READ},
     {VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR,
      VK_IMAGE_LAYOUT_UNDEFINED}},
    // A build writes the structure, and the write is ordered against the build stage rather than the shader
    // stage - `vkCmdBuildAccelerationStructuresKHR` is not shader work. This pair is what makes the graph emit
    // the build -> trace barrier a node would otherwise have to record by hand (#14).
    {{ResourceUsage::ACCEL_STRUCTURE, ResourceIOType::WRITE},
     {VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
      VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::TASK_PAYLOAD, ResourceIOType::READ_WRITE},
     {VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
      VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::MESH_PAYLOAD, ResourceIOType::READ_WRITE},
     {VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
      VK_IMAGE_LAYOUT_UNDEFINED}},
    {{ResourceUsage::WORKGRAPH_NODE, ResourceIOType::READ_WRITE},
     {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
      VK_IMAGE_LAYOUT_UNDEFINED}}};

/// Looks up the `UsagePolicy` for a key.
///
/// @return The policy, or nothing when the pair is unsupported - the caller reports that with the
///         resource and both names in the message, which a bare string here cannot do.
constexpr std::optional<UsagePolicy> ResolvePolicy(UsageKey key)
{
    for (auto&& [k, v] : K_USAGE_POLICIES)
    {
        if (k == key) return v;
    }
    return std::nullopt;
}

/// Which optional device tiers a node's acceleration-structure use depends on.
///
/// Carried separately from `ResolveResourceUse` so the graph's tier answers can be tested without a device
/// and so an unsupported chain fails naming the node, the resource and the missing tier instead of
/// emitting a stage the device did not enable. A read from a compute or graphics node is a ray-query read
/// (`bRayQueryEnabled`); a read from a ray-tracing node is a trace (`bRayTracingPipelineEnabled`); a write
/// is an acceleration-structure build (`bAccelerationStructureEnabled`). Every acceleration-structure use
/// needs `bAccelerationStructureEnabled` as well, because the build, read and dependency stages all require
/// `VK_KHR_acceleration_structure` with `accelerationStructure`.
struct UsageTierPolicy
{
    bool bAccelerationStructureEnabled = false;  ///< `VK_KHR_acceleration_structure` with `accelerationStructure`.
    bool bRayQueryEnabled = false;               ///< `VK_KHR_ray_query` with `rayQuery`.
    bool bRayTracingPipelineEnabled = false;     ///< `VK_KHR_ray_tracing_pipeline` with `rayTracingPipeline`.
};

/// @param queueType A node's queue type.
/// @return The queue name used in diagnostics.
constexpr const char* QueueTypeName(QueueType queueType)
{
    switch (queueType)
    {
        case QueueType::GRAPHICS:
            return "GRAPHICS";
        case QueueType::COMPUTE:
            return "COMPUTE";
        case QueueType::COPY:
            return "COPY";
        case QueueType::RAY_TRACING:
            return "RAY_TRACING";
        case QueueType::CPU:
            return "CPU";
        case QueueType::COUNT:
            break;
    }
    return "(unknown queue)";
}

/// Rejects an acceleration-structure use whose queue or device tier cannot back its barrier stage.
///
/// Device-free: the caller passes the device's tier answers as `policy`, so the unsupported-tier path is
/// testable on any machine and a device without ray query, an RT pipeline or acceleration structures
/// reports a named graph error rather than a validation VUID.
///
/// @param nodeName  Node that declared the use; named in the message.
/// @param use       The resolved use.
/// @param queueType Queue the node runs on.
/// @param policy    Which acceleration-structure tiers the device enabled.
/// @throws std::runtime_error if the use is an acceleration-structure read on an unsupported queue or a
///         device without the required tier, or an acceleration-structure write without
///         `accelerationStructure`.
inline void ValidateUsageTierPolicy(const std::string& nodeName, const ResolvedResourceUse& use, QueueType queueType,
                                    const UsageTierPolicy& policy)
{
    if (use.usage != ResourceUsage::ACCEL_STRUCTURE) return;

    const std::string sPrefix = "Node '" + nodeName + "' uses acceleration structure '" + use.handle + "' as " +
                                NameOf(use.io) + " on a " + QueueTypeName(queueType) + " node";
    if (!policy.bAccelerationStructureEnabled)
    {
        throw std::runtime_error(sPrefix + ", which requires " VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME
                                           " with accelerationStructure; this device did not enable it.");
    }
    if (use.io == ResourceIOType::WRITE)
    {
        if (queueType == QueueType::CPU)
        {
            throw std::runtime_error(sPrefix +
                                     ", but a CPU node records no command buffer and cannot build an acceleration "
                                     "structure; build it in a GPU node.");
        }
        return;
    }
    if (use.io != ResourceIOType::READ) return;

    switch (queueType)
    {
        case QueueType::COMPUTE:
        case QueueType::GRAPHICS:
            if (!policy.bRayQueryEnabled)
            {
                throw std::runtime_error(sPrefix + ", which requires " VK_KHR_RAY_QUERY_EXTENSION_NAME
                                                   " with rayQuery; this device did not enable it.");
            }
            return;
        case QueueType::RAY_TRACING:
            if (!policy.bRayTracingPipelineEnabled)
            {
                throw std::runtime_error(sPrefix + ", which requires " VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME
                                                   " with rayTracingPipeline; this device did not enable it.");
            }
            return;
        case QueueType::COPY:
        case QueueType::CPU:
        case QueueType::COUNT:
            throw std::runtime_error(sPrefix +
                                     "; an acceleration-structure read is supported on a COMPUTE node (ray query), "
                                     "a RAY_TRACING node (trace) or a GRAPHICS node (ray query).");
    }
    throw std::runtime_error(sPrefix + "; unsupported queue type.");
}

/// Resolve a node's `ResourceUse` into a `ResolvedResourceUse`.
///
/// Fills in the barrier stages/access and (for images) the target layout from `K_USAGE_POLICIES`, and copies
/// the binding information through.
///
/// The declaration alone decides what a write means: `WRITE` is a shader store and `HOST_WRITE` is a host
/// write through a mapping (#152). The node's queue type is deliberately **not** consulted for that choice -
/// it was the proxy that used to make it, and it was wrong for a GPU node that maps a buffer. The queue is
/// consulted only for acceleration-structure stages, where the legal stage is what the node does with the
/// structure.
///
/// @param use       The declared resource use.
/// @param queueType Queue the node runs on. It selects the acceleration-structure read stage: the compute
///                  stage for a ray-query node, the ray-tracing shader stage for a trace node, or the
///                  graphics shader stages for a graphics ray-query node. Every other use is queue
///                  independent; the default is `QueueType::GRAPHICS`.
/// @return The resolved use consumed by the graph's barrier and binding logic.
/// @throws std::runtime_error if the pair has no barrier policy, or if an acceleration-structure read names
///         a queue type with no shader stage.
inline ResolvedResourceUse ResolveResourceUse(const ResourceUse& use, QueueType queueType = QueueType::GRAPHICS)
{
    // Special handling
    if (use.usage == ResourceUsage::PUSH_CONSTANTS)
    {
        throw std::logic_error("Push constants are not resolved as resources");
    }

    const std::optional<UsagePolicy> policy = ResolvePolicy({use.usage, use.io});
    if (!policy.has_value())
    {
        // Named, because this is the error a caller meets when a declaration picks the wrong pair - most
        // often TRANSFER_DEST with WRITE, which for a buffer means a shader store in this table. The resource
        // is named too, so a node with several uses says which one is wrong.
        throw std::runtime_error(std::string("Resource '") + use.handle + "' declares usage " + NameOf(use.usage) +
                                 " with IO " + NameOf(use.io) +
                                 ", which has no barrier policy. Check the pair: a shader store is WRITE, a "
                                 "copy destination is TRANSFER_WRITE with TRANSFER_DEST, and a host upload is "
                                 "HOST_WRITE.");
    }

    ResolvedResourceUse resolved{};
    resolved.handle = use.handle;
    resolved.version = 0;
    resolved.kind = use.kind;
    resolved.io = use.io;
    resolved.usage = use.usage;
    resolved.stages = policy->stages;
    resolved.access = policy->access;
    resolved.bufferRange = use.bufferRange;
    resolved.imageRange = use.imageRange;

    // Acceleration-structure stages are queue-dependent. The table's read row names the trace stage; a
    // compute ray query is compute work and a graphics ray query is graphics-stage work. A build is the
    // acceleration-structure build stage on any GPU queue.
    if (use.usage == ResourceUsage::ACCEL_STRUCTURE)
    {
        if (use.io == ResourceIOType::WRITE)
        {
            if (queueType == QueueType::CPU)
            {
                throw std::runtime_error("Resource '" + use.handle +
                                         "': ACCEL_STRUCTURE WRITE has no pipeline stage on a CPU node; build the "
                                         "structure in a GPU node.");
            }
            resolved.stages = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        }
        else if (use.io == ResourceIOType::READ)
        {
            switch (queueType)
            {
                case QueueType::COMPUTE:
                    resolved.stages = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                    break;
                case QueueType::RAY_TRACING:
                    resolved.stages = VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
                    break;
                case QueueType::GRAPHICS:
                    resolved.stages = VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT |
                                      VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                      VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
                                      VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
                                      VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT |
                                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                    break;
                case QueueType::COPY:
                case QueueType::CPU:
                case QueueType::COUNT:
                    throw std::runtime_error(
                        "Resource '" + use.handle + "': ACCEL_STRUCTURE READ has no shader stage on a " +
                        QueueTypeName(queueType) +
                        " node; acceleration-structure reads are supported on COMPUTE (ray query), RAY_TRACING "
                        "(trace) and GRAPHICS (ray query) nodes.");
            }
        }
    }

    if (use.kind == ResourceKind::IMAGE)
    {
        resolved.imageLayout = policy->layout;
    }

    return resolved;
}

/// Device depth/stencil resolve capabilities a resolve pairing is validated against.
///
/// Copied from `VkPhysicalDeviceDepthStencilResolveProperties` at `Build()`. A free struct rather than a
/// device pointer so the mode rules - which resolve modes a device accepts and when a combined depth/stencil
/// source may use different or partially empty modes - are device-free testable.
struct ResolveModeCapabilities
{
    VkResolveModeFlags supportedDepthModes = 0;    ///< `supportedDepthResolveModes`.
    VkResolveModeFlags supportedStencilModes = 0;  ///< `supportedStencilResolveModes`.
    bool independentResolveNone = false;           ///< Depth and stencil may differ when one mode is `NONE`.
    bool independentResolve = false;               ///< Depth and stencil may resolve with different modes.
};

/// The facts about one resolve pairing that decide whether it is compatible.
///
/// Collected by `Build()`/`Execute()` from the declarations and the resolved resources (or re-pointed
/// imports), then checked by `ValidateResolveAttachment`. Keeping the facts separate is what lets the
/// sample-count, format, extent, usage and resolve-mode rules be tested without a device.
struct ResolveAttachmentFacts
{
    ResolveAttachment attachment;          ///< The declared source, target and resolve modes.
    bool bSourceDepthStencil = false;      ///< True when the source is a `DEPTH_STENCIL_ATTACHMENT`, false for colour.
    bool bSourceHasStencilAspect = false;  ///< True when the source's format carries a stencil aspect.
    VkFormat sourceFormat = VK_FORMAT_UNDEFINED;                      ///< Source image format.
    VkFormat targetFormat = VK_FORMAT_UNDEFINED;                      ///< Target image format.
    VkSampleCountFlagBits sourceSampleCount = VK_SAMPLE_COUNT_1_BIT;  ///< Source image sample count.
    VkSampleCountFlagBits targetSampleCount = VK_SAMPLE_COUNT_1_BIT;  ///< Target image sample count.
    VkExtent2D sourceExtent = {0, 0};  ///< Effective extent of the source attachment view.
    VkExtent2D targetExtent = {0, 0};  ///< Effective extent of the target attachment view.
    bool bTargetUsageKnown = true;     ///< False for an imported target, whose usage bits are the host's promise.
    bool bTargetHasColorAttachmentUsage = true;         ///< Graph-owned target carries `COLOR_ATTACHMENT_BIT`.
    bool bTargetHasDepthStencilAttachmentUsage = true;  ///< Graph-owned target carries `DEPTH_STENCIL_ATTACHMENT_BIT`.
};

/// Validate one multisample resolve pairing's compatibility rules.
///
/// The rules encoded here are the ones a driver would otherwise report as a validation error at
/// `vkCmdBeginRendering` or `vkCmdDraw`, or as an undefined resolve:
///
/// - the source is multisampled and the target is single-sampled
///   (`VUID-VkRenderingAttachmentInfo-imageView-06861` and `-06864`), with matching formats (VUID `-06865`)
///   and the same effective extent;
/// - a graph-owned target carries the colour or depth/stencil attachment usage bit its source role needs
///   (VUID `VUID-VkRenderingInfo-colorAttachmentCount-09476` and `VUID-VkRenderingInfo-pDepthAttachment-09477`);
/// - a colour source uses only `AVERAGE` for a non-integer format or `SAMPLE_ZERO` for an integer format
///   (`VUID-VkRenderingAttachmentInfo-imageView-06129` and `-06130`);
/// - a depth/stencil source's modes are set in the device's supported masks
/// (`VUID-VkRenderingInfo-pDepthAttachment-06102`
///   and `-06103`) and obey `independentResolve`/`independentResolveNone` for a combined attachment
///   (`VUID-VkRenderingInfo-pDepthAttachment-06104` and `-06105`), and a depth-only format cannot resolve
///   stencil.
///
/// @param nodeName     Node declaring the resolve; named in the message.
/// @param facts        The pairing's source/target facts.
/// @param capabilities The device's depth/stencil resolve properties.
/// @throws std::runtime_error if the pairing is incompatible; the message names the node, the source and
///         target handles, the offending values and the Vulkan requirement.
inline void ValidateResolveAttachment(const std::string& nodeName, const ResolveAttachmentFacts& facts,
                                      const ResolveModeCapabilities& capabilities = {})
{
    const ResolveAttachment& pair = facts.attachment;
    const std::string sPrefix =
        "Node '" + nodeName + "' resolves attachment '" + pair.source + "' into '" + pair.target + "'";
    const std::string sSource = "source '" + pair.source + "'";
    const std::string sTarget = "target '" + pair.target + "'";

    if (pair.source == pair.target)
    {
        throw std::runtime_error("Node '" + nodeName + "' declares a resolve whose source and target are both '" +
                                 pair.source + "'; a resolve needs two distinct images.");
    }

    if (facts.bSourceDepthStencil)
    {
        if (!IsDepthStencilFormat(facts.sourceFormat))
        {
            throw std::runtime_error(sPrefix + ": source '" + pair.source +
                                     "' is declared DEPTH_STENCIL_ATTACHMENT, "
                                     "but its format " +
                                     std::to_string(static_cast<int>(facts.sourceFormat)) + " is a colour format.");
        }
    }
    else if (IsDepthStencilFormat(facts.sourceFormat))
    {
        throw std::runtime_error(sPrefix + ": source '" + pair.source + "' is a colour attachment, but its format " +
                                 std::to_string(static_cast<int>(facts.sourceFormat)) + " is a depth/stencil format.");
    }
    if (facts.sourceFormat != facts.targetFormat)
    {
        throw std::runtime_error(sPrefix + ": the source format (" +
                                 std::to_string(static_cast<int>(facts.sourceFormat)) + ") and target format (" +
                                 std::to_string(static_cast<int>(facts.targetFormat)) +
                                 ") differ; resolve source and target must have the same format "
                                 "(VUID-VkRenderingAttachmentInfo-imageView-06865).");
    }

    const uint8_t sourceSamples = SampleCountValue(facts.sourceSampleCount);
    const uint8_t targetSamples = SampleCountValue(facts.targetSampleCount);
    if (sourceSamples == 0 || sourceSamples <= 1)
    {
        throw std::runtime_error(sPrefix + ": " + sSource + " has sampleCount " + std::to_string(sourceSamples) + " (" +
                                 NameOfSampleCount(facts.sourceSampleCount) +
                                 "); a resolve source must be multisampled (sampleCount above 1).");
    }
    if (targetSamples != 1)
    {
        throw std::runtime_error(sPrefix + ": " + sSource + " has sampleCount " + std::to_string(sourceSamples) +
                                 " and " + sTarget + " has sampleCount " + std::to_string(targetSamples) + " (" +
                                 NameOfSampleCount(facts.targetSampleCount) +
                                 "); the resolve target must be single-sampled "
                                 "(VUID-VkRenderingAttachmentInfo-imageView-06864).");
    }
    if (facts.sourceExtent.width != facts.targetExtent.width || facts.sourceExtent.height != facts.targetExtent.height)
    {
        throw std::runtime_error(sPrefix + ": " + sSource + " covers " + std::to_string(facts.sourceExtent.width) +
                                 "x" + std::to_string(facts.sourceExtent.height) + " and " + sTarget + " covers " +
                                 std::to_string(facts.targetExtent.width) + "x" +
                                 std::to_string(facts.targetExtent.height) +
                                 "; the resolve target must cover the same extent as its source.");
    }

    if (facts.bSourceDepthStencil)
    {
        if (facts.bTargetUsageKnown && !facts.bTargetHasDepthStencilAttachmentUsage)
        {
            throw std::runtime_error(sPrefix + ": " + sTarget +
                                     " was declared without VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, which a "
                                     "depth/stencil resolve target requires "
                                     "(VUID-VkRenderingInfo-pDepthAttachment-09477).");
        }
        const VkResolveModeFlagBits depthMode = ToVkResolveMode(pair.mode);
        const VkResolveModeFlagBits stencilMode = ToVkResolveMode(pair.stencilMode);
        if (!facts.bSourceHasStencilAspect)
        {
            if (stencilMode != VK_RESOLVE_MODE_NONE)
            {
                throw std::runtime_error(sPrefix + ": a depth-only format (" +
                                         std::to_string(static_cast<int>(facts.sourceFormat)) +
                                         ") has no stencil aspect, "
                                         "but stencilMode is " +
                                         NameOf(pair.stencilMode) + ".");
            }
            if (depthMode == VK_RESOLVE_MODE_NONE)
            {
                throw std::runtime_error(sPrefix +
                                         ": mode is NONE, so the pairing would resolve nothing; set a "
                                         "supported depth resolve mode.");
            }
            if ((capabilities.supportedDepthModes & depthMode) == 0)
            {
                throw std::runtime_error(sPrefix + ": depth resolve mode " + NameOf(pair.mode) +
                                         " is not one of this device's supportedDepthResolveModes (" +
                                         std::to_string(capabilities.supportedDepthModes) +
                                         "); "
                                         "(VUID-VkRenderingInfo-pDepthAttachment-06102).");
            }
            return;
        }

        if (depthMode == VK_RESOLVE_MODE_NONE && stencilMode == VK_RESOLVE_MODE_NONE)
        {
            throw std::runtime_error(sPrefix +
                                     ": both mode and stencilMode are NONE, so the pairing would resolve "
                                     "nothing; set at least one mode for the combined depth/stencil attachment.");
        }
        if (depthMode != VK_RESOLVE_MODE_NONE && (capabilities.supportedDepthModes & depthMode) == 0)
        {
            throw std::runtime_error(sPrefix + ": depth resolve mode " + NameOf(pair.mode) +
                                     " is not one of this device's supportedDepthResolveModes (" +
                                     std::to_string(capabilities.supportedDepthModes) +
                                     "); "
                                     "(VUID-VkRenderingInfo-pDepthAttachment-06102).");
        }
        if (stencilMode != VK_RESOLVE_MODE_NONE && (capabilities.supportedStencilModes & stencilMode) == 0)
        {
            throw std::runtime_error(sPrefix + ": stencil resolve mode " + NameOf(pair.stencilMode) +
                                     " is not one of this device's supportedStencilResolveModes (" +
                                     std::to_string(capabilities.supportedStencilModes) +
                                     "); "
                                     "(VUID-VkRenderingInfo-pStencilAttachment-06103).");
        }
        // Both pDepthAttachment and pStencilAttachment are non-null for a combined format, so the device's
        // independent-resolve flags decide whether the two modes may differ or one may be NONE.
        if (depthMode != stencilMode)
        {
            if (!capabilities.independentResolveNone)
            {
                throw std::runtime_error(sPrefix + ": a combined depth/stencil attachment resolves depth with " +
                                         NameOf(pair.mode) + " and stencil with " + NameOf(pair.stencilMode) +
                                         ", but this device reports independentResolveNone = false, so both aspects "
                                         "must use the same resolve mode "
                                         "(VUID-VkRenderingInfo-pDepthAttachment-06104).");
            }
            if (depthMode != VK_RESOLVE_MODE_NONE && stencilMode != VK_RESOLVE_MODE_NONE &&
                !capabilities.independentResolve)
            {
                throw std::runtime_error(sPrefix + ": a combined depth/stencil attachment resolves depth with " +
                                         NameOf(pair.mode) + " and stencil with " + NameOf(pair.stencilMode) +
                                         ", but this device reports independentResolve = false, so both non-NONE "
                                         "modes must be the same (VUID-VkRenderingInfo-pDepthAttachment-06105).");
            }
        }
        return;
    }

    if (pair.stencilMode != ResolveMode::NONE)
    {
        throw std::runtime_error(sPrefix + ": a colour attachment cannot resolve stencil (stencilMode is " +
                                 NameOf(pair.stencilMode) + ").");
    }
    if (facts.bTargetUsageKnown && !facts.bTargetHasColorAttachmentUsage)
    {
        throw std::runtime_error(sPrefix + ": " + sTarget +
                                 " was declared without VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, which a colour resolve "
                                 "target requires (VUID-VkRenderingInfo-colorAttachmentCount-09476).");
    }
    if (IsIntegerColorFormat(facts.sourceFormat))
    {
        if (pair.mode != ResolveMode::SAMPLE_ZERO)
        {
            throw std::runtime_error(sPrefix + ": source '" + pair.source + "' has integer colour format " +
                                     std::to_string(static_cast<int>(facts.sourceFormat)) +
                                     ", whose only colour "
                                     "resolve mode is SAMPLE_ZERO; mode is " +
                                     NameOf(pair.mode) + " (VUID-VkRenderingAttachmentInfo-imageView-06130).");
        }
        return;
    }
    if (pair.mode != ResolveMode::AVERAGE)
    {
        throw std::runtime_error(sPrefix + ": source '" + pair.source + "' has non-integer colour format " +
                                 std::to_string(static_cast<int>(facts.sourceFormat)) +
                                 ", whose only colour resolve "
                                 "mode is AVERAGE; mode is " +
                                 NameOf(pair.mode) + " (VUID-VkRenderingAttachmentInfo-imageView-06129).");
    }
}
}  // namespace Muyo::RenderGraph
