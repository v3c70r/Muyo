#pragma once
// Internal to muyo_rg: implementation detail, not part of the public surface. See docs/RenderGraph.md.
/// @file
/// @brief Query positions and timestamp-interval assembly for one execution (RenderGraph, internal).

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "RenderGraphExecutionPlan.h"
#include "RenderGraphTrace.h"

namespace Muyo::RenderGraph
{
/// One raw timestamp sample, in the form the interval assembly consumes.
struct TraceTimestampSample
{
    uint64_t ticks = 0;       ///< Timestamp value in `timestampPeriod` ticks.
    bool bAvailable = false;  ///< True when the query completed and `ticks` is meaningful.
};

/// One segment's query positions inside its queue's layout.
struct TraceSegmentTiming
{
    std::size_t segmentIndex = 0;  ///< Index into `RenderGraphTrace::segments`.
    uint32_t beginQuery = 0;       ///< Queue-local query written at the segment's start, or 0 when untimed.
    uint32_t endQuery = 0;         ///< Queue-local query written at the segment's end, or 0 when untimed.
    /// Queue-local `(begin, end)` query pair for each GPU node in the segment, in node order.
    std::vector<std::pair<uint32_t, uint32_t>> nodeQueries;
};

/// One queue's query positions across its segments.
struct TraceQueueTiming
{
    QueueType queueType = QueueType::GRAPHICS;  ///< Queue key the segments run on.
    uint32_t family = 0;                        ///< Vulkan queue family the key resolves to.
    uint32_t validBits = 0;                     ///< `timestampValidBits` for that family; 0 means untimed.
    uint32_t firstQuery = 0;                    ///< Offset of this queue's query 0 in the flat sample array.
    uint32_t queryCount = 0;                    ///< Queries in this queue's own pool; 0 when untimed.
    std::vector<TraceSegmentTiming> segments;   ///< Segments on this queue, in execution order.
};

/// Where every GPU timestamp of one execution goes, per queue.
///
/// Built from the same plan the executor runs, before anything is recorded. Each timed queue owns a
/// contiguous query range and therefore its own pool; a queue whose family reports zero `timestampValidBits`
/// has no queries at all, and its intervals stay invalid rather than reading as zero.
struct TraceTimingLayout
{
    std::vector<TraceQueueTiming> queues;  ///< One entry per queue that ran work, in first-appearance order.
    uint32_t totalQueryCount = 0;          ///< Queries across all timed queues.

    /// @param queueType Queue key to find.
    /// @return The queue's layout, or nullptr when the plan ran no segment on that queue.
    const TraceQueueTiming* Find(QueueType queueType) const;
    /// @param segmentIndex Index into `RenderGraphTrace::segments`.
    /// @return The segment's timing block, or nullptr when the layout has no entry for that segment.
    const TraceSegmentTiming* FindSegment(std::size_t segmentIndex) const;
    /// @return True when at least one queue can write timestamps, so a timing trace can be produced.
    bool HasTimedQueue() const;
    /// @param queueType Queue key to size a pool for.
    /// @return The number of queries that queue's pool needs, or 0 for an untimed or absent queue.
    uint32_t QueryCountFor(QueueType queueType) const;
};

/// Build the query layout for `plan`.
/// @param plan Plan the executor will run.
/// @param graphicsFamily Vulkan family graphics segments resolve to.
/// @param computeFamily Vulkan family compute segments resolve to.
/// @param validBitsGraphics `timestampValidBits` of the graphics family; 0 means untimed.
/// @param validBitsCompute `timestampValidBits` of the compute family; 0 means untimed.
/// @param transferFamily Vulkan family COPY segments resolve to; `VK_QUEUE_FAMILY_IGNORED` keeps the old
///        graphics-fallback mapping for hand-built plans that have no transfer family.
/// @param validBitsTransfer `timestampValidBits` of the transfer family; 0 means untimed.
/// @return The layout, with one segment block per plan segment and one whole-queue block per queue.
TraceTimingLayout BuildTraceTimingLayout(const RenderGraphExecutionPlan& plan, uint32_t graphicsFamily,
                                         uint32_t computeFamily, uint32_t validBitsGraphics, uint32_t validBitsCompute,
                                         uint32_t transferFamily = VK_QUEUE_FAMILY_IGNORED,
                                         uint32_t validBitsTransfer = 0);

/// Fill a structural trace's GPU intervals and timestamp scope from raw query results.
///
/// An interval is marked valid only when both of its queries are available, the queue can write timestamps,
/// `periodNs` is positive, and the end value is strictly later than the begin value in both ticks and
/// nanoseconds. Any other interval stays invalid with zeroed times, so an unmeasured or wrapped range never
/// reads as instantaneous. The scope's `bKnown` becomes true only when at least one interval was measured.
/// @param trace Structural trace produced for the same plan; its scope must already carry the device's
///        timestamp capability (`validBits*`, `periodNs`, device-level `bSharedDomain`).
/// @param layout Layout built for that plan.
/// @param samples Flat query results in layout order; a missing or shorter range is treated as unavailable.
/// @param bCalibrated True when a calibrated-timestamp sample succeeded for this execution.
/// @return True when at least one interval was measured (`trace.scope.timestamps.bKnown`).
bool ApplyTraceTimings(RenderGraphTrace& trace, const TraceTimingLayout& layout,
                       std::span<const TraceTimestampSample> samples, bool bCalibrated);
}  // namespace Muyo::RenderGraph
