#include "RenderGraphTiming.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace Muyo::RenderGraph
{
namespace
{
/// Scale timestamp ticks to nanoseconds with the device's timestamp period.
/// @param ticks Timestamp value.
/// @param periodNs Nanoseconds per tick.
/// @return The scaled value, rounded to the nearest nanosecond.
uint64_t TicksToNs(uint64_t ticks, double periodNs)
{
    const long double scaled = static_cast<long double>(ticks) * static_cast<long double>(periodNs);
    return static_cast<uint64_t>(std::llround(scaled));
}
}  // namespace

const TraceQueueTiming* TraceTimingLayout::Find(QueueType queueType) const
{
    for (const TraceQueueTiming& queue : queues)
    {
        if (queue.queueType == queueType) return &queue;
    }
    return nullptr;
}

const TraceSegmentTiming* TraceTimingLayout::FindSegment(std::size_t segmentIndex) const
{
    for (const TraceQueueTiming& queue : queues)
    {
        for (const TraceSegmentTiming& segment : queue.segments)
        {
            if (segment.segmentIndex == segmentIndex) return &segment;
        }
    }
    return nullptr;
}

bool TraceTimingLayout::HasTimedQueue() const
{
    for (const TraceQueueTiming& queue : queues)
    {
        if (queue.validBits != 0 && queue.queryCount > 0) return true;
    }
    return false;
}

uint32_t TraceTimingLayout::QueryCountFor(QueueType queueType) const
{
    const TraceQueueTiming* pQueue = Find(queueType);
    return pQueue != nullptr ? pQueue->queryCount : 0;
}

TraceTimingLayout BuildTraceTimingLayout(const RenderGraphExecutionPlan& plan, uint32_t graphicsFamily,
                                         uint32_t computeFamily, uint32_t validBitsGraphics, uint32_t validBitsCompute,
                                         uint32_t transferFamily, uint32_t validBitsTransfer)
{
    TraceTimingLayout layout;
    const RenderGraphQueueFamilies families{
        .graphics = graphicsFamily, .compute = computeFamily, .transfer = transferFamily};

    for (std::size_t s = 0; s < plan.segments.size(); ++s)
    {
        const QueueType queueType = plan.segments[s].queueType;
        auto queueIt = layout.queues.begin();
        while (queueIt != layout.queues.end() && queueIt->queueType != queueType) ++queueIt;
        if (queueIt == layout.queues.end())
        {
            TraceQueueTiming queue;
            queue.queueType = queueType;
            queue.family = GetQueueFamilyForQueueType(queueType, families);
            if (queueType == QueueType::COMPUTE)
            {
                queue.validBits = validBitsCompute;
            }
            else if (queueType == QueueType::COPY)
            {
                queue.validBits = transferFamily != VK_QUEUE_FAMILY_IGNORED ? validBitsTransfer : validBitsGraphics;
            }
            else
            {
                queue.validBits = validBitsGraphics;
            }
            layout.queues.push_back(std::move(queue));
            queueIt = std::prev(layout.queues.end());
        }

        TraceSegmentTiming segment;
        segment.segmentIndex = s;
        if (queueIt->validBits != 0)
        {
            segment.beginQuery = queueIt->queryCount++;
            segment.nodeQueries.reserve(
                plan.segments[s].end > plan.segments[s].begin ? plan.segments[s].end - plan.segments[s].begin : 0);
            for (std::size_t node = plan.segments[s].begin; node < plan.segments[s].end; ++node)
            {
                segment.nodeQueries.emplace_back(queueIt->queryCount, queueIt->queryCount + 1);
                queueIt->queryCount += 2;
            }
            segment.endQuery = queueIt->queryCount++;
        }
        queueIt->segments.push_back(std::move(segment));
    }

    // A timed queue's local query indices start at 0 because each queue owns its own pool; the flat sample
    // array the interval assembly reads concatenates those pools in layout order.
    uint32_t firstQuery = 0;
    for (TraceQueueTiming& queue : layout.queues)
    {
        queue.firstQuery = firstQuery;
        firstQuery += queue.queryCount;
    }
    layout.totalQueryCount = firstQuery;
    return layout;
}

bool ApplyTraceTimings(RenderGraphTrace& trace, const TraceTimingLayout& layout,
                       std::span<const TraceTimestampSample> samples, bool bCalibrated)
{
    TraceTimestamps& timestamps = trace.scope.timestamps;
    const double periodNs = timestamps.periodNs;
    // The layout is where the queries actually live; keep the trace's validity bits consistent with it.
    for (const TraceQueueTiming& queue : layout.queues)
    {
        if (queue.queueType == QueueType::COMPUTE)
        {
            timestamps.validBitsCompute = queue.validBits;
        }
        else if (queue.queueType == QueueType::COPY)
        {
            timestamps.validBitsTransfer = queue.validBits;
        }
        else
        {
            timestamps.validBitsGraphics = queue.validBits;
        }
    }

    // Re-assembling replaces every temporal field, so no value from an earlier assembly survives.
    for (TraceNode& node : trace.nodes) node.gpu = TraceInterval{};
    for (TraceSegment& segment : trace.segments) segment.gpu = TraceInterval{};
    for (TraceQueueInterval& queue : trace.queues) queue.gpu = TraceInterval{};

    bool bAnyValid = false;
    // One entry per distinct queue family that produced a measured interval; used to decide whether the
    // trace's lanes share a clock domain.
    std::vector<uint32_t> measuredFamilies;

    for (const TraceQueueTiming& queue : layout.queues)
    {
        TraceQueueInterval* pQueueInterval = nullptr;
        for (TraceQueueInterval& candidate : trace.queues)
        {
            if (candidate.queueType == queue.queueType)
            {
                pQueueInterval = &candidate;
                break;
            }
        }
        if (pQueueInterval == nullptr)
        {
            trace.queues.push_back(TraceQueueInterval{.queueType = queue.queueType, .family = queue.family});
            pQueueInterval = &trace.queues.back();
        }
        pQueueInterval->family = queue.family;

        if (queue.validBits == 0 || !(periodNs > 0.0)) continue;

        const auto sampleAt = [&samples, &queue](uint32_t localIndex) -> const TraceTimestampSample*
        {
            const std::size_t flatIndex = static_cast<std::size_t>(queue.firstQuery) + localIndex;
            return flatIndex < samples.size() ? &samples[flatIndex] : nullptr;
        };
        const auto makeInterval = [&sampleAt, &queue, periodNs](uint32_t beginQuery, uint32_t endQuery) -> TraceInterval
        {
            if (queue.validBits == 0 || !(periodNs > 0.0)) return TraceInterval{};
            const TraceTimestampSample* pBegin = sampleAt(beginQuery);
            const TraceTimestampSample* pEnd = sampleAt(endQuery);
            if (pBegin == nullptr || pEnd == nullptr || !pBegin->bAvailable || !pEnd->bAvailable)
            {
                return TraceInterval{};
            }
            // Equal values, a reversed pair and a wrapped counter are not measurements; a zero-duration
            // interval is never claimed as measured.
            if (pEnd->ticks <= pBegin->ticks) return TraceInterval{};

            TraceInterval interval;
            interval.beginNs = TicksToNs(pBegin->ticks, periodNs);
            interval.endNs = TicksToNs(pEnd->ticks, periodNs);
            if (interval.endNs <= interval.beginNs) return TraceInterval{};
            interval.valid = true;
            return interval;
        };

        bool bQueueMeasured = false;
        for (const TraceSegmentTiming& segmentTiming : queue.segments)
        {
            if (segmentTiming.segmentIndex >= trace.segments.size()) continue;
            TraceSegment& segment = trace.segments[segmentTiming.segmentIndex];

            segment.gpu = makeInterval(segmentTiming.beginQuery, segmentTiming.endQuery);
            bQueueMeasured = bQueueMeasured || segment.gpu.valid;

            for (std::size_t j = 0; j < segmentTiming.nodeQueries.size(); ++j)
            {
                const std::size_t nodeIndex = segment.begin + j;
                if (nodeIndex >= trace.nodes.size()) break;
                const auto& [beginQuery, endQuery] = segmentTiming.nodeQueries[j];
                trace.nodes[nodeIndex].gpu = makeInterval(beginQuery, endQuery);
                bQueueMeasured = bQueueMeasured || trace.nodes[nodeIndex].gpu.valid;
            }
        }

        if (!queue.segments.empty())
        {
            // The whole-queue interval spans the queue's first segment begin to its last segment end.
            pQueueInterval->gpu = makeInterval(queue.segments.front().beginQuery, queue.segments.back().endQuery);
            bQueueMeasured = bQueueMeasured || pQueueInterval->gpu.valid;
        }

        if (bQueueMeasured)
        {
            bAnyValid = true;
            if (std::find(measuredFamilies.begin(), measuredFamilies.end(), queue.family) == measuredFamilies.end())
            {
                measuredFamilies.emplace_back(queue.family);
            }
        }
    }

    timestamps.bCalibrated = bCalibrated;
    timestamps.bKnown = bAnyValid;
    if (!measuredFamilies.empty())
    {
        // One queue family is one clock. Two families are comparable only when a calibrated-timestamp sample
        // succeeded for this execution; timestampComputeAndGraphics is not used as a proxy.
        timestamps.bSharedDomain = measuredFamilies.size() == 1 || bCalibrated;
    }
    return bAnyValid;
}
}  // namespace Muyo::RenderGraph
