// Device-free tests for GPU timestamp layout and interval assembly (#197, M2 timing half).
//
// The device cases in `rg_tests` prove a real query pool produces real numbers; these cases prove the
// properties a hand-built plan cannot fake: a plan never claims timings, a valid interval only appears when
// both query results are available and strictly increasing, scaling uses the device period, a lane whose
// family cannot timestamp stays invalid rather than zero, and cross-family comparability follows the
// clock-domain policy rather than `timestampComputeAndGraphics`.

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "RenderGraph/RenderGraphNodeResource.h"
#include "RenderGraph/RenderGraphTiming.h"
#include "RenderGraph/RenderGraphTrace.h"

using namespace Muyo::RenderGraph;

namespace
{
using UseList = std::vector<TraceUseView>;

/// A plan shaped to exercise every timing case: two graphics segments around an async compute segment,
/// plus a host node. The GPU node map is shadow(0), gbuffer(1) on gfx; bloomDown(2), bloomBlur(3) on
/// async compute; present(4) on gfx; upload(5) is host-side and has no GPU interval.
struct TimingFixture
{
    UseList shadowUses;
    UseList gbufferUses;
    UseList bloomDownUses;
    UseList bloomBlurUses;
    UseList presentUses;
    UseList uploadUses;

    std::vector<TraceNodeView> nodes;
    RenderGraphExecutionPlan plan;
    TraceScope scope;

    TimingFixture(uint32_t graphicsFamily = 0, uint32_t computeFamily = 1, uint32_t validBitsGraphics = 64,
                  uint32_t validBitsCompute = 64, double periodNs = 10.0, bool bDedicatedCompute = true)
    {
        shadowUses = {{.handle = "shadow.depth", .io = ResourceIOType::WRITE}};
        gbufferUses = {{.handle = "gbuffer.albedo", .io = ResourceIOType::WRITE},
                       {.handle = "shadow.depth", .io = ResourceIOType::READ}};
        bloomDownUses = {{.handle = "gbuffer.albedo", .io = ResourceIOType::READ},
                         {.handle = "bloom.mips", .io = ResourceIOType::WRITE}};
        bloomBlurUses = {{.handle = "bloom.mips", .io = ResourceIOType::READ_WRITE}};
        presentUses = {{.handle = "swapchain", .io = ResourceIOType::TRANSFER_WRITE}};
        uploadUses = {{.handle = "particles", .io = ResourceIOType::HOST_WRITE}};

        nodes = {
            {.name = "shadow", .queueType = QueueType::GRAPHICS, .bAsync = false, .uses = shadowUses},
            {.name = "gbuffer", .queueType = QueueType::GRAPHICS, .bAsync = false, .uses = gbufferUses},
            {.name = "bloomDown", .queueType = QueueType::COMPUTE, .bAsync = true, .uses = bloomDownUses},
            {.name = "bloomBlur", .queueType = QueueType::COMPUTE, .bAsync = true, .uses = bloomBlurUses},
            {.name = "present", .queueType = QueueType::GRAPHICS, .bAsync = false, .uses = presentUses},
            {.name = "upload", .queueType = QueueType::CPU, .bAsync = false, .uses = uploadUses},
        };

        plan.segments = {
            {.queueType = QueueType::GRAPHICS, .begin = 0, .end = 2},
            {.queueType = QueueType::COMPUTE, .begin = 2, .end = 4},
            {.queueType = QueueType::GRAPHICS, .begin = 4, .end = 5},
        };
        plan.cpuNodes = {5};
        plan.transfers = {
            {.producer = 0, .consumer = 1, .handle = "gbuffer.albedo", .producerFamily = 0, .consumerFamily = 1}};

        scope = {.deviceName = "test device",
                 .graphicsFamily = graphicsFamily,
                 .computeFamily = computeFamily,
                 .bDedicatedCompute = bDedicatedCompute,
                 .inFlightCount = 2};
        scope.timestamps.validBitsGraphics = validBitsGraphics;
        scope.timestamps.validBitsCompute = validBitsCompute;
        scope.timestamps.periodNs = periodNs;
        scope.timestamps.bSharedDomain = !bDedicatedCompute;
    }

