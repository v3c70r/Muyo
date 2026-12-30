#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <string>
#include <vector>

#include "Debug/RenderGraphLaneLayout.h"

using namespace Muyo;
using RenderGraph::QueueType;
using RenderGraph::RenderGraphTrace;
using RenderGraph::TraceEdge;
using RenderGraph::TraceEdgeKind;
using RenderGraph::TraceNode;
using RenderGraph::TraceSegment;

namespace
{
/// Minimal trace builder: node names in compiled order, segments, edges and host nodes.
struct TraceFixture
{
    RenderGraphTrace trace;

    TraceFixture& Node(const std::string& name, QueueType queue = QueueType::GRAPHICS)
    {
        trace.nodes.push_back(TraceNode{.index = trace.nodes.size(), .name = name, .queueType = queue});
        return *this;
    }
    TraceFixture& Segment(QueueType queue, std::size_t begin, std::size_t end)
    {
        TraceSegment segment;
        segment.index = trace.segments.size();
        segment.queueType = queue;
        segment.begin = begin;
        segment.end = end;
        trace.segments.push_back(std::move(segment));
        return *this;
    }
    TraceFixture& Edge(std::size_t from, std::size_t to, const std::string& resource, TraceEdgeKind kind)
    {
        trace.segments[to].dependsOn.push_back(TraceEdge{.from = from, .to = to, .resource = resource, .kind = kind});
        return *this;
    }
    TraceFixture& HostNode(std::size_t index)
    {
        trace.cpuNodes.push_back(index);
        return *this;
    }
};

LaneViewport Viewport()
{
    LaneViewport viewport;
    viewport.width = 1000.0F;
    viewport.leftGutter = 72.0F;
    viewport.laneHeight = 24.0F;
    viewport.laneGap = 6.0F;
    return viewport;
}

const LaneRect& BlockOfSegment(const LaneLayout& layout, std::size_t segment)
{
    for (const LaneRect& block : layout.blocks)
    {
        if (!block.bHostBlock && block.segment == segment)
        {
            return block;
        }
    }
    FAIL("no block for segment " << segment);
    return layout.blocks.front();
}
}  // namespace

TEST_CASE("RenderGraphLaneLayout: a host node between GPU segments splits the lane by eye", "[LaneLayout]")
{
    // The property the panel exists for: a CPU node that splits a run of GPU work into two segments is visible as two
    // blocks with a host block between them. If the layout ignored host nodes, the two segments would abut and the
    // split would be invisible - which is exactly what a reader is trying to check.
    const TraceFixture fixture = TraceFixture()
                                     .Node("shadow", QueueType::GRAPHICS)
                                     .Node("gbuffer", QueueType::GRAPHICS)
                                     .Node("upload", QueueType::CPU)
                                     .Node("lighting", QueueType::GRAPHICS)
                                     .Segment(QueueType::GRAPHICS, 0, 2)
                                     .Segment(QueueType::GRAPHICS, 3, 4)
                                     .HostNode(2);

    const LaneLayout layout = BuildLaneLayout(fixture.trace, Viewport());

    REQUIRE(layout.blocks.size() == 3);
    // Execution order, left to right: segment 0, host node, segment 1.
    CHECK_FALSE(layout.blocks[0].bHostBlock);
    CHECK(layout.blocks[1].bHostBlock);
    CHECK_FALSE(layout.blocks[2].bHostBlock);
    CHECK(layout.blocks[0].segment == 0);
    CHECK(layout.blocks[2].segment == 1);

    // The host block occupies horizontal space between them, and it is on its own lane.
    const LaneRect& first = layout.blocks[0];
    const LaneRect& host = layout.blocks[1];
    const LaneRect& second = layout.blocks[2];
    CHECK(host.lane == QueueType::CPU);
    CHECK(host.x >= first.x + first.w);
    CHECK(second.x >= host.x + host.w);
    // Both GPU segments are on the graphics lane, so the split is a *gap in one lane* filled by another lane's block.
    CHECK(first.lane == QueueType::GRAPHICS);
    CHECK(second.lane == QueueType::GRAPHICS);
    CHECK(host.y != first.y);
}

