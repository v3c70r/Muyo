#include "RenderGraphTrace.h"

#include <algorithm>
#include <array>
#include <cstdio>

namespace Muyo::RenderGraph
{
namespace
{
/// A stage bit and the name it renders as.
struct StageName
{
    VkPipelineStageFlags2 bit;
    const char* name;
};

/// Every stage the graph emits a barrier for. Kept as a table so an unknown bit falls through to hex rather than
/// disappearing - a stage that silently renders as nothing is worse than one that renders as `0x…`.
constexpr std::array<StageName, 20> K_STAGE_NAMES{{
    {VK_PIPELINE_STAGE_2_NONE, "NONE"},
    {VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, "TOP_OF_PIPE"},
    {VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, "DRAW_INDIRECT"},
    {VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT, "VERTEX_INPUT"},
    {VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, "VERTEX_SHADER"},
    {VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT, "TESSELLATION_CONTROL_SHADER"},
    {VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT, "TESSELLATION_EVALUATION_SHADER"},
    {VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT, "GEOMETRY_SHADER"},
    {VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT, "TASK_SHADER"},
    {VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT, "MESH_SHADER"},
    {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, "FRAGMENT_SHADER"},
    {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT, "EARLY_FRAGMENT"},
    {VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, "LATE_FRAGMENT"},
    {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, "COLOR_ATTACHMENT_OUTPUT"},
    {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, "COMPUTE_SHADER"},
    {VK_PIPELINE_STAGE_2_TRANSFER_BIT, "TRANSFER"},
    {VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR, "RAY_TRACING_SHADER"},
    {VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, "ACCELERATION_STRUCTURE_BUILD"},
    {VK_PIPELINE_STAGE_2_HOST_BIT, "HOST"},
    {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, "ALL_COMMANDS"},
}};

/// An access bit and the name it renders as.
struct AccessName
{
    VkAccessFlags2 bit;
    const char* name;
};

/// Every access the graph emits a barrier for, for the same reason as `K_STAGE_NAMES`.
constexpr std::array<AccessName, 16> K_ACCESS_NAMES{{
    {VK_ACCESS_2_NONE, "NONE"},
    {VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, "INDIRECT_COMMAND_READ"},
    {VK_ACCESS_2_INDEX_READ_BIT, "INDEX_READ"},
    {VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT, "VERTEX_ATTRIBUTE_READ"},
    {VK_ACCESS_2_UNIFORM_READ_BIT, "UNIFORM_READ"},
    {VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT, "INPUT_ATTACHMENT_READ"},
    {VK_ACCESS_2_SHADER_READ_BIT, "SHADER_READ"},
    {VK_ACCESS_2_SHADER_WRITE_BIT, "SHADER_WRITE"},
    {VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT, "COLOR_ATTACHMENT_READ"},
    {VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, "COLOR_ATTACHMENT_WRITE"},
    {VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT, "DEPTH_STENCIL_ATTACHMENT_READ"},
    {VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, "DEPTH_STENCIL_ATTACHMENT_WRITE"},
    {VK_ACCESS_2_TRANSFER_READ_BIT, "TRANSFER_READ"},
    {VK_ACCESS_2_TRANSFER_WRITE_BIT, "TRANSFER_WRITE"},
    {VK_ACCESS_2_HOST_WRITE_BIT, "HOST_WRITE"},
    {VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR, "ACCELERATION_STRUCTURE_READ"},
}};

/// Render one mask through a name table, appending any unrecognised bits as hex.
template <typename Mask, typename Name, std::size_t N>
std::string RenderMask(Mask mask, const std::array<Name, N>& names)
{
    if (mask == 0)
    {
        return "NONE";
    }

    std::string result;
    Mask remaining = mask;
    for (const Name& entry : names)
    {
        if (entry.bit == 0 || (mask & entry.bit) == 0)
        {
            continue;
        }
        if (!result.empty())
        {
            result += '|';
        }
        result += entry.name;
        remaining &= ~entry.bit;
    }

    if (remaining != 0)
    {
        // A bit with no name: print it rather than dropping it, so a stage the table has not learned yet shows up
        // in the trace instead of vanishing from it.
        char buffer[24];
        std::snprintf(buffer, sizeof(buffer), "0x%llx", static_cast<unsigned long long>(remaining));
        if (!result.empty())
        {
            result += '|';
        }
        result += buffer;
    }
    return result;
}

/// Append a JSON string literal, escaping what the format requires.
void AppendJsonString(std::string& out, std::string_view text)
{
    out += '"';
    for (const char c : text)
    {
        switch (c)
        {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(c));
                    out += buffer;
                }
                else
                {
                    out += c;
                }
                break;
        }
    }
    out += '"';
}

/// Append a comma-separated array rendered by `renderOne`.
template <typename T, typename Fn>
void AppendJsonArray(std::string& out, const std::vector<T>& items, Fn renderOne)
{
    out += '[';
    for (std::size_t i = 0; i < items.size(); ++i)
    {
        if (i != 0)
        {
            out += ',';
        }
        renderOne(out, items[i]);
    }
    out += ']';
}

/// Append a comma-separated array of strings.
void AppendJsonStringArray(std::string& out, const std::vector<ResourceHandle>& items)
{
    AppendJsonArray(out, items, [](std::string& sink, const ResourceHandle& item) { AppendJsonString(sink, item); });
}