    TraceTimingLayout Layout() const
    {
        return BuildTraceTimingLayout(plan, scope.graphicsFamily, scope.computeFamily,
                                      scope.timestamps.validBitsGraphics, scope.timestamps.validBitsCompute);
    }

    RenderGraphTrace Trace() const { return TracePlan(plan, nodes, scope); }
};

/// Fill every query of every timed queue with a strictly increasing synthetic timestamp.
/// @param layout Layout to size the samples for.
/// @param base First tick value.
/// @param step Tick increment between consecutive local queries.
/// @return Flat samples in layout order.
std::vector<TraceTimestampSample> MonotonicSamples(const TraceTimingLayout& layout, uint64_t base = 1000,
                                                   uint64_t step = 10)
{
    std::vector<TraceTimestampSample> samples(layout.totalQueryCount);
    for (const TraceQueueTiming& queue : layout.queues)
    {
        for (uint32_t local = 0; local < queue.queryCount; ++local)
        {
            samples[static_cast<std::size_t>(queue.firstQuery) + local] = {
                .ticks = base + static_cast<uint64_t>(local) * step, .bAvailable = true};
        }
    }
    return samples;
}

/// @return The flat sample index for a queue-local query.
std::size_t FlatIndex(const TraceQueueTiming& queue, uint32_t localQuery)
{
    return static_cast<std::size_t>(queue.firstQuery) + localQuery;
}

/// @return The node with `name` in `trace`.
const TraceNode& NodeNamed(const RenderGraphTrace& trace, std::string_view name)
{
    for (const TraceNode& node : trace.nodes)
    {
        if (node.name == name) return node;
    }
    FAIL("no node named " << name);
    return trace.nodes.front();
}

/// @return The queue entry for `queueType` in `trace`.
const TraceQueueInterval& QueueOf(const RenderGraphTrace& trace, QueueType queueType)
{
    for (const TraceQueueInterval& queue : trace.queues)
    {
        if (queue.queueType == queueType) return queue;
    }
    FAIL("no queue entry for " << NameOf(queueType));
    return trace.queues.front();
}
}  // namespace

TEST_CASE("RenderGraphTiming: a structural plan never claims timings", "[RenderGraphTrace][Timing]")
{
    TimingFixture fixture;
    // Even a caller that hands a scope claiming a prior readback and calibration gets a structural trace:
    // `TracePlan` records no measurement, so it must not report one.
    fixture.scope.timestamps.bKnown = true;
    fixture.scope.timestamps.bCalibrated = true;
    fixture.scope.timestamps.bSharedDomain = true;

    const RenderGraphTrace trace = fixture.Trace();
    REQUIRE(trace.segments.size() == 3);
    REQUIRE(trace.queues.size() == 2);
    CHECK(trace.queues[0].queueType == QueueType::GRAPHICS);
    CHECK(trace.queues[0].family == 0);
    CHECK(trace.queues[1].queueType == QueueType::COMPUTE);
    CHECK(trace.queues[1].family == 1);

    CHECK_FALSE(trace.scope.timestamps.bKnown);
    CHECK_FALSE(trace.scope.timestamps.bCalibrated);
    for (const TraceNode& node : trace.nodes)
    {
        CHECK_FALSE(node.gpu.valid);
        CHECK(node.gpu.beginNs == 0);
        CHECK(node.gpu.endNs == 0);
    }
    for (const TraceSegment& segment : trace.segments)
    {
        CHECK_FALSE(segment.gpu.valid);
    }
    for (const TraceQueueInterval& queue : trace.queues)
    {
        CHECK_FALSE(queue.gpu.valid);
    }

    const std::string json = ToJson(trace);
    CHECK(json.find("\"timings\":false") != std::string::npos);
    CHECK(json.find("\"queues\"") != std::string::npos);
    CHECK(json.find("\"gpu\":{\"valid\":false") != std::string::npos);
    CHECK(ToText(trace).find("timings=unavailable") != std::string::npos);
}

