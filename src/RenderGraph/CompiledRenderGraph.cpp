#include "CompiledRenderGraph.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace Muyo::RenderGraph
{
void CompiledRenderGraphNode::Destroy(VkDevice device)
{
    if (pipeline != VK_NULL_HANDLE && bOwnsPipeline) vkDestroyPipeline(device, pipeline, nullptr);

    // Cleared rather than merely destroyed, because this is documented as safe to call repeatedly and one
    // of its callers acts while the node still exists: the compile guard that runs when compilation throws.
    // A destroyed handle left in place would be freed a second time by whoever destroys the graph next.
    pipeline = VK_NULL_HANDLE;
    bOwnsPipeline = true;
}

void CompiledRenderGraph::RebuildExecutionPlan(const RenderGraphQueueFamilies& families)
{
    m_executionPlan = RenderGraphExecutionPlan{};
    const bool bAsyncTransferQueue = families.bAsyncTransferQueue;

    // ── Split the nodes into contiguous per-queue segments; CPU nodes run inline on the host. ──
    std::size_t segmentBegin = 0;
    QueueType segmentQueue = QueueType::COUNT;
    bool bInSegment = false;

    for (std::size_t i = 0; i < m_nodes.size(); ++i)
    {
        const CompiledRenderGraphNode& node = m_nodes[i];
        if (node.queueType == QueueType::CPU)
        {
            // A host-side node belongs to no queue segment, and a segment must never span one: the
            // recording loop would otherwise process the CPU node as GPU work, running its callback
            // a second time and emitting a barrier whose destination access mask is a HOST bit.
            // Close the open segment so every range contains GPU nodes only.
            if (bInSegment)
            {
                m_executionPlan.segments.push_back({segmentQueue, segmentBegin, i});
                bInSegment = false;
            }
            m_executionPlan.cpuNodes.push_back(i);
            continue;
        }

        QueueType key = GetQueueKey(node.queueType, node.async, bAsyncTransferQueue);
        if (key == QueueType::COPY && node.bCopyRequiresGraphicsQueue &&
            !families.bTransferQueueSupportsDepthStencilCopy)
        {
            key = QueueType::GRAPHICS;
        }
        if (!bInSegment || key != segmentQueue)
        {
            if (bInSegment) m_executionPlan.segments.push_back({segmentQueue, segmentBegin, i});
            segmentBegin = i;
            segmentQueue = key;
            bInSegment = true;
        }
    }
    if (bInSegment) m_executionPlan.segments.push_back({segmentQueue, segmentBegin, m_nodes.size()});

    if (m_executionPlan.segments.empty()) return;

    // ── Detect resources shared between segments: ownership transfers, same-family queue waits and
    //    cross-execution routes. ──────────────────────────────────────────────────────────────────
    //
    // A resource whose consecutive uses are on different queue *families* needs an ownership release/acquire
    // plus a timeline wait (`transfers`). One whose uses are on two different queues of the same family
    // needs only the timeline wait (`dependencies`): ownership stays with that family, and the two queues
    // have no implicit execution order. One whose first and last uses are in different families changes
    // owner between executions, so the builder releases it at the last use and acquires it at the next
    // execution's first use (`crossExecution`). A host-written resource is excluded from the
    // cross-execution route: a host write is not a queue-family operation, and mixing one with a
    // cross-family acquire would need a barrier shape the graph does not model (documented constraint).
    struct ResourceRoute
    {
        std::size_t firstSegment = static_cast<std::size_t>(-1);
        std::size_t lastSegment = static_cast<std::size_t>(-1);
        bool bHostWritten = false;
    };
    std::unordered_map<ResourceHandle, ResourceRoute> routes;
    for (const CompiledRenderGraphNode& node : m_nodes)
    {
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            if (use.io == ResourceIOType::HOST_WRITE || (node.queueType == QueueType::CPU && IsWrite(use.io)))
            {
                routes[use.handle].bHostWritten = true;
            }
        }
    }

    std::unordered_map<ResourceHandle, std::size_t> lastSegmentForResource;
    for (std::size_t s = 0; s < m_executionPlan.segments.size(); ++s)
    {
        std::unordered_set<ResourceHandle> resourcesInSegment;
        for (std::size_t i = m_executionPlan.segments[s].begin; i < m_executionPlan.segments[s].end; ++i)
        {
            for (const auto& use : m_nodes[i].resourceUses)
            {
                resourcesInSegment.insert(use.handle);
            }
        }
        for (const auto& handle : resourcesInSegment)
        {
            ResourceRoute& route = routes[handle];
            if (route.firstSegment == static_cast<std::size_t>(-1)) route.firstSegment = s;
            route.lastSegment = s;

            auto it = lastSegmentForResource.find(handle);
            if (it != lastSegmentForResource.end() && it->second != s)
            {
                const QueueType producerQueue = m_executionPlan.segments[it->second].queueType;
                const QueueType consumerQueue = m_executionPlan.segments[s].queueType;
                const uint32_t producerFamily = GetQueueFamilyForQueueType(producerQueue, families);
                const uint32_t consumerFamily = GetQueueFamilyForQueueType(consumerQueue, families);
                if (producerFamily != consumerFamily)
                {
                    m_executionPlan.transfers.push_back({it->second, s, handle, producerFamily, consumerFamily});
                }
                else if (!AreQueueTypesSameQueue(producerQueue, consumerQueue, families))
                {
                    m_executionPlan.dependencies.push_back({it->second, s, handle, producerFamily});
                }
            }
            lastSegmentForResource[handle] = s;
        }
    }

    for (const auto& [handle, route] : routes)
    {
        if (route.bHostWritten) continue;
        if (route.firstSegment == static_cast<std::size_t>(-1) || route.lastSegment == static_cast<std::size_t>(-1))
        {
            continue;
        }
        const uint32_t firstFamily =
            GetQueueFamilyForQueueType(m_executionPlan.segments[route.firstSegment].queueType, families);
        const uint32_t lastFamily =
            GetQueueFamilyForQueueType(m_executionPlan.segments[route.lastSegment].queueType, families);
        if (firstFamily == lastFamily) continue;
        m_executionPlan.crossExecution.push_back(
            {handle, route.firstSegment, route.lastSegment, firstFamily, lastFamily});
    }

    // Deterministic order: transfers are collected from unordered sets, and a stable plan makes
    // submission order (and therefore captures and logs) reproducible once the executor keys
    // semaphores off these entries.
    std::sort(m_executionPlan.transfers.begin(), m_executionPlan.transfers.end(),
              [](const RenderGraphQueueTransfer& a, const RenderGraphQueueTransfer& b)
              {
                  if (a.producer != b.producer) return a.producer < b.producer;
                  if (a.consumer != b.consumer) return a.consumer < b.consumer;
                  return a.handle < b.handle;
              });
    std::sort(m_executionPlan.dependencies.begin(), m_executionPlan.dependencies.end(),
              [](const RenderGraphQueueDependency& a, const RenderGraphQueueDependency& b)
              {
                  if (a.producer != b.producer) return a.producer < b.producer;
                  if (a.consumer != b.consumer) return a.consumer < b.consumer;
                  return a.handle < b.handle;
              });
    std::sort(m_executionPlan.crossExecution.begin(), m_executionPlan.crossExecution.end(),
              [](const RenderGraphCrossExecutionTransfer& a, const RenderGraphCrossExecutionTransfer& b)
              { return a.handle < b.handle; });
}

void CompiledRenderGraph::Destroy(VkDevice device)
{
    for (CompiledRenderGraphNode& rgn : m_nodes)
    {
        rgn.Destroy(device);
    }
    m_nodes.clear();
    // The plan holds indices into m_nodes; leaving it populated would make a later Execute() index
    // out of range.
    m_executionPlan = RenderGraphExecutionPlan{};
}
}  // namespace Muyo::RenderGraph