TEST_CASE("RenderGraphLaneLayout: an async segment lands on its own lane and the handover spans lanes", "[LaneLayout]")
{
    // A host node sits between the two segments on purpose: with adjacent blocks the producer's right edge and the
    // consumer's left edge are the *same coordinate*, so an arrow with its ends swapped would still pass. That is how
    // the first version of this case failed to catch the mutation that swapped them - the gap is what makes the two
    // endpoints distinguishable.
    const TraceFixture fixture = TraceFixture()
                                     .Node("shadow", QueueType::GRAPHICS)
                                     .Node("upload", QueueType::CPU)
                                     .Node("bloomDown", QueueType::COMPUTE)
                                     .Node("bloomBlur", QueueType::COMPUTE)
                                     .Segment(QueueType::GRAPHICS, 0, 1)
                                     .Segment(QueueType::COMPUTE, 2, 4)
                                     .HostNode(1)
                                     .Edge(0, 1, "gbuffer.albedo", TraceEdgeKind::Transfer);

    const LaneLayout layout = BuildLaneLayout(fixture.trace, Viewport());

    REQUIRE(layout.lanes.size() == 3);
    // First appearance decides lane order, so a graphics-then-compute graph reads top to bottom.
    CHECK(layout.lanes[0] == QueueType::GRAPHICS);
    CHECK(layout.lanes[1] == QueueType::COMPUTE);

    const LaneRect& producer = BlockOfSegment(layout, 0);
    const LaneRect& consumer = BlockOfSegment(layout, 1);
    CHECK(producer.lane == QueueType::GRAPHICS);
    CHECK(consumer.lane == QueueType::COMPUTE);
    // The compute segment has two nodes against the graphics segment's one, so it is wider.
    CHECK(consumer.w > producer.w);
    // Strictly greater: the host block occupies the space between them, which is what makes the next two checks
    // meaningful rather than tautological.
    CHECK(consumer.x > producer.x + producer.w);

    REQUIRE(layout.arrows.size() == 1);
    const LaneArrow& arrow = layout.arrows[0];
    CHECK(arrow.from == QueueType::GRAPHICS);
    CHECK(arrow.to == QueueType::COMPUTE);
    CHECK(arrow.producerSegment == 0);
    CHECK(arrow.consumerSegment == 1);
    // Endpoints sit on the blocks, not on the lanes' origins: the arrow starts where the producer ends and finishes
    // where the consumer begins.
    CHECK(arrow.x0 == producer.x + producer.w);
    CHECK(arrow.x1 == consumer.x);
    CHECK(arrow.y0 == producer.y + Viewport().laneHeight * 0.5F);
    CHECK(arrow.y1 == consumer.y + Viewport().laneHeight * 0.5F);
    CHECK(arrow.label == "gbuffer.albedo (transfer)");
}

TEST_CASE("RenderGraphLaneLayout: zoom scales the blocks without reordering them", "[LaneLayout]")
{
    // Zoom is what makes a long graph readable, so it has to be an affine map: same order, same lanes, only wider.
    // A layout that re-fitted instead of scaling would keep every block the same width and change nothing.
    const TraceFixture fixture = TraceFixture()
                                     .Node("a")
                                     .Node("b")
                                     .Node("c")
                                     .Segment(QueueType::GRAPHICS, 0, 1)
                                     .Segment(QueueType::GRAPHICS, 1, 2)
                                     .Segment(QueueType::GRAPHICS, 2, 3)
                                     .Edge(0, 1, "x", TraceEdgeKind::QueueOrder);

    LaneViewport once = Viewport();
    LaneViewport twice = Viewport();
    twice.zoom = 2.0F;

    const LaneLayout unzoomed = BuildLaneLayout(fixture.trace, once);
    const LaneLayout zoomed = BuildLaneLayout(fixture.trace, twice);

    REQUIRE(unzoomed.blocks.size() == zoomed.blocks.size());
    for (std::size_t i = 0; i < unzoomed.blocks.size(); ++i)
    {
        CHECK(zoomed.blocks[i].segment == unzoomed.blocks[i].segment);
        CHECK(zoomed.blocks[i].lane == unzoomed.blocks[i].lane);
        CHECK(zoomed.blocks[i].w > unzoomed.blocks[i].w);
        // The gutter does not scale: labels stay put and only the lane area grows.
        CHECK(zoomed.blocks[i].x >= unzoomed.blocks[i].x);
    }
    CHECK(zoomed.width > unzoomed.width);
}