/// Append a `TraceInterval` as its JSON object.
void AppendJsonInterval(std::string& out, const TraceInterval& interval)
{
    out += R"({"valid":)" + std::string(interval.valid ? "true" : "false");
    out += ",\"begin_ns\":" + std::to_string(interval.beginNs);
    out += ",\"end_ns\":" + std::to_string(interval.endNs);
    out += '}';
}

std::string RenderSchema(const RenderGraphTrace& trace) { return std::to_string(trace.schema); }

std::string RenderExecution(const RenderGraphTrace& trace) { return std::to_string(trace.execution); }

std::string RenderCapabilities(const RenderGraphTrace& trace)
{
    // `timings` is the capability that tells a consumer whether the temporal fields mean anything. It follows
    // `bKnown`, which is set only after a real query readback, so a reader never has to guess from a zero.
    return std::string(R"({"timings":)") + (trace.scope.timestamps.bKnown ? "true" : "false") + "}";
}

std::string RenderScope(const RenderGraphTrace& trace)
{
    const TraceScope& scope = trace.scope;
    std::string out = R"({"device":)";
    AppendJsonString(out, scope.deviceName);
    out += ",\"graphics_family\":" + std::to_string(scope.graphicsFamily);
    out += ",\"compute_family\":" + std::to_string(scope.computeFamily);
    out += ",\"transfer_family\":" + std::to_string(scope.transferFamily);
    out += std::string(",\"dedicated_compute\":") + (scope.bDedicatedCompute ? "true" : "false");
    out += ",\"in_flight\":" + std::to_string(scope.inFlightCount);
    out += R"(,"timestamps":{"known":)" + std::string(scope.timestamps.bKnown ? "true" : "false");
    out += ",\"valid_bits_graphics\":" + std::to_string(scope.timestamps.validBitsGraphics);
    out += ",\"valid_bits_compute\":" + std::to_string(scope.timestamps.validBitsCompute);
    out += ",\"valid_bits_transfer\":" + std::to_string(scope.timestamps.validBitsTransfer);
    out += ",\"period_ns\":" + std::to_string(scope.timestamps.periodNs);
    out += std::string(",\"shared_domain\":") + (scope.timestamps.bSharedDomain ? "true" : "false");
    out += std::string(",\"calibrated\":") + (scope.timestamps.bCalibrated ? "true" : "false");
    out += "}}";
    return out;
}

std::string RenderNodes(const RenderGraphTrace& trace)
{
    std::string out;
    AppendJsonArray(out, trace.nodes,
                    [](std::string& sink, const TraceNode& node)
                    {
                        sink += R"({"index":)" + std::to_string(node.index);
                        sink += ",\"name\":";
                        AppendJsonString(sink, node.name);
                        sink += ",\"queue\":";
                        AppendJsonString(sink, NameOf(node.queueType));
                        sink += std::string(",\"async\":") + (node.bAsync ? "true" : "false");
                        sink += ",\"reads\":";
                        AppendJsonStringArray(sink, node.reads);
                        sink += ",\"writes\":";
                        AppendJsonStringArray(sink, node.writes);
                        sink += ",\"gpu\":";
                        AppendJsonInterval(sink, node.gpu);
                        sink += '}';
                    });
    return out;
}

std::string RenderCpuNodes(const RenderGraphTrace& trace)
{
    std::string out = "[";
    for (std::size_t i = 0; i < trace.cpuNodes.size(); ++i)
    {
        if (i != 0)
        {
            out += ',';
        }
        out += std::to_string(trace.cpuNodes[i]);
    }
    out += ']';
    return out;
}

std::string RenderSegments(const RenderGraphTrace& trace)
{
    std::string out;
    AppendJsonArray(out, trace.segments,
                    [](std::string& sink, const TraceSegment& segment)
                    {
                        sink += R"({"index":)" + std::to_string(segment.index);
                        sink += ",\"queue\":";
                        AppendJsonString(sink, NameOf(segment.queueType));
                        sink += ",\"family\":" + std::to_string(segment.family);
                        sink += ",\"begin\":" + std::to_string(segment.begin);
                        sink += ",\"end\":" + std::to_string(segment.end);
                        sink += ",\"depends_on\":";
                        AppendJsonArray(sink, segment.dependsOn,
                                        [](std::string& edgeSink, const TraceEdge& edge)
                                        {
                                            edgeSink += R"({"from":)" + std::to_string(edge.from);
                                            edgeSink += ",\"to\":" + std::to_string(edge.to);
                                            edgeSink += ",\"resource\":";
                                            AppendJsonString(edgeSink, edge.resource);
                                            edgeSink += ",\"kind\":";
                                            AppendJsonString(edgeSink, NameOf(edge.kind));
                                            edgeSink += '}';
                                        });
                        sink += ",\"barriers\":";
                        AppendJsonArray(sink, segment.barriers,
                                        [](std::string& barrierSink, const TraceBarrier& barrier)
                                        {
                                            barrierSink += R"({"resource":)";
                                            AppendJsonString(barrierSink, barrier.resource);
                                            barrierSink += ",\"kind\":";
                                            AppendJsonString(barrierSink, NameOf(barrier.kind));
                                            barrierSink += ",\"src_stage\":";
                                            AppendJsonString(barrierSink, barrier.srcStage);
                                            barrierSink += ",\"dst_stage\":";
                                            AppendJsonString(barrierSink, barrier.dstStage);
                                            barrierSink += ",\"src_access\":";
                                            AppendJsonString(barrierSink, barrier.srcAccess);
                                            barrierSink += ",\"dst_access\":";
                                            AppendJsonString(barrierSink, barrier.dstAccess);
                                            barrierSink += ",\"src_family\":" + std::to_string(barrier.srcFamily);
                                            barrierSink += ",\"dst_family\":" + std::to_string(barrier.dstFamily);
                                            barrierSink += ",\"mip_base\":" + std::to_string(barrier.baseMipLevel);
                                            barrierSink += ",\"mip_count\":" + std::to_string(barrier.levelCount);
                                            barrierSink += ",\"layer_base\":" + std::to_string(barrier.baseArrayLayer);
                                            barrierSink += ",\"layer_count\":" + std::to_string(barrier.layerCount);
                                            barrierSink += '}';
                                        });
                        // Present in every trace; invalid so a reader cannot mistake "unmeasured" for
                        // "instantaneous".
                        sink += R"(,"gpu":)";
                        AppendJsonInterval(sink, segment.gpu);
                        sink += '}';
                    });
    return out;
}

