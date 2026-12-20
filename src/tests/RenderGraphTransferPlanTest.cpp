// Device-free tests for M11's queue mapping and execution-plan routes (#403).
//
// The plan is derived from the compiled nodes and the device's queue families alone, so which queue key a
// COPY node takes, when a resource needs an ownership transfer rather than a same-family dependency wait,
// and when it crosses families between executions can all be asserted without a GPU. The topology-dependent
// device cases live in RenderGraphTransferQueueTests.cpp (rg_tests).

#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <string>
#include <vector>

#include "RenderGraph/CompiledRenderGraph.h"
#include "RenderGraph/RenderGraphExecutionPlan.h"
#include "RenderGraph/RenderGraphTrace.h"

using namespace Muyo::RenderGraph;

namespace
{
ResolvedResourceUse BufferUse(const char* handle, ResourceIOType io)
{
    ResolvedResourceUse use;
    use.handle = handle;
    use.kind = ResourceKind::BUFFER;
    use.io = io;
    use.usage = io == ResourceIOType::READ ? ResourceUsage::TRANSFER_SOURCE : ResourceUsage::TRANSFER_DEST;
    use.stages = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    use.access = io == ResourceIOType::READ ? VK_ACCESS_2_TRANSFER_READ_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT;
    return use;
}

CompiledRenderGraphNode Node(QueueType type, bool bAsync, std::vector<ResolvedResourceUse> uses)
{
    CompiledRenderGraphNode node;
    node.name = "node-" + std::to_string(static_cast<int>(type)) + (bAsync ? "-async" : "");
    node.queueType = type;
    node.async = bAsync;
    node.resourceUses = std::move(uses);
    return node;
}

/// RADV RDNA2/RDNA3/RDNA4: family 0 graphics+compute+transfer (1 queue), family 1 compute+transfer (4 queues:
/// compute at queue 0, transfer at queue 1), family 2 sparse-only. The transfer selection is a second queue
/// on the non-graphics family.
RenderGraphQueueFamilies RadvFamilies()
{
    return RenderGraphQueueFamilies{
        .graphics = 0, .compute = 1, .transfer = 1, .transferQueueIndex = 1, .bAsyncTransferQueue = true};
}

/// llvmpipe: one graphics+compute+transfer family, so COPY falls back to the graphics queue.
RenderGraphQueueFamilies FallbackFamilies()
{
    return RenderGraphQueueFamilies{
        .graphics = 0, .compute = 0, .transfer = 0, .transferQueueIndex = 0, .bAsyncTransferQueue = false};
}
}  // namespace

TEST_CASE("RenderGraph transfer plan: queue keys resolve by flags and topology, not family index",
          "[RenderGraph][Transfer][Plan]")
{
    const RenderGraphQueueFamilies radv = RadvFamilies();
    CHECK(GetQueueKey(QueueType::COPY, false, radv.bAsyncTransferQueue) == QueueType::COPY);
    CHECK(GetQueueFamilyForQueueType(QueueType::COPY, radv) == 1);
    CHECK(GetQueueIndexForQueueType(QueueType::COPY, radv) == 1);
    CHECK(GetQueueFamilyForQueueType(QueueType::COMPUTE, radv) == 1);
    CHECK(GetQueueIndexForQueueType(QueueType::COMPUTE, radv) == 0);
    // Compute and transfer share family 1 but not a queue: same family, different queue identity.
    CHECK_FALSE(AreQueueTypesSameQueue(QueueType::COMPUTE, QueueType::COPY, radv));
    CHECK(GetQueueIdentity(QueueType::COMPUTE, radv) != GetQueueIdentity(QueueType::COPY, radv));

    const RenderGraphQueueFamilies fallback = FallbackFamilies();
    CHECK(GetQueueKey(QueueType::COPY, false, fallback.bAsyncTransferQueue) == QueueType::GRAPHICS);
    CHECK(GetQueueFamilyForQueueType(QueueType::COPY, fallback) == 0);
    CHECK(AreQueueTypesSameQueue(QueueType::GRAPHICS, QueueType::COPY, fallback));

    // A dedicated transfer-only family is a distinct family and is selected over the compute family.
    const RenderGraphQueueFamilies transferOnly{
        .graphics = 0, .compute = 1, .transfer = 2, .transferQueueIndex = 0, .bAsyncTransferQueue = true};
    CHECK(GetQueueKey(QueueType::COPY, false, transferOnly.bAsyncTransferQueue) == QueueType::COPY);
    CHECK(GetQueueFamilyForQueueType(QueueType::COPY, transferOnly) == 2);
    CHECK_FALSE(AreQueueTypesSameQueue(QueueType::GRAPHICS, QueueType::COPY, transferOnly));

    // A hand-built families value from before M11 has no transfer family: COPY keeps its old graphics key.
    const RenderGraphQueueFamilies legacy{.graphics = 0, .compute = 1};
    CHECK(GetQueueKey(QueueType::COPY, false) == QueueType::GRAPHICS);
    CHECK(GetQueueFamilyForQueueType(QueueType::COPY, legacy) == 0);
}

