#pragma once
/// @file
/// @brief The record of one execution a trace sink receives, the analysis it supports (Summarise, Diff,
///        Analyse), and the text forms it is rendered to: JSON, Mermaid and Graphviz (RenderGraph).

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "RenderGraphExecutionPlan.h"
#include "RenderGraphNodeResource.h"
#include "RenderGraphResourceHandle.h"

namespace Muyo::RenderGraph
{
/// A GPU time range recorded for a node, a segment or a whole queue.
///
/// Every interval is invalid in the structural trace and in a trace whose timing is off; `valid` is what
/// distinguishes "this took no time" from "nobody measured it" - a zero would read as instantaneous to anything
/// consuming the trace. A valid interval's `beginNs` and `endNs` are absolute device timestamps scaled by
/// `TraceTimestamps::periodNs`, not durations; subtract them for a duration. Two intervals are comparable only
/// when `TraceTimestamps::bSharedDomain` is true or when they come from the same queue lane.
struct TraceInterval
{
    bool valid = false;    ///< True once a begin and an end were measured and end > begin.
    uint64_t beginNs = 0;  ///< Nanoseconds, scaled from ticks at the edge. Meaningless when `!valid`.
    uint64_t endNs = 0;    ///< Nanoseconds, scaled from ticks at the edge. Meaningless when `!valid`.
};

/// Timestamp capability and clock-domain state of the queues a trace ran on.
///
/// Recorded so a trace states its own scope: a run whose queue family has no timestamps, or whose compute and
/// graphics timestamps are not comparable, cannot be quoted as if it did. `bSharedDomain` is true when every
/// measured lane is on one queue family, or when the device has calibrated timestamps enabled and a
/// calibration sample succeeded for the execution. `VkPhysicalDeviceLimits::timestampComputeAndGraphics` is
/// not a comparability proof and is not used to set it.
struct TraceTimestamps
{
    uint32_t validBitsGraphics = 0;  ///< `VkQueueFamilyProperties::timestampValidBits`; 0 means no timings at all.
    uint32_t validBitsCompute = 0;   ///< Same for the compute family; 0 means that lane is unmeasurable.
    /// Same for the transfer family; 0 means the transfer lane is unmeasurable. On the RADV rows the
    /// transfer queue shares family 1 with compute, so this equals `validBitsCompute`; a transfer-only
    /// family reports its own bits and the graphics fallback reports the graphics bits.
    uint32_t validBitsTransfer = 0;
    double periodNs = 0.0;           ///< `timestampPeriod`: nanoseconds per timestamp tick.
    /// True when compute and graphics timestamps share one clock domain: one queue family, or calibrated
    /// timestamps enabled with a successful sample for this execution.
    bool bSharedDomain = false;
    /// True when host and GPU clocks were aligned for this execution (a calibrated-timestamp sample succeeded).
    bool bCalibrated = false;
    /// True when the trace carries real readback: the structural trace and a trace with no measured interval
    /// leave it false, and `capabilities.timings` follows it.
    bool bKnown = false;
};

/// What produced a trace and what it can therefore be compared against.
///
/// A trace that does not name its device and topology can be quoted outside the configuration it describes - the
/// same failure mode `[test device]` exists to prevent for test runs.
struct TraceScope
{
    std::string deviceName;          ///< `VkPhysicalDeviceProperties::deviceName`.
    uint32_t graphicsFamily = 0;     ///< Queue family running graphics work.
    uint32_t computeFamily = 0;      ///< Queue family running async compute work.
    /// Queue family running COPY work. Equal to `graphicsFamily` on a single-family device or in the
    /// graphics fallback; equal to `computeFamily` on the RADV rows (family 1, queue 1); a distinct
    /// transfer-only family where one exists. Defaults to 0 so a hand-built trace scope that predates M11
    /// maps COPY segments to the graphics family, matching the single-family fallback.
    uint32_t transferFamily = 0;
    bool bDedicatedCompute = false;  ///< False when there is one family, so no async compute at all.
    uint32_t inFlightCount = 1;      ///< Executions that may be in flight at once.
    TraceTimestamps timestamps;      ///< What can be timed on these queues.
};

/// One compiled node, as the trace records it.
struct TraceNode
{
    std::size_t index = 0;                      ///< Index into `CompiledRenderGraph::GetNodes()`.
    std::string name;                           ///< Node name, as declared.
    QueueType queueType = QueueType::GRAPHICS;  ///< Queue the node declared.
    bool bAsync = false;                        ///< True when the node opted into the dedicated async compute queue.
    std::vector<ResourceHandle> reads;          ///< Resources the node reads, in declaration order.
    std::vector<ResourceHandle> writes;         ///< Resources the node writes, in declaration order.
    /// GPU time range bracketing the node's recorded commands; invalid for a CPU node, a queue that cannot
    /// timestamp, or a trace without timings.
    TraceInterval gpu;
};

/// Which kind of barrier a recorded barrier is.
///
/// An enum rather than a `const char*` because the first version used a bare pointer, and comparing it with `==`
/// against a literal silently compared two `const char*` values from different translation units - which is exactly
/// the kind of quiet false negative this record exists to prevent.
enum class TraceBarrierKind : uint8_t
{
    Image,   ///< `VkImageMemoryBarrier2`.
    Buffer,  ///< `VkBufferMemoryBarrier2`, including an acceleration structure's backing buffer.
    Memory,  ///< Device-wide `VkMemoryBarrier2`; addressed to no single resource.
};

/// Why a segment waits.
enum class TraceWaitReason : uint8_t
{
    Timeline,  ///< A graph handover: the segment waits on another segment's timeline value.
    Caller,    ///< An external wait gating the first segment (image acquired, frame pacing).
};

/// Why one segment must run after another.
enum class TraceEdgeKind : uint8_t
{
    Transfer,         ///< A resource is handed over across a queue-family boundary.
    QueueOrder,       ///< Both segments submit to the same queue, so program order already orders them.
    QueueDependency,  ///< Two queues in the same family share a resource: a timeline wait, no hand-over.
};

/// An ordering constraint between two segments, **with its cause**.
///
/// The cause is the point: a dependency without the resource that forces it is a fact nobody can act on, and it
/// is free to record where the barrier or handover is derived.
struct TraceEdge
{
    std::size_t from = 0;                            ///< Segment that must complete first.
    std::size_t to = 0;                              ///< Segment that must wait.
    ResourceHandle resource;                         ///< Resource forcing the order; empty for `QueueOrder`.
    TraceEdgeKind kind = TraceEdgeKind::QueueOrder;  ///< Why the order exists.
};

/// One barrier recorded inside a segment, in the forms a reader can interpret.
///
/// Stages and accesses are stored as **names**, not bitmasks: a reviewer or a model reading `EARLY_FRAGMENT` can
/// act on it, where `0x100` is a puzzle. The mask itself is not carried - the trace is for reading, and the
/// barrier is re-derivable from the uses.
struct TraceBarrier
{
    ResourceHandle resource;  ///< Resource the barrier addresses; empty for a device-wide memory barrier.
    TraceBarrierKind kind = TraceBarrierKind::Image;  ///< Which kind of barrier this is.
    std::string srcStage;                             ///< Source stage mask, rendered by `NameOfPipelineStages`.
    std::string dstStage;                             ///< Destination stage mask.
    std::string srcAccess;                            ///< Source access mask, rendered by `NameOfAccesses`.
    std::string dstAccess;                            ///< Destination access mask.
    /// Layout the image is in before the barrier; `UNDEFINED` for a buffer or memory barrier. A first use
    /// with `oldLayout == UNDEFINED` discards the resource's contents, so an imported image that was meant
    /// to keep them is visible here as the difference between its stated layout and `UNDEFINED`.
    VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    /// Layout the use needs. `UNDEFINED` for a buffer or memory barrier.
    VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED;  ///< Source family for a handover, `IGNORED` otherwise.
    uint32_t dstFamily = VK_QUEUE_FAMILY_IGNORED;  ///< Destination family for a handover, `IGNORED` otherwise.
    /// First mip level an image barrier covers; 0 for a buffer or memory barrier.
    uint32_t baseMipLevel = 0;
    /// Number of mip levels an image barrier covers; 0 for a buffer or memory barrier.
    uint32_t levelCount = 0;
    /// First array layer an image barrier covers; 0 for a buffer or memory barrier.
    uint32_t baseArrayLayer = 0;
    /// Number of array layers an image barrier covers; 0 for a buffer or memory barrier.
    uint32_t layerCount = 0;
};

/// A contiguous run of compiled nodes that executes on one queue, as recorded.
struct TraceSegment
{
    std::size_t index = 0;                      ///< Segment index, in execution order.
    QueueType queueType = QueueType::GRAPHICS;  ///< Resolved queue the segment runs on.
    uint32_t family = 0;                        ///< Vulkan queue family the queue key resolved to.
    std::size_t begin = 0;                      ///< First compiled node index (inclusive).
    std::size_t end = 0;                        ///< One past the last compiled node index.
    std::vector<TraceEdge> dependsOn;           ///< Edges forcing this segment to wait, with their causes.
    std::vector<TraceBarrier> barriers;         ///< Barriers recorded in this segment, in emission order.
    TraceInterval gpu;                          ///< GPU time range; invalid until timestamps were read back.
};

/// The whole-execution interval of one queue: from its first segment's begin to its last segment's end.
///
/// One entry per queue that ran work, in first-appearance order. Invalid when that queue cannot timestamp or
/// timing is off. Two queues on different families are comparable only when `TraceTimestamps::bSharedDomain`
/// is true; a trace never sums them into a frame time.
struct TraceQueueInterval
{
    QueueType queueType = QueueType::GRAPHICS;  ///< Queue key the execution ran on.
    uint32_t family = 0;                        ///< Vulkan queue family the key resolved to.
    TraceInterval gpu;                          ///< Whole-queue span; invalid when unmeasured.
};

/// A timeline value signalled when a segment completes.
struct TraceSignal
{
    std::size_t segment = 0;                ///< Segment whose completion is signalled.
    QueueType queue = QueueType::GRAPHICS;  ///< Queue the value belongs to.
    uint64_t value = 0;                     ///< Timeline value signalled.
};

/// What a segment waits for, and why.
struct TraceWait
{
    std::size_t segment = 0;  ///< Segment that waits.
    /// Queue this wait is recorded against.
    ///
    /// For `Timeline` it is the producer segment's queue, which owns the counter. For `Caller` the waited value
    /// belongs to a semaphore the **caller** owns - it is not a graph timeline at all - so this records the queue the
    /// gated segment runs on, which is what places the wait on a lane.
    QueueType queue = QueueType::GRAPHICS;
    uint64_t value = 0;                                  ///< Timeline value waited for.
    TraceWaitReason reason = TraceWaitReason::Timeline;  ///< What demanded the wait.
};

/// One execution of a compiled graph, as data.
///
/// Read-only by construction: it is derived from `CompiledRenderGraph`'s const accessors and never written back.
/// It is a **value**, not a view over the graph - the graph is rebuilt every frame, consumers keep history, and
/// out-of-process consumers need something they can serialise and diff.
///
/// Three layers live in one object:
///
/// - **structural**: nodes, segments, transfers, dependency edges and barriers;
/// - **temporal**: the GPU intervals on nodes, segments and whole queues, and the timestamp scope. Every
///   interval is `valid == false` in the structural trace; a timing trace delivered after query readback
///   fills them;
/// - **derived**: occupancy, bubbles, critical path and cross-trace statistics are computed by `Analyse`,
///   `Summarise` and `Diff` from the two above (#197); they are never stored in the trace itself.
struct RenderGraphTrace
{
    /// Wire format version of the serialised form. A *format* version, not the library's version: a bump is a
    /// compatibility statement to tools, not to linkers. Version 2 adds `nodes[].gpu`, `queues`, and fills
    /// `capabilities.timings` after query readback (version 1 reserved the timestamp fields and always
    /// reported `timings: false`). Version 3 adds each image barrier's subresource range
    /// (`mip_base`, `mip_count`, `layer_base`, `layer_count`). Version 4 adds the transfer queue's
    /// family and timestamp valid bits, and `queue-dependency` edges for same-family queue waits.
    uint32_t schema = 4;
    uint64_t execution = 0;              ///< Execution counter; engine-lifetime, not per-frame.
    TraceScope scope;                    ///< Device and topology that produced this trace.
    std::vector<TraceNode> nodes;        ///< Every compiled node, in compiled order.
    std::vector<std::size_t> cpuNodes;   ///< Host-side nodes, which run before any GPU segment.
    std::vector<TraceSegment> segments;  ///< GPU segments, in execution order.
    std::vector<TraceQueueInterval> queues;  ///< Whole-queue intervals, in first-appearance order.
    std::vector<TraceSignal> signals;    ///< Timeline values signalled, filled at submit.
    std::vector<TraceWait> waits;        ///< Waits, filled at submit.
};

/// One node's aggregated GPU time across a set of traces.
///
/// A node's duration in one trace is its own `TraceNode::gpu` interval, not the duration of the segment
/// that covers it - a multi-node segment would otherwise charge its whole duration to every node it covers.
/// The percentile uses the nearest-rank rule: sort the durations ascending and take index
/// `ceil(k * n / 100) - 1`, clamped to the list - no interpolation, so p50 of one sample is that sample,
/// p50 of two samples is the first and p95 of two samples is the second.
///
/// Per-node intervals are single-node query pairs, not queue totals: under TOP_OF_PIPE/BOTTOM_OF_PIPE staging
/// a node's interval can overlap another node's on the same queue. Per-node samples must therefore not be
/// summed across nodes or fed to the critical path - the critical path uses segment intervals, the queue's own
/// begin/end around the segment's nodes.
struct TraceNodeSummary
{
    std::size_t node = 0;     ///< Node index the samples were matched by.
    std::string name;         ///< Node name from the first trace that names this index.
    std::size_t samples = 0;  ///< Valid per-trace durations collected; zero means nothing was measured.
    uint64_t p50Ns = 0;       ///< Median duration in nanoseconds; meaningless when `samples` is zero.
    uint64_t p95Ns = 0;       ///< 95th-percentile duration in nanoseconds; meaningless when `samples` is zero.
};

/// What a set of traces says about node GPU time and execution span.
///
/// Traces are matched by node index: a trace whose node names disagree with the first trace's, or whose
/// node count differs, is a topology mismatch and is flagged rather than silently merged. The total is the
/// per-trace execution span - the earliest valid begin to the latest valid end of one trace's segments -
/// reduced to p50/p95 over traces, never a sum across lanes or traces: lanes on different clock domains are
/// not comparable, so any trace without `TraceTimestamps::bSharedDomain`, or with no valid segment, marks
/// the totals unavailable instead of mixing clocks.
///
/// Per-node samples are single-node intervals, not queue totals: overlapping TOP_OF_PIPE/BOTTOM_OF_PIPE
/// intervals on one queue make a sum across nodes meaningless.
struct TraceSummary
{
    std::vector<TraceNodeSummary> nodes;  ///< Per-node summaries, in node-index order.
    bool bTopologyMatch = true;           ///< True when every trace agrees on node count and names.
    bool bTotalsValid = false;            ///< True when every trace reported a comparable execution span.
    std::size_t samples = 0;              ///< Execution spans collected; zero means no trace reported one.
    uint64_t minNs = 0;                   ///< Shortest execution span, nanoseconds; meaningless when `!bTotalsValid`.
    uint64_t p50Ns = 0;                   ///< Median execution span, nanoseconds; meaningless when `!bTotalsValid`.
    uint64_t p95Ns = 0;  ///< 95th-percentile execution span, nanoseconds; meaningless when `!bTotalsValid`.
    uint64_t maxNs = 0;  ///< Longest execution span, nanoseconds; meaningless when `!bTotalsValid`.
};

/// One node's change between two summaries.
///
/// A delta is reported only when both summaries measured the node; a node measured on only one side gets a
/// zero delta, which reads as "no change" only when both sides actually measured it.
struct TraceNodeDelta
{
    std::size_t node = 0;    ///< Node index.
    std::string name;        ///< Node name from whichever side has one.
    int64_t p50DeltaNs = 0;  ///< after minus before, nanoseconds; zero when either side has no samples.
    int64_t p95DeltaNs = 0;  ///< after minus before, nanoseconds; zero when either side has no samples.
};

/// The change between two summaries, per node and in total.
///
/// Both sides' own topology flags must hold, and the two node sets must agree on node count and on every
/// index's name: each side's flag compares that side's traces with each other, so two sides that are each
/// internally consistent but describe different graphs would otherwise diff as matching.
struct TraceDiff
{
    std::vector<TraceNodeDelta> nodes;  ///< Per-node deltas over the union of both node sets, in node-index order.
    bool bTopologyMatch = true;         ///< True when neither summary reports a topology mismatch.
    bool bTotalsValid = false;          ///< True when both summaries reported a valid execution span.
    int64_t spanDeltaNs = 0;            ///< after minus before execution span (the p50 of each side), nanoseconds;
                                        ///< meaningless when `!bTotalsValid`.
};

/// One lane's measured occupancy in a trace.
///
/// A lane with no valid segment is not reported at all: a zero would read as "measured, instantaneous",
/// which is exactly what the validity flag exists to prevent.
struct TraceLaneOccupancy
{
    QueueType lane = QueueType::GRAPHICS;  ///< Lane this occupancy belongs to.
    uint64_t busyNs = 0;                   ///< Sum of valid segment durations on the lane, nanoseconds.
    uint64_t spanNs = 0;                   ///< Last valid end minus first valid begin on the lane, nanoseconds.
};

/// A gap between two adjacent measured segments of one lane, and what blocks it.
///
/// The blocking producer is the next segment's `dependsOn` producer whose measured end falls strictly
/// inside the gap - end after the gap start and at or before its end; a producer ending exactly at the gap
/// start is the previous segment, not a blocker. The latest such end wins. Comparability is per edge, not
/// per trace: a producer in the consumer's own queue family is always comparable, and a cross-family
/// producer only when `TraceTimestamps::bSharedDomain` says the clocks agree. A cross-family producer
/// that is not comparable is skipped and flagged by `bCrossFamilySkipped`: the gap may be blocked by one
/// of those, which this trace cannot prove.
///
/// Only `dependsOn` edges are candidates: a caller wait (`TraceWaitReason::Caller`) gates the first segment
/// without forming an edge, so it never blocks a bubble and is never attributed to one.
struct TraceBubble
{
    QueueType lane = QueueType::GRAPHICS;  ///< Lane the gap is on.
    uint64_t beginNs = 0;                  ///< Gap start: the previous segment's end.
    uint64_t endNs = 0;                    ///< Gap end: the next segment's begin.
    uint64_t durationNs = 0;               ///< `endNs - beginNs`, nanoseconds.
    bool bAttributable = false;            ///< True when at least one candidate producer was comparable.
    bool bHasBlockingEdge = false;         ///< True when a comparable producer's measured end falls in the gap.
    bool bCrossFamilySkipped = false;  ///< True when a cross-family producer was skipped for lack of a shared domain.
    TraceEdge blockingEdge;  ///< The blocking dependency edge, with its cause; default when `!bHasBlockingEdge`.
};

/// One segment on the critical path.
struct TraceCriticalPathSegment
{
    std::size_t segment = 0;         ///< Segment index on the path.
    std::vector<std::size_t> nodes;  ///< Node indices the segment covers, in compiled order.
    uint64_t durationNs = 0;         ///< Valid duration of the segment, nanoseconds.
};

/// The longest measured path through the execution's segments, or an explicit statement that it is
/// unavailable.
///
/// Available only when the clocks are comparable, every segment is measured, and every `dependsOn` edge
/// points from a lower segment index to a higher one: the dynamic program below walks indices ascending and
/// reads `dist[from]` for each edge, so an edge that breaks execution order would be read before it is
/// computed, and is marked unavailable instead. Ties resolve to the lowest segment index, so the result is
/// deterministic.
struct TraceCriticalPath
{
    bool bAvailable = false;  ///< True when the path was computed from measured, comparable timings.
    uint64_t totalNs = 0;     ///< Sum of the path's segment durations; meaningless when `!bAvailable`.
    std::vector<TraceCriticalPathSegment> segments;  ///< Path in order; empty when `!bAvailable`.
};

/// What one trace's timings say: lane occupancy, bubbles and the critical path.
struct TraceAnalysis
{
    std::vector<TraceLaneOccupancy> lanes;  ///< Per-lane occupancy, in first-appearance order.
    std::vector<TraceBubble> bubbles;       ///< Gaps between adjacent measured segments of one lane, in lane order.
    TraceCriticalPath criticalPath;         ///< Longest measured path; unavailable when incomparable or unmeasured.
};

/// One resolved use of a node, as the trace needs it.
struct TraceUseView
{
    std::string_view handle;                   ///< Resource name.
    ResourceIOType io = ResourceIOType::READ;  ///< Read, write or both; `IsWrite` decides which list it lands in.
};

/// The parts of a compiled node the trace needs.
///
/// A view rather than `CompiledRenderGraphNode` so the trace does not depend on the compiled graph's full
/// definition - the record is about names, queues and uses, and nothing else.
struct TraceNodeView
{
    std::string_view name;                      ///< Node name.
    QueueType queueType = QueueType::GRAPHICS;  ///< Queue the node declared.
    bool bAsync = false;                        ///< True when the node opted into async compute.
    std::span<const TraceUseView> uses;         ///< Resolved uses, in declaration order.
};

/// Build the structural part of a trace from a plan and the compiled nodes it refers to.
///
/// Device-free: the plan carries segments and transfers, and the views carry names and queues, so a test can
/// build the same record a device would without creating one. Dependency edges are derived here with their
/// causes - a transfer for each cross-family handover, program order for consecutive segments on one queue.
/// A structural trace never claims timings: `scope.timestamps.bKnown` and `bCalibrated` are forced false and
/// every interval is invalid.
/// @param plan Plan the executor will run.
/// @param nodes Compiled nodes the plan indexes, in compiled order.
/// @param scope Device and topology producing this trace; nothing is queried from it.
/// @return The structural trace, with every temporal field still invalid.
RenderGraphTrace TracePlan(const RenderGraphExecutionPlan& plan, std::span<const TraceNodeView> nodes,
                           const TraceScope& scope);

/// Names an edge kind for a serialised trace.
/// @param kind Kind to name.
/// @return The name used in serialised traces, e.g. `transfer`.
const char* NameOf(TraceEdgeKind kind);

/// Names a barrier kind for a serialised trace.
/// @param kind Barrier kind to name.
/// @return `image`, `buffer` or `memory`.
const char* NameOf(TraceBarrierKind kind);

/// Names an image layout for a serialised trace.
/// @param layout Image layout to name.
/// @return The layout's short name (e.g. `shader_read`), or `unknown` for a value this version does not know.
const char* NameOf(VkImageLayout layout);

/// Names a wait reason for a serialised trace.
/// @param reason Wait reason to name.
/// @return `timeline` or `caller`.
const char* NameOf(TraceWaitReason reason);

/// Names a queue type for a serialised trace.
/// @param type Queue type to name.
/// @return The name used in serialised traces, e.g. `compute`.
const char* NameOf(QueueType type);

/// Render a stage mask as names, joined by `|`, with `NONE` for an empty mask.
///
/// An unrecognised bit renders as `0x…` rather than disappearing, so a new stage is visible in a trace instead of
/// silently missing from it.
/// @param stages Stage mask to render.
/// @return A name such as `COLOR_ATTACHMENT_OUTPUT` or `EARLY_FRAGMENT|LATE_FRAGMENT`.
std::string NameOfPipelineStages(VkPipelineStageFlags2 stages);

/// Render an access mask as names, joined by `|`, with `NONE` for an empty mask.
/// @param accesses Access mask to render.
/// @return A name such as `SHADER_READ`, with unrecognised bits rendered as `0x…`.
std::string NameOfAccesses(VkAccessFlags2 accesses);

/// One field of the serialised object: its key, and what renders its value.
///
/// The table exists so the field list is **data**. The JSON emitter walks it, and a test asserts every key
/// appears in the output, so a struct member that is added without being emitted fails the suite instead of
/// quietly missing from the contract.
struct TraceField
{
    const char* name;                                ///< JSON key.
    std::string (*render)(const RenderGraphTrace&);  ///< Renders the value, already JSON-encoded.
};

/// Lists the fields the serialised trace carries.
/// @return Every field the serialised trace carries, in emission order.
std::span<const TraceField> TraceFields();

/// Serialise a trace as one JSON object on one line (newline-delimited JSON).
///
/// NDJSON rather than an array so a capture file stays streamable and `tail -1` is a valid document.
/// @param trace Trace to serialise.
/// @return The object, without a trailing newline.
std::string ToJson(const RenderGraphTrace& trace);

/// Render a trace as aligned text: lanes, node order, dependency edges and the barrier table.
///
/// This is what a person reads in a log and what the debug panel's text tab shows, so the two can never disagree.
/// @param trace Trace to render.
/// @return A multi-line block.
std::string ToText(const RenderGraphTrace& trace);

/// A segment, as a graph viewer wants it.
struct TraceGraphNode
{
    std::size_t segment = 0;  ///< Segment index.
    std::string label;        ///< Lane and node names, e.g. `gfx: shadow, gbuffer`.
};

/// An ordering constraint, as a graph viewer wants it.
struct TraceGraphEdge
{
    std::size_t from = 0;  ///< Producing segment.
    std::size_t to = 0;    ///< Consuming segment.
    std::string label;     ///< Cause, e.g. `bloom.mips (transfer)`.
};

/// The topology of one execution, independent of any renderer's syntax.
struct TraceGraph
{
    std::vector<TraceGraphNode> nodes;  ///< Segments.
    std::vector<TraceGraphEdge> edges;  ///< Dependency edges, labelled with their cause.
};

/// Projects a trace onto its segments and the edges between them.
/// @param trace Trace to project.
/// @return Segments and edges, unlabelled by any diagram syntax.
TraceGraph ToGraph(const RenderGraphTrace& trace);

/// Render a graph as Graphviz DOT, which `dot -Tsvg` turns into an image with no browser involved.
/// @param graph Graph to render.
/// @return A DOT document.
std::string ToDot(const TraceGraph& graph);

/// Render a graph as a Mermaid flowchart, which GitHub renders inline in issues, pull requests and markdown.
/// @param graph Graph to render.
/// @return A Mermaid document.
std::string ToMermaid(const TraceGraph& graph);

/// Aggregate node GPU time and execution spans across a set of traces.
///
/// Node durations are each node's own `TraceNode::gpu` interval per trace, reduced to p50/p95 with the
/// nearest-rank rule. Totals are per-trace execution spans - earliest valid begin to latest valid end - and
/// are valid only when every trace reports a shared clock domain and has at least one measured segment.
/// @param traces Traces to aggregate; an empty set produces empty node summaries and no valid totals.
/// @return Per-node summaries, the topology-match flag and the execution-span statistics.
TraceSummary Summarise(std::span<const RenderGraphTrace> traces);

/// Difference between two summaries, per node and in total.
/// @param before Summary of the earlier run.
/// @param after Summary of the later run.
/// @return Per-node deltas over the union of both node sets, and the signed execution-span delta.
TraceDiff Diff(const TraceSummary& before, const TraceSummary& after);

/// Derive occupancy, bubbles and the critical path from one trace's timings.
///
/// Only measured intervals count; invalid intervals are reported as unavailable rather than as zero. Bubble
/// attribution is per edge: same-family producers are always comparable, cross-family ones only with a
/// shared domain. The critical path needs comparable clocks, a fully measured trace and edges in execution
/// order, and is marked unavailable otherwise.
/// @param trace Execution whose timings to analyse.
/// @return Lane occupancy, bubbles and the critical path.
TraceAnalysis Analyse(const RenderGraphTrace& trace);
}  // namespace Muyo::RenderGraph