TEST_CASE("RenderGraphLaneLayout: blocks never overlap within a lane, and order follows node indices", "[LaneLayout]")
{
    // The invariant that makes the picture readable at any zoom. Asserted on the layout rather than on a screenshot,
    // because a screenshot cannot be a test.
    const TraceFixture fixture = TraceFixture()
                                     .Node("graphicsA")
                                     .Node("computeA")
                                     .Node("computeB")
                                     .Node("graphicsB")
                                     .Node("host")
                                     .Segment(QueueType::GRAPHICS, 0, 1)
                                     .Segment(QueueType::COMPUTE, 1, 3)
                                     .Segment(QueueType::GRAPHICS, 3, 4)
                                     .HostNode(4);

    for (const float zoom : {1.0F, 3.0F})
    {
        LaneViewport viewport = Viewport();
        viewport.zoom = zoom;
        const LaneLayout layout = BuildLaneLayout(fixture.trace, viewport);

        REQUIRE(layout.blocks.size() == 4);
        float previousEnd = 0.0F;
        for (const LaneRect& block : layout.blocks)
        {
            INFO("zoom " << zoom << " block " << block.segment);
            CHECK(block.x >= previousEnd);
            CHECK(block.w > 0.0F);
            previousEnd = block.x + block.w;
        }
        // Non-decreasing node order is what makes "left to right" mean "execution order".
        for (std::size_t i = 1; i < layout.blocks.size(); ++i)
        {
            CHECK(layout.blocks[i].firstNode >= layout.blocks[i - 1].firstNode);
        }
    }
}

TEST_CASE("RenderGraphLaneLayout: an empty execution produces no lanes and no blocks", "[LaneLayout]")
{
    // A graph whose work is all host-side, or an execution that recorded nothing, must not divide by zero or invent a
    // lane. This is the case a panel hits on its first frame.
    RenderGraphTrace empty;
    const LaneLayout layout = BuildLaneLayout(empty, Viewport());
    CHECK(layout.blocks.empty());
    CHECK(layout.arrows.empty());
    CHECK(layout.lanes.empty());
    CHECK(layout.height == 0.0F);

    // Host work alone still gets its lane: it is a thing that ran.
    RenderGraphTrace hostOnly;
    hostOnly.nodes.push_back(TraceNode{.index = 0, .name = "upload", .queueType = QueueType::CPU});
    hostOnly.cpuNodes.push_back(0);
    const LaneLayout hostLayout = BuildLaneLayout(hostOnly, Viewport());
    REQUIRE(hostLayout.lanes.size() == 1);
    CHECK(hostLayout.lanes[0] == QueueType::CPU);
    REQUIRE(hostLayout.blocks.size() == 1);
    CHECK(hostLayout.blocks[0].bHostBlock);
    CHECK(hostLayout.blocks[0].label == "upload");
}

TEST_CASE("RenderGraphLaneLayout: measured timestamps place blocks by their spans, not node counts", "[LaneLayout]")
{
    // The duration view (#197): with a known, comparable clock, a block sits at its measured begin and spans its
    // measured duration. The sequence view would have made the two-node segment twice the one-node segment's width;
    // the measured spans say otherwise (200 ns against 300 ns), and that is what the picture must show.
    TraceFixture fixture = TraceFixture()
                               .Node("a")
                               .Node("b")
                               .Node("c")
                               .Segment(QueueType::GRAPHICS, 0, 2)
                               .Segment(QueueType::GRAPHICS, 2, 3);
    fixture.trace.segments[0].gpu = {.valid = true, .beginNs = 100, .endNs = 300};
    fixture.trace.segments[1].gpu = {.valid = true, .beginNs = 300, .endNs = 600};
    fixture.trace.scope.timestamps.bKnown = true;
    fixture.trace.scope.timestamps.bSharedDomain = true;

    const LaneLayout layout = BuildLaneLayout(fixture.trace, Viewport());
    REQUIRE(layout.blocks.size() == 2);
    const LaneRect& first = layout.blocks[0];
    const LaneRect& second = layout.blocks[1];
    // Span 500 ns across 1000 usable units: scale 2. First block at the gutter, 400 wide; second contiguous,
    // 600 wide - wider than the first despite covering one node against two.
    CHECK(first.x == Catch::Approx(72.0F));
    CHECK(first.w == Catch::Approx(400.0F));
    CHECK(second.x == Catch::Approx(first.x + first.w));
    CHECK(second.w == Catch::Approx(600.0F));
    CHECK(second.w > first.w);  // Node counts would have said the opposite.
    CHECK(layout.width == Catch::Approx(1072.0F));
}

