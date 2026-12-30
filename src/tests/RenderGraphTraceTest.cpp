#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>
#include <vector>

#include "RenderGraph/RenderGraphNodeResource.h"
#include "RenderGraph/RenderGraphTrace.h"

using namespace Muyo::RenderGraph;

namespace
{
using UseList = std::vector<TraceUseView>;

/// A trace whose shape is the interesting part: a graphics segment, an async compute segment that consumes a
/// handed-over resource, then two further graphics segments split by a CPU node. Small enough to read, and it
/// exercises every edge kind and both families.
struct Fixture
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

    Fixture()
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

        // gfx[0..2) -> compute[2..4) -> gfx[4..5) -> gfx[5..6), with the CPU node after all GPU work.
        plan.segments = {
            {.queueType = QueueType::GRAPHICS, .begin = 0, .end = 2},
            {.queueType = QueueType::COMPUTE, .begin = 2, .end = 4},
            {.queueType = QueueType::GRAPHICS, .begin = 4, .end = 5},
            {.queueType = QueueType::GRAPHICS, .begin = 5, .end = 6},
        };
        plan.cpuNodes = {};
        plan.transfers = {
            {.producer = 0, .consumer = 1, .handle = "gbuffer.albedo", .producerFamily = 0, .consumerFamily = 1}};

        scope = {.deviceName = "test device",
                 .graphicsFamily = 0,
                 .computeFamily = 1,
                 .bDedicatedCompute = true,
                 .inFlightCount = 1};
    }

    RenderGraphTrace Build() const { return TracePlan(plan, nodes, scope); }
};
}  // namespace

TEST_CASE("RenderGraphTrace: the plan is recorded with its edges and their causes", "[RenderGraphTrace]")
{
    const Fixture fixture;
    const RenderGraphTrace trace = fixture.Build();

    REQUIRE(trace.nodes.size() == fixture.nodes.size());
    CHECK(trace.nodes[2].name == "bloomDown");
    CHECK(trace.nodes[2].bAsync);
    // Uses are split by `IsWrite`, so a read-write use lands in `writes` and a host write is a write.
    CHECK(trace.nodes[1].reads == std::vector<ResourceHandle>{"shadow.depth"});
    CHECK(trace.nodes[1].writes == std::vector<ResourceHandle>{"gbuffer.albedo"});
    CHECK(trace.nodes[3].writes == std::vector<ResourceHandle>{"bloom.mips"});
    CHECK(trace.nodes[5].writes == std::vector<ResourceHandle>{"particles"});

    REQUIRE(trace.segments.size() == 4);
    // Queue keys resolve to families through the scope, so the trace says which family actually ran the work.
    CHECK(trace.segments[0].family == 0);
    CHECK(trace.segments[1].queueType == QueueType::COMPUTE);
    CHECK(trace.segments[1].family == 1);
    CHECK(trace.segments[2].family == 0);

    // The transfer is an edge *with its cause*, not just a pair of indices.
    REQUIRE(trace.segments[1].dependsOn.size() == 1);
    CHECK(trace.segments[1].dependsOn[0].from == 0);
    CHECK(trace.segments[1].dependsOn[0].to == 1);
    CHECK(trace.segments[1].dependsOn[0].resource == "gbuffer.albedo");
    CHECK(trace.segments[1].dependsOn[0].kind == TraceEdgeKind::Transfer);

    // Different queue families share no program order, so no edge is recorded between them beyond the transfer.
    CHECK(trace.segments[2].dependsOn.empty());

    // Two adjacent segments on one queue are ordered by program order, and that edge is recorded too - it is what
    // makes a split visible when the plan shows two segments where a reader expected one.
    REQUIRE(trace.segments[3].dependsOn.size() == 1);
    CHECK(trace.segments[3].dependsOn[0].from == 2);
    CHECK(trace.segments[3].dependsOn[0].kind == TraceEdgeKind::QueueOrder);
    CHECK(trace.segments[3].dependsOn[0].resource.empty());

    // Time is reserved and unfilled: nothing may read a zero as "instantaneous".
    for (const TraceSegment& segment : trace.segments)
    {
        CHECK_FALSE(segment.gpu.valid);
    }
    CHECK_FALSE(trace.scope.timestamps.bKnown);
}