std::string RenderQueues(const RenderGraphTrace& trace)
{
    std::string out;
    AppendJsonArray(out, trace.queues,
                    [](std::string& sink, const TraceQueueInterval& queue)
                    {
                        sink += R"({"queue":)";
                        AppendJsonString(sink, NameOf(queue.queueType));
                        sink += ",\"family\":" + std::to_string(queue.family);
                        sink += ",\"gpu\":";
                        AppendJsonInterval(sink, queue.gpu);
                        sink += '}';
                    });
    return out;
}

std::string RenderSignals(const RenderGraphTrace& trace)
{
    std::string out;
    AppendJsonArray(out, trace.signals,
                    [](std::string& sink, const TraceSignal& signal)
                    {
                        sink += R"({"segment":)" + std::to_string(signal.segment);
                        sink += ",\"queue\":";
                        AppendJsonString(sink, NameOf(signal.queue));
                        sink += ",\"value\":" + std::to_string(signal.value);
                        sink += '}';
                    });
    return out;
}

std::string RenderWaits(const RenderGraphTrace& trace)
{
    std::string out;
    AppendJsonArray(out, trace.waits,
                    [](std::string& sink, const TraceWait& wait)
                    {
                        sink += R"({"segment":)" + std::to_string(wait.segment);
                        sink += ",\"queue\":";
                        AppendJsonString(sink, NameOf(wait.queue));
                        sink += ",\"value\":" + std::to_string(wait.value);
                        sink += ",\"reason\":";
                        AppendJsonString(sink, NameOf(wait.reason));
                        sink += '}';
                    });
    return out;
}

/// The field table. Order is the emission order, and it is the contract a test guards.
constexpr std::array<TraceField, 10> K_TRACE_FIELDS{{
    {"schema", RenderSchema},
    {"execution", RenderExecution},
    {"capabilities", RenderCapabilities},
    {"scope", RenderScope},
    {"nodes", RenderNodes},
    {"cpu_nodes", RenderCpuNodes},
    {"segments", RenderSegments},
    {"queues", RenderQueues},
    {"signals", RenderSignals},
    {"waits", RenderWaits},
}};

/// Short lane name, e.g. `gfx` or `compute`.
const char* LaneName(QueueType type)
{
    switch (type)
    {
        case QueueType::GRAPHICS:
            return "gfx";
        case QueueType::COMPUTE:
            return "compute";
        case QueueType::COPY:
            return "copy";
        case QueueType::RAY_TRACING:
            return "rt";
        case QueueType::CPU:
            return "cpu";
        case QueueType::COUNT:
            break;
    }
    return "?";
}

/// Node names of a segment, comma separated.
std::string SegmentNodeNames(const RenderGraphTrace& trace, const TraceSegment& segment)
{
    std::string names;
    for (std::size_t i = segment.begin; i < segment.end && i < trace.nodes.size(); ++i)
    {
        if (!names.empty())
        {
            names += ", ";
        }
        names += trace.nodes[i].name;
    }
    return names;
}

/// Render one interval for the text form: `begin..end ns (duration ns)`, or `unavailable`.
void AppendIntervalText(std::string& out, const TraceInterval& interval)
{
    if (!interval.valid)
    {
        out += "unavailable";
        return;
    }
    out += std::to_string(interval.beginNs) + ".." + std::to_string(interval.endNs) + " ns (" +
           std::to_string(interval.endNs - interval.beginNs) + " ns)";
}

/// Escape a label for DOT's quoted strings.
std::string EscapeDot(std::string_view text)
{
    std::string out;
    for (const char c : text)
    {
        if (c == '"' || c == '\\')
        {
            out += '\\';
        }
        out += c;
    }
    return out;
}

/// Escape a label for Mermaid's quoted strings: it has no backslash escapes inside labels, so quotes become entities.
std::string EscapeMermaid(std::string_view text)
{
    std::string out;
    for (const char c : text)
    {
        if (c == '"')
        {
            out += "#quot;";
        }
        else
        {
            out += c;
        }
    }
    return out;
}
}  // namespace

const char* NameOf(TraceEdgeKind kind)
{
    switch (kind)
    {
        case TraceEdgeKind::Transfer:
            return "transfer";
        case TraceEdgeKind::QueueOrder:
            return "queue-order";
        case TraceEdgeKind::QueueDependency:
            return "queue-dependency";
    }
    return "?";
}

const char* NameOf(TraceBarrierKind kind)
{
    switch (kind)
    {
        case TraceBarrierKind::Image:
            return "image";
        case TraceBarrierKind::Buffer:
            return "buffer";
        case TraceBarrierKind::Memory:
            return "memory";
    }
    return "?";
}

