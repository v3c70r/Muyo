#pragma once
// Internal to muyo_rg: implementation detail, not part of the public surface. See docs/RenderGraph.md.
//
// The pipeline-cache key for one node. It lives in its own header so the key contents - in particular
// that the shader stage layout is part of it - are device-free testable.
#include <vulkan/vulkan.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "RenderGraphBuilder.h"

namespace Muyo::RenderGraph
{
/// Build the pipeline-cache key for one node.
///
/// The key is a byte string rather than a hash so two different declarations cannot collide into the
/// wrong pipeline. It records the queue type, the shader stage layout, the shader content hashes, every
/// `PSODesc` field (vertex input, input assembly and vertex type are omitted for a mesh pipeline, which
/// has neither), the attachment formats and the specialization values. That includes the vertex-input
/// mode and the caller-supplied bindings and attributes, the canonical effective dynamic-state list (the
/// declared `dynamicStates` plus the M13a depth-bias/blend-constant flags, deduplicated and ordered), the
/// full blend state (every per-attachment factor, operation and write mask, the blend constants, logic-op
/// enable/op and the independent-blend declaration), the depth-bias enable, float constant, clamp and
/// slope, and the multisample state. A state that makes a field dynamic is keyed together with its
/// declared value, so changing a declaration misses the cache even when the graph sets the value at
/// `BeginRendering`. Descriptor and layout state stay out, because the heap path creates every pipeline
/// with `layout = VK_NULL_HANDLE`.
/// @param queueType Queue the node runs on.
/// @param shaderHashes Content hash of each shader module, in the order of `shaderStages`.
/// @param shaderStages Stage layout of the shaders, one per module; the graph passes the canonical order
///        derived from reflection.
/// @param pso Pipeline state.
/// @param colorFormats Formats of the node's colour and present attachments, in declaration order.
/// @param depthFormat Depth/stencil attachment format, or `VK_FORMAT_UNDEFINED`.
/// @param specializationConstants Values supplied for the shaders' specialization constants.
/// @return The key.
std::string MakePipelineKey(QueueType queueType, const std::vector<std::uint64_t>& shaderHashes,
                            std::span<const VkShaderStageFlagBits> shaderStages, const PSODesc& pso,
                            const std::vector<VkFormat>& colorFormats, VkFormat depthFormat,
                            const std::vector<SpecializationValue>& specializationConstants);
}  // namespace Muyo::RenderGraph
