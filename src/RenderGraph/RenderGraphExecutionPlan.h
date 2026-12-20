#pragma once
/// @file
/// @brief The scheduling plan a build derives: its queue segments, its cross-queue transfers, and the
///        queue-family lookup (RenderGraph).

#include <vulkan/vulkan.h>

#include <cstddef>
#include <vector>

#include "RenderGraphNodeResource.h"
#include "RenderGraphResourceHandle.h"

namespace Muyo::RenderGraph
{
/// Queue family indices a plan resolves queue keys against.
///
/// `graphics` and `compute` are the families selected for graphics and compute work; `compute` is
/// `UINT32_MAX` when the device reports no compute-capable family. `transfer` is the family selected for
/// COPY work and is always a valid index when graphics work exists: in the graphics fallback it equals
/// `graphics`. `bAsyncTransferQueue` is true when the transfer queue is distinct from the graphics queue
/// (the `NonGraphicsQueue` and `TransferOnlyFamily` modes of `TransferQueueMode`); only then does a COPY
/// node become its own `QueueType::COPY` segment instead of merging into the graphics queue.
///
/// `transferQueueIndex` is the queue index inside `transfer`; it matters only when `transfer` shares a
/// family with `compute` (RADV family 1: compute is queue 0, transfer is queue 1). Two segments on the
/// same family but different `transferQueueIndex`/compute index are different queues and need an execution
/// dependency wait even though no ownership transfer is required.
struct RenderGraphQueueFamilies
{
    uint32_t graphics = VK_QUEUE_FAMILY_IGNORED;  ///< Family that runs graphics and ray tracing work.
    uint32_t compute = VK_QUEUE_FAMILY_IGNORED;   ///< Family that runs compute work.
    uint32_t transfer = VK_QUEUE_FAMILY_IGNORED;  ///< Family that runs COPY work; ignored means the graphics fallback.
    uint32_t transferQueueIndex = 0;              ///< Queue index inside `transfer` (1 for RADV family 1).
    bool bAsyncTransferQueue = false;             ///< True when COPY work has its own queue distinct from graphics.
    /// True when the transfer queue may copy depth or stencil image aspects. A non-graphics transfer queue
    /// needs `VK_KHR_maintenance10`'s `maintenance10` feature for that (`VUID-vkCmdCopyImageToBuffer-
    /// commandBuffer-10216`); when it is absent, a COPY node with a depth/stencil image use is scheduled on
    /// the graphics queue instead. Defaults true so the fallback and hand-built plans without a transfer
    /// family keep every COPY node on graphics.
    bool bTransferQueueSupportsDepthStencilCopy = true;
};

/// Resolve which queue a node's work runs on.
///
/// An explicitly-marked async compute node uses the compute queue key. A COPY node uses the transfer queue
/// key when the device selected an asynchronous transfer queue (`bAsyncTransferQueue`); without one it
/// follows the graphics queue, keeping the single-family fallback's existing schedule. Everything else
/// (including non-async compute) follows the graphics queue.
/// @param type Queue the node declared.
/// @param bAsync Whether the node opted into the async compute queue.
/// @param bAsyncTransferQueue Whether COPY work has a queue distinct from the graphics queue.
/// @return The queue key the node is scheduled on.
inline QueueType GetQueueKey(QueueType type, bool bAsync, bool bAsyncTransferQueue = false)
{
    if (type == QueueType::COMPUTE && bAsync) return QueueType::COMPUTE;
    if (type == QueueType::COPY && bAsyncTransferQueue) return QueueType::COPY;
    return QueueType::GRAPHICS;
}

/// Resolves a queue type to the Vulkan queue family it runs on.
/// @param queueType A resolved queue key (as returned by `GetQueueKey`).
/// @param families Queue family indices for this device.
/// @return The Vulkan queue family the key runs on. Compute uses the compute family; COPY uses the
/// transfer family when one is recorded (otherwise the graphics family); graphics, ray tracing and CPU
/// work follow the graphics family.
inline uint32_t GetQueueFamilyForQueueType(QueueType queueType, const RenderGraphQueueFamilies& families)
{
    if (queueType == QueueType::COMPUTE) return families.compute;
    if (queueType == QueueType::COPY && families.transfer != VK_QUEUE_FAMILY_IGNORED) return families.transfer;
    return families.graphics;
}

/// Resolves a queue type to the queue index inside its family.
/// @param queueType A resolved queue key.
/// @param families Queue family indices for this device.
/// @return The queue index. Graphics, compute and ray tracing use queue 0 (the compute family's first
///         queue); COPY uses `families.transferQueueIndex`, which is 1 when the transfer queue is the
///         second queue of a family that also hosts the compute queue.
inline uint32_t GetQueueIndexForQueueType(QueueType queueType, const RenderGraphQueueFamilies& families)
{
    return queueType == QueueType::COPY ? families.transferQueueIndex : 0;
}

/// Reports whether two queue keys submit to the exact same Vulkan queue.
///
/// Same family is not enough: compute and transfer share family 1 on RADV but submit to queue 0 and queue 1,
/// and two different queues in one family have no implicit execution order. Their ordering needs a timeline
/// wait (`RenderGraphQueueDependency`), not a queue-family ownership transfer.
/// @param a First queue key.
/// @param b Second queue key.
/// @param families Queue family indices for this device.
/// @return True when both keys resolve to the same family and queue index.
inline bool AreQueueTypesSameQueue(QueueType a, QueueType b, const RenderGraphQueueFamilies& families)
{
    return GetQueueFamilyForQueueType(a, families) == GetQueueFamilyForQueueType(b, families) &&
           GetQueueIndexForQueueType(a, families) == GetQueueIndexForQueueType(b, families);
}

/// Identifies the exact Vulkan queue a key resolves to, as one integer.
///
/// Used where a value must distinguish two queues in one family - the transient aliasing domain, for
/// example: two transients whose uses run on queue 0 and queue 1 of family 1 cannot share a memory slot,
/// because the graph orders an alias hand-over within one queue and the executor would not insert a wait
/// for an aliased pair.
/// @param queueType A resolved queue key.
/// @param families Queue family indices for this device.
/// @return `(family << 32) | queueIndex`.
inline uint64_t GetQueueIdentity(QueueType queueType, const RenderGraphQueueFamilies& families)
{
    return (static_cast<uint64_t>(GetQueueFamilyForQueueType(queueType, families)) << 32) |
           static_cast<uint64_t>(GetQueueIndexForQueueType(queueType, families));
}

/// A contiguous run of compiled nodes that executes on one queue.
///
/// Segment indices are ranges into `CompiledRenderGraph::GetNodes()`, so they are stable as long as
/// the graph is not rebuilt.
///
/// Segments are split at CPU nodes, so two *adjacent* segments can share a queue: a
/// `[GPU, CPU, GPU]` sequence on one queue yields two segments, and therefore two submissions where
/// the pre-split code made one. That is correct (program order on one queue) and adjacent segments
/// with the same `queueType` need no ownership transfer, so a scheduler is free to merge them into
/// a single submission.
struct RenderGraphQueueSegment
{
    QueueType queueType = QueueType::GRAPHICS;  ///< Resolved queue this segment runs on.
    std::size_t begin = 0;                      ///< First compiled node index (inclusive).
    std::size_t end = 0;                        ///< One past the last compiled node index.
};

/// A resource handed from one queue segment to another across a queue-family boundary.
///
/// Requires a release barrier when the producer segment ends and an acquire barrier before the
/// consumer segment first touches the resource, plus a semaphore to order the two submissions.
struct RenderGraphQueueTransfer
{
    std::size_t producer = 0;                           ///< Segment that last used the resource.
    std::size_t consumer = 0;                           ///< Segment that next uses it.
    ResourceHandle handle;                              ///< Resource being handed over.
    uint32_t producerFamily = VK_QUEUE_FAMILY_IGNORED;  ///< Queue family handing it over.
    uint32_t consumerFamily = VK_QUEUE_FAMILY_IGNORED;  ///< Queue family taking ownership.
};

/// An execution-order wait between two queues in the **same** queue family.
///
/// Two queues of one family have no implicit order: a segment on the compute queue (family 1, queue 0) and
/// one on the transfer queue (family 1, queue 1) are as concurrent as two families would be. When the
/// producer touches a resource the consumer next reads or writes, the consumer must wait on the producer's
/// timeline value. Unlike `RenderGraphQueueTransfer` this is **not** an ownership hand-over - no release or
/// acquire barrier is recorded - because ownership stays with the same family.
struct RenderGraphQueueDependency
{
    std::size_t producer = 0;                   ///< Segment that last used the resource.
    std::size_t consumer = 0;                   ///< Segment that next uses it.
    ResourceHandle handle;                      ///< Resource whose shared use forces the order.
    uint32_t family = VK_QUEUE_FAMILY_IGNORED;  ///< Queue family both segments run on.
};

/// A resource whose ownership crosses queue families between two consecutive executions.
///
/// The graph clears its per-execution access state at each `Execute`, so a resource whose first use is in
/// one family and whose last use is in another would otherwise end the execution owned by the last family
/// and start the next one with no acquire. The builder records a release from `lastFamily` to `firstFamily`
/// at the end of the last-use segment and seeds an acquire from `lastFamily` at the next execution's first
/// use. Only resources whose ownership really changes between executions appear here; a resource whose
/// first and last uses are the same family - including every resource on a single-family fallback - needs
/// no cross-execution barrier and is listed nowhere.
struct RenderGraphCrossExecutionTransfer
{
    ResourceHandle handle;                           ///< Resource crossing families between executions.
    std::size_t firstSegment = 0;                    ///< First segment using the resource in an execution.
    std::size_t lastSegment = 0;                     ///< Last segment using the resource in an execution.
    uint32_t firstFamily = VK_QUEUE_FAMILY_IGNORED;  ///< Family of `firstSegment`.
    uint32_t lastFamily = VK_QUEUE_FAMILY_IGNORED;   ///< Family of `lastSegment`.
};

/// The scheduling plan derived from a compiled graph.
///
/// Tells an executor what to run where: which nodes are host-side, how the GPU nodes split into
/// per-queue segments, and which resources cross a queue-family boundary. Derived purely from the
/// compiled nodes and the device's queue families, so it is rebuilt whenever the graph is built and
/// is read-only during execution.
struct RenderGraphExecutionPlan
{
    /// Compiled node indices that run host-side (QueueType::CPU). They all run before any GPU
    /// segment is recorded, and belong to no segment.
    std::vector<std::size_t> cpuNodes;
    /// Contiguous per-queue runs of compiled nodes, in execution order.
    std::vector<RenderGraphQueueSegment> segments;
    /// Resources crossing a queue-family boundary between two segments: ownership release/acquire plus a
    /// timeline wait.
    std::vector<RenderGraphQueueTransfer> transfers;
    /// Execution-order waits between two queues of the same family: a timeline wait with no ownership
    /// release/acquire.
    std::vector<RenderGraphQueueDependency> dependencies;
    /// Resources whose ownership crosses a queue family between consecutive executions.
    std::vector<RenderGraphCrossExecutionTransfer> crossExecution;

    /// Reports whether the plan has any work.
    /// @return True when the graph has no GPU work to run.
    bool IsEmpty() const { return segments.empty(); }
    /// The number of queue segments in the plan.
    /// @return Number of queue segments.
    std::size_t GetSegmentCount() const { return segments.size(); }
    /// The number of cross-queue transfers in the plan.
    /// @return Number of cross-queue transfers.
    std::size_t GetTransferCount() const { return transfers.size(); }
    /// The number of same-family queue dependencies in the plan.
    /// @return Number of same-family queue dependency waits.
    std::size_t GetDependencyCount() const { return dependencies.size(); }
    /// The number of resources whose ownership crosses families between executions.
    /// @return Number of cross-execution transfers.
    std::size_t GetCrossExecutionCount() const { return crossExecution.size(); }
};
}  // namespace Muyo::RenderGraph