const char* NameOf(VkImageLayout layout)
{
    switch (layout)
    {
        case VK_IMAGE_LAYOUT_UNDEFINED:
            return "undefined";
        case VK_IMAGE_LAYOUT_GENERAL:
            return "general";
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            return "color_attachment";
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            return "depth_stencil_attachment";
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            return "shader_read";
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            return "transfer_src";
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            return "transfer_dst";
        case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
            return "present_src";
        default:
            return "unknown";
    }
}

const char* NameOf(TraceWaitReason reason)
{
    switch (reason)
    {
        case TraceWaitReason::Timeline:
            return "timeline";
        case TraceWaitReason::Caller:
            return "caller";
    }
    return "?";
}

const char* NameOf(QueueType type)
{
    switch (type)
    {
        case QueueType::GRAPHICS:
            return "graphics";
        case QueueType::COMPUTE:
            return "compute";
        case QueueType::COPY:
            return "copy";
        case QueueType::RAY_TRACING:
            return "ray-tracing";
        case QueueType::CPU:
            return "cpu";
        case QueueType::COUNT:
            break;
    }
    return "?";
}

std::string NameOfPipelineStages(VkPipelineStageFlags2 stages) { return RenderMask(stages, K_STAGE_NAMES); }

std::string NameOfAccesses(VkAccessFlags2 accesses) { return RenderMask(accesses, K_ACCESS_NAMES); }

RenderGraphTrace TracePlan(const RenderGraphExecutionPlan& plan, std::span<const TraceNodeView> nodes,
                           const TraceScope& scope)
{
    RenderGraphTrace trace;
    trace.scope = scope;
    // A plan records no timings: whatever scope the caller passed, a structural trace must not claim a
    // timestamp readback or a calibration that never happened.
    trace.scope.timestamps.bKnown = false;
    trace.scope.timestamps.bCalibrated = false;

    trace.nodes.reserve(nodes.size());
    for (std::size_t i = 0; i < nodes.size(); ++i)
    {
        TraceNode node;
        node.index = i;
        node.name = std::string(nodes[i].name);
        node.queueType = nodes[i].queueType;
        node.bAsync = nodes[i].bAsync;
        for (const TraceUseView& use : nodes[i].uses)
        {
            if (IsWrite(use.io))
            {
                node.writes.emplace_back(use.handle);
            }
            else
            {
                node.reads.emplace_back(use.handle);
            }
        }
        trace.nodes.push_back(std::move(node));
    }

    trace.cpuNodes = plan.cpuNodes;

    // Families come from the scope rather than the plan: the plan knows queue keys, and which Vulkan family a key
    // resolves to is a property of the device the trace ran on.
    const RenderGraphQueueFamilies families{
        .graphics = scope.graphicsFamily, .compute = scope.computeFamily, .transfer = scope.transferFamily};
    trace.segments.reserve(plan.segments.size());
    for (std::size_t s = 0; s < plan.segments.size(); ++s)
    {
        TraceSegment segment;
        segment.index = s;
        segment.queueType = plan.segments[s].queueType;
        segment.family = GetQueueFamilyForQueueType(segment.queueType, families);
        segment.begin = plan.segments[s].begin;
        segment.end = plan.segments[s].end;
        trace.segments.push_back(std::move(segment));

        // One whole-queue slot per queue that runs work, in first-appearance order. It stays invalid until
        // timings are read back, so the structural trace already has the shape a timed trace fills.
        const auto existingQueue =
            std::find_if(trace.queues.begin(), trace.queues.end(), [&plan, s](const TraceQueueInterval& queue)
                         { return queue.queueType == plan.segments[s].queueType; });
        if (existingQueue == trace.queues.end())
        {
            trace.queues.push_back(TraceQueueInterval{
                .queueType = plan.segments[s].queueType,
                .family = trace.segments.back().family,
            });
        }
    }

    // A handover is an explicit ordering constraint, and the resource is its cause.
    for (const RenderGraphQueueTransfer& transfer : plan.transfers)
    {
        if (transfer.consumer >= trace.segments.size() || transfer.producer >= trace.segments.size())
        {
            continue;
        }
        TraceEdge edge;
        edge.from = transfer.producer;
        edge.to = transfer.consumer;
        edge.resource = transfer.handle;
        edge.kind = TraceEdgeKind::Transfer;
        trace.segments[transfer.consumer].dependsOn.push_back(std::move(edge));
    }

    // Two queues of one family have no implicit order either: a shared resource forces a timeline wait,
    // but ownership stays with the family, so the edge is a dependency rather than a handover.
    for (const RenderGraphQueueDependency& dependency : plan.dependencies)
    {
        if (dependency.consumer >= trace.segments.size() || dependency.producer >= trace.segments.size())
        {
            continue;
        }
        TraceEdge edge;
        edge.from = dependency.producer;
        edge.to = dependency.consumer;
        edge.resource = dependency.handle;
        edge.kind = TraceEdgeKind::QueueDependency;
        trace.segments[dependency.consumer].dependsOn.push_back(std::move(edge));
    }

    // Two consecutive segments on one queue are ordered by program order. Recording it makes the edge visible
    // instead of implied by the plan's ordering, which is what a reader needs to see when a CPU node has split a
    // run of GPU work - the split is only visible in the gap.
    for (std::size_t s = 1; s < trace.segments.size(); ++s)
    {
        if (trace.segments[s].queueType != trace.segments[s - 1].queueType)
        {
            continue;
        }
        TraceEdge edge;
        edge.from = s - 1;
        edge.to = s;
        edge.kind = TraceEdgeKind::QueueOrder;
        trace.segments[s].dependsOn.push_back(std::move(edge));
    }

    return trace;
}