TEST_CASE("RenderGraphTrace: a CPU node is recorded as host work, in order", "[RenderGraphTrace]")
{
    Fixture fixture;
    fixture.plan.cpuNodes = {5};
    const RenderGraphTrace trace = fixture.Build();

    CHECK(trace.cpuNodes == std::vector<std::size_t>{5});
    CHECK(trace.nodes[5].queueType == QueueType::CPU);
    // The CPU node belongs to no segment, so the plan's segments are untouched by its presence.
    CHECK(trace.segments.size() == fixture.plan.segments.size());
}

TEST_CASE("RenderGraphNodeResource: every usage has a diagnostic name", "[RenderGraphBuilder]")
{
    // The enumerators are contiguous from SAMPLED to PUSH_CONSTANTS. A new one added without a case in
    // `NameOf` stops the build (`-Wswitch`); this test pins what a diagnostic prints once it has a case.
    // `PRESENT` was the enumerator that had none, so any message naming a present use said
    // "(unknown usage)" (#169).
    for (uint8_t value = static_cast<uint8_t>(ResourceUsage::SAMPLED);
         value <= static_cast<uint8_t>(ResourceUsage::PUSH_CONSTANTS); ++value)
    {
        const auto usage = static_cast<ResourceUsage>(value);
        INFO("usage value " << static_cast<int>(value));
        CHECK(std::string(NameOf(usage)) != "(unknown usage)");
    }
    CHECK(std::string(NameOf(ResourceUsage::PRESENT)) == "PRESENT");
}

