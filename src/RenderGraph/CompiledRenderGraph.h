#pragma once
/// @file
/// @brief The compiled graph a builder produces and an executor runs (RenderGraph).

#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "RenderGraphExecutionPlan.h"
#include "RenderGraphNodeContext.h"
#include "RenderGraphNodeResource.h"

/// The render graph: declarative resources and nodes, with ordering, synchronisation, queues and
/// descriptors derived from the declaration.
namespace Muyo::RenderGraph
{
/// GPU objects and execution metadata for one node, produced by `RenderGraphBuilder::Build()`.
///
/// Immutable between builds: `Execute()` only reads it. The definition carries everything a node
/// needs at record time, so it does not point back at the authoring structures.
struct CompiledRenderGraphNode
{
    /// Node name, used in diagnostics.
    std::string name;
    /// Resolved resource accesses, used to emit barriers between nodes.
    std::vector<ResolvedResourceUse> resourceUses;
    /// Clear values for the node's colour and present attachments, in attachment declaration order.
    std::vector<VkClearValue> attachmentClearValues;
    /// Declared depth/stencil clear value, when the node set one; unset keeps the graph's default
    /// `{1.0f, 0}`. Recorded during `Execute` only for a first-write clear of the depth/stencil attachment.
    std::optional<VkClearDepthStencilValue> depthStencilClearValue;
    /// Multisample resolves the node performs, copied from its declaration. Each entry pairs a rendered
    /// attachment with its single-sampled resolve target; `BeginRendering` turns it into the source
    /// attachment's `VkRenderingAttachmentInfo` resolve fields.
    std::vector<ResolveAttachment> resolveAttachments;
    /// Sample count every rendered attachment of this node was compiled with; `VK_SAMPLE_COUNT_1_BIT` when
    /// the node renders to no attachment. `Execute()` rechecks a re-pointed import against it.
    VkSampleCountFlagBits attachmentSampleCount = VK_SAMPLE_COUNT_1_BIT;
    /// True when the node opted into the dedicated async compute queue.
    bool async = false;
    /// True when the node's graphics pipeline leaves depth bias dynamic (`DEPTH_BIAS` in the effective
    /// `PSODesc::dynamicStates` list, which includes the M13a `dynamicDepthBias` flag); `BeginRendering` sets
    /// the declared depth-bias factors with `vkCmdSetDepthBias` before the node's work. False for a node
    /// without a graphics pipeline, whose `PSODesc` is a no-op.
    bool dynamicDepthBias = false;
    /// Constant depth-bias factor `BeginRendering` sets when `dynamicDepthBias` is true.
    float depthBiasConstant = 0.0F;
    /// Depth-bias clamp `BeginRendering` sets when `dynamicDepthBias` is true.
    float depthBiasClamp = 0.0F;
    /// Slope depth-bias factor `BeginRendering` sets when `dynamicDepthBias` is true.
    float depthBiasSlope = 0.0F;
    /// True when the node's graphics pipeline leaves blend constants dynamic (`BLEND_CONSTANTS` in the
    /// effective `PSODesc::dynamicStates` list, which includes the M13a `dynamicBlendConstants` flag);
    /// `BeginRendering` sets the four declared blend constants with `vkCmdSetBlendConstants` before the
    /// node's work. False for a node without a graphics pipeline, whose `PSODesc` is a no-op.
    bool dynamicBlendConstants = false;
    /// Blend constants `BeginRendering` sets when `dynamicBlendConstants` is true.
    std::array<float, 4> blendConstants{};
    /// True when the node's graphics pipeline leaves vertex input dynamic (`VERTEX_INPUT` in the effective
    /// `PSODesc::dynamicStates` list); `BeginRendering` sets the declared bindings and attributes with
    /// `vkCmdSetVertexInputEXT` before the node's work. False for a node without a graphics pipeline or one
    /// whose declaration does not list `VERTEX_INPUT`.
    bool dynamicVertexInput = false;
    /// Vertex input bindings `BeginRendering` sets when `dynamicVertexInput` is true.
    std::vector<VkVertexInputBindingDescription> vertexInputBindings;
    /// Vertex input attributes `BeginRendering` sets when `dynamicVertexInput` is true.
    std::vector<VkVertexInputAttributeDescription> vertexInputAttributes;
    /// True when this is a COPY node that transfers a depth or stencil image aspect. A non-graphics transfer
    /// queue cannot perform that copy without `maintenance10`; the plan routes such a node to the graphics
    /// queue when the device did not enable it.
    bool bCopyRequiresGraphicsQueue = false;