TEST_CASE("RenderGraph transfer plan: same-family compute and COPY queues get a dependency, not an ownership transfer",
          "[RenderGraph][Transfer][Plan]")
{
    CompiledRenderGraph graph;
    graph.AddNode(Node(QueueType::COMPUTE, /*bAsync=*/true, {BufferUse("Shared", ResourceIOType::WRITE)}));
    graph.AddNode(Node(QueueType::COPY, /*bAsync=*/false, {BufferUse("Shared", ResourceIOType::READ)}));
    graph.RebuildExecutionPlan(RadvFamilies());

    const RenderGraphExecutionPlan& plan = graph.GetExecutionPlan();
    REQUIRE(plan.GetSegmentCount() == 2);
    CHECK(plan.segments[0].queueType == QueueType::COMPUTE);
    CHECK(plan.segments[1].queueType == QueueType::COPY);

    // The two queues share family 1: no ownership release/acquire, but an execution-order wait is required.
    CHECK(plan.GetTransferCount() == 0);
    REQUIRE(plan.GetDependencyCount() == 1);
    CHECK(plan.dependencies[0].producer == 0);
    CHECK(plan.dependencies[0].consumer == 1);
    CHECK(plan.dependencies[0].handle == "Shared");
    CHECK(plan.dependencies[0].family == 1);
    // First and last uses are both family 1, so nothing changes owner between executions.
    CHECK(plan.GetCrossExecutionCount() == 0);

    // The trace names the wait edge with its cause and the same family on both segments.
    const std::vector<TraceNodeView> nodes;
    TraceScope scope;
    scope.deviceName = "test device";
    scope.graphicsFamily = 0;
    scope.computeFamily = 1;
    scope.transferFamily = 1;
    const RenderGraphTrace trace = TracePlan(plan, nodes, scope);
    REQUIRE(trace.segments.size() == 2);
    CHECK(trace.segments[0].queueType == QueueType::COMPUTE);
    CHECK(trace.segments[0].family == 1);
    CHECK(trace.segments[1].queueType == QueueType::COPY);
    CHECK(trace.segments[1].family == 1);
    REQUIRE(trace.segments[1].dependsOn.size() == 1);
    CHECK(trace.segments[1].dependsOn[0].kind == TraceEdgeKind::QueueDependency);
    CHECK(trace.segments[1].dependsOn[0].resource == "Shared");
    CHECK(std::string(NameOf(trace.segments[1].dependsOn[0].kind)) == "queue-dependency");
}

TEST_CASE("RenderGraph transfer plan: a COPY node on the graphics fallback merges into the graphics queue",
          "[RenderGraph][Transfer][Plan]")
{
    CompiledRenderGraph graph;
    graph.AddNode(Node(QueueType::GRAPHICS, false, {BufferUse("Base", ResourceIOType::WRITE)}));
    graph.AddNode(Node(QueueType::COPY, false,
                       {BufferUse("Base", ResourceIOType::READ), BufferUse("CopyOut", ResourceIOType::WRITE)}));
    graph.RebuildExecutionPlan(FallbackFamilies());

    const RenderGraphExecutionPlan& plan = graph.GetExecutionPlan();
    // The fallback runs COPY on the graphics queue, so it shares the GRAPHICS key and segment.
    REQUIRE(plan.GetSegmentCount() == 1);
    CHECK(plan.segments[0].queueType == QueueType::GRAPHICS);
    CHECK(plan.GetTransferCount() == 0);
    CHECK(plan.GetDependencyCount() == 0);
    CHECK(plan.GetCrossExecutionCount() == 0);
}

TEST_CASE("RenderGraph transfer plan: graphics and transfer families produce a transfer and a cross-execution route",
          "[RenderGraph][Transfer][Plan]")
{
    CompiledRenderGraph graph;
    graph.AddNode(Node(QueueType::GRAPHICS, false, {BufferUse("Frame", ResourceIOType::WRITE)}));
    graph.AddNode(Node(QueueType::COPY, false, {BufferUse("Frame", ResourceIOType::READ)}));
    graph.RebuildExecutionPlan(RadvFamilies());

    const RenderGraphExecutionPlan& plan = graph.GetExecutionPlan();
    REQUIRE(plan.GetSegmentCount() == 2);
    CHECK(plan.segments[0].queueType == QueueType::GRAPHICS);
    CHECK(plan.segments[1].queueType == QueueType::COPY);

    // Different families: ownership release/acquire plus a timeline wait, and no same-family dependency.
    REQUIRE(plan.GetTransferCount() == 1);
    CHECK(plan.transfers[0].handle == "Frame");
    CHECK(plan.transfers[0].producerFamily == 0);
    CHECK(plan.transfers[0].consumerFamily == 1);
    CHECK(plan.GetDependencyCount() == 0);

    // The resource starts an execution in family 0 and ends it in family 1, so the next execution needs an
    // acquire from family 1 at its first (graphics) use.
    REQUIRE(plan.GetCrossExecutionCount() == 1);
    CHECK(plan.crossExecution[0].handle == "Frame");
    CHECK(plan.crossExecution[0].firstSegment == 0);
    CHECK(plan.crossExecution[0].lastSegment == 1);
    CHECK(plan.crossExecution[0].firstFamily == 0);
    CHECK(plan.crossExecution[0].lastFamily == 1);
}

