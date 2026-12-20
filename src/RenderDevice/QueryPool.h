/// @file
/// @brief Timestamp query pools and the device timestamp capabilities they run on (device layer).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <span>

namespace Muyo
{
class VkRenderDevice;

/// What a device reports about timestamp queries, recorded at `VkRenderDevice::CreateDevice`.
///
/// The fields are the facts a trace states about its own clock domain. `bTimestampComputeAndGraphics` is
/// recorded for information only: it states that graphics and compute queues support timestamp queries,
/// not that their values are comparable across queue families. Cross-family comparability needs the
/// calibrated-timestamps extension, which the caller requests; see `bCalibratedTimestampsEnabled` and
/// `VkRenderDevice::SampleCalibratedTimestamps`.
struct TimestampCapabilities
{
    uint32_t validBitsGraphics = 0;  ///< `VkQueueFamilyProperties::timestampValidBits` for the graphics family.
    /// `VkQueueFamilyProperties::timestampValidBits` for the compute family, or the graphics family's value
    /// when compute shares it. 0 means that lane cannot be timed.
    uint32_t validBitsCompute = 0;
    /// `VkQueueFamilyProperties::timestampValidBits` for the selected transfer family. On the RADV rows
    /// the transfer queue shares family 1 with compute, so this equals `validBitsCompute`, and the graphics
    /// fallback reports the graphics bits. A transfer-only family reports 0: query-pool commands require a
    /// graphics, compute, video or optical-flow queue (`VUID-vkCmdResetQueryPool-commandBuffer-cmdpool`),
    /// so that lane cannot be timed even when the family advertises timestamp bits.
    uint32_t validBitsTransfer = 0;
    double periodNs = 0.0;  ///< `VkPhysicalDeviceLimits::timestampPeriod`: nanoseconds per timestamp tick.
    /// `VkPhysicalDeviceLimits::timestampComputeAndGraphics`; information only, not a comparability proof.
    bool bTimestampComputeAndGraphics = false;
    /// True when the physical device exposes `VK_KHR_calibrated_timestamps` or `VK_EXT_calibrated_timestamps`.
    bool bCalibratedTimestampsSupported = false;
    /// True when the caller requested a calibrated-timestamps extension, its entry points resolved and both
    /// the device and a host time domain are calibrateable.
    bool bCalibratedTimestampsEnabled = false;
    /// True when the graphics, compute and transfer queues share one clock domain: they all run on the
    /// graphics family (the single-family / fallback topology), or calibrated timestamps is enabled (an
    /// implementation that supports it uses one time domain for all of its queues). The graph still
    /// requires a successful calibration sample for a distinct compute or transfer family before it marks
    /// a trace's intervals cross-queue comparable.
    bool bSharedClockDomain = false;
};

/// One calibrated timestamp sample: the GPU and host clocks read at the same moment.
///
/// `deviceTicks` is in the same time domain, units and `timestampPeriod` ticks as a timestamp written by
/// `vkCmdWriteTimestamp2`, so it can align a trace's intervals with the host clock. The sample is a single
/// observation; re-sample per execution when the intervals need host alignment.
struct TimestampCalibration
{
    uint64_t deviceTicks = 0;     ///< Device timestamp for `VK_TIME_DOMAIN_DEVICE_KHR`, in `timestampPeriod` ticks.
    uint64_t hostNs = 0;          ///< Host clock value in `hostDomain`, in nanoseconds.
    uint64_t maxDeviationNs = 0;  ///< Strictly positive maximum deviation the driver reports, in nanoseconds.
    VkTimeDomainKHR hostDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;  ///< Host time domain that was sampled.
};

/// One timestamp query as read from a pool.
struct TimestampQueryResult
{
    uint64_t ticks = 0;       ///< Timestamp value in `timestampPeriod` ticks. Meaningful only when `bAvailable`.
    bool bAvailable = false;  ///< True when the query had completed and its value was written.
};

/// Owns a `VkQueryPool` of `VK_QUERY_TYPE_TIMESTAMP` queries.
///
/// Create one per in-flight execution slot, reset a range before recording timestamps into it, write
/// timestamps with `WriteTimestamp`, and read results with `Read` once the submission that wrote them has
/// completed. `Read` never passes `VK_QUERY_RESULT_WAIT_BIT`: it reports per-query availability instead, so
/// the graph's steady-state loop reads only after an execution's timeline completed and never asks the
/// driver to wait for a query.
///
/// **Synchronization.** `WriteTimestamp` writes a query that must currently be unavailable, so the range
/// must have been reset by `Reset` (recorded in the same command buffer before the write, or on the host)
/// since the previous execution. A range may be written at most once between resets. `Read` requires the
/// range to have been reset at least once (a newly created pool's queries are uninitialized) and the
/// submission that wrote it to have completed. A query that has not completed is reported with
/// `bAvailable == false`; `Read` passes no wait flag, though a driver may still return `VK_NOT_READY` (or
/// serialise a read against an in-flight write to the same pool), which is why the graph reads a pool only
/// after its execution has completed.
///
/// **Lifetime.** The device must outlive the pool, and the pool must outlive every command buffer that
/// names it. The `VkQueryPool` is destroyed in the destructor.
class TimestampQueryPool
{
public:
    /// Creates a timestamp query pool.
    /// @param device Device to create the pool on. Its logical device must exist and must outlive this
    ///        object.
    /// @param queryCount Number of timestamp queries the pool holds; at least 1.
    /// @throws std::runtime_error when `device` has no logical device.
    /// @throws std::invalid_argument when `queryCount` is 0.
    /// @note Aborts via `VK_ASSERT` if `vkCreateQueryPool` fails.
    TimestampQueryPool(VkRenderDevice& device, uint32_t queryCount);
    /// Destroys the `VkQueryPool`. The device must be idle and no submission may still name the pool.
    ~TimestampQueryPool();