TEST_CASE("RenderGraphTiming: query layout covers every segment and node per queue", "[RenderGraphTrace][Timing]")
{
    TimingFixture fixture;
    const TraceTimingLayout layout = fixture.Layout();
    REQUIRE(layout.queues.size() == 2);
    CHECK(layout.HasTimedQueue());
    // gfx: s0 has 2 nodes (2 + 4 = 6 queries), s2 has 1 node (2 + 2 = 4 queries) -> 10.
    // compute: s1 has 2 nodes -> 6 queries.
    CHECK(layout.totalQueryCount == 16);

    const TraceQueueTiming* pGraphics = layout.Find(QueueType::GRAPHICS);
    REQUIRE(pGraphics != nullptr);
    CHECK(pGraphics->family == 0);
    CHECK(pGraphics->validBits == 64);
    CHECK(pGraphics->queryCount == 10);
    CHECK(pGraphics->firstQuery == 0);
    REQUIRE(pGraphics->segments.size() == 2);
    CHECK(pGraphics->segments[0].segmentIndex == 0);
    CHECK(pGraphics->segments[0].beginQuery == 0);
    CHECK(pGraphics->segments[0].endQuery == 5);
    REQUIRE(pGraphics->segments[0].nodeQueries.size() == 2);
    CHECK(pGraphics->segments[0].nodeQueries[0] == std::pair<uint32_t, uint32_t>{1, 2});
    CHECK(pGraphics->segments[0].nodeQueries[1] == std::pair<uint32_t, uint32_t>{3, 4});
    CHECK(pGraphics->segments[1].segmentIndex == 2);
    CHECK(pGraphics->segments[1].beginQuery == 6);
    CHECK(pGraphics->segments[1].endQuery == 9);
    REQUIRE(pGraphics->segments[1].nodeQueries.size() == 1);
    CHECK(pGraphics->segments[1].nodeQueries[0] == std::pair<uint32_t, uint32_t>{7, 8});

    const TraceQueueTiming* pCompute = layout.Find(QueueType::COMPUTE);
    REQUIRE(pCompute != nullptr);
    CHECK(pCompute->family == 1);
    CHECK(pCompute->queryCount == 6);
    CHECK(pCompute->firstQuery == 10);  // after the graphics queue's 10 queries
    REQUIRE(pCompute->segments.size() == 1);
    CHECK(pCompute->segments[0].segmentIndex == 1);
    CHECK(pCompute->segments[0].beginQuery == 0);
    CHECK(pCompute->segments[0].endQuery == 5);

    CHECK(layout.QueryCountFor(QueueType::GRAPHICS) == 10);
    CHECK(layout.QueryCountFor(QueueType::COMPUTE) == 6);
    CHECK(layout.Find(QueueType::COPY) == nullptr);
    REQUIRE(layout.FindSegment(1) != nullptr);
    CHECK(layout.FindSegment(1)->beginQuery == 0);
    CHECK(layout.FindSegment(3) == nullptr);
}