std::span<const TraceField> TraceFields() { return K_TRACE_FIELDS; }

std::string ToJson(const RenderGraphTrace& trace)
{
    std::string out = "{";
    bool bFirst = true;
    for (const TraceField& field : TraceFields())
    {
        if (!bFirst)
        {
            out += ',';
        }
        bFirst = false;
        AppendJsonString(out, field.name);
        out += ':';
        out += field.render(trace);
    }
    out += '}';
    return out;
}

std::string ToText(const RenderGraphTrace& trace)
{
    std::string out;
    out += "execution " + std::to_string(trace.execution) + "  device=\"" + trace.scope.deviceName + "\"";
    out += "  families gfx=" + std::to_string(trace.scope.graphicsFamily) +
           " compute=" + std::to_string(trace.scope.computeFamily);
    if (trace.scope.transferFamily != VK_QUEUE_FAMILY_IGNORED)
    {
        out += " transfer=" + std::to_string(trace.scope.transferFamily);
    }
    out += std::string("  dedicated-compute=") + (trace.scope.bDedicatedCompute ? "yes" : "no");
    out += "  in-flight=" + std::to_string(trace.scope.inFlightCount);
    out += std::string("  timings=") + (trace.scope.timestamps.bKnown ? "measured" : "unavailable");
    if (trace.scope.timestamps.bKnown)
    {
        char period[32];
        std::snprintf(period, sizeof(period), "%.3f", trace.scope.timestamps.periodNs);
        out += "  period=" + std::string(period) + " ns";
        out += "  valid-bits gfx=" + std::to_string(trace.scope.timestamps.validBitsGraphics) +
               " compute=" + std::to_string(trace.scope.timestamps.validBitsCompute) +
               " transfer=" + std::to_string(trace.scope.timestamps.validBitsTransfer);
        out += std::string("  shared-clock=") + (trace.scope.timestamps.bSharedDomain ? "yes" : "no");
        out += std::string("  calibrated=") + (trace.scope.timestamps.bCalibrated ? "yes" : "no");
    }
    out += '\n';

    for (const std::size_t index : trace.cpuNodes)
    {
        const std::string name = index < trace.nodes.size() ? trace.nodes[index].name : std::string("<out of range>");
        out += std::string("  cpu     ") + name + "\n";
    }

    for (const TraceSegment& segment : trace.segments)
    {
        out += "  ";
        out += LaneName(segment.queueType);
        out += " s" + std::to_string(segment.index);
        out += "  nodes[" + std::to_string(segment.begin) + ".." + std::to_string(segment.end) + ")  ";
        out += SegmentNodeNames(trace, segment);

        for (const TraceEdge& edge : segment.dependsOn)
        {
            out += "  waits s" + std::to_string(edge.from) + " (";
            out += edge.resource.empty() ? std::string(NameOf(edge.kind)) : edge.resource + ", " + NameOf(edge.kind);
            out += ")";
        }
        out += '\n';

        if (trace.scope.timestamps.bKnown)
        {
            out += "    gpu  ";
            AppendIntervalText(out, segment.gpu);
            out += '\n';
            for (std::size_t i = segment.begin; i < segment.end && i < trace.nodes.size(); ++i)
            {
                out += "      node " + trace.nodes[i].name + "  gpu  ";
                AppendIntervalText(out, trace.nodes[i].gpu);
                out += '\n';
            }
        }

        if (segment.barriers.empty())
        {
            continue;
        }
        out += "    barriers\n";
        for (const TraceBarrier& barrier : segment.barriers)
        {
            out += "      " + (barrier.resource.empty() ? std::string("<device-wide>") : barrier.resource);
            out += "  " + std::string(NameOf(barrier.kind));
            out += "  " + barrier.srcStage + "/" + barrier.dstStage;
            out += "  " + barrier.srcAccess + "->" + barrier.dstAccess;
            if (barrier.kind == TraceBarrierKind::Image && (barrier.levelCount > 0 || barrier.layerCount > 0))
            {
                out += "  mips [" + std::to_string(barrier.baseMipLevel) + ", " +
                       std::to_string(barrier.baseMipLevel + barrier.levelCount) + ") layers [" +
                       std::to_string(barrier.baseArrayLayer) + ", " +
                       std::to_string(barrier.baseArrayLayer + barrier.layerCount) + ")";
            }
            if (barrier.srcFamily != VK_QUEUE_FAMILY_IGNORED || barrier.dstFamily != VK_QUEUE_FAMILY_IGNORED)
            {
                out += "  family " + std::to_string(barrier.srcFamily) + "->" + std::to_string(barrier.dstFamily);
            }
            out += '\n';
        }
    }

    if (trace.scope.timestamps.bKnown)
    {
        for (const TraceQueueInterval& queue : trace.queues)
        {
            out += "  queue   " + std::string(LaneName(queue.queueType)) + " family=" + std::to_string(queue.family) +
                   "  gpu  ";
            AppendIntervalText(out, queue.gpu);
            out += '\n';
        }
    }

    for (const TraceSignal& signal : trace.signals)
    {
        out += std::string("  signal  ") + LaneName(signal.queue) + " v" + std::to_string(signal.value) + " at s" +
               std::to_string(signal.segment) + "\n";
    }
    for (const TraceWait& wait : trace.waits)
    {
        out += std::string("  wait    ") + LaneName(wait.queue) + " v" + std::to_string(wait.value) + " in s" +
               std::to_string(wait.segment) + " (" + NameOf(wait.reason) + ")\n";
    }
    return out;
}

