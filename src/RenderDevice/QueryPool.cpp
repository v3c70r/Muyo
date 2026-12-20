#include "QueryPool.h"

#include <stdexcept>
#include <vector>

#include "Debug.h"
#include "VkRenderDevice.h"

namespace Muyo
{
TimestampQueryPool::TimestampQueryPool(VkRenderDevice& device, uint32_t queryCount)
    : m_device(device.GetDevice()), m_queryCount(queryCount)
{
    if (m_device == VK_NULL_HANDLE)
    {
        throw std::runtime_error(
            "TimestampQueryPool requires a device with a logical device; CreateDevice has not run.");
    }
    if (queryCount == 0)
    {
        throw std::invalid_argument("TimestampQueryPool needs at least one query; queryCount was 0.");
    }

    VkQueryPoolCreateInfo createInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    createInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    createInfo.queryCount = queryCount;
    VK_ASSERT(vkCreateQueryPool(m_device, &createInfo, nullptr, &m_queryPool));
}

TimestampQueryPool::~TimestampQueryPool()
{
    if (m_queryPool != VK_NULL_HANDLE)
    {
        vkDestroyQueryPool(m_device, m_queryPool, nullptr);
    }
}

void TimestampQueryPool::Reset(VkCommandBuffer commandBuffer) const { Reset(commandBuffer, 0, m_queryCount); }

void TimestampQueryPool::Reset(VkCommandBuffer commandBuffer, uint32_t firstQuery, uint32_t queryCount) const
{
    if (queryCount == 0)
    {
        throw std::invalid_argument("TimestampQueryPool::Reset needs a non-empty query range; queryCount was 0.");
    }
    if (firstQuery >= m_queryCount || queryCount > m_queryCount - firstQuery)
    {
        throw std::invalid_argument("TimestampQueryPool::Reset range [" + std::to_string(firstQuery) + ", " +
                                    std::to_string(firstQuery + queryCount) + ") is outside the " +
                                    std::to_string(m_queryCount) + "-query pool.");
    }
    vkCmdResetQueryPool(commandBuffer, m_queryPool, firstQuery, queryCount);
}

void TimestampQueryPool::WriteTimestamp(VkCommandBuffer commandBuffer, uint32_t query,
                                        VkPipelineStageFlags2 stage) const
{
    if (query >= m_queryCount)
    {
        throw std::invalid_argument("TimestampQueryPool::WriteTimestamp query " + std::to_string(query) +
                                    " is outside the " + std::to_string(m_queryCount) + "-query pool.");
    }
    // vkCmdWriteTimestamp2 allows exactly one stage bit (VUID-vkCmdWriteTimestamp2-stage-03859); rejecting a
    // mask here names the caller's mistake instead of leaving it to the validation layer.
    if (stage == VK_PIPELINE_STAGE_2_NONE || (stage & (stage - 1)) != 0)
    {
        throw std::invalid_argument(
            "TimestampQueryPool::WriteTimestamp stage must be exactly one VkPipelineStageFlagBits2 bit.");
    }
    vkCmdWriteTimestamp2(commandBuffer, stage, m_queryPool, query);
}

bool TimestampQueryPool::Read(std::span<TimestampQueryResult> results, uint32_t firstQuery) const
{
    if (results.empty())
    {
        throw std::invalid_argument("TimestampQueryPool::Read needs at least one destination entry.");
    }
    if (firstQuery >= m_queryCount || results.size() > m_queryCount - firstQuery)
    {
        throw std::invalid_argument("TimestampQueryPool::Read range [" + std::to_string(firstQuery) + ", " +
                                    std::to_string(firstQuery + results.size()) + ") is outside the " +
                                    std::to_string(m_queryCount) + "-query pool.");
    }

    // With VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT each query writes a 64-bit result
    // followed by a 64-bit availability value, so the stride is 16 bytes and pData stays 8-byte aligned.
    constexpr VkDeviceSize kResultStride = 2 * sizeof(uint64_t);
    std::vector<uint64_t> raw(results.size() * 2, 0);
    const VkResult result = vkGetQueryPoolResults(
        m_device, m_queryPool, firstQuery, static_cast<uint32_t>(results.size()), raw.size() * sizeof(uint64_t),
        raw.data(), kResultStride, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    // VK_NOT_READY is the expected answer for an unavailable query when WAIT_BIT is absent; anything else
    // means the read itself failed.
    if (result != VK_SUCCESS && result != VK_NOT_READY)
    {
        VK_ASSERT(result);
    }

    bool bAllAvailable = true;
    for (std::size_t i = 0; i < results.size(); ++i)
    {
        results[i].ticks = raw[i * 2];
        results[i].bAvailable = raw[i * 2 + 1] != 0;
        bAllAvailable = bAllAvailable && results[i].bAvailable;
    }
    return bAllAvailable;
}
}  // namespace Muyo