TEST_CASE("RenderGraphTiming: readback fills per-node, per-segment and whole-queue intervals",
          "[RenderGraphTrace][Timing]")
{
    TimingFixture fixture;
    const TraceTimingLayout layout = fixture.Layout();
    const std::vector<TraceTimestampSample> samples = MonotonicSamples(layout);

    RenderGraphTrace trace = fixture.Trace();
    REQUIRE(ApplyTraceTimings(trace, layout, samples, /*bCalibrated=*/true));

    constexpr uint64_t kBase = 1000;
    constexpr uint64_t kStep = 10;
    constexpr double kPeriod = 10.0;
    const auto ns = [](uint64_t ticks) { return static_cast<uint64_t>(ticks * kPeriod); };

    // Values come from the supplied ticks, not from node counts or plan shape.
    const TraceNode& shadow = NodeNamed(trace, "shadow");
    REQUIRE(shadow.gpu.valid);
    CHECK(shadow.gpu.beginNs == ns(kBase + 1 * kStep));
    CHECK(shadow.gpu.endNs == ns(kBase + 2 * kStep));
    const TraceNode& gbuffer = NodeNamed(trace, "gbuffer");
    REQUIRE(gbuffer.gpu.valid);
    CHECK(gbuffer.gpu.beginNs == ns(kBase + 3 * kStep));
    CHECK(gbuffer.gpu.endNs == ns(kBase + 4 * kStep));

    const TraceNode& bloomDown = NodeNamed(trace, "bloomDown");
    REQUIRE(bloomDown.gpu.valid);
    CHECK(bloomDown.gpu.beginNs == ns(kBase + 1 * kStep));  // compute queue's local query 1
    CHECK(bloomDown.gpu.endNs == ns(kBase + 2 * kStep));
    const TraceNode& present = NodeNamed(trace, "present");
    REQUIRE(present.gpu.valid);
    CHECK(present.gpu.beginNs == ns(kBase + 7 * kStep));  // graphics segment 2, node query 7
    CHECK(present.gpu.endNs == ns(kBase + 8 * kStep));
    // A CPU node has no GPU interval even though the execution was timed.
    CHECK_FALSE(NodeNamed(trace, "upload").gpu.valid);

    // Segment intervals span their own begin/end queries.
    REQUIRE(trace.segments[0].gpu.valid);
    CHECK(trace.segments[0].gpu.beginNs == ns(kBase + 0 * kStep));
    CHECK(trace.segments[0].gpu.endNs == ns(kBase + 5 * kStep));
    REQUIRE(trace.segments[1].gpu.valid);
    CHECK(trace.segments[1].gpu.beginNs == ns(kBase + 0 * kStep));
    CHECK(trace.segments[1].gpu.endNs == ns(kBase + 5 * kStep));
    REQUIRE(trace.segments[2].gpu.valid);
    CHECK(trace.segments[2].gpu.beginNs == ns(kBase + 6 * kStep));
    CHECK(trace.segments[2].gpu.endNs == ns(kBase + 9 * kStep));

    // The whole-queue interval spans the queue's first segment begin to its last segment end.
    const TraceQueueInterval& graphicsQueue = QueueOf(trace, QueueType::GRAPHICS);
    REQUIRE(graphicsQueue.gpu.valid);
    CHECK(graphicsQueue.gpu.beginNs == ns(kBase + 0 * kStep));
    CHECK(graphicsQueue.gpu.endNs == ns(kBase + 9 * kStep));
    const TraceQueueInterval& computeQueue = QueueOf(trace, QueueType::COMPUTE);
    REQUIRE(computeQueue.gpu.valid);
    CHECK(computeQueue.gpu.beginNs == ns(kBase + 0 * kStep));
    CHECK(computeQueue.gpu.endNs == ns(kBase + 5 * kStep));

    // Both families measured and calibration succeeded: the lanes share one clock domain.
    CHECK(trace.scope.timestamps.bKnown);
    CHECK(trace.scope.timestamps.bCalibrated);
    CHECK(trace.scope.timestamps.bSharedDomain);

    const std::string json = ToJson(trace);
    CHECK(json.find("\"timings\":true") != std::string::npos);
    CHECK(json.find("\"gpu\":{\"valid\":true,\"begin_ns\":" + std::to_string(shadow.gpu.beginNs) +
                    ",\"end_ns\":" + std::to_string(shadow.gpu.endNs) + "}") != std::string::npos);
    const std::string text = ToText(trace);
    CHECK(text.find("timings=measured") != std::string::npos);
    CHECK(text.find("period=10.000 ns") != std::string::npos);
    CHECK(text.find("shared-clock=yes") != std::string::npos);
    CHECK(text.find("calibrated=yes") != std::string::npos);
    CHECK(text.find("node shadow  gpu") != std::string::npos);
    CHECK(text.find("queue   gfx family=0  gpu") != std::string::npos);
}