    /// Compiled pipeline, or `VK_NULL_HANDLE` for CPU nodes. Every graph pipeline is created with
    /// `VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT` and `layout = VK_NULL_HANDLE` (B1b).
    VkPipeline pipeline = VK_NULL_HANDLE;
    /// True when this node owns `pipeline`. False for a pipeline reused from the builder's pipeline
    /// cache: Destroy() must then leave it alive, because another node or the next Build still uses it.
    bool bOwnsPipeline = true;
    /// True when this node dispatches a ray tracing pipeline.
    bool isRayTracing = false;
    /// Shader binding table regions, for ray tracing nodes.
    std::array<VkStridedDeviceAddressRegionKHR, 3> sbtRegions{};
    /// Extent the ray tracing trace call is issued over.
    VkExtent2D traceExtent = {0, 0};
    /// Resource use -> service index, for a heap node. Key is `handle#usage`, with a mip/layer suffix when
    /// the use declared an `imageRange`; a whole-image range is also stored under the unsuffixed key.
    std::unordered_map<std::string, uint32_t> heapIndices;
    /// Push-constant ranges declared by a heap node's shaders; each must be covered by PushData.
    std::vector<VkPushConstantRange> heapPushRanges;
    /// Queue the node was compiled for.
    QueueType queueType = QueueType::GRAPHICS;
    /// Bind point of the compiled pipeline.
    VkPipelineBindPoint bindingPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    /// Destroy this node's GPU objects and clear the handles. Safe to call repeatedly.
    ///
    /// Used in two places, and the second is the one that matters: destroying a built graph, and
    /// releasing a node whose compilation threw part-way through. A compile creates its pipeline while its
    /// declaration checks are interleaved around it - so a rejected declaration can throw with the
    /// pipeline already created, and a caller that never sees it is a caller that cannot destroy it.
    /// @param device Device the objects were created on.
    void Destroy(VkDevice device);

    /// Records the node's work.
    RenderGraphNodeCallback execute;
};

/// The compiled, reusable result of `RenderGraphBuilder::Build()`.
///
/// Owns the per-node GPU objects and the metadata an executor needs. It is immutable between builds
/// and deliberately holds no per-execution state: barrier bookkeeping, command buffers and
/// in-flight slots belong to whoever executes it.
class CompiledRenderGraph
{
public:
    /// The nodes the last `Build()` compiled.
    /// @return The compiled nodes, in execution (topological) order.
    const std::vector<CompiledRenderGraphNode>& GetNodes() const { return m_nodes; }
    /// The number of nodes the last `Build()` compiled.
    /// @return The node count.
    std::size_t GetNodeCount() const { return m_nodes.size(); }

    /// Append a compiled node. Used by `RenderGraphBuilder::Build()` when compiling.
    /// @param node Compiled node to append.
    void AddNode(CompiledRenderGraphNode node) { m_nodes.push_back(std::move(node)); }
    /// Reserve room for `count` nodes, to avoid reallocation while compiling.
    /// @param count Number of nodes expected.
    void ReserveNodes(std::size_t count) { m_nodes.reserve(count); }

    /// Recompute the scheduling plan from the current nodes. Called by `RenderGraphBuilder::Build()`
    /// after the nodes are compiled.
    /// @param families Queue family indices used to decide which resources cross a queue family.
    void RebuildExecutionPlan(const RenderGraphQueueFamilies& families);
    /// The scheduling plan for the current nodes.
    /// @return The plan. Read-only during execution.
    const RenderGraphExecutionPlan& GetExecutionPlan() const { return m_executionPlan; }

    /// Destroy every node's GPU objects and clear the node list. Safe to call repeatedly.
    /// @param device Device the objects were created on.
    void Destroy(VkDevice device);

private:
    std::vector<CompiledRenderGraphNode> m_nodes;
    RenderGraphExecutionPlan m_executionPlan;
};
}  // namespace Muyo::RenderGraph