    /// Owns a `VkQueryPool`, so copying would double-destroy it.
    TimestampQueryPool(const TimestampQueryPool&) = delete;
    /// Deleted for the same reason as the copy constructor.
    TimestampQueryPool& operator=(const TimestampQueryPool&) = delete;
    /// Owns a `VkQueryPool`, so moving would leave the source holding a dangling handle.
    TimestampQueryPool(TimestampQueryPool&&) = delete;
    /// Deleted for the same reason as the move constructor.
    TimestampQueryPool& operator=(TimestampQueryPool&&) = delete;

    /// Records a reset of every query in the pool.
    ///
    /// Must be called while `commandBuffer` is recording and outside a render pass instance
    /// (`VUID-vkCmdResetQueryPool-renderpass`). The queries must not be active and any earlier submission
    /// that wrote them must have completed.
    /// @param commandBuffer Command buffer to record the reset into.
    void Reset(VkCommandBuffer commandBuffer) const;

    /// Records a reset of one query range.
    ///
    /// Same recording and synchronization requirements as the whole-pool overload.
    /// @param commandBuffer Command buffer to record the reset into.
    /// @param firstQuery First query to reset.
    /// @param queryCount Number of consecutive queries to reset; at least 1.
    /// @throws std::invalid_argument when the range is empty or extends past the pool.
    void Reset(VkCommandBuffer commandBuffer, uint32_t firstQuery, uint32_t queryCount) const;

    /// Records a timestamp write into one query.
    ///
    /// The command pool the buffer came from must belong to a queue family with non-zero
    /// `timestampValidBits`, and the query must be unavailable (reset since its previous write).
    /// @param commandBuffer Command buffer to record the write into; may be inside or outside a render pass.
    /// @param query Query index to write.
    /// @param stage Pipeline stage to timestamp at; exactly one stage bit, valid for the queue family.
    /// @throws std::invalid_argument when `query` is outside the pool or `stage` is not a single stage bit.
    void WriteTimestamp(VkCommandBuffer commandBuffer, uint32_t query, VkPipelineStageFlags2 stage) const;

    /// Reads query results without waiting for the GPU.
    ///
    /// Passes `VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT` and no
    /// `VK_QUERY_RESULT_WAIT_BIT`. Each result carries its own availability; a query whose write has not
    /// completed reports `bAvailable == false`, and its `ticks` are zero unless the driver wrote a value.
    /// The queries must have been reset at least once.
    /// @param results Destination, one entry per query starting at `firstQuery`.
    /// @param firstQuery First query to read.
    /// @return True when every requested query was available and its value was written.
    /// @throws std::invalid_argument when `results` is empty or the range extends past the pool.
    /// @note Aborts via `VK_ASSERT` if `vkGetQueryPoolResults` returns an error other than
    ///       `VK_NOT_READY`.
    bool Read(std::span<TimestampQueryResult> results, uint32_t firstQuery = 0) const;

    /// The number of queries the pool holds.
    /// @return The query count this pool was created with.
    uint32_t GetQueryCount() const { return m_queryCount; }

private:
    VkDevice m_device = VK_NULL_HANDLE;        ///< Device that owns the pool.
    VkQueryPool m_queryPool = VK_NULL_HANDLE;  ///< The pool, or `VK_NULL_HANDLE` when uninitialized.
    uint32_t m_queryCount = 0;                 ///< Queries in `m_queryPool`.
};
}  // namespace Muyo