TEST_CASE("RenderGraphTiming: scaling uses the device period and rejects zero-duration pairs",
          "[RenderGraphTrace][Timing]")
{
    TimingFixture fixture(0, 1, 64, 64, /*periodNs=*/2.5);
    const TraceTimingLayout layout = fixture.Layout();
    const std::vector<TraceTimestampSample> samples = MonotonicSamples(layout, /*base=*/1000, /*step=*/10);

    RenderGraphTrace trace = fixture.Trace();
    REQUIRE(ApplyTraceTimings(trace, layout, samples, false));
    const TraceNode& shadow = NodeNamed(trace, "shadow");
    REQUIRE(shadow.gpu.valid);
    // ticks 1010 * 2.5 = 2525 ns; ticks 1020 * 2.5 = 2550 ns.
    CHECK(shadow.gpu.beginNs == 2525);
    CHECK(shadow.gpu.endNs == 2550);

    // Equal begin and end ticks are not a measurement: valid stays false, never a zero-duration interval.
    std::vector<TraceTimestampSample> equal = samples;
    for (TraceTimestampSample& sample : equal) sample.ticks = 5000;
    RenderGraphTrace equalTrace = fixture.Trace();
    CHECK_FALSE(ApplyTraceTimings(equalTrace, layout, equal, false));
    CHECK_FALSE(equalTrace.scope.timestamps.bKnown);
    // With no measured family the device-level clock-domain capability is left as the scope stated it.
    CHECK_FALSE(equalTrace.scope.timestamps.bSharedDomain);
    for (const TraceNode& node : equalTrace.nodes)
    {
        CHECK_FALSE(node.gpu.valid);
        CHECK(node.gpu.beginNs == 0);
        CHECK(node.gpu.endNs == 0);
    }
    CHECK(ToJson(equalTrace).find("\"timings\":false") != std::string::npos);

    // A zero timestamp period cannot scale ticks to nanoseconds; nothing is claimed.
    TimingFixture zeroPeriodFixture(0, 1, 64, 64, /*periodNs=*/0.0);
    const TraceTimingLayout zeroPeriodLayout = zeroPeriodFixture.Layout();
    RenderGraphTrace zeroPeriodTrace = zeroPeriodFixture.Trace();
    CHECK_FALSE(ApplyTraceTimings(zeroPeriodTrace, zeroPeriodLayout, MonotonicSamples(zeroPeriodLayout), true));
    CHECK_FALSE(zeroPeriodTrace.scope.timestamps.bKnown);
    for (const TraceSegment& segment : zeroPeriodTrace.segments) CHECK_FALSE(segment.gpu.valid);
}

TEST_CASE("RenderGraphTiming: unavailable and unmeasurable intervals stay invalid, not zero",
          "[RenderGraphTrace][Timing]")
{
    TimingFixture fixture;
    const TraceTimingLayout layout = fixture.Layout();

    SECTION("one unavailable node query invalidates only that node")
    {
        std::vector<TraceTimestampSample> samples = MonotonicSamples(layout);
        const TraceQueueTiming* pGraphics = layout.Find(QueueType::GRAPHICS);
        REQUIRE(pGraphics != nullptr);
        const TraceSegmentTiming& first = pGraphics->segments[0];
        REQUIRE(first.nodeQueries.size() == 2);
        samples[FlatIndex(*pGraphics, first.nodeQueries[1].second)].bAvailable = false;

        RenderGraphTrace trace = fixture.Trace();
        REQUIRE(ApplyTraceTimings(trace, layout, samples, false));
        CHECK_FALSE(NodeNamed(trace, "gbuffer").gpu.valid);
        CHECK(NodeNamed(trace, "shadow").gpu.valid);
        CHECK(trace.segments[0].gpu.valid);
        CHECK(trace.scope.timestamps.bKnown);
    }

    SECTION("a non-monotonic pair is rejected rather than reported as a wrapped duration")
    {
        std::vector<TraceTimestampSample> samples = MonotonicSamples(layout);
        const TraceQueueTiming* pGraphics = layout.Find(QueueType::GRAPHICS);
        REQUIRE(pGraphics != nullptr);
        const TraceSegmentTiming& first = pGraphics->segments[0];
        REQUIRE(first.nodeQueries.size() == 2);
        samples[FlatIndex(*pGraphics, first.nodeQueries[0].first)].ticks = 9000;
        samples[FlatIndex(*pGraphics, first.nodeQueries[0].second)].ticks = 8000;

        RenderGraphTrace trace = fixture.Trace();
        REQUIRE(ApplyTraceTimings(trace, layout, samples, false));
        CHECK_FALSE(NodeNamed(trace, "shadow").gpu.valid);
        CHECK(NodeNamed(trace, "gbuffer").gpu.valid);
    }

    SECTION("a compute family with zero timestampValidBits leaves compute lanes invalid")
    {
        TimingFixture computeUntimed(0, 1, /*validBitsGraphics=*/64, /*validBitsCompute=*/0);
        const TraceTimingLayout computeLayout = computeUntimed.Layout();
        CHECK(computeLayout.HasTimedQueue());
        CHECK(computeLayout.QueryCountFor(QueueType::COMPUTE) == 0);
        std::vector<TraceTimestampSample> samples = MonotonicSamples(computeLayout);

        RenderGraphTrace trace = computeUntimed.Trace();
        REQUIRE(ApplyTraceTimings(trace, computeLayout, samples, false));
        CHECK(trace.scope.timestamps.bKnown);
        // Graphics is measured and is the only measured family, so the lanes in this trace share a domain.
        CHECK(trace.scope.timestamps.bSharedDomain);
        CHECK(NodeNamed(trace, "shadow").gpu.valid);
        CHECK(NodeNamed(trace, "present").gpu.valid);
        CHECK_FALSE(NodeNamed(trace, "bloomDown").gpu.valid);
        CHECK_FALSE(NodeNamed(trace, "bloomBlur").gpu.valid);
        CHECK_FALSE(trace.segments[1].gpu.valid);
        CHECK_FALSE(QueueOf(trace, QueueType::COMPUTE).gpu.valid);
        CHECK(NodeNamed(trace, "bloomDown").gpu.beginNs == 0);
        CHECK(ToText(trace).find("gpu  unavailable") != std::string::npos);
    }

    SECTION("no timestamp-capable queue leaves the whole trace unmeasured")
    {
        TimingFixture untimed(0, 1, /*validBitsGraphics=*/0, /*validBitsCompute=*/0);
        const TraceTimingLayout untimedLayout = untimed.Layout();
        CHECK_FALSE(untimedLayout.HasTimedQueue());
        CHECK(untimedLayout.totalQueryCount == 0);
        CHECK(untimedLayout.QueryCountFor(QueueType::GRAPHICS) == 0);

        RenderGraphTrace trace = untimed.Trace();
        CHECK_FALSE(ApplyTraceTimings(trace, untimedLayout, {}, true));
        CHECK_FALSE(trace.scope.timestamps.bKnown);
        for (const TraceNode& node : trace.nodes) CHECK_FALSE(node.gpu.valid);
        for (const TraceSegment& segment : trace.segments) CHECK_FALSE(segment.gpu.valid);
        for (const TraceQueueInterval& queue : trace.queues) CHECK_FALSE(queue.gpu.valid);
        CHECK(ToJson(trace).find("\"timings\":false") != std::string::npos);
    }
}