TEST_CASE("RenderGraphLaneLayout: unmeasured segments and host blocks trail the measured span", "[LaneLayout]")
{
    // A partially measured trace must not invent positions: the measured block keeps its span, and everything the
    // clocks did not measure trails the measured span at minSegmentWidth, in execution order.
    TraceFixture fixture = TraceFixture()
                               .Node("a")
                               .Node("b")
                               .Node("upload", QueueType::CPU)
                               .Node("c")
                               .Segment(QueueType::GRAPHICS, 0, 2)
                               .Segment(QueueType::GRAPHICS, 3, 4)
                               .HostNode(2);
    fixture.trace.segments[0].gpu = {.valid = true, .beginNs = 0, .endNs = 100};
    fixture.trace.scope.timestamps.bKnown = true;
    fixture.trace.scope.timestamps.bSharedDomain = true;

    const LaneLayout layout = BuildLaneLayout(fixture.trace, Viewport());
    REQUIRE(layout.blocks.size() == 3);
    // Span 100 ns across 1000 units: the measured block fills the view; the rest trail at 8 units each.
    const LaneRect& measured = layout.blocks[0];
    const LaneRect& host = layout.blocks[1];
    const LaneRect& unmeasured = layout.blocks[2];
    CHECK(measured.segment == 0);
    CHECK(measured.x == Catch::Approx(72.0F));
    CHECK(measured.w == Catch::Approx(1000.0F));
    CHECK(host.bHostBlock);
    CHECK(host.x == Catch::Approx(measured.x + measured.w));
    CHECK(host.w == Catch::Approx(8.0F));  // Viewport().minSegmentWidth.
    CHECK(unmeasured.segment == 1);
    CHECK(unmeasured.x == Catch::Approx(host.x + host.w));
    CHECK(unmeasured.w == Catch::Approx(8.0F));
    CHECK(layout.width == Catch::Approx(1088.0F));
}

TEST_CASE("RenderGraphLaneLayout: the minSegmentWidth clamp never overlaps a neighbouring block", "[LaneLayout]")
{
    // Three short measured segments on one lane: the span is wide enough that every 10 ns span clamps to
    // minSegmentWidth, and the first two land within a unit of each other in time - so the clamp is what
    // must separate them, and the trailing host block must start past the last drawn right edge, not just
    // past the measured span's end.
    TraceFixture fixture = TraceFixture()
                               .Node("a")
                               .Node("b")
                               .Node("c")
                               .Node("d")
                               .Node("e")
                               .Node("f")
                               .Node("g", QueueType::CPU)
                               .Segment(QueueType::GRAPHICS, 0, 2)
                               .Segment(QueueType::GRAPHICS, 2, 4)
                               .Segment(QueueType::GRAPHICS, 4, 6)
                               .HostNode(6);
    fixture.trace.segments[0].gpu = {.valid = true, .beginNs = 0, .endNs = 10};
    fixture.trace.segments[1].gpu = {.valid = true, .beginNs = 10, .endNs = 20};
    fixture.trace.segments[2].gpu = {.valid = true, .beginNs = 100000, .endNs = 100010};
    fixture.trace.scope.timestamps.bKnown = true;
    fixture.trace.scope.timestamps.bSharedDomain = true;

    const LaneLayout layout = BuildLaneLayout(fixture.trace, Viewport());
    REQUIRE(layout.blocks.size() == 4);
    const LaneRect& s0 = layout.blocks[0];
    const LaneRect& s1 = layout.blocks[1];
    const LaneRect& s2 = layout.blocks[2];
    const LaneRect& host = layout.blocks[3];
    CHECK(s0.x == Catch::Approx(72.0F));
    CHECK(s0.w == Catch::Approx(8.0F));
    // The second segment begins 10 ns after the first - far inside one clamped width - so it must start at
    // the first block's right edge rather than on top of it.
    CHECK(s1.x == Catch::Approx(s0.x + s0.w));
    CHECK(s1.w == Catch::Approx(8.0F));
    CHECK(s2.w == Catch::Approx(8.0F));
    CHECK(s2.x > s1.x + s1.w);
    CHECK(host.bHostBlock);
    CHECK(host.x >= s2.x + s2.w);
    CHECK(host.w == Catch::Approx(8.0F));
    CHECK(layout.width == Catch::Approx(host.x + host.w));
}