TEST_CASE("RenderGraph transfer plan: a resource ending in its first family needs no cross-execution transfer",
          "[RenderGraph][Transfer][Plan]")
{
    // transfer -> graphics -> transfer for one resource ends in family 1, the same family it started in, so
    // no release/acquire is needed at the execution boundary even though it crossed twice inside.
    CompiledRenderGraph graph;
    graph.AddNode(Node(QueueType::COPY, false, {BufferUse("PingPong", ResourceIOType::WRITE)}));
    graph.AddNode(Node(QueueType::GRAPHICS, false,
                       {BufferUse("PingPong", ResourceIOType::READ), BufferUse("Frame", ResourceIOType::WRITE)}));
    graph.AddNode(Node(QueueType::COPY, false, {BufferUse("PingPong", ResourceIOType::WRITE)}));
    graph.RebuildExecutionPlan(RadvFamilies());

    const RenderGraphExecutionPlan& plan = graph.GetExecutionPlan();
    REQUIRE(plan.GetSegmentCount() == 3);
    CHECK(plan.GetTransferCount() == 2);
    // Frame starts and ends in family 0 (graphics only); PingPong starts and ends in family 1 (transfer).
    CHECK(plan.GetCrossExecutionCount() == 0);
}

TEST_CASE("RenderGraph transfer plan: a host-written resource is excluded from cross-execution ownership",
          "[RenderGraph][Transfer][Plan]")
{
    // A host write is not a queue-family operation, so a cross-family acquire around it has no valid barrier
    // shape. The plan records the within-execution transfer but leaves the resource out of the
    // cross-execution route (documented constraint: keep host-written resources in one family across frames).
    CompiledRenderGraph graph;
    graph.AddNode(Node(QueueType::GRAPHICS, false, {BufferUse("HostWritten", ResourceIOType::HOST_WRITE)}));
    graph.AddNode(Node(QueueType::COPY, false, {BufferUse("HostWritten", ResourceIOType::READ)}));
    graph.RebuildExecutionPlan(RadvFamilies());

    const RenderGraphExecutionPlan& plan = graph.GetExecutionPlan();
    REQUIRE(plan.GetTransferCount() == 1);
    CHECK(plan.transfers[0].handle == "HostWritten");
    CHECK(plan.GetCrossExecutionCount() == 0);
}

TEST_CASE("RenderGraph transfer plan: a copy of a depth/stencil image falls back to graphics without maintenance10",
          "[RenderGraph][Transfer][Plan]")
{
    // A non-graphics queue cannot copy a depth/stencil aspect without maintenance10. The compiled node marks
    // that declaration, and the plan keeps it on the graphics queue when the families say maintenance10 is not
    // available; the same node takes the transfer queue when it is.
    CompiledRenderGraphNode depthCopy = Node(QueueType::COPY, false, {});
    ResolvedResourceUse use;
    use.handle = "DepthImage";
    use.kind = ResourceKind::IMAGE;
    use.io = ResourceIOType::READ;
    use.usage = ResourceUsage::TRANSFER_SOURCE;
    use.stages = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    use.access = VK_ACCESS_2_TRANSFER_READ_BIT;
    use.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
    depthCopy.resourceUses.push_back(use);
    depthCopy.bCopyRequiresGraphicsQueue = true;

    RenderGraphQueueFamilies families = RadvFamilies();
    families.bTransferQueueSupportsDepthStencilCopy = false;
    CompiledRenderGraph withoutMaintenance10;
    withoutMaintenance10.AddNode(depthCopy);
    withoutMaintenance10.RebuildExecutionPlan(families);
    REQUIRE(withoutMaintenance10.GetExecutionPlan().GetSegmentCount() == 1);
    CHECK(withoutMaintenance10.GetExecutionPlan().segments[0].queueType == QueueType::GRAPHICS);

    families.bTransferQueueSupportsDepthStencilCopy = true;
    CompiledRenderGraph withMaintenance10;
    withMaintenance10.AddNode(depthCopy);
    withMaintenance10.RebuildExecutionPlan(families);
    REQUIRE(withMaintenance10.GetExecutionPlan().GetSegmentCount() == 1);
    CHECK(withMaintenance10.GetExecutionPlan().segments[0].queueType == QueueType::COPY);
}