TraceGraph ToGraph(const RenderGraphTrace& trace)
{
    TraceGraph graph;
    graph.nodes.reserve(trace.segments.size());
    for (const TraceSegment& segment : trace.segments)
    {
        TraceGraphNode node;
        node.segment = segment.index;
        node.label = std::string(LaneName(segment.queueType)) + ": " + SegmentNodeNames(trace, segment);
        graph.nodes.push_back(std::move(node));

        for (const TraceEdge& edge : segment.dependsOn)
        {
            TraceGraphEdge graphEdge;
            graphEdge.from = edge.from;
            graphEdge.to = edge.to;
            graphEdge.label =
                edge.resource.empty() ? std::string(NameOf(edge.kind)) : edge.resource + " (" + NameOf(edge.kind) + ")";
            graph.edges.push_back(std::move(graphEdge));
        }
    }
    return graph;
}

std::string ToDot(const TraceGraph& graph)
{
    std::string out =
        "digraph rendergraph {\n  rankdir=LR;\n  node [shape=box, style=rounded, fontname=\"monospace\"];\n";
    for (const TraceGraphNode& node : graph.nodes)
    {
        out += "  s" + std::to_string(node.segment) + " [label=\"" + EscapeDot(node.label) + "\"];\n";
    }
    for (const TraceGraphEdge& edge : graph.edges)
    {
        out += "  s" + std::to_string(edge.from) + " -> s" + std::to_string(edge.to);
        if (!edge.label.empty())
        {
            out += " [label=\"" + EscapeDot(edge.label) + "\"]";
        }
        out += ";\n";
    }
    out += "}\n";
    return out;
}

std::string ToMermaid(const TraceGraph& graph)
{
    std::string out = "flowchart LR\n";
    for (const TraceGraphNode& node : graph.nodes)
    {
        out += "  s" + std::to_string(node.segment) + "[\"" + EscapeMermaid(node.label) + "\"]\n";
    }
    for (const TraceGraphEdge& edge : graph.edges)
    {
        out += "  s" + std::to_string(edge.from) + " -->";
        if (!edge.label.empty())
        {
            out += "|\"" + EscapeMermaid(edge.label) + "\"|";
        }
        out += " s" + std::to_string(edge.to) + "\n";
    }
    return out;
}

namespace
{
/// Duration of a valid interval, in nanoseconds. An invalid interval has no duration: returning zero would
/// read as "instantaneous", which is exactly what the validity flag exists to prevent.
uint64_t IntervalDurationNs(const TraceInterval& interval)
{
    return interval.valid ? interval.endNs - interval.beginNs : 0;
}

/// Nearest-rank percentile of a sorted duration list: index `ceil(k * n / 100) - 1`, clamped to [1, n].
/// No interpolation: p50 of two samples is the first, p95 of two samples is the second.
uint64_t PercentileNs(const std::vector<uint64_t>& sorted, uint32_t k)
{
    if (sorted.empty())
    {
        return 0;
    }
    const std::size_t n = sorted.size();
    std::size_t rank = (static_cast<std::size_t>(k) * n + 99) / 100;  // ceil(k * n / 100).
    if (rank < 1)
    {
        rank = 1;
    }
    if (rank > n)
    {
        rank = n;
    }
    return sorted[rank - 1];
}
}  // namespace

TraceSummary Summarise(std::span<const RenderGraphTrace> traces)
{
    TraceSummary summary;
    std::vector<std::string> names;              ///< Node name per index, from the first trace that names it.
    std::vector<std::vector<uint64_t>> samples;  ///< Valid per-trace durations per node index.
    std::vector<uint64_t> spans;                 ///< One execution span per trace that reported one.
    bool bTopologyMatch = true;
    bool bFirstTrace = true;
    std::size_t firstNodeCount = 0;

    for (const RenderGraphTrace& trace : traces)
    {
        // The execution span is one trace's earliest valid begin to its latest valid end, across its lanes.
        // That needs one clock domain: lanes on different families are not comparable, so a trace without a
        // shared domain contributes no span and marks the totals unavailable instead of mixing clocks.
        if (trace.scope.timestamps.bSharedDomain)
        {
            uint64_t firstBegin = 0;
            uint64_t lastEnd = 0;
            bool bAny = false;
            for (const TraceSegment& segment : trace.segments)
            {
                if (!segment.gpu.valid)
                {
                    continue;
                }
                if (!bAny)
                {
                    firstBegin = segment.gpu.beginNs;
                    lastEnd = segment.gpu.endNs;
                    bAny = true;
                }
                else
                {
                    firstBegin = std::min(firstBegin, segment.gpu.beginNs);
                    lastEnd = std::max(lastEnd, segment.gpu.endNs);
                }
            }
            if (bAny)
            {
                spans.push_back(lastEnd - firstBegin);
            }
        }
        if (bFirstTrace)
        {
            firstNodeCount = trace.nodes.size();
            bFirstTrace = false;
        }
        else if (trace.nodes.size() != firstNodeCount)
        {
            bTopologyMatch = false;
        }
        for (std::size_t i = 0; i < trace.nodes.size(); ++i)
        {
            if (i >= names.size())
            {
                names.push_back(trace.nodes[i].name);
                samples.emplace_back();
            }
            else if (names[i] != trace.nodes[i].name)
            {
                bTopologyMatch = false;
            }
        }
        // A node's duration is its own recorded interval, not the duration of the segment that covers it:
        // a segment of four nodes would otherwise charge its whole duration to each of the four.
        for (std::size_t i = 0; i < trace.nodes.size() && i < samples.size(); ++i)
        {
            if (trace.nodes[i].gpu.valid)
            {
                samples[i].push_back(IntervalDurationNs(trace.nodes[i].gpu));
            }
        }
    }

    summary.bTopologyMatch = bTopologyMatch;
    summary.nodes.reserve(names.size());
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        TraceNodeSummary node;
        node.node = i;
        node.name = names[i];
        std::vector<uint64_t> sorted = samples[i];
        std::sort(sorted.begin(), sorted.end());
        node.samples = sorted.size();
        node.p50Ns = PercentileNs(sorted, 50);
        node.p95Ns = PercentileNs(sorted, 95);
        summary.nodes.push_back(std::move(node));
    }
    // The totals are valid only when every trace contributed a span: one missing span would silently turn
    // the percentiles into a distribution over the traces that happened to measure.
    summary.bTotalsValid = !traces.empty() && spans.size() == traces.size();
    std::sort(spans.begin(), spans.end());
    summary.samples = spans.size();
    summary.minNs = spans.empty() ? 0 : spans.front();
    summary.p50Ns = PercentileNs(spans, 50);
    summary.p95Ns = PercentileNs(spans, 95);
    summary.maxNs = spans.empty() ? 0 : spans.back();
    return summary;
}