TEST_CASE("RenderGraphTiming: clock-domain policy does not trust a single queue-family guess",
          "[RenderGraphTrace][Timing]")
{
    // Dedicated compute, no calibrated-timestamp sample: graphics and compute intervals are each measured,
    // but the trace does not claim they share a clock domain.
    {
        TimingFixture dedicated;
        const TraceTimingLayout layout = dedicated.Layout();
        RenderGraphTrace trace = dedicated.Trace();
        REQUIRE(ApplyTraceTimings(trace, layout, MonotonicSamples(layout), /*bCalibrated=*/false));
        CHECK(trace.scope.timestamps.bKnown);
        CHECK_FALSE(trace.scope.timestamps.bCalibrated);
        CHECK_FALSE(trace.scope.timestamps.bSharedDomain);
        CHECK(NodeNamed(trace, "shadow").gpu.valid);
        CHECK(NodeNamed(trace, "bloomDown").gpu.valid);
        CHECK(ToText(trace).find("shared-clock=no") != std::string::npos);
    }

    // The same topology with a successful calibration sample is comparable.
    {
        TimingFixture dedicated;
        const TraceTimingLayout layout = dedicated.Layout();
        RenderGraphTrace trace = dedicated.Trace();
        REQUIRE(ApplyTraceTimings(trace, layout, MonotonicSamples(layout), /*bCalibrated=*/true));
        CHECK(trace.scope.timestamps.bCalibrated);
        CHECK(trace.scope.timestamps.bSharedDomain);
    }

    // One queue family (the single-family llvmpipe topology) needs no calibration: there is only one clock.
    {
        TimingFixture singleFamily(/*graphicsFamily=*/0, /*computeFamily=*/0, 64, 64, 10.0,
                                   /*bDedicatedCompute=*/false);
        const TraceTimingLayout layout = singleFamily.Layout();
        RenderGraphTrace trace = singleFamily.Trace();
        REQUIRE(ApplyTraceTimings(trace, layout, MonotonicSamples(layout), /*bCalibrated=*/false));
        CHECK(trace.scope.timestamps.bKnown);
        CHECK_FALSE(trace.scope.timestamps.bCalibrated);
        CHECK(trace.scope.timestamps.bSharedDomain);
        CHECK(layout.Find(QueueType::COMPUTE)->family == layout.Find(QueueType::GRAPHICS)->family);
        CHECK(NodeNamed(trace, "bloomDown").gpu.valid);
    }
}