TEST_CASE("RenderGraphTrace: stage and access masks render as names, unknown bits as hex", "[RenderGraphTrace]")
{
    CHECK(NameOfPipelineStages(0) == "NONE");
    CHECK(NameOfPipelineStages(VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT) == "COLOR_ATTACHMENT_OUTPUT");
    CHECK(NameOfPipelineStages(VK_PIPELINE_STAGE_2_HOST_BIT) == "HOST");

    // The union a merged in-family barrier carries renders as both names, in table order.
    const std::string combined = NameOfPipelineStages(VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                                      VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT);
    CHECK(combined.find("EARLY_FRAGMENT") != std::string::npos);
    CHECK(combined.find("LATE_FRAGMENT") != std::string::npos);

    // A bit the table does not know is *visible*, not dropped: a new stage must not vanish from a trace.
    const std::string unknown = NameOfPipelineStages(VK_PIPELINE_STAGE_2_CONDITIONAL_RENDERING_BIT_EXT);
    CHECK(unknown.find("0x") != std::string::npos);

    CHECK(NameOfAccesses(0) == "NONE");
    CHECK(NameOfAccesses(VK_ACCESS_2_HOST_WRITE_BIT) == "HOST_WRITE");
    const std::string accessUnion = NameOfAccesses(VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    CHECK(accessUnion.find("SHADER_READ") != std::string::npos);
    CHECK(accessUnion.find("SHADER_WRITE") != std::string::npos);
}

TEST_CASE("RenderGraphTrace: JSON carries every schema field and escapes what it must", "[RenderGraphTrace]")
{
    Fixture fixture;
    RenderGraphTrace trace = fixture.Build();
    trace.execution = 7;
    // A name that would break a naive serialiser. Node names are user-supplied, so this is reachable input.
    trace.nodes[0].name = "shadow\"quoted\"\nnewline";

    TraceBarrier handover;
    handover.resource = "gbuffer.albedo";
    handover.kind = TraceBarrierKind::Image;
    handover.srcStage = NameOfPipelineStages(VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
    handover.dstStage = NameOfPipelineStages(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    handover.srcAccess = NameOfAccesses(VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    handover.dstAccess = NameOfAccesses(VK_ACCESS_2_SHADER_READ_BIT);
    handover.srcFamily = 0;
    handover.dstFamily = 1;
    handover.baseMipLevel = 1;
    handover.levelCount = 1;
    handover.baseArrayLayer = 2;
    handover.layerCount = 2;
    trace.segments[0].barriers.push_back(handover);

    const std::string json = ToJson(trace);

    // The field list is data, and this is the check that keeps it complete: a struct member that gains no field
    // fails here rather than silently missing from the contract.
    for (const TraceField& field : TraceFields())
    {
        INFO("missing field: " << field.name);
        CHECK(json.find(std::string("\"") + field.name + "\"") != std::string::npos);
    }

    // NDJSON: one object, one line, so `tail -1` is a valid document.
    CHECK(json.find('\n') == std::string::npos);
    CHECK(json.find("\\\"quoted\\\"") != std::string::npos);
    CHECK(json.find("\\nnewline") != std::string::npos);

    CHECK(json.find("\"COLOR_ATTACHMENT_WRITE\"") != std::string::npos);
    CHECK(json.find("\"src_family\":0") != std::string::npos);
    CHECK(json.find("\"dst_family\":1") != std::string::npos);
    // Schema 4: earlier image barriers carry their subresource range; this version adds the transfer
    // family/timestamp bits and queue-dependency edges for same-family queue waits.
    CHECK(trace.schema == 4);
    CHECK(json.find("\"transfer_family\":0") != std::string::npos);
    CHECK(json.find("\"valid_bits_transfer\":0") != std::string::npos);
    CHECK(json.find("\"mip_base\":1") != std::string::npos);
    CHECK(json.find("\"mip_count\":1") != std::string::npos);
    CHECK(json.find("\"layer_base\":2") != std::string::npos);
    CHECK(json.find("\"layer_count\":2") != std::string::npos);
    // Structural trace: no query was read back, so `capabilities.timings` is false and the intervals are
    // invalid. A trace delivered through the timing sink after readback reports true instead (#197).
    CHECK(json.find("\"timings\":false") != std::string::npos);
    // The stage names, not the masks.
    CHECK(json.find("COLOR_ATTACHMENT_OUTPUT") != std::string::npos);
}

TEST_CASE("RenderGraphTrace: text, dot and mermaid describe the same trace", "[RenderGraphTrace]")
{
    Fixture fixture;
    RenderGraphTrace trace = fixture.Build();
    trace.execution = 3;

    TraceBarrier barrier;
    barrier.resource = "gbuffer.albedo";
    barrier.kind = TraceBarrierKind::Image;
    barrier.srcStage = "COLOR_ATTACHMENT_OUTPUT";
    barrier.dstStage = "COMPUTE_SHADER";
    barrier.srcAccess = "COLOR_ATTACHMENT_WRITE";
    barrier.dstAccess = "SHADER_READ";
    barrier.srcFamily = 0;
    barrier.dstFamily = 1;
    barrier.baseMipLevel = 1;
    barrier.levelCount = 1;
    barrier.baseArrayLayer = 2;
    barrier.layerCount = 3;
    trace.segments[0].barriers.push_back(barrier);

    const std::string text = ToText(trace);
    CHECK(text.find("execution 3") != std::string::npos);
    CHECK(text.find("bloomDown") != std::string::npos);
    CHECK(text.find("timings=unavailable") != std::string::npos);
    // A handover shows both families, which is the fact a reviewer checks by eye.
    CHECK(text.find("family 0->1") != std::string::npos);
    // An image barrier shows the subresource range it covers, so two ranges of one image are distinguishable.
    CHECK(text.find("mips [1, 2) layers [2, 5)") != std::string::npos);

    const TraceGraph graph = ToGraph(trace);
    CHECK(graph.nodes.size() == trace.segments.size());
    std::size_t edgeCount = 0;
    for (const TraceSegment& segment : trace.segments)
    {
        edgeCount += segment.dependsOn.size();
    }
    CHECK(graph.edges.size() == edgeCount);

    // Each diagram syntax renders the graph, not a second interpretation of the trace.
    const std::string dot = ToDot(graph);
    const std::string mermaid = ToMermaid(graph);
    CHECK(dot.find("digraph") != std::string::npos);
    CHECK(mermaid.find("flowchart LR") != std::string::npos);
    for (const TraceGraphNode& node : graph.nodes)
    {
        CHECK(dot.find("s" + std::to_string(node.segment)) != std::string::npos);
        CHECK(mermaid.find("s" + std::to_string(node.segment)) != std::string::npos);
    }
    CHECK(dot.find("gbuffer.albedo (transfer)") != std::string::npos);
    CHECK(mermaid.find("gbuffer.albedo (transfer)") != std::string::npos);
}

TEST_CASE("RenderGraphTrace: node summaries use each node's own interval, not its segment's",
          "[RenderGraphTrace]")
{
    Fixture fixture;
    RenderGraphTrace trace = fixture.Build();
    // Segment 0 covers nodes 0 and 1; each node has its own interval, shorter than the segment's. The old
    // rule charged the segment's whole duration to both nodes, double-counting it.
    trace.nodes[0].gpu = {.valid = true, .beginNs = 100, .endNs = 300};
    trace.nodes[1].gpu = {.valid = true, .beginNs = 300, .endNs = 450};
    trace.segments[0].gpu = {.valid = true, .beginNs = 100, .endNs = 450};
    trace.scope.timestamps.bSharedDomain = true;

    const std::vector<RenderGraphTrace> traces{trace};
    const TraceSummary summary = Summarise(traces);

    REQUIRE(summary.nodes.size() == fixture.nodes.size());
    CHECK(summary.nodes[0].samples == 1);
    CHECK(summary.nodes[0].p50Ns == 200);  // 300 - 100, not the segment's 350.
    CHECK(summary.nodes[1].samples == 1);
    CHECK(summary.nodes[1].p50Ns == 150);  // 450 - 300.
    // The other nodes belong to unmeasured segments; nothing is invented for them.
    for (std::size_t node = 2; node < summary.nodes.size(); ++node)
    {
        CHECK(summary.nodes[node].samples == 0);
    }
    // The execution span is earliest begin to latest end of the trace, not a sum of lane time.
    CHECK(summary.bTotalsValid);
    CHECK(summary.samples == 1);
    CHECK(summary.minNs == 350);
    CHECK(summary.maxNs == 350);
}

TEST_CASE("RenderGraphTrace: percentiles follow the nearest-rank rule", "[RenderGraphTrace]")
{
    Fixture fixture;
    struct Expect
    {
        std::size_t n;
        uint64_t p50;
        uint64_t p95;
    };
    // Nearest rank: index ceil(k * n / 100) - 1 over the sorted list 1..n. n=2: p50 the first, p95 the
    // second; n=10: indices 4 and 9; n=20: indices 9 and 18.
    const std::vector<Expect> expects = {{1, 1, 1}, {2, 1, 2}, {10, 5, 10}, {20, 10, 19}};
    for (const Expect& expect : expects)
    {
        std::vector<RenderGraphTrace> traces;
        for (std::size_t i = 0; i < expect.n; ++i)
        {
            RenderGraphTrace trace = fixture.Build();
            trace.nodes[0].gpu = {.valid = true, .beginNs = 0, .endNs = i + 1};
            traces.push_back(std::move(trace));
        }
        const TraceSummary summary = Summarise(traces);
        INFO("n = " << expect.n);
        REQUIRE(summary.nodes.size() == fixture.nodes.size());
        CHECK(summary.nodes[0].samples == expect.n);
        CHECK(summary.nodes[0].p50Ns == expect.p50);
        CHECK(summary.nodes[0].p95Ns == expect.p95);
    }
}

TEST_CASE("RenderGraphTrace: totals are per-trace execution spans, not summed lane time", "[RenderGraphTrace]")
{
    Fixture fixture;
    RenderGraphTrace first = fixture.Build();
    // Two segments on one lane: the span is earliest begin to latest end (500 - 100), not the sum of the
    // two durations (300 + 300).
    first.segments[0].gpu = {.valid = true, .beginNs = 100, .endNs = 400};
    first.segments[2].gpu = {.valid = true, .beginNs = 200, .endNs = 500};
    first.scope.timestamps.bSharedDomain = true;

    RenderGraphTrace second = fixture.Build();
    second.segments[0].gpu = {.valid = true, .beginNs = 1000, .endNs = 1300};
    second.scope.timestamps.bSharedDomain = true;

    const std::vector<RenderGraphTrace> both{first, second};
    const TraceSummary summary = Summarise(both);
    CHECK(summary.bTotalsValid);
    CHECK(summary.samples == 2);
    CHECK(summary.minNs == 300);  // second trace: 1300 - 1000.
    CHECK(summary.p50Ns == 300);  // nearest rank of {300, 400}: the first.
    CHECK(summary.p95Ns == 400);
    CHECK(summary.maxNs == 400);  // first trace: 500 - 100.

    // The diff compares the p50 span of each side.
    const std::vector<RenderGraphTrace> firstOnly{first};
    const std::vector<RenderGraphTrace> secondOnly{second};
    const TraceDiff diff = Diff(Summarise(secondOnly), Summarise(firstOnly));
    CHECK(diff.bTotalsValid);
    CHECK(diff.spanDeltaNs == 100);

    // A trace whose clocks are not comparable contributes no span, and the totals go unavailable with it.
    RenderGraphTrace uncalibrated = fixture.Build();
    uncalibrated.segments[0].gpu = {.valid = true, .beginNs = 0, .endNs = 100};
    uncalibrated.scope.timestamps.bSharedDomain = false;
    const std::vector<RenderGraphTrace> mixed{first, uncalibrated};
    CHECK_FALSE(Summarise(mixed).bTotalsValid);

    // A comparable trace with nothing measured also has no span.
    RenderGraphTrace unmeasured = fixture.Build();
    unmeasured.scope.timestamps.bSharedDomain = true;
    const std::vector<RenderGraphTrace> noSpan{first, unmeasured};
    CHECK_FALSE(Summarise(noSpan).bTotalsValid);

    // An invalid side makes the whole diff invalid.
    CHECK_FALSE(Diff(summary, Summarise(noSpan)).bTotalsValid);

    // An empty set has no totals to be valid about.
    const std::vector<RenderGraphTrace> empty;
    const TraceSummary none = Summarise(empty);
    CHECK(none.nodes.empty());
    CHECK_FALSE(none.bTotalsValid);
}

TEST_CASE("RenderGraphTrace: a bubble blocks only on a producer ending strictly inside the gap",
          "[RenderGraphTrace]")
{
    Fixture fixture;
    RenderGraphTrace trace = fixture.Build();
    // Graphics lane: segments 2 and 3 measured, with a gap between them. The only candidate producer is
    // segment 2's QueueOrder edge, which ends exactly at the gap start - that is the previous segment, not
    // a blocker. The old rule counted it.
    trace.segments[2].gpu = {.valid = true, .beginNs = 200, .endNs = 300};
    trace.segments[3].gpu = {.valid = true, .beginNs = 320, .endNs = 400};
    trace.scope.timestamps.bSharedDomain = true;

    const TraceAnalysis analysis = Analyse(trace);
    REQUIRE(analysis.bubbles.size() == 1);
    const TraceBubble& bubble = analysis.bubbles[0];
    CHECK(bubble.lane == QueueType::GRAPHICS);
    CHECK(bubble.beginNs == 300);
    CHECK(bubble.endNs == 320);
    CHECK(bubble.durationNs == 20);
    CHECK(bubble.bAttributable);           // segment 2 is same-family: comparable without calibration.
    CHECK_FALSE(bubble.bHasBlockingEdge);  // its end is the gap start, not inside the gap.
    CHECK_FALSE(bubble.bCrossFamilySkipped);
    CHECK(bubble.blockingEdge.from == 0);  // default edge: nothing was found.
    CHECK(bubble.blockingEdge.to == 0);
}

TEST_CASE("RenderGraphTrace: the latest producer ending inside the gap blocks, with its full edge",
          "[RenderGraphTrace]")
{
    Fixture fixture;
    RenderGraphTrace trace = fixture.Build();
    // Graphics lane: segment 0 measured [0, 315), segment 2 [200, 300), segment 3 [320, 400). The only gap
    // is between 2 and 3, and two comparable producers end inside it: segment 0 at 315 and segment 1 at 310.
    trace.segments[0].gpu = {.valid = true, .beginNs = 0, .endNs = 315};
    trace.segments[1].gpu = {.valid = true, .beginNs = 100, .endNs = 310};
    trace.segments[2].gpu = {.valid = true, .beginNs = 200, .endNs = 300};
    trace.segments[3].gpu = {.valid = true, .beginNs = 320, .endNs = 400};
    trace.scope.timestamps.bSharedDomain = true;
    trace.segments[3].dependsOn.push_back(
        {.from = 1, .to = 3, .resource = "bloom.mips", .kind = TraceEdgeKind::Transfer});
    trace.segments[3].dependsOn.push_back(
        {.from = 0, .to = 3, .resource = "", .kind = TraceEdgeKind::QueueOrder});

    const TraceAnalysis analysis = Analyse(trace);
    REQUIRE(analysis.bubbles.size() == 1);
    const TraceBubble& bubble = analysis.bubbles[0];
    CHECK(bubble.bAttributable);
    CHECK(bubble.bHasBlockingEdge);
    CHECK_FALSE(bubble.bCrossFamilySkipped);
    // The latest end wins: segment 0 at 315, not segment 1 at 310.
    CHECK(bubble.blockingEdge.from == 0);
    CHECK(bubble.blockingEdge.to == 3);
    CHECK(bubble.blockingEdge.kind == TraceEdgeKind::QueueOrder);
    CHECK(bubble.blockingEdge.resource.empty());
}

TEST_CASE("RenderGraphTrace: without a shared domain, same-family bubbles attribute and cross-family ones are skipped",
          "[RenderGraphTrace]")
{
    Fixture fixture;
    RenderGraphTrace trace = fixture.Build();
    // Multi-family, no calibration: `bSharedDomain` stays false. The gap is on the graphics lane between
    // segments 2 and 3; the candidates are segment 0 (family 0, ends at 310), segment 2 (family 0, ends at
    // the gap start) and segment 1 (family 1, unmeasured).
    trace.segments[0].gpu = {.valid = true, .beginNs = 0, .endNs = 310};
    trace.segments[2].gpu = {.valid = true, .beginNs = 200, .endNs = 300};
    trace.segments[3].gpu = {.valid = true, .beginNs = 320, .endNs = 400};
    trace.segments[3].dependsOn.push_back(
        {.from = 0, .to = 3, .resource = "", .kind = TraceEdgeKind::QueueOrder});
    trace.segments[3].dependsOn.push_back(
        {.from = 1, .to = 3, .resource = "bloom.mips", .kind = TraceEdgeKind::Transfer});

    const TraceAnalysis analysis = Analyse(trace);
    REQUIRE(analysis.bubbles.size() == 1);
    const TraceBubble& bubble = analysis.bubbles[0];
    CHECK(bubble.beginNs == 300);
    CHECK(bubble.endNs == 320);
    // The same-family producer (segment 0) is comparable without calibration and blocks the gap.
    CHECK(bubble.bAttributable);
    CHECK(bubble.bHasBlockingEdge);
    CHECK(bubble.blockingEdge.from == 0);
    CHECK(bubble.blockingEdge.kind == TraceEdgeKind::QueueOrder);
    // The cross-family producer (segment 1) is skipped for lack of a shared domain, and that is explicit.
    CHECK(bubble.bCrossFamilySkipped);
}

TEST_CASE("RenderGraphTrace: the critical path needs comparable clocks, full measurement and order",
          "[RenderGraphTrace]")
{
    Fixture fixture;
    RenderGraphTrace trace = fixture.Build();
    trace.segments[0].gpu = {.valid = true, .beginNs = 0, .endNs = 100};
    trace.segments[1].gpu = {.valid = true, .beginNs = 100, .endNs = 300};
    trace.segments[2].gpu = {.valid = true, .beginNs = 300, .endNs = 350};
    trace.segments[3].gpu = {.valid = true, .beginNs = 350, .endNs = 500};
    trace.scope.timestamps.bSharedDomain = true;
    // A same-family dependency between the compute segment and the second graphics segment, so the path
    // runs through both lanes: 0 -> 1 -> 2 -> 3.
    trace.segments[2].dependsOn.push_back(
        {.from = 1, .to = 2, .resource = "bloom.mips", .kind = TraceEdgeKind::QueueDependency});

    const TraceAnalysis analysis = Analyse(trace);
    CHECK(analysis.criticalPath.bAvailable);
    CHECK(analysis.criticalPath.totalNs == 500);  // 100 + 200 + 50 + 150.
    REQUIRE(analysis.criticalPath.segments.size() == 4);
    CHECK(analysis.criticalPath.segments[0].segment == 0);
    CHECK(analysis.criticalPath.segments[3].segment == 3);
    CHECK(analysis.criticalPath.segments[3].durationNs == 150);

    // Incomparable clocks: unavailable, not a fabricated sum.
    RenderGraphTrace uncalibrated = trace;
    uncalibrated.scope.timestamps.bSharedDomain = false;
    CHECK_FALSE(Analyse(uncalibrated).criticalPath.bAvailable);

    // An unmeasured segment: likewise.
    RenderGraphTrace unmeasured = trace;
    unmeasured.segments[1].gpu.valid = false;
    CHECK_FALSE(Analyse(unmeasured).criticalPath.bAvailable);

    // An edge that breaks execution order - a producer recorded at or after its consumer - violates the
    // dynamic program's assumption: unavailable instead of a wrong number.
    RenderGraphTrace backwards = trace;
    backwards.segments[1].dependsOn.push_back(
        {.from = 2, .to = 1, .resource = "", .kind = TraceEdgeKind::QueueOrder});
    CHECK_FALSE(Analyse(backwards).criticalPath.bAvailable);
}