TraceDiff Diff(const TraceSummary& before, const TraceSummary& after)
{
    TraceDiff diff;
    diff.bTopologyMatch = before.bTopologyMatch && after.bTopologyMatch;
    // Each side's flag only says that side's traces agree with each other; a diff compares two summaries, so
    // the two node sets themselves must agree too: a different node count, or the same count under different
    // names, is a mismatch the per-node deltas would silently straddle.
    if (diff.bTopologyMatch)
    {
        if (before.nodes.size() != after.nodes.size())
        {
            diff.bTopologyMatch = false;
        }
        else
        {
            for (std::size_t i = 0; i < before.nodes.size(); ++i)
            {
                if (before.nodes[i].name != after.nodes[i].name)
                {
                    diff.bTopologyMatch = false;
                    break;
                }
            }
        }
    }
    diff.bTotalsValid = before.bTotalsValid && after.bTotalsValid;
    // Both sides are distributions over their own traces; the comparable total is each side's p50 span.
    diff.spanDeltaNs = diff.bTotalsValid ? static_cast<int64_t>(after.p50Ns) - static_cast<int64_t>(before.p50Ns) : 0;
    const std::size_t count = std::max(before.nodes.size(), after.nodes.size());
    diff.nodes.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        const TraceNodeSummary* b = i < before.nodes.size() ? &before.nodes[i] : nullptr;
        const TraceNodeSummary* a = i < after.nodes.size() ? &after.nodes[i] : nullptr;
        TraceNodeDelta delta;
        delta.node = i;
        delta.name = b != nullptr ? b->name : (a != nullptr ? a->name : std::string());
        const bool bMeasured = b != nullptr && b->samples > 0;
        const bool aMeasured = a != nullptr && a->samples > 0;
        if (bMeasured && aMeasured)
        {
            delta.p50DeltaNs = static_cast<int64_t>(a->p50Ns) - static_cast<int64_t>(b->p50Ns);
            delta.p95DeltaNs = static_cast<int64_t>(a->p95Ns) - static_cast<int64_t>(b->p95Ns);
        }
        diff.nodes.push_back(std::move(delta));
    }
    return diff;
}