TEST_CASE("RenderGraphTiming: analysis derives occupancy, bubbles and a critical path from a measured trace",
          "[RenderGraphTrace][Timing]")
{
    TimingFixture fixture;
    const TraceTimingLayout layout = fixture.Layout();
    RenderGraphTrace trace = fixture.Trace();
    REQUIRE(ApplyTraceTimings(trace, layout, MonotonicSamples(layout), /*bCalibrated=*/true));
    // Dedicated compute plus a successful calibration: the lanes share one clock domain, so the analysis may
    // combine them.
    REQUIRE(trace.scope.timestamps.bSharedDomain);

    const TraceAnalysis analysis = Analyse(trace);

    // Lane occupancy: graphics ran segments 0 (500 ns) and 2 (300 ns) over 10000..10900 ns; compute ran
    // segment 1 (500 ns) over 10000..10500 ns.
    REQUIRE(analysis.lanes.size() == 2);
    CHECK(analysis.lanes[0].lane == QueueType::GRAPHICS);
    CHECK(analysis.lanes[0].busyNs == 800);
    CHECK(analysis.lanes[0].spanNs == 900);
    CHECK(analysis.lanes[1].lane == QueueType::COMPUTE);
    CHECK(analysis.lanes[1].busyNs == 500);
    CHECK(analysis.lanes[1].spanNs == 500);

    // One gap: the graphics lane is idle between segment 0's end (10500 ns) and segment 2's begin (10600 ns).
    // Segment 2 has no recorded dependencies, so nothing is attributable and nothing is skipped.
    REQUIRE(analysis.bubbles.size() == 1);
    const TraceBubble& bubble = analysis.bubbles[0];
    CHECK(bubble.lane == QueueType::GRAPHICS);
    CHECK(bubble.beginNs == 10500);
    CHECK(bubble.endNs == 10600);
    CHECK(bubble.durationNs == 100);
    CHECK_FALSE(bubble.bAttributable);
    CHECK_FALSE(bubble.bHasBlockingEdge);
    CHECK_FALSE(bubble.bCrossFamilySkipped);

    // The only ordering edge is the transfer segment 0 -> segment 1, so the critical path is those two
    // segments: 500 + 500 ns. Segment 2 is isolated and off the path.
    REQUIRE(analysis.criticalPath.bAvailable);
    CHECK(analysis.criticalPath.totalNs == 1000);
    REQUIRE(analysis.criticalPath.segments.size() == 2);
    CHECK(analysis.criticalPath.segments[0].segment == 0);
    CHECK(analysis.criticalPath.segments[0].nodes == std::vector<std::size_t>{0, 1});
    CHECK(analysis.criticalPath.segments[0].durationNs == 500);
    CHECK(analysis.criticalPath.segments[1].segment == 1);
    CHECK(analysis.criticalPath.segments[1].nodes == std::vector<std::size_t>{2, 3});
    CHECK(analysis.criticalPath.segments[1].durationNs == 500);

    // Without the calibration sample the dedicated lanes are not comparable, so the path is unavailable even
    // though every segment is measured.
    RenderGraphTrace uncalibrated = fixture.Trace();
    REQUIRE(ApplyTraceTimings(uncalibrated, layout, MonotonicSamples(layout), /*bCalibrated=*/false));
    CHECK_FALSE(uncalibrated.scope.timestamps.bSharedDomain);
    CHECK_FALSE(Analyse(uncalibrated).criticalPath.bAvailable);
}

TEST_CASE("RenderGraphTiming: an empty trace has no analysis and no critical path", "[RenderGraphTrace][Timing]")
{
    // The analysis must not index into empty vectors: a trace with no segments reports no lane occupancy and
    // no bubbles, and the critical path is explicitly unavailable - the vacuous "all measured" of an empty
    // list would otherwise let the backtrack read `pred[0]` out of an empty vector.
    RenderGraphTrace empty;
    empty.scope.timestamps.bSharedDomain = true;
    const TraceAnalysis analysis = Analyse(empty);
    CHECK(analysis.lanes.empty());
    CHECK(analysis.bubbles.empty());
    CHECK_FALSE(analysis.criticalPath.bAvailable);
    CHECK(analysis.criticalPath.segments.empty());
}