TEST_CASE("RenderGraphLaneLayout: without comparable timestamps the sequence view stays", "[LaneLayout]")
{
    // The duration axis is opt-in by evidence: bKnown and bSharedDomain must both hold. A trace with measured
    // intervals but no shared clock, or no readback at all, keeps the node-count widths - the picture never claims
    // a position the clocks did not agree on.
    TraceFixture fixture = TraceFixture()
                               .Node("a")
                               .Node("b")
                               .Node("c")
                               .Segment(QueueType::GRAPHICS, 0, 2)
                               .Segment(QueueType::GRAPHICS, 2, 3);
    fixture.trace.segments[0].gpu = {.valid = true, .beginNs = 0, .endNs = 10};
    fixture.trace.segments[1].gpu = {.valid = true, .beginNs = 10, .endNs = 900};

    // Known but not shared: sequence.
    fixture.trace.scope.timestamps.bKnown = true;
    LaneLayout unshared = BuildLaneLayout(fixture.trace, Viewport());
    REQUIRE(unshared.blocks.size() == 2);
    CHECK(unshared.blocks[0].w == Catch::Approx(2.0F * unshared.blocks[1].w));  // Two nodes against one.

    // Shared but not known: sequence.
    fixture.trace.scope.timestamps.bKnown = false;
    fixture.trace.scope.timestamps.bSharedDomain = true;
    LaneLayout unknown = BuildLaneLayout(fixture.trace, Viewport());
    CHECK(unknown.blocks[0].w == Catch::Approx(2.0F * unknown.blocks[1].w));

    // Neither: sequence, and identical to the unshared case - the intervals change nothing.
    fixture.trace.scope.timestamps.bSharedDomain = false;
    LaneLayout plain = BuildLaneLayout(fixture.trace, Viewport());
    CHECK(plain.blocks[0].w == Catch::Approx(unshared.blocks[0].w));
    CHECK(plain.blocks[0].x == Catch::Approx(unshared.blocks[0].x));
}

TEST_CASE("RenderGraphLaneLayout: zoom scales the duration axis from the gutter", "[LaneLayout]")
{
    // Same affine property the sequence view has: zoom widens the measured spans and their offsets from the gutter,
    // without reordering or refitting.
    TraceFixture fixture = TraceFixture()
                               .Node("a")
                               .Node("b")
                               .Node("c")
                               .Segment(QueueType::GRAPHICS, 0, 2)
                               .Segment(QueueType::GRAPHICS, 2, 3);
    fixture.trace.segments[0].gpu = {.valid = true, .beginNs = 100, .endNs = 300};
    fixture.trace.segments[1].gpu = {.valid = true, .beginNs = 300, .endNs = 600};
    fixture.trace.scope.timestamps.bKnown = true;
    fixture.trace.scope.timestamps.bSharedDomain = true;

    LaneViewport twice = Viewport();
    twice.zoom = 2.0F;
    const LaneLayout unzoomed = BuildLaneLayout(fixture.trace, Viewport());
    const LaneLayout zoomed = BuildLaneLayout(fixture.trace, twice);

    REQUIRE(zoomed.blocks.size() == unzoomed.blocks.size());
    for (std::size_t i = 0; i < zoomed.blocks.size(); ++i)
    {
        CHECK(zoomed.blocks[i].segment == unzoomed.blocks[i].segment);
        CHECK(zoomed.blocks[i].w == Catch::Approx(2.0F * unzoomed.blocks[i].w));
        // Offsets from the gutter double; the gutter itself stays put.
        CHECK(zoomed.blocks[i].x - 72.0F == Catch::Approx(2.0F * (unzoomed.blocks[i].x - 72.0F)));
    }
    CHECK(zoomed.width == Catch::Approx(2072.0F));  // 72 + 2000 usable units.
}