TraceAnalysis Analyse(const RenderGraphTrace& trace)
{
    TraceAnalysis analysis;
    const bool bComparable = trace.scope.timestamps.bSharedDomain;

    // Lanes in first-appearance order; a lane is reported only when it has a measured segment.
    std::vector<QueueType> lanes;
    for (const TraceSegment& segment : trace.segments)
    {
        if (std::find(lanes.begin(), lanes.end(), segment.queueType) == lanes.end())
        {
            lanes.push_back(segment.queueType);
        }
    }

    for (const QueueType lane : lanes)
    {
        uint64_t busyNs = 0;
        uint64_t firstBegin = 0;
        uint64_t lastEnd = 0;
        bool bAny = false;
        for (const TraceSegment& segment : trace.segments)
        {
            if (segment.queueType != lane || !segment.gpu.valid)
            {
                continue;
            }
            busyNs += IntervalDurationNs(segment.gpu);
            if (!bAny)
            {
                firstBegin = segment.gpu.beginNs;
                lastEnd = segment.gpu.endNs;
                bAny = true;
            }
            else
            {
                firstBegin = std::min(firstBegin, segment.gpu.beginNs);
                lastEnd = std::max(lastEnd, segment.gpu.endNs);
            }
        }
        if (bAny)
        {
            analysis.lanes.push_back(
                TraceLaneOccupancy{.lane = lane, .busyNs = busyNs, .spanNs = lastEnd - firstBegin});
        }
    }

    // Bubbles: gaps between adjacent measured segments of one lane, sorted by begin. The geometry lives in
    // the lane's own clock, so it is valid even when the trace's clocks are not comparable. Attribution is
    // per edge: a producer in the consumer's own queue family is comparable without a shared domain, and a
    // cross-family producer only when `bSharedDomain` says the clocks agree.
    for (const QueueType lane : lanes)
    {
        std::vector<const TraceSegment*> measured;
        for (const TraceSegment& segment : trace.segments)
        {
            if (segment.queueType == lane && segment.gpu.valid)
            {
                measured.push_back(&segment);
            }
        }
        std::sort(measured.begin(), measured.end(),
                  [](const TraceSegment* a, const TraceSegment* b) { return a->gpu.beginNs < b->gpu.beginNs; });
        for (std::size_t i = 0; i + 1 < measured.size(); ++i)
        {
            const TraceSegment& prev = *measured[i];
            const TraceSegment& next = *measured[i + 1];
            if (prev.gpu.endNs >= next.gpu.beginNs)
            {
                continue;  // Overlapping or adjacent: no gap.
            }
            TraceBubble bubble;
            bubble.lane = lane;
            bubble.beginNs = prev.gpu.endNs;
            bubble.endNs = next.gpu.beginNs;
            bubble.durationNs = bubble.endNs - bubble.beginNs;
            // The blocking producer: a comparable dependsOn producer whose measured end falls strictly
            // inside the gap - a producer ending exactly at the gap start is the previous segment, not a
            // blocker. The latest such end wins. None: "no valid blocking edge".
            uint64_t bestEnd = 0;
            bool bFound = false;
            for (const TraceEdge& edge : next.dependsOn)
            {
                if (edge.from >= trace.segments.size())
                {
                    continue;
                }
                const TraceSegment& producer = trace.segments[edge.from];
                if (!trace.scope.timestamps.bSharedDomain && producer.family != next.family)
                {
                    bubble.bCrossFamilySkipped = true;
                    continue;
                }
                bubble.bAttributable = true;
                if (!producer.gpu.valid || producer.gpu.endNs <= bubble.beginNs || producer.gpu.endNs > bubble.endNs)
                {
                    continue;
                }
                if (!bFound || producer.gpu.endNs > bestEnd)
                {
                    bFound = true;
                    bestEnd = producer.gpu.endNs;
                    bubble.blockingEdge = edge;
                }
            }
            bubble.bHasBlockingEdge = bFound;
            analysis.bubbles.push_back(std::move(bubble));
        }
    }

    // Critical path: the longest path through the segment DAG, weighted by durations. Available only when the
    // trace has at least one segment, the clocks are comparable and every segment is measured; a path through
    // an unmeasured segment, or across incomparable domains, would be a fabricated number. An empty trace has
    // nothing to walk - the backtracking below reads `pred[0]` - so it is unavailable, not vacuously empty.
    TraceCriticalPath& path = analysis.criticalPath;
    const bool bAllMeasured = std::all_of(trace.segments.begin(), trace.segments.end(),
                                          [](const TraceSegment& segment) { return segment.gpu.valid; });
    // The dynamic program below walks segment indices ascending and reads `dist[edge.from]` for every
    // `dependsOn` edge, so it assumes execution order: every edge points from a strictly lower segment
    // index to a higher one. An edge that breaks that - a producer recorded at or after its consumer, or a
    // self-loop - would be read before it is computed, so the path is marked unavailable instead of
    // returning a wrong number.
    bool bInExecutionOrder = true;
    for (std::size_t s = 0; s < trace.segments.size() && bInExecutionOrder; ++s)
    {
        for (const TraceEdge& edge : trace.segments[s].dependsOn)
        {
            if (edge.from >= s)
            {
                bInExecutionOrder = false;
                break;
            }
        }
    }
    path.bAvailable = !trace.segments.empty() && bComparable && bAllMeasured && bInExecutionOrder;
    if (!path.bAvailable)
    {
        return analysis;
    }

    // dist[s] = max over incoming edges of dist[p] + duration[s]. Ties resolve to the first maximum in the
    // segment's recorded edge order, so the result is deterministic.
    constexpr std::size_t kNoSegment = static_cast<std::size_t>(-1);
    const std::size_t count = trace.segments.size();
    std::vector<uint64_t> dist(count, 0);
    std::vector<std::size_t> pred(count, kNoSegment);
    for (std::size_t s = 0; s < count; ++s)
    {
        uint64_t best = 0;
        for (const TraceEdge& edge : trace.segments[s].dependsOn)
        {
            if (edge.from >= count || edge.from == s)
            {
                continue;
            }
            if (pred[s] == kNoSegment || dist[edge.from] > best)
            {
                best = dist[edge.from];
                pred[s] = edge.from;
            }
        }
        dist[s] = best + IntervalDurationNs(trace.segments[s].gpu);
    }
    std::size_t endSegment = 0;
    for (std::size_t s = 1; s < count; ++s)
    {
        if (dist[s] > dist[endSegment])
        {
            endSegment = s;
        }
    }
    std::vector<std::size_t> reversed;
    for (std::size_t s = endSegment; s != kNoSegment;)
    {
        reversed.push_back(s);
        s = pred[s];
    }
    std::reverse(reversed.begin(), reversed.end());
    for (const std::size_t s : reversed)
    {
        TraceCriticalPathSegment entry;
        entry.segment = s;
        entry.durationNs = IntervalDurationNs(trace.segments[s].gpu);
        for (std::size_t node = trace.segments[s].begin; node < trace.segments[s].end; ++node)
        {
            entry.nodes.push_back(node);
        }
        path.segments.push_back(std::move(entry));
    }
    path.totalNs = dist[endSegment];
    return analysis;
}
}  // namespace Muyo::RenderGraph