TEST_CASE("RenderGraphTiming: summaries and diffs aggregate measured traces under the clock-domain policy",
          "[RenderGraphTrace][Timing]")
{
    // Two runs of the same topology, plus one with a doubled timestamp period.
    TimingFixture fixture;
    const TraceTimingLayout layout = fixture.Layout();
    RenderGraphTrace first = fixture.Trace();
    REQUIRE(ApplyTraceTimings(first, layout, MonotonicSamples(layout), /*bCalibrated=*/true));
    RenderGraphTrace second = fixture.Trace();
    REQUIRE(ApplyTraceTimings(second, layout, MonotonicSamples(layout), /*bCalibrated=*/true));
    TimingFixture doubled(0, 1, 64, 64, /*periodNs=*/20.0);
    const TraceTimingLayout doubledLayout = doubled.Layout();
    RenderGraphTrace slow = doubled.Trace();
    REQUIRE(ApplyTraceTimings(slow, doubledLayout, MonotonicSamples(doubledLayout), /*bCalibrated=*/true));

    const std::vector<RenderGraphTrace> runs{first, second};
    const TraceSummary summary = Summarise(runs);
    CHECK(summary.bTopologyMatch);
    CHECK(summary.bTotalsValid);
    CHECK(summary.samples == 2);
    // Every GPU node runs 100 ns in both runs (10 ticks at 10 ns); the host node is never measured.
    REQUIRE(summary.nodes.size() == first.nodes.size());
    for (std::size_t i = 0; i < 5; ++i)
    {
        CHECK(summary.nodes[i].samples == 2);
        CHECK(summary.nodes[i].p50Ns == 100);
        CHECK(summary.nodes[i].p95Ns == 100);
    }
    CHECK(summary.nodes[5].samples == 0);
    // The execution span is one trace's 10000..10900 ns, never a sum across lanes or runs.
    CHECK(summary.minNs == 900);
    CHECK(summary.p50Ns == 900);
    CHECK(summary.p95Ns == 900);
    CHECK(summary.maxNs == 900);

    const TraceSummary slowSummary = Summarise(std::vector<RenderGraphTrace>{slow});
    CHECK(slowSummary.bTotalsValid);
    CHECK(slowSummary.p50Ns == 1800);
    CHECK(slowSummary.nodes[0].p50Ns == 200);

    // The diff is after minus before: the doubled period adds 100 ns to every node and 900 ns to the span.
    const TraceDiff diff = Diff(summary, slowSummary);
    CHECK(diff.bTotalsValid);
    CHECK(diff.spanDeltaNs == 900);
    REQUIRE(diff.nodes.size() == summary.nodes.size());
    for (std::size_t i = 0; i < 5; ++i)
    {
        CHECK(diff.nodes[i].p50DeltaNs == 100);
        CHECK(diff.nodes[i].p95DeltaNs == 100);
    }
    CHECK(diff.nodes[5].p50DeltaNs == 0);

    // A run whose clocks are not comparable contributes no span: the totals go unavailable, not zero.
    RenderGraphTrace uncalibrated = fixture.Trace();
    REQUIRE(ApplyTraceTimings(uncalibrated, layout, MonotonicSamples(layout), /*bCalibrated=*/false));
    const TraceSummary uncalibratedSummary = Summarise(std::vector<RenderGraphTrace>{uncalibrated});
    CHECK_FALSE(uncalibratedSummary.bTotalsValid);
    CHECK(uncalibratedSummary.samples == 0);
    CHECK_FALSE(Diff(summary, uncalibratedSummary).bTotalsValid);

    // The diff compares two summaries, not two runs of one trace: a different node count, or the same count
    // under different names, is a topology mismatch even though each side is internally consistent.
    TraceSummary resized = summary;
    resized.nodes.pop_back();
    CHECK_FALSE(Diff(summary, resized).bTopologyMatch);
    CHECK_FALSE(Diff(resized, summary).bTopologyMatch);
    TraceSummary renamed = summary;
    renamed.nodes[0].name = "other";
    CHECK_FALSE(Diff(summary, renamed).bTopologyMatch);
    CHECK(Diff(summary, summary).bTopologyMatch);
}
