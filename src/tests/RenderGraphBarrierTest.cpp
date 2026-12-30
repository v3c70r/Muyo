/// @file
/// @brief Device-free barrier derivation tests (RenderGraph).
///
/// The barrier-derivation cases moved to `muyo-renderer` with the renderer split (#318); this file
/// restores the library-subject coverage and adds the multi-reader cases for #344 and #359.
///
/// Every case calls the free functions in `RenderGraphBarrier.h` directly: the masks are the
/// dependency scopes the graph will emit, and asserting them needs no device. That matters because a
/// wrong mask still validates on most devices - a driver may happen to order work the barrier did not -
/// so a run is not evidence about this part of the graph. Handles are sentinels and never dereferenced.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "RenderGraph/RenderGraphBarrier.h"
#include "RenderGraph/ResourceUseResolver.h"

using namespace Muyo::RenderGraph;

namespace
{
constexpr VkPipelineStageFlags2 kAllStages = ~static_cast<VkPipelineStageFlags2>(0);

constexpr VkPipelineStageFlags2 kComputeStage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr VkPipelineStageFlags2 kFragmentStage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
constexpr VkPipelineStageFlags2 kTransferStage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
constexpr VkPipelineStageFlags2 kColorOutputStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

constexpr VkAccessFlags2 kShaderRead = VK_ACCESS_2_SHADER_READ_BIT;
constexpr VkAccessFlags2 kShaderWrite = VK_ACCESS_2_SHADER_WRITE_BIT;
constexpr VkAccessFlags2 kTransferRead = VK_ACCESS_2_TRANSFER_READ_BIT;
constexpr VkAccessFlags2 kColorWrite = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;

VkImage FakeImage() { return reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x11)); }
VkBuffer FakeBuffer() { return reinterpret_cast<VkBuffer>(static_cast<uintptr_t>(0x22)); }

/// A resolver returning sentinel handles: the derivation copies handles into barriers and never
/// dereferences them.
BarrierTarget ResolveAnyTarget(const ResourceHandle&)
{
    return BarrierTarget{.image = FakeImage(), .buffer = FakeBuffer(), .aspect = VK_IMAGE_ASPECT_COLOR_BIT};
}

/// A resolved use with explicit stages and access.
///
/// Needed for the multi-reader cases because one resource kind's policy table cannot express two
/// readers at different stages with the same access - which is exactly the shape #359 is about.
ResolvedResourceUse MakeUse(const char* handle, ResourceKind kind, ResourceIOType io, ResourceUsage usage,
                            VkPipelineStageFlags2 stages, VkAccessFlags2 access,
                            VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED)
{
    return ResolvedResourceUse{.handle = ResourceHandle(handle),
                               .kind = kind,
                               .io = io,
                               .usage = usage,
                               .stages = stages,
                               .access = access,
                               .imageLayout = layout};
}

ResolvedResourceUse MakeBufferUse(const char* handle, ResourceIOType io, VkPipelineStageFlags2 stages,
                                  VkAccessFlags2 access)
{
    return MakeUse(handle, ResourceKind::BUFFER, io, ResourceUsage::STORAGE_BUFFER, stages, access);
}

/// Derive one node's barriers and advance the recorded state, as `RecordBarriers` does during Execute.
BarrierBatch RecordNode(std::unordered_map<ResourceHandle, BarrierPriorState>& states,
                        const std::vector<ResolvedResourceUse>& uses, BarrierObserver* pObserver = nullptr)
{
    return DeriveBarrierBatch(uses, states, 0, kAllStages, ResolveAnyTarget, pObserver);
}

/// Assert the complete subresource range an image barrier covers.
void CheckImageRange(const VkImageSubresourceRange& range, VkImageAspectFlags aspect, uint32_t mipLevels,
                     uint32_t arrayLayers)
{
    CHECK(range.aspectMask == aspect);
    CHECK(range.baseMipLevel == 0);
    CHECK(range.levelCount == mipLevels);
    CHECK(range.baseArrayLayer == 0);
    CHECK(range.layerCount == arrayLayers);
}

/// Assert one subresource rectangle of an image barrier.
void CheckSubresourceRange(const VkImageSubresourceRange& range, uint32_t baseMip, uint32_t mipCount,
                           uint32_t baseLayer, uint32_t layerCount,
                           VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
{
    CHECK(range.aspectMask == aspect);
    CHECK(range.baseMipLevel == baseMip);
    CHECK(range.levelCount == mipCount);
    CHECK(range.baseArrayLayer == baseLayer);
    CHECK(range.layerCount == layerCount);
}

/// A resolved image use, optionally declaring a subresource range.
ResolvedResourceUse MakeImageUse(const char* handle, ResourceIOType io, ResourceUsage usage,
                                 std::optional<ImageSubresourceRange> imageRange = std::nullopt)
{
    return ResolveResourceUse(ResourceUse{.handle = ResourceHandle(handle),
                                          .io = io,
                                          .usage = usage,
                                          .kind = ResourceKind::IMAGE,
                                          .imageRange = imageRange});
}

/// A resolver for one image target with the given counts and optional whole-image fallback.
auto ImageTargetResolver(VkImage image, uint32_t mipLevels, uint32_t arrayLayers, bool bWholeImageOnly = false)
{
    return [image, mipLevels, arrayLayers, bWholeImageOnly](const ResourceHandle&)
    {
        return BarrierTarget{.image = image,
                             .buffer = VK_NULL_HANDLE,
                             .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                             .mipLevels = mipLevels,
                             .arrayLayers = arrayLayers,
                             .bWholeImageOnly = bWholeImageOnly};
    };
}

/// Collects what a use reported to the trace observer, keyed by resource.
class RecordingObserver final : public BarrierObserver
{
public:
    struct Report
    {
        ResourceHandle handle;
        std::vector<VkBufferMemoryBarrier2> buffers;
        std::vector<VkImageMemoryBarrier2> images;
        bool bMemory = false;
    };

    void OnUseBarriers(const ResourceHandle& handle, const UseBarriers& barriers) override
    {
        Report report{.handle = handle,
                      .buffers = barriers.barriers.buffers,
                      .images = barriers.barriers.images,
                      .bMemory = barriers.memory.has_value()};
        m_reports.push_back(std::move(report));
    }

    std::vector<Report> m_reports;
};
}  // namespace

// ── Ported from muyo-renderer/src/tests/RenderGraphBuilderTest.cpp (the lost #318 coverage) ─────────────

TEST_CASE("RenderGraphBarrier: barrier masks come from the uses, not ALL_COMMANDS", "[RenderGraphBarrier]")
{
    // #12. The masks are the product of the two uses: a colour-attachment write becomes visible at
    // COLOR_ATTACHMENT_OUTPUT, and the sampled read that follows it waits at the stages that can sample.
    // A run cannot tell the difference - `ALL_COMMANDS` on both sides validates too, and did for a year -
    // so the derivation is checked directly, without a device.
    const ResourceUse write{.handle = ResourceHandle("Target"),
                            .io = ResourceIOType::WRITE,
                            .usage = ResourceUsage::COLOR_ATTACHMENT,
                            .kind = ResourceKind::IMAGE};
    const ResourceUse read{.handle = ResourceHandle("Target"),
                           .io = ResourceIOType::READ,
                           .usage = ResourceUsage::SAMPLED,
                           .kind = ResourceKind::IMAGE};
    // Every stage that can sample. A vertex-stage sample is legal Vulkan, so the read scope names it, and
    // the device's filter is what removes the stages it does not enable (review C1).
    const auto sampledStages = static_cast<VkPipelineStageFlags2>(
        VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT |
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
        VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT |
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
        VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);

    const ResolvedResourceUse writeUse = ResolveResourceUse(write);
    BarrierPriorState state;
    const BarrierMasks first = DeriveBarrierMasks(state, writeUse, 0);
    CHECK(first.bNeeded);                                          // the layout transition alone requires a barrier
    CHECK(first.srcStage == VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);  // nothing to wait for yet
    CHECK(first.srcAccess == 0);
    CHECK(first.dstStage == VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
    CHECK(first.dstAccess == VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    CHECK(first.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    CHECK(first.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

    state = RecordAccess(state, writeUse);
    const BarrierMasks second = DeriveBarrierMasks(state, ResolveResourceUse(read), 0);
    CHECK(second.bNeeded);
    CHECK(second.srcStage == VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
    CHECK(second.srcAccess == VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    CHECK(second.dstStage == sampledStages);
    CHECK(second.dstAccess == VK_ACCESS_2_SHADER_READ_BIT);
    CHECK(second.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    CHECK(second.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    // The same derivation, on a device that does not enable ray tracing: the stage bit must be gone,
    // because a mask naming it is rejected even when nothing would ever reach it.
    const auto noRayTracing = ~static_cast<VkPipelineStageFlags2>(VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);
    const BarrierMasks filtered = DeriveBarrierMasks(state, ResolveResourceUse(read), 0, noRayTracing);
    CHECK(filtered.dstStage ==
          (sampledStages & ~static_cast<VkPipelineStageFlags2>(VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR)));

    // Review N3. The *stored* stages are filtered too: `RecordQueueTransferBarriers` emits them as a release
    // barrier's source scope, so storing the raw table stages would leak a disabled bit into that mask - the
    // VUID class the filter exists to prevent, one call site away from where it is applied.
    const BarrierPriorState stored = RecordAccess(BarrierPriorState{}, ResolveResourceUse(read), noRayTracing);
    CHECK((stored.lastStages & VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR) == 0);
    CHECK((stored.lastStages & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0);
    // A second identical read on that device must not see the disabled bit as a stage change: both the
    // stored and the incoming stages are filtered before they are compared.
    CHECK_FALSE(DeriveBarrierMasks(stored, ResolveResourceUse(read), 0, noRayTracing).bNeeded);
}

TEST_CASE("RenderGraphBarrier: hazards and the host-write source", "[RenderGraphBarrier]")
{
    // #12. What is left once the masks come from the uses: whether a barrier is needed at all, and the
    // two cases where the previous stages are not the source scope.
    const ResourceUse read{.handle = ResourceHandle("Texture"),
                           .io = ResourceIOType::READ,
                           .usage = ResourceUsage::SAMPLED,
                           .kind = ResourceKind::IMAGE};
    const ResourceUse write{.handle = ResourceHandle("Target"),
                            .io = ResourceIOType::WRITE,
                            .usage = ResourceUsage::COLOR_ATTACHMENT,
                            .kind = ResourceKind::IMAGE};
    const ResourceUse vertex{.handle = ResourceHandle("Vertices"),
                             .io = ResourceIOType::READ,
                             .usage = ResourceUsage::VERTEX_BUFFER,
                             .kind = ResourceKind::BUFFER};

    // Read after read, same masks: nothing to order.
    const ResolvedResourceUse readUse = ResolveResourceUse(read);
    CHECK_FALSE(DeriveBarrierMasks(RecordAccess(BarrierPriorState{}, readUse), readUse, 0).bNeeded);

    // Write after write, *identical* masks: a WAW hazard remains, so the barrier is still required.
    const ResolvedResourceUse writeUse = ResolveResourceUse(write);
    CHECK(DeriveBarrierMasks(RecordAccess(BarrierPriorState{}, writeUse), writeUse, 0).bNeeded);

    // A CPU node wrote it: the source is the host, and the consumer waits at its own stage.
    BarrierPriorState hostWritten;
    hostWritten.bWrittenByHost = true;
    const BarrierMasks afterHost = DeriveBarrierMasks(hostWritten, ResolveResourceUse(vertex), 0);
    CHECK(afterHost.bNeeded);
    CHECK(afterHost.srcStage == VK_PIPELINE_STAGE_2_HOST_BIT);
    CHECK(afterHost.srcAccess == VK_ACCESS_2_HOST_WRITE_BIT);
    CHECK(afterHost.dstStage == VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT);
    CHECK(afterHost.dstAccess == VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);

    // A pending handover: the window is a queue-family acquire, not a normal barrier.
    BarrierPriorState pending;
    pending.pendingAcquireFamily = 1;
    const BarrierMasks acquired = DeriveBarrierMasks(pending, readUse, 0);
    CHECK(acquired.bNeeded);
    CHECK(acquired.srcQueueFamily == 1);
    CHECK(acquired.dstQueueFamily == 0);
    CHECK(acquired.srcStage == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);  // the producer's stages are unknown
    CHECK((acquired.dstStage & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0);
    CHECK((acquired.dstStage & VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT) != 0);
}

TEST_CASE("RenderGraphBarrier: an imported image's stated layout is the first barrier's source", "[RenderGraphBarrier]")
{
    // #20 increment 1. A caller importing content the graph did not produce (the legacy scene's composite)
    // states the layout it is in. Without the seed the first use derives `UNDEFINED` and the transition
    // discards that content - legal Vulkan, silently wrong pixels. The seed is checked directly, device-free,
    // so deleting it fails here rather than on a driver whose UNDEFINED transition happens to be a no-op.
    const ResourceUse read{.handle = ResourceHandle("Composite"),
                           .io = ResourceIOType::READ,
                           .usage = ResourceUsage::SAMPLED,
                           .kind = ResourceKind::IMAGE};

    // The default is unchanged: nothing is promised about an import with no stated layout.
    const BarrierMasks undefined = DeriveBarrierMasks(BarrierPriorState{}, ResolveResourceUse(read), 0);
    CHECK(undefined.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);

    BarrierPriorState seeded;
    SeedImportedImageLayout(seeded, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const BarrierMasks preserved = DeriveBarrierMasks(seeded, ResolveResourceUse(read), 0);
    CHECK(preserved.bNeeded);
    CHECK(preserved.oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(preserved.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(preserved.srcStage == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    CHECK(preserved.srcAccess == 0);
    CHECK(preserved.dstAccess == VK_ACCESS_2_SHADER_READ_BIT);

    // A use that asks for a different layout transitions from the stated one, not from UNDEFINED.
    const ResourceUse write{.handle = ResourceHandle("Composite"),
                            .io = ResourceIOType::WRITE,
                            .usage = ResourceUsage::COLOR_ATTACHMENT,
                            .kind = ResourceKind::IMAGE};
    const BarrierMasks retarget = DeriveBarrierMasks(seeded, ResolveResourceUse(write), 0);
    CHECK(retarget.oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(retarget.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

TEST_CASE("RenderGraphBarrier: WRITE is a shader store and HOST_WRITE is a host write", "[RenderGraphBarrier]")
{
    // #152. The declaration says which write it means, not the node's queue type: a GPU node that maps a buffer
    // writes through the host just as a CPU node does, and the two need different barrier scopes.
    const ResourceUse shaderWrite{.handle = ResourceHandle("Out"),
                                  .io = ResourceIOType::WRITE,
                                  .usage = ResourceUsage::STORAGE_BUFFER,
                                  .kind = ResourceKind::BUFFER};
    const ResolvedResourceUse gpu = ResolveResourceUse(shaderWrite);
    CHECK(gpu.stages == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    CHECK(gpu.access == VK_ACCESS_2_SHADER_WRITE_BIT);

    const ResourceUse hostWrite{.handle = ResourceHandle("Out"),
                                .io = ResourceIOType::HOST_WRITE,
                                .usage = ResourceUsage::STORAGE_BUFFER,
                                .kind = ResourceKind::BUFFER};
    const ResolvedResourceUse host = ResolveResourceUse(hostWrite);
    CHECK(host.stages == VK_PIPELINE_STAGE_2_HOST_BIT);
    CHECK(host.access == VK_ACCESS_2_HOST_WRITE_BIT);

    // And a host write orders the next writer at the host stage, which is the property that was missing when a
    // GPU node's mapped write resolved to a shader store.
    BarrierPriorState state = RecordAccess(BarrierPriorState{}, host);
    const BarrierMasks masks = DeriveBarrierMasks(state, ResolveResourceUse(shaderWrite), 0);
    CHECK(masks.bNeeded);
    CHECK(masks.srcStage == VK_PIPELINE_STAGE_2_HOST_BIT);
    CHECK(masks.srcAccess == VK_ACCESS_2_HOST_WRITE_BIT);
}

TEST_CASE("RenderGraphBarrier: an acceleration-structure build is ordered against the trace", "[RenderGraphBarrier]")
{
    // #14. A build writes the structure at the acceleration-structure-build stage; a trace reads it at the
    // ray tracing stage. An acceleration structure has no barrier type of its own - the pair is ordered by a
    // memory barrier naming the AS access bits - so the masks are the whole of the dependency. This runs in
    // the non-ray-tracing build too, because the derivation needs no device.
    const ResourceUse build{.handle = ResourceHandle("TLAS"),
                            .io = ResourceIOType::WRITE,
                            .usage = ResourceUsage::ACCEL_STRUCTURE,
                            .kind = ResourceKind::ACCELERATION_STRUCTURE};
    const ResourceUse trace{.handle = ResourceHandle("TLAS"),
                            .io = ResourceIOType::READ,
                            .usage = ResourceUsage::ACCEL_STRUCTURE,
                            .kind = ResourceKind::ACCELERATION_STRUCTURE};

    const ResolvedResourceUse buildUse = ResolveResourceUse(build);
    const ResolvedResourceUse traceUse = ResolveResourceUse(trace, QueueType::RAY_TRACING);
    CHECK(buildUse.stages == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(buildUse.access == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    CHECK(traceUse.access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    BarrierPriorState state;
    const BarrierMasks first = DeriveBarrierMasks(state, buildUse, 0);
    CHECK(first.bNeeded);
    CHECK(first.dstStage == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(first.dstAccess == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);

    state = RecordAccess(state, buildUse);
    const BarrierMasks afterBuild = DeriveBarrierMasks(state, traceUse, 0);
    CHECK(afterBuild.bNeeded);
    CHECK(afterBuild.srcStage == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(afterBuild.srcAccess == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    CHECK(afterBuild.dstStage == VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);
    CHECK(afterBuild.dstAccess == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
}

TEST_CASE("RenderGraphBarrier: a refit is ordered against an earlier read and a ray query reads the build",
          "[RenderGraphBarrier]")
{
    // M6 (#400): the host-owned contract puts build and refit in a node's callback, so the graph must still order
    // them as AS writes. A build before a compute ray query is a device-wide memory barrier at the AS build ->
    // compute shader pair (there is no AS barrier handle); a refit (another WRITE) after a read waits for the
    // reader at the compute stage. A cross-queue refit handover is a buffer barrier on the backing buffer.
    const auto kFakeBuffer = FakeBuffer();
    const ResourceUse build{.handle = ResourceHandle("TLAS"),
                            .io = ResourceIOType::WRITE,
                            .usage = ResourceUsage::ACCEL_STRUCTURE,
                            .kind = ResourceKind::ACCELERATION_STRUCTURE};
    const ResourceUse queryRead{.handle = ResourceHandle("TLAS"),
                                .io = ResourceIOType::READ,
                                .usage = ResourceUsage::ACCEL_STRUCTURE,
                                .kind = ResourceKind::ACCELERATION_STRUCTURE};
    const ResolvedResourceUse buildUse = ResolveResourceUse(build, QueueType::COMPUTE);
    const ResolvedResourceUse queryUse = ResolveResourceUse(queryRead, QueueType::COMPUTE);

    // Build -> compute ray-query read: the in-family barrier is a memory barrier with the AS bits.
    const BarrierPriorState afterBuild = RecordAccess(BarrierPriorState{}, buildUse);
    const BarrierMasks queryMasks = DeriveBarrierMasks(afterBuild, queryUse, 0);
    CHECK(queryMasks.bNeeded);
    CHECK(queryMasks.srcStage == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(queryMasks.srcAccess == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    CHECK(queryMasks.dstStage == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    CHECK(queryMasks.dstAccess == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    const UseBarriers queryBarriers =
        DeriveUseBarriers(queryUse, queryMasks, VK_NULL_HANDLE, kFakeBuffer, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
    CHECK(queryBarriers.barriers.buffers.empty());
    CHECK(queryBarriers.barriers.images.empty());
    REQUIRE(queryBarriers.memory.has_value());
    CHECK(queryBarriers.memory->srcStageMask == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(queryBarriers.memory->srcAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    CHECK(queryBarriers.memory->dstStageMask == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    CHECK(queryBarriers.memory->dstAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    // Refit (WRITE) after that read: the write waits for the compute read, so the in-place UPDATE build cannot
    // overwrite the structure while the ray query is still reading it. The source scope also covers the earlier
    // build the refit overwrites (a WAW), which is the writer history the barrier keeps since that build.
    const BarrierPriorState afterQuery = RecordAccess(afterBuild, queryUse);
    const BarrierMasks refitMasks = DeriveBarrierMasks(afterQuery, buildUse, 0);
    CHECK(refitMasks.bNeeded);
    CHECK(refitMasks.srcStage ==
          (VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT));
    CHECK(refitMasks.srcAccess ==
          (VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR));
    CHECK(refitMasks.dstStage == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(refitMasks.dstAccess == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    const UseBarriers refitBarriers =
        DeriveUseBarriers(buildUse, refitMasks, VK_NULL_HANDLE, kFakeBuffer, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
    REQUIRE(refitBarriers.memory.has_value());
    CHECK(refitBarriers.memory->srcStageMask ==
          (VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT));
    CHECK(refitBarriers.memory->srcAccessMask ==
          (VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR));
    CHECK(refitBarriers.memory->dstStageMask == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(refitBarriers.memory->dstAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);

    // The trace stage still reads the build (M4's queue-aware stage), and its barrier shape is unchanged.
    const ResolvedResourceUse traceUse = ResolveResourceUse(queryRead, QueueType::RAY_TRACING);
    const BarrierMasks traceMasks = DeriveBarrierMasks(afterBuild, traceUse, 0);
    CHECK(traceMasks.srcStage == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(traceMasks.dstStage == VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);
    const UseBarriers traceBarriers =
        DeriveUseBarriers(traceUse, traceMasks, VK_NULL_HANDLE, kFakeBuffer, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
    REQUIRE(traceBarriers.memory.has_value());
    CHECK(traceBarriers.memory->srcStageMask == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(traceBarriers.memory->dstStageMask == VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);

    // A refit on another queue hands the backing buffer over: the release scope covers the earlier read as well
    // as the build, and the acquire is a buffer barrier on the backing buffer with the consumer's compute read.
    QueueTransferBarriers release;
    AppendReleaseTransfer(release, "TLAS", ResourceKind::ACCELERATION_STRUCTURE, VK_NULL_HANDLE, kFakeBuffer,
                          VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, afterQuery, 1, 0);
    REQUIRE(release.buffers.size() == 1);
    CHECK((release.buffers[0].srcStageMask & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) != 0);
    CHECK((release.buffers[0].srcAccessMask & VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR) != 0);
    CHECK(release.buffers[0].srcQueueFamilyIndex == 1);
    CHECK(release.buffers[0].dstQueueFamilyIndex == 0);

    BarrierPriorState pending = afterQuery;
    pending.pendingAcquireFamily = 1;
    const BarrierMasks acquireMasks = DeriveBarrierMasks(pending, buildUse, 0);
    QueueTransferBarriers acquire;
    AppendAcquireTransfer(acquire, "TLAS", ResourceKind::ACCELERATION_STRUCTURE, VK_NULL_HANDLE, kFakeBuffer,
                          VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, acquireMasks);
    REQUIRE(acquire.buffers.size() == 1);
    CHECK(acquire.buffers[0].buffer == kFakeBuffer);
    CHECK(acquire.buffers[0].srcQueueFamilyIndex == 1);
    CHECK(acquire.buffers[0].dstQueueFamilyIndex == 0);
    CHECK(acquire.buffers[0].dstStageMask == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(acquire.buffers[0].dstAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
}

TEST_CASE("RenderGraphBarrier: a use the device cannot enable is reported, not silently emptied",
          "[RenderGraphBarrier]")
{
    // #12. An acceleration-structure read has exactly one stage, so filtering it out of a build without
    // ray tracing leaves an empty stage mask with a non-empty access mask - which is not a valid barrier
    // and not a silent no-op either. The error names the resource.
    const ResourceUse use{.handle = ResourceHandle("TLAS"),
                          .io = ResourceIOType::READ,
                          .usage = ResourceUsage::ACCEL_STRUCTURE,
                          .kind = ResourceKind::ACCELERATION_STRUCTURE};
    const ResolvedResourceUse resolved = ResolveResourceUse(use, QueueType::RAY_TRACING);
    const auto noRayTracing = ~static_cast<VkPipelineStageFlags2>(VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);
    CHECK_THROWS_WITH(
        DeriveBarrierMasks(BarrierPriorState{}, resolved, 0, noRayTracing),
        Catch::Matchers::ContainsSubstring("'TLAS'") && Catch::Matchers::ContainsSubstring("does not enable"));

    // The build side of the same rule (review A1): the filter has to drop the acceleration-structure build
    // stage too, or a non-ray-tracing build emits a mask naming a stage it does not enable - which is
    // exactly what the throw above exists to prevent, one row over.
    // Built by hand rather than through the table: the `{ACCEL_STRUCTURE, WRITE}` row arrives with the AS
    // barrier work, and what this case pins is the *filter*, not the row.
    ResolvedResourceUse built{};
    built.handle = ResourceHandle("TLASBuild");
    built.kind = ResourceKind::ACCELERATION_STRUCTURE;
    built.io = ResourceIOType::WRITE;
    built.usage = ResourceUsage::ACCEL_STRUCTURE;
    built.stages = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    built.access = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    const auto noBuildStage =
        ~static_cast<VkPipelineStageFlags2>(VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK_THROWS_WITH(
        DeriveBarrierMasks(BarrierPriorState{}, built, 0, noBuildStage),
        Catch::Matchers::ContainsSubstring("'TLASBuild'") && Catch::Matchers::ContainsSubstring("does not enable"));
}

TEST_CASE("RenderGraphBarrier: a CPU node's write makes the next GPU use wait on the host", "[RenderGraphBarrier]")
{
    // #155. The CPU-node loop in `Execute` marked the resource host-written and unseen; deleting that line left the
    // whole suite green, because nothing observed the transition - the device-free cases built the flag by hand
    // instead. `ApplyHostWrites` owns it now, and this asserts the property it exists for: the next GPU use waits on
    // HOST rather than on whatever the previous GPU use left behind.
    const auto kBuffer = FakeBuffer();
    const auto resolve = [kBuffer](const ResourceHandle&) { return BarrierTarget{.buffer = kBuffer}; };
    constexpr VkPipelineStageFlags2 kAll = ~static_cast<VkPipelineStageFlags2>(0);

    const ResourceUse vertexRead{.handle = ResourceHandle("Vertices"),
                                 .io = ResourceIOType::READ,
                                 .usage = ResourceUsage::VERTEX_BUFFER,
                                 .kind = ResourceKind::BUFFER};
    const ResourceUse hostWrite{.handle = ResourceHandle("Vertices"),
                                .io = ResourceIOType::HOST_WRITE,
                                .usage = ResourceUsage::VERTEX_BUFFER,
                                .kind = ResourceKind::BUFFER};

    std::unordered_map<ResourceHandle, BarrierPriorState> states;

    // A GPU node read it, so the recorded state is a shader read at VERTEX_INPUT.
    DeriveBarrierBatch({ResolveResourceUse(vertexRead)}, states, 0, kAll, resolve);
    REQUIRE(states[vertexRead.handle].bSeen);
    CHECK(states[vertexRead.handle].lastStages == VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT);

    // Then a CPU node wrote it.
    ApplyHostWrites({ResolveResourceUse(hostWrite)}, states);
    CHECK(states[vertexRead.handle].bWrittenByHost);
    CHECK_FALSE(states[vertexRead.handle].bSeen);

    // The next GPU read therefore waits on the host, which is the whole point of the transition.
    const BarrierBatch afterHost = DeriveBarrierBatch({ResolveResourceUse(vertexRead)}, states, 0, kAll, resolve);
    REQUIRE(afterHost.buffers.size() == 1);
    CHECK(afterHost.buffers[0].srcStageMask == VK_PIPELINE_STAGE_2_HOST_BIT);
    CHECK(afterHost.buffers[0].srcAccessMask == VK_ACCESS_2_HOST_WRITE_BIT);
    CHECK(afterHost.buffers[0].dstStageMask == VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT);

    // Only writes are recorded: a CPU node that merely reads does not disturb what the state says.
    std::unordered_map<ResourceHandle, BarrierPriorState> readOnly;
    DeriveBarrierBatch({ResolveResourceUse(vertexRead)}, readOnly, 0, kAll, resolve);
    ApplyHostWrites({ResolveResourceUse(vertexRead)}, readOnly);
    CHECK_FALSE(readOnly[vertexRead.handle].bWrittenByHost);
    CHECK(readOnly[vertexRead.handle].bSeen);
}

TEST_CASE("RenderGraphBarrier: the barrier batch is assembled from the node's uses", "[RenderGraphBarrier]")
{
    // #160. Dropping an append from the batch used to leave the whole suite green, because nothing looked at the
    // barriers that were about to be recorded. `DeriveBarrierBatch` owns the assembly now, so this asserts it
    // device-free: which list each use lands in, what the masks are, and that the recorded state advanced.
    const auto kImage = FakeImage();
    const auto kBuffer = FakeBuffer();
    const auto resolve = [kImage, kBuffer](const ResourceHandle&)
    { return BarrierTarget{.image = kImage, .buffer = kBuffer, .aspect = VK_IMAGE_ASPECT_COLOR_BIT}; };
    constexpr VkPipelineStageFlags2 kAll = ~static_cast<VkPipelineStageFlags2>(0);

    const ResourceUse attachmentWrite{.handle = ResourceHandle("Target"),
                                      .io = ResourceIOType::WRITE,
                                      .usage = ResourceUsage::COLOR_ATTACHMENT,
                                      .kind = ResourceKind::IMAGE};
    const ResourceUse sampledRead{.handle = ResourceHandle("Target"),
                                  .io = ResourceIOType::READ,
                                  .usage = ResourceUsage::SAMPLED,
                                  .kind = ResourceKind::IMAGE};

    // A node that writes the attachment and then samples it: two image barriers, the second waiting on the write.
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        const BarrierBatch batch = DeriveBarrierBatch(
            {ResolveResourceUse(attachmentWrite), ResolveResourceUse(sampledRead)}, states, 0, kAll, resolve);
        REQUIRE(batch.images.size() == 2);
        CHECK(batch.buffers.empty());
        CHECK_FALSE(batch.memory.has_value());
        CHECK(batch.images[0].dstStageMask == VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
        CHECK(batch.images[1].srcStageMask == VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
        CHECK(batch.images[1].dstAccessMask == VK_ACCESS_2_SHADER_READ_BIT);
        // The state advanced to the *last* use, which is what the next node's barrier is derived from.
        CHECK(states[attachmentWrite.handle].bSeen);
        CHECK(states[attachmentWrite.handle].lastAccess == VK_ACCESS_2_SHADER_READ_BIT);
        CHECK((states[attachmentWrite.handle].lastStages & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0);

        // And a resource touched once records that use.
        std::unordered_map<ResourceHandle, BarrierPriorState> once;
        DeriveBarrierBatch({ResolveResourceUse(attachmentWrite)}, once, 0, kAll, resolve);
        CHECK(once[attachmentWrite.handle].lastStages == VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
        CHECK(once[attachmentWrite.handle].lastAccess == VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    }

    const ResourceUse tlasRead{.handle = ResourceHandle("TLAS"),
                               .io = ResourceIOType::READ,
                               .usage = ResourceUsage::ACCEL_STRUCTURE,
                               .kind = ResourceKind::ACCELERATION_STRUCTURE};

    // A handover pending: the buffer list, no memory barrier.
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        states[tlasRead.handle].pendingAcquireFamily = 1;
        const BarrierBatch batch =
            DeriveBarrierBatch({ResolveResourceUse(tlasRead, QueueType::RAY_TRACING)}, states, 0, kAll, resolve);
        REQUIRE(batch.buffers.size() == 1);
        CHECK(batch.images.empty());
        CHECK_FALSE(batch.memory.has_value());
        CHECK(batch.buffers[0].srcQueueFamilyIndex == 1);
        CHECK(batch.buffers[0].dstQueueFamilyIndex == 0);
    }

    // In family: the memory barrier, no buffer barrier.
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        const BarrierBatch batch =
            DeriveBarrierBatch({ResolveResourceUse(tlasRead, QueueType::RAY_TRACING)}, states, 0, kAll, resolve);
        REQUIRE(batch.memory.has_value());
        CHECK(batch.buffers.empty());
        CHECK(batch.memory->dstAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    }

    // Two in-family AS uses in one node: the batch carries the **union** of their masks. This pins the *merge*,
    // which is a different statement from pinning the append - before review N1 only the append was pinned, and
    // replacing the ORs with a plain assignment left every suite green.
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        const ResourceUse buildUse{.handle = ResourceHandle("TLASBuild"),
                                   .io = ResourceIOType::WRITE,
                                   .usage = ResourceUsage::ACCEL_STRUCTURE,
                                   .kind = ResourceKind::ACCELERATION_STRUCTURE};
        const ResourceUse traceUse{.handle = ResourceHandle("TLASTrace"),
                                   .io = ResourceIOType::READ,
                                   .usage = ResourceUsage::ACCEL_STRUCTURE,
                                   .kind = ResourceKind::ACCELERATION_STRUCTURE};
        const BarrierBatch batch =
            DeriveBarrierBatch({ResolveResourceUse(buildUse), ResolveResourceUse(traceUse, QueueType::RAY_TRACING)},
                               states, 0, kAll, resolve);
        REQUIRE(batch.memory.has_value());
        CHECK(batch.buffers.empty());
        CHECK(batch.memory->dstStageMask ==
              static_cast<VkPipelineStageFlags2>(VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                                                 VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR));
        CHECK(batch.memory->dstAccessMask ==
              static_cast<VkAccessFlags2>(VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                                          VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR));
    }
}

TEST_CASE("RenderGraphBarrier: a pending handover routes an acceleration structure to the buffer path",
          "[RenderGraphBarrier]")
{
    // #158. After #156 the *emission* was asserted; the decision to reach it was not, and falsifying that
    // decision left the whole suite green. `DeriveUseBarriers` now owns it, so the routing can be asserted here
    // - with a pending handover the use becomes a buffer barrier carrying both indices and no memory barrier,
    // and without one it stays the device-wide memory barrier.
    const auto kFakeBuffer = FakeBuffer();
    const ResourceUse trace{.handle = ResourceHandle("TLAS"),
                            .io = ResourceIOType::READ,
                            .usage = ResourceUsage::ACCEL_STRUCTURE,
                            .kind = ResourceKind::ACCELERATION_STRUCTURE};
    const ResolvedResourceUse use = ResolveResourceUse(trace, QueueType::RAY_TRACING);

    BarrierPriorState pending;
    pending.pendingAcquireFamily = 1;
    const BarrierMasks acquire = DeriveBarrierMasks(pending, use, 0);
    const UseBarriers routed =
        DeriveUseBarriers(use, acquire, VK_NULL_HANDLE, kFakeBuffer, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
    CHECK(routed.barriers.images.empty());
    REQUIRE(routed.barriers.buffers.size() == 1);
    CHECK(routed.barriers.buffers[0].srcQueueFamilyIndex == 1);
    CHECK(routed.barriers.buffers[0].dstQueueFamilyIndex == 0);
    CHECK(routed.barriers.buffers[0].dstStageMask == VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);
    CHECK_FALSE(routed.memory.has_value());  // a memory barrier here would be the family-less acquire #153 was

    BarrierPriorState inFamily;
    inFamily.bSeen = true;
    inFamily.lastStages = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    inFamily.lastAccess = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    const BarrierMasks local = DeriveBarrierMasks(inFamily, use, 0);
    const UseBarriers same =
        DeriveUseBarriers(use, local, VK_NULL_HANDLE, kFakeBuffer, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
    CHECK(same.barriers.buffers.empty());
    REQUIRE(same.memory.has_value());
    CHECK(same.memory->srcStageMask == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(same.memory->dstAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    // The other kinds route to their own lists, so this is a router and not an AS special case.
    const ResourceUse readImage{.handle = ResourceHandle("Texture"),
                                .io = ResourceIOType::READ,
                                .usage = ResourceUsage::SAMPLED,
                                .kind = ResourceKind::IMAGE};
    const ResolvedResourceUse imageUse = ResolveResourceUse(readImage);
    const UseBarriers imageBarriers =
        DeriveUseBarriers(imageUse, DeriveBarrierMasks(BarrierPriorState{}, imageUse, 0), VK_NULL_HANDLE,
                          VK_NULL_HANDLE, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
    CHECK(imageBarriers.barriers.buffers.empty());
    CHECK(imageBarriers.barriers.images.size() == 1);
    CHECK_FALSE(imageBarriers.memory.has_value());
}

TEST_CASE("RenderGraphBarrier: a queue handover is recorded for every kind that can cross a family",
          "[RenderGraphBarrier]")
{
    // Review A2 on #153. What regressed was the *emitted* barrier - an acceleration structure was skipped
    // entirely - and neither the validation layer nor a run can observe that here: deleting both halves leaves
    // the suite green with 0 VUIDs. So the barrier is built by a free function and asserted directly, the same
    // move as `DeriveBarrierMasks`. The handles are null on purpose: the mask, the indices and which list the
    // barrier lands in are the subject, not the handle.
    // A sentinel rather than `VK_NULL_HANDLE`: an acceleration structure's acquire refuses a null backing
    // buffer (that is the guard this case's last assertion covers), and these handles are never dereferenced.
    const auto kFakeBuffer = FakeBuffer();

    BarrierPriorState prior;
    prior.bSeen = true;
    prior.lastStages = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    prior.lastAccess = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;

    QueueTransferBarriers release;
    AppendReleaseTransfer(release, "TLAS", ResourceKind::ACCELERATION_STRUCTURE, VK_NULL_HANDLE, kFakeBuffer,
                          VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, prior, 1, 0);
    REQUIRE(release.buffers.size() == 1);
    CHECK(release.images.empty());
    CHECK(release.buffers[0].srcStageMask == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(release.buffers[0].srcAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    CHECK(release.buffers[0].dstStageMask == VK_PIPELINE_STAGE_2_NONE);
    CHECK(release.buffers[0].dstAccessMask == 0);
    CHECK(release.buffers[0].srcQueueFamilyIndex == 1);
    CHECK(release.buffers[0].dstQueueFamilyIndex == 0);

    // The acquire names the consumer's scope and carries the same pair of indices, which is the half that used
    // to be a family-less memory barrier.
    const ResourceUse trace{.handle = ResourceHandle("TLAS"),
                            .io = ResourceIOType::READ,
                            .usage = ResourceUsage::ACCEL_STRUCTURE,
                            .kind = ResourceKind::ACCELERATION_STRUCTURE};
    BarrierPriorState pending = prior;
    pending.pendingAcquireFamily = 1;
    const BarrierMasks masks = DeriveBarrierMasks(pending, ResolveResourceUse(trace, QueueType::RAY_TRACING), 0);
    QueueTransferBarriers acquire;
    AppendAcquireTransfer(acquire, "TLAS", ResourceKind::ACCELERATION_STRUCTURE, VK_NULL_HANDLE, kFakeBuffer,
                          VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, masks);
    REQUIRE(acquire.buffers.size() == 1);
    CHECK(acquire.buffers[0].dstStageMask == VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);
    CHECK(acquire.buffers[0].dstAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    CHECK(acquire.buffers[0].srcQueueFamilyIndex == 1);
    CHECK(acquire.buffers[0].dstQueueFamilyIndex == 0);

    // An image goes to the other list and keeps its layout, since the acquire performs the transition.
    BarrierPriorState imagePrior;
    imagePrior.bSeen = true;
    imagePrior.lastStages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    imagePrior.lastAccess = VK_ACCESS_2_SHADER_READ_BIT;
    imagePrior.lastLayout = VK_IMAGE_LAYOUT_GENERAL;
    QueueTransferBarriers imageRelease;
    AppendReleaseTransfer(imageRelease, "Target", ResourceKind::IMAGE, VK_NULL_HANDLE, VK_NULL_HANDLE,
                          VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, imagePrior, 1, 0);
    REQUIRE(imageRelease.images.size() == 1);
    CHECK(imageRelease.buffers.empty());
    CHECK(imageRelease.images[0].oldLayout == VK_IMAGE_LAYOUT_GENERAL);
    CHECK(imageRelease.images[0].newLayout == VK_IMAGE_LAYOUT_GENERAL);

    // A kind with no barrier is reported rather than skipped, and so is an acquire with nothing to address.
    CHECK_THROWS_WITH(AppendReleaseTransfer(release, "NotTransferable", ResourceKind::SAMPLER, VK_NULL_HANDLE,
                                            VK_NULL_HANDLE, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, prior, 1, 0),
                      Catch::Matchers::ContainsSubstring("no barrier to express it"));
    QueueTransferBarriers noBuffer;
    CHECK_THROWS_WITH(AppendAcquireTransfer(noBuffer, "TLAS", ResourceKind::ACCELERATION_STRUCTURE, VK_NULL_HANDLE,
                                            VK_NULL_HANDLE, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, masks),
                      Catch::Matchers::ContainsSubstring("backing buffer"));
}

TEST_CASE("RenderGraphBarrier: image barriers cover the image's real mip and layer extent", "[RenderGraphBarrier]")
{
    // #404 (M12a). Every image barrier used to hard-code mip 0/layer 0, so a multi-mip or multi-layer image
    // was transitioned only in its first subresource and every other mip/layer stayed in the previous layout.
    // The range is derived from the counts the graph resolves for the image, not from a default, and this
    // asserts both the use-barrier path and the direct `DeriveUseBarriers` construction.
    const auto kImage = FakeImage();
    const auto resolve = [kImage](const ResourceHandle&)
    {
        return BarrierTarget{.image = kImage,
                             .buffer = FakeBuffer(),
                             .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
                             .mipLevels = 3,
                             .arrayLayers = 2};
    };
    const ResourceUse writeUse{.handle = ResourceHandle("Atlas"),
                               .io = ResourceIOType::TRANSFER_WRITE,
                               .usage = ResourceUsage::TRANSFER_DEST,
                               .kind = ResourceKind::IMAGE};
    const ResourceUse readUse{.handle = ResourceHandle("Atlas"),
                              .io = ResourceIOType::READ,
                              .usage = ResourceUsage::SAMPLED,
                              .kind = ResourceKind::IMAGE};

    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    const BarrierBatch first = DeriveBarrierBatch({ResolveResourceUse(writeUse)}, states, 0, kAllStages, resolve);
    REQUIRE(first.images.size() == 1);
    CheckImageRange(first.images[0].subresourceRange, VK_IMAGE_ASPECT_COLOR_BIT, 3, 2);
    CHECK(first.images[0].newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    const BarrierBatch second = DeriveBarrierBatch({ResolveResourceUse(readUse)}, states, 0, kAllStages, resolve);
    REQUIRE(second.images.size() == 1);
    CheckImageRange(second.images[0].subresourceRange, VK_IMAGE_ASPECT_COLOR_BIT, 3, 2);
    CHECK(second.images[0].oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(second.images[0].newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    // `DeriveUseBarriers` builds the same range directly. A combined depth/stencil aspect survives unchanged
    // alongside the mip and layer counts, so G1's stencil-aspect behaviour is not lost in the change.
    const ResolvedResourceUse sampled = ResolveResourceUse(readUse);
    const UseBarriers direct = DeriveUseBarriers(sampled, DeriveBarrierMasks(BarrierPriorState{}, sampled, 0), kImage,
                                                 VK_NULL_HANDLE, VK_IMAGE_ASPECT_COLOR_BIT, 3, 2);
    REQUIRE(direct.barriers.images.size() == 1);
    CheckImageRange(direct.barriers.images[0].subresourceRange, VK_IMAGE_ASPECT_COLOR_BIT, 3, 2);

    const VkImageAspectFlags depthStencil = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    const UseBarriers combined = DeriveUseBarriers(sampled, DeriveBarrierMasks(BarrierPriorState{}, sampled, 0), kImage,
                                                   VK_NULL_HANDLE, depthStencil, 2, 4);
    REQUIRE(combined.barriers.images.size() == 1);
    CheckImageRange(combined.barriers.images[0].subresourceRange, depthStencil, 2, 4);
}

TEST_CASE("RenderGraphBarrier: a depth/stencil attachment read and written in one node keeps both accesses",
          "[RenderGraphBarrier]")
{
    // #433. The policy table gave `DEPTH_STENCIL_ATTACHMENT` only a `WRITE` row, so a node declaring the
    // attachment `READ_WRITE` - a depth test reading the stored value alongside a stencil write, or a
    // preserve-then-write - was rejected by `ResolveResourceUse` with "no barrier policy". The row added
    // for it mirrors the colour `READ_WRITE` row: both fragment-test stages, both access bits, and the
    // attachment layout the `WRITE` row already targets. Checked device-free, because a run cannot tell
    // the access masks apart.
    constexpr VkPipelineStageFlags2 kDepthTestStages =
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags2 kDepthRead = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    constexpr VkAccessFlags2 kDepthWrite = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    const ResolvedResourceUse writeUse =
        MakeImageUse("Depth", ResourceIOType::WRITE, ResourceUsage::DEPTH_STENCIL_ATTACHMENT);
    CHECK(writeUse.stages == kDepthTestStages);
    CHECK(writeUse.access == kDepthWrite);

    const ResolvedResourceUse readWriteUse =
        MakeImageUse("Depth", ResourceIOType::READ_WRITE, ResourceUsage::DEPTH_STENCIL_ATTACHMENT);
    CHECK(readWriteUse.stages == kDepthTestStages);
    CHECK(readWriteUse.access == (kDepthRead | kDepthWrite));

    // First touch: the layout transition alone needs a barrier, and it lands in the attachment layout.
    const BarrierMasks first = DeriveBarrierMasks(BarrierPriorState{}, readWriteUse, 0);
    CHECK(first.bNeeded);
    CHECK(first.dstStage == kDepthTestStages);
    CHECK(first.dstAccess == (kDepthRead | kDepthWrite));
    CHECK(first.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

    // A write followed by the read/write use: a hazard barrier over both accesses, with no layout change.
    const BarrierPriorState written = RecordAccess(BarrierPriorState{}, writeUse);
    const BarrierMasks second = DeriveBarrierMasks(written, readWriteUse, 0);
    CHECK(second.bNeeded);
    CHECK(second.srcAccess == kDepthWrite);
    CHECK(second.dstAccess == (kDepthRead | kDepthWrite));
    CHECK(second.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    CHECK(second.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
}

TEST_CASE("RenderGraphBarrier: a handover's image barriers cover the image's full subresource extent",
          "[RenderGraphBarrier]")
{
    // #404 (M12a). The release and acquire halves of a queue-family handover are derived outside
    // `DeriveBarrierBatch` too, and they were hard-coded to mip 0/layer 0 as well. A multi-mip image handed
    // between queues must be transitioned and released over its real extent or the consumer sees the other
    // mips in the producer's layout.
    const auto kImage = FakeImage();
    const ResourceUse readUse{.handle = ResourceHandle("Atlas"),
                              .io = ResourceIOType::READ,
                              .usage = ResourceUsage::SAMPLED,
                              .kind = ResourceKind::IMAGE};
    const ResolvedResourceUse use = ResolveResourceUse(readUse);

    BarrierPriorState prior;
    prior.bSeen = true;
    prior.lastStages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    prior.lastAccess = VK_ACCESS_2_SHADER_READ_BIT;
    prior.lastLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    QueueTransferBarriers release;
    AppendReleaseTransfer(release, "Atlas", ResourceKind::IMAGE, kImage, VK_NULL_HANDLE, VK_IMAGE_ASPECT_COLOR_BIT, 3,
                          2, prior, 1, 0);
    REQUIRE(release.images.size() == 1);
    CheckImageRange(release.images[0].subresourceRange, VK_IMAGE_ASPECT_COLOR_BIT, 3, 2);
    CHECK(release.images[0].srcQueueFamilyIndex == 1);
    CHECK(release.images[0].dstQueueFamilyIndex == 0);

    BarrierPriorState pending = prior;
    pending.pendingAcquireFamily = 1;
    const BarrierMasks masks = DeriveBarrierMasks(pending, use, 0);
    QueueTransferBarriers acquire;
    AppendAcquireTransfer(acquire, "Atlas", ResourceKind::IMAGE, kImage, VK_NULL_HANDLE, VK_IMAGE_ASPECT_COLOR_BIT, 3,
                          2, masks);
    REQUIRE(acquire.images.size() == 1);
    CheckImageRange(acquire.images[0].subresourceRange, VK_IMAGE_ASPECT_COLOR_BIT, 3, 2);
    CHECK(acquire.images[0].srcQueueFamilyIndex == 1);
    CHECK(acquire.images[0].dstQueueFamilyIndex == 0);

    // A malformed range is reported rather than emitting a barrier that transitions nothing.
    QueueTransferBarriers zero;
    CHECK_THROWS_WITH(AppendReleaseTransfer(zero, "Atlas", ResourceKind::IMAGE, kImage, VK_NULL_HANDLE,
                                            VK_IMAGE_ASPECT_COLOR_BIT, 0, 2, prior, 1, 0),
                      Catch::Matchers::ContainsSubstring("at least one mip level"));
}

TEST_CASE("RenderGraphBarrier: the present transition covers the image's full subresource extent",
          "[RenderGraphBarrier]")
{
    // #404 (M12a). Present is the one transition emitted after a node rather than before a consumer, and it
    // was the fourth hard-coded mip 0/layer 0 range. The derivation is free so the range is asserted without
    // a device.
    const auto kImage = FakeImage();
    const VkImageMemoryBarrier2 barrier = DerivePresentTransitionBarrier(kImage, VK_IMAGE_ASPECT_COLOR_BIT, 4, 3);
    CHECK(barrier.image == kImage);
    CHECK(barrier.srcStageMask == VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
    CHECK(barrier.srcAccessMask == VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    CHECK(barrier.dstStageMask == VK_PIPELINE_STAGE_2_NONE);
    CHECK(barrier.dstAccessMask == 0);
    CHECK(barrier.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    CHECK(barrier.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    CHECK(barrier.srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    CHECK(barrier.dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    CheckImageRange(barrier.subresourceRange, VK_IMAGE_ASPECT_COLOR_BIT, 4, 3);

    CHECK_THROWS_WITH(DerivePresentTransitionBarrier(kImage, VK_IMAGE_ASPECT_COLOR_BIT, 4, 0),
                      Catch::Matchers::ContainsSubstring("at least one mip level"));

    // M12b: a present use with an imageRange transitions only that rectangle.
    const ImageSubresourceRange presentRange{.baseMip = 2, .mipCount = 1, .baseLayer = 1, .layerCount = 2};
    const VkImageMemoryBarrier2 ranged = DerivePresentTransitionBarrierForRange(
        kImage, MakeImageSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT, presentRange));
    CHECK(ranged.image == kImage);
    CHECK(ranged.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    CHECK(ranged.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    CheckSubresourceRange(ranged.subresourceRange, 2, 1, 1, 2);
}

// ── Per-subresource barrier state, coalescing and fallbacks (#404, M12b) ───────────────────────────────

TEST_CASE("RenderGraphBarrier: disjoint mip ranges track layout and hazard state independently",
          "[RenderGraphBarrier][ImageSubresource]")
{
    // M12b acceptance shape: a 4-mip image can move mip 1 to TRANSFER_DST while mip 0 is sampled, and a
    // whole-image use afterwards emits one barrier per distinct state group rather than one guessed layout.
    const auto kImage = FakeImage();
    const auto resolve = ImageTargetResolver(kImage, 4, 1);
    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    SubresourceStateMap subresources;

    const auto derive = [&](const ResolvedResourceUse& use)
    { return DeriveBarrierBatch({use}, states, 0, kAllStages, resolve, nullptr, &subresources); };

    // Mip 1 is uploaded first; only that mip transitions.
    const BarrierBatch uploadMip1 =
        derive(MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST,
                            ImageSubresourceRange{.baseMip = 1, .mipCount = 1, .baseLayer = 0, .layerCount = 1}));
    REQUIRE(uploadMip1.images.size() == 1);
    CheckSubresourceRange(uploadMip1.images[0].subresourceRange, 1, 1, 0, 1);
    CHECK(uploadMip1.images[0].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    CHECK(uploadMip1.images[0].newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(uploadMip1.images[0].srcStageMask == VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    CHECK(uploadMip1.images[0].srcAccessMask == 0);

    // Sampling mip 0 must not inherit mip 1's transfer write: its own state is still unseen.
    const BarrierBatch sampleMip0 =
        derive(MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED,
                            ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1}));
    REQUIRE(sampleMip0.images.size() == 1);
    CheckSubresourceRange(sampleMip0.images[0].subresourceRange, 0, 1, 0, 1);
    CHECK(sampleMip0.images[0].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    CHECK(sampleMip0.images[0].newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(sampleMip0.images[0].srcStageMask == VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    CHECK(sampleMip0.images[0].srcAccessMask == 0);

    // Sampling mip 1 waits for its own upload and transitions from TRANSFER_DST_OPTIMAL.
    const BarrierBatch sampleMip1 =
        derive(MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED,
                            ImageSubresourceRange{.baseMip = 1, .mipCount = 1, .baseLayer = 0, .layerCount = 1}));
    REQUIRE(sampleMip1.images.size() == 1);
    CheckSubresourceRange(sampleMip1.images[0].subresourceRange, 1, 1, 0, 1);
    CHECK(sampleMip1.images[0].oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(sampleMip1.images[0].newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(sampleMip1.images[0].srcStageMask == VK_PIPELINE_STAGE_2_TRANSFER_BIT);
    CHECK(sampleMip1.images[0].srcAccessMask == VK_ACCESS_2_TRANSFER_WRITE_BIT);

    // An identical repeated read of mip 0 needs no barrier.
    const BarrierBatch repeatMip0 =
        derive(MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED,
                            ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1}));
    CHECK(repeatMip0.images.empty());

    // A whole-image write intersects three distinct state groups: mip 0 (read), mip 1 (written then read) and
    // mips 2..3 (unseen). Each group gets its own range; none may borrow another's old layout.
    const BarrierBatch writeWhole =
        derive(MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST));
    REQUIRE(writeWhole.images.size() == 3);
    CheckSubresourceRange(writeWhole.images[0].subresourceRange, 0, 1, 0, 1);
    CheckSubresourceRange(writeWhole.images[1].subresourceRange, 1, 1, 0, 1);
    CheckSubresourceRange(writeWhole.images[2].subresourceRange, 2, 2, 0, 1);
    CHECK(writeWhole.images[0].oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(writeWhole.images[1].oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(writeWhole.images[2].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    CHECK(writeWhole.images[0].srcStageMask ==
          (static_cast<VkPipelineStageFlags2>(
              VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT |
              VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
              VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR |
              VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT)));
    CHECK(writeWhole.images[1].srcAccessMask == (VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT));
    CHECK(writeWhole.images[2].srcStageMask == VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
}

TEST_CASE("RenderGraphBarrier: adjacent subresources with identical masks coalesce into one barrier range",
          "[RenderGraphBarrier][ImageSubresource]")
{
    // Two mips whose recorded history differs only in `performed*` (so their state partitions do not merge)
    // still need the same barrier. Coalescing is on the derived masks, so the barrier covers both mips.
    const auto kImage = FakeImage();
    const auto resolve = ImageTargetResolver(kImage, 2, 1);
    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    SubresourceStateMap subresources;
    const auto derive = [&](const ResolvedResourceUse& use)
    { return DeriveBarrierBatch({use}, states, 0, kAllStages, resolve, nullptr, &subresources); };

    // Give mip 0 an extra earlier read so its `performed` union differs from mip 1's.
    derive(MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED,
                        ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1}));
    derive(MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST,
                        ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1}));
    derive(MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST,
                        ImageSubresourceRange{.baseMip = 1, .mipCount = 1, .baseLayer = 0, .layerCount = 1}));

    const BarrierBatch wholeRead = derive(MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED));
    REQUIRE(wholeRead.images.size() == 1);
    CheckSubresourceRange(wholeRead.images[0].subresourceRange, 0, 2, 0, 1);
    CHECK(wholeRead.images[0].oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(wholeRead.images[0].newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(wholeRead.images[0].srcStageMask == VK_PIPELINE_STAGE_2_TRANSFER_BIT);
    CHECK(wholeRead.images[0].srcAccessMask == VK_ACCESS_2_TRANSFER_WRITE_BIT);
}

TEST_CASE("RenderGraphBarrier: adjacent array layers with identical masks coalesce into one barrier range",
          "[RenderGraphBarrier][ImageSubresource]")
{
    // The layer-axis counterpart of the mip coalescing case: two layers with different `performed` history
    // need the same barrier, and the range covers both layers.
    const auto kImage = FakeImage();
    const auto resolve = ImageTargetResolver(kImage, 1, 2);
    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    SubresourceStateMap subresources;
    const auto derive = [&](const ResolvedResourceUse& use)
    { return DeriveBarrierBatch({use}, states, 0, kAllStages, resolve, nullptr, &subresources); };

    derive(MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED,
                        ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1}));
    derive(MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST,
                        ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1}));
    derive(MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST,
                        ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 1, .layerCount = 1}));

    const BarrierBatch wholeRead = derive(MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED));
    REQUIRE(wholeRead.images.size() == 1);
    CheckSubresourceRange(wholeRead.images[0].subresourceRange, 0, 1, 0, 2);
    CHECK(wholeRead.images[0].oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(wholeRead.images[0].newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(wholeRead.images[0].srcStageMask == VK_PIPELINE_STAGE_2_TRANSFER_BIT);
    CHECK(wholeRead.images[0].srcAccessMask == VK_ACCESS_2_TRANSFER_WRITE_BIT);
}

TEST_CASE("RenderGraphBarrier: whole-image fallback expands ranged uses for unsafe disjoint tracking",
          "[RenderGraphBarrier][ImageSubresource]")
{
    const auto kImage = FakeImage();
    const ImageSubresourceRange mip1{.baseMip = 1, .mipCount = 1, .baseLayer = 0, .layerCount = 1};

    SECTION("An aliasing hand-over keeps the use whole-image and waits for the previous occupant")
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        BarrierPriorState seeded;
        SeedAliasHandover(seeded, kComputeStage, kShaderWrite);
        states["Atlas"] = seeded;
        SubresourceStateMap subresources;

        const BarrierBatch batch = DeriveBarrierBatch(
            {MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST, mip1)}, states, 0,
            kAllStages, ImageTargetResolver(kImage, 4, 2), nullptr, &subresources);
        REQUIRE(batch.images.size() == 1);
        CheckImageRange(batch.images[0].subresourceRange, VK_IMAGE_ASPECT_COLOR_BIT, 4, 2);
        CHECK(batch.images[0].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
        CHECK(batch.images[0].newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        CHECK(batch.images[0].srcStageMask == kComputeStage);
        CHECK(batch.images[0].srcAccessMask == kShaderWrite);
        CHECK(subresources.find("Atlas") == subresources.end());
    }

    SECTION("A queue-family transfer fallback keeps the use whole-image")
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        SubresourceStateMap subresources;
        const BarrierBatch batch = DeriveBarrierBatch(
            {MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST, mip1)}, states, 0,
            kAllStages, ImageTargetResolver(kImage, 4, 2, true), nullptr, &subresources);
        REQUIRE(batch.images.size() == 1);
        CheckImageRange(batch.images[0].subresourceRange, VK_IMAGE_ASPECT_COLOR_BIT, 4, 2);
        CHECK(batch.images[0].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
        CHECK(batch.images[0].newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        CHECK(states["Atlas"].bWholeImageFallback);
        CHECK(subresources.find("Atlas") == subresources.end());
    }

    SECTION("A host write discards per-subresource state and forces whole-image barriers")
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        SubresourceStateMap subresources;
        const auto resolve = ImageTargetResolver(kImage, 4, 2);
        DeriveBarrierBatch({MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST, mip1)},
                           states, 0, kAllStages, resolve, nullptr, &subresources);
        REQUIRE(subresources.find("Atlas") != subresources.end());

        const ResolvedResourceUse hostWrite = MakeUse("Atlas", ResourceKind::IMAGE, ResourceIOType::HOST_WRITE,
                                                      ResourceUsage::STORAGE_IMAGE, kHostStageBits, kHostAccessBits);
        ApplyHostWrites({hostWrite}, states, &subresources);
        CHECK(subresources.find("Atlas") == subresources.end());
        CHECK(states["Atlas"].bWholeImageFallback);

        const BarrierBatch batch = DeriveBarrierBatch(
            {MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED,
                          ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1})},
            states, 0, kAllStages, resolve, nullptr, &subresources);
        REQUIRE(batch.images.size() == 1);
        CheckImageRange(batch.images[0].subresourceRange, VK_IMAGE_ASPECT_COLOR_BIT, 4, 2);
        CHECK(batch.images[0].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
        CHECK(batch.images[0].newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        CHECK(batch.images[0].srcStageMask == VK_PIPELINE_STAGE_2_HOST_BIT);
        CHECK(batch.images[0].srcAccessMask == VK_ACCESS_2_HOST_WRITE_BIT);
    }

    SECTION("A fallback requested after per-subresource state was recorded is reported")
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        SubresourceStateMap subresources;
        DeriveBarrierBatch({MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST, mip1)},
                           states, 0, kAllStages, ImageTargetResolver(kImage, 4, 2), nullptr, &subresources);
        CHECK_THROWS_WITH(
            DeriveBarrierBatch(
                {MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED,
                              ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1})},
                states, 0, kAllStages, ImageTargetResolver(kImage, 4, 2, true), nullptr, &subresources),
            Catch::Matchers::ContainsSubstring("requires whole-image barrier semantics"));
    }
}

TEST_CASE("RenderGraphBarrier: an imported image's stated layout seeds per-subresource tracking",
          "[RenderGraphBarrier][ImageSubresource]")
{
    // The stated layout holds for every subresource, so the first ranged use starts from it and the untouched
    // mips keep it; this is why imported layout state is not forced onto the whole-image fallback.
    const auto kImage = FakeImage();
    const auto resolve = ImageTargetResolver(kImage, 4, 1);
    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    SeedImportedImageLayout(states["Atlas"], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    SubresourceStateMap subresources;

    const BarrierBatch writeMip1 = DeriveBarrierBatch(
        {MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST,
                      ImageSubresourceRange{.baseMip = 1, .mipCount = 1, .baseLayer = 0, .layerCount = 1})},
        states, 0, kAllStages, resolve, nullptr, &subresources);
    REQUIRE(writeMip1.images.size() == 1);
    CheckSubresourceRange(writeMip1.images[0].subresourceRange, 1, 1, 0, 1);
    CHECK(writeMip1.images[0].oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(writeMip1.images[0].newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    CHECK(writeMip1.images[0].srcStageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    CHECK(writeMip1.images[0].srcAccessMask == 0);

    // Mip 0 was never touched, so it still transitions from the import's stated layout rather than UNDEFINED.
    const BarrierBatch readMip0 = DeriveBarrierBatch(
        {MakeImageUse("Atlas", ResourceIOType::READ, ResourceUsage::SAMPLED,
                      ImageSubresourceRange{.baseMip = 0, .mipCount = 1, .baseLayer = 0, .layerCount = 1})},
        states, 0, kAllStages, resolve, nullptr, &subresources);
    REQUIRE(readMip0.images.size() == 1);
    CheckSubresourceRange(readMip0.images[0].subresourceRange, 0, 1, 0, 1);
    CHECK(readMip0.images[0].oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(readMip0.images[0].newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(readMip0.images[0].srcStageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    CHECK(readMip0.images[0].srcAccessMask == 0);
}

TEST_CASE("RenderGraphBarrier: image subresource ranges are validated against the image and the kind",
          "[RenderGraphBarrier][ImageSubresource]")
{
    CHECK_NOTHROW(ValidateImageSubresourceRange("Node", "Atlas", ImageSubresourceRange{0, 4, 0, 2}, 4, 2));
    CHECK_NOTHROW(ValidateImageSubresourceRange("Node", "Atlas", ImageSubresourceRange{3, 1, 1, 1}, 4, 2));

    CHECK_THROWS_WITH(ValidateImageSubresourceRange("Node", "Atlas", ImageSubresourceRange{0, 0, 0, 1}, 4, 2),
                      Catch::Matchers::ContainsSubstring("empty imageRange") &&
                          Catch::Matchers::ContainsSubstring("mipCount 0") &&
                          Catch::Matchers::ContainsSubstring("leave imageRange unset"));
    CHECK_THROWS_WITH(
        ValidateImageSubresourceRange("Node", "Atlas", ImageSubresourceRange{0, 1, 0, 0}, 4, 2),
        Catch::Matchers::ContainsSubstring("empty imageRange") && Catch::Matchers::ContainsSubstring("layerCount 0"));
    CHECK_THROWS_WITH(
        ValidateImageSubresourceRange("Node", "Atlas", ImageSubresourceRange{1, 2, 0, 1}, 2, 2),
        Catch::Matchers::ContainsSubstring("imageRange mips [1, 3)") &&
            Catch::Matchers::ContainsSubstring("outside the image's 2 mip level(s) and 2 array layer(s)"));
    CHECK_THROWS_WITH(
        ValidateImageSubresourceRange("Node", "Atlas", ImageSubresourceRange{3, 1, 0, 1}, 3, 1),
        Catch::Matchers::ContainsSubstring("imageRange mips [3, 4)") &&
            Catch::Matchers::ContainsSubstring("outside the image's 3 mip level(s) and 1 array layer(s)"));
    CHECK_THROWS_WITH(
        ValidateImageSubresourceRange("Node", "Atlas", ImageSubresourceRange{0, 1, 1, 2}, 1, 2),
        Catch::Matchers::ContainsSubstring("imageRange mips [0, 1) and layers [1, 3)") &&
            Catch::Matchers::ContainsSubstring("outside the image's 1 mip level(s) and 2 array layer(s)"));
}

TEST_CASE("RenderGraphBarrier: a malformed image range is reported by the subresource derivation",
          "[RenderGraphBarrier][ImageSubresource]")
{
    const auto kImage = FakeImage();
    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    SubresourceStateMap subresources;

    // Out of bounds against the target the resolver reports.
    CHECK_THROWS_WITH(
        DeriveBarrierBatch(
            {MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST,
                          ImageSubresourceRange{.baseMip = 1, .mipCount = 2, .baseLayer = 0, .layerCount = 1})},
            states, 0, kAllStages, ImageTargetResolver(kImage, 2, 2), nullptr, &subresources),
        Catch::Matchers::ContainsSubstring("Image 'Atlas'") &&
            Catch::Matchers::ContainsSubstring("outside the image") &&
            Catch::Matchers::ContainsSubstring("2 mip level(s)"));

    // An empty range is rejected before splitting.
    CHECK_THROWS_WITH(
        DeriveBarrierBatch(
            {MakeImageUse("Atlas", ResourceIOType::TRANSFER_WRITE, ResourceUsage::TRANSFER_DEST,
                          ImageSubresourceRange{.baseMip = 0, .mipCount = 0, .baseLayer = 0, .layerCount = 1})},
            states, 0, kAllStages, ImageTargetResolver(kImage, 2, 2), nullptr, &subresources),
        Catch::Matchers::ContainsSubstring("Image 'Atlas'") && Catch::Matchers::ContainsSubstring("outside the image"));

    // A range on a non-image is a declaration error even when no subresource state is supplied.
    const ResolvedResourceUse bufferUse =
        ResolveResourceUse(ResourceUse{.handle = ResourceHandle("Buffer"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER,
                                       .imageRange = ImageSubresourceRange{0, 1, 0, 1}});
    CHECK_THROWS_WITH(DeriveBarrierBatch({bufferUse}, states, 0, kAllStages, ResolveAnyTarget),
                      Catch::Matchers::ContainsSubstring("Resource 'Buffer' sets imageRange") &&
                          Catch::Matchers::ContainsSubstring("non-image"));
}

// ── Multi-reader synchronization (#344, #359) ─────────────────────────────────────────────────────────

TEST_CASE("RenderGraphBarrier: each reader at a different stage gets its own write-to-read barrier",
          "[RenderGraphBarrier]")
{
    // #359 shape 1. A write, reader A at stage S1 with access A, reader B at stage S2 with the *same* access.
    // Pre-fix, B saw `prior.lastAccess == use.access` and no write hazard, so no barrier was emitted and B's
    // stage was in no barrier's destination scope: the write was never made visible to B.
    const ResolvedResourceUse write = MakeBufferUse("Shared", ResourceIOType::WRITE, kComputeStage, kShaderWrite);
    const ResolvedResourceUse readAtCompute = MakeBufferUse("Shared", ResourceIOType::READ, kComputeStage, kShaderRead);
    const ResolvedResourceUse readAtFragment =
        MakeBufferUse("Shared", ResourceIOType::READ, kFragmentStage, kShaderRead);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;

    const BarrierBatch writeBatch = RecordNode(states, {write});
    REQUIRE(writeBatch.buffers.size() == 1);
    CHECK(writeBatch.buffers[0].dstStageMask == kComputeStage);
    CHECK(writeBatch.buffers[0].dstAccessMask == kShaderWrite);

    const BarrierBatch firstReader = RecordNode(states, {readAtCompute});
    REQUIRE(firstReader.buffers.size() == 1);
    CHECK(firstReader.buffers[0].srcStageMask == kComputeStage);
    CHECK(firstReader.buffers[0].srcAccessMask == kShaderWrite);
    CHECK(firstReader.buffers[0].dstStageMask == kComputeStage);
    CHECK(firstReader.buffers[0].dstAccessMask == kShaderRead);

    // The second reader's stage is outside the first reader's destination scope, so it gets its own barrier.
    // That barrier names the writer in its own first scope - the reader does not rely on the earlier
    // barrier's second scope being extended to it.
    const BarrierBatch secondReader = RecordNode(states, {readAtFragment});
    REQUIRE(secondReader.buffers.size() == 1);
    CHECK((secondReader.buffers[0].dstStageMask & kFragmentStage) != 0);
    CHECK(secondReader.buffers[0].dstAccessMask == kShaderRead);
    CHECK((secondReader.buffers[0].srcStageMask & kComputeStage) != 0);
    CHECK((secondReader.buffers[0].srcAccessMask & kShaderWrite) != 0);
}

TEST_CASE("RenderGraphBarrier: every reader after a write gets its own barrier", "[RenderGraphBarrier]")
{
    // #344's conservative choice. The specification says a barrier's second synchronization scope covers
    // every later command submitted to the same queue at the destination stages, and the second access scope
    // covers the destination access mask - so one barrier before the first reader is spec-sufficient for a
    // later reader with the same scope. The RTX 3090 report in #344 is a graph that relies on exactly that
    // reach (one ALL_COMMANDS -> ALL_COMMANDS barrier before the first of three readers) and sees the later
    // readers read stale data. The graph therefore emits a barrier immediately before each reader while a
    // write is pending, which is redundant under the specification but legal, and does not depend on a
    // driver extending one barrier's second scope across intervening nodes. Hardware verification is pending
    // on the review machine.
    const ResolvedResourceUse write = MakeBufferUse("Shared", ResourceIOType::WRITE, kComputeStage, kShaderWrite);
    const ResolvedResourceUse read = MakeBufferUse("Shared", ResourceIOType::READ, kComputeStage, kShaderRead);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    RecordNode(states, {write});
    const BarrierBatch firstReader = RecordNode(states, {read});
    REQUIRE(firstReader.buffers.size() == 1);
    CHECK(firstReader.buffers[0].dstAccessMask == kShaderRead);

    const BarrierBatch secondReader = RecordNode(states, {read});
    REQUIRE(secondReader.buffers.size() == 1);
    CHECK(secondReader.buffers[0].dstStageMask == kComputeStage);
    CHECK(secondReader.buffers[0].dstAccessMask == kShaderRead);
    CHECK((secondReader.buffers[0].srcStageMask & kComputeStage) != 0);
    CHECK((secondReader.buffers[0].srcAccessMask & kShaderWrite) != 0);

    // A reader is only given a barrier while a write is pending: the write's visibility source stays in
    // force until the next write replaces it.
    const BarrierBatch thirdReader = RecordNode(states, {read});
    REQUIRE(thirdReader.buffers.size() == 1);
}

TEST_CASE("RenderGraphBarrier: a write after several readers waits for every reader", "[RenderGraphBarrier]")
{
    // #359 shape 2. Write, reader at S1, reader at S2, then another write. Pre-fix the final write's source
    // scope was derived from `lastStages`, which after the second reader was S2 alone, so the writer could
    // overtake the reader at S1 (a write-after-read hazard).
    const ResolvedResourceUse write1 = MakeBufferUse("Shared", ResourceIOType::WRITE, kComputeStage, kShaderWrite);
    const ResolvedResourceUse readAtCompute = MakeBufferUse("Shared", ResourceIOType::READ, kComputeStage, kShaderRead);
    const ResolvedResourceUse readAtFragment =
        MakeBufferUse("Shared", ResourceIOType::READ, kFragmentStage, kShaderRead);
    const ResolvedResourceUse write2 = MakeBufferUse("Shared", ResourceIOType::WRITE, kComputeStage, kShaderWrite);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    RecordNode(states, {write1});

    const BarrierBatch firstReader = RecordNode(states, {readAtCompute});
    REQUIRE(firstReader.buffers.size() == 1);
    CHECK((firstReader.buffers[0].dstStageMask & kComputeStage) != 0);
    CHECK(firstReader.buffers[0].dstAccessMask == kShaderRead);

    const BarrierBatch secondReader = RecordNode(states, {readAtFragment});
    REQUIRE(secondReader.buffers.size() == 1);
    CHECK((secondReader.buffers[0].dstStageMask & kFragmentStage) != 0);
    CHECK(secondReader.buffers[0].dstAccessMask == kShaderRead);

    const BarrierBatch finalWrite = RecordNode(states, {write2});
    REQUIRE(finalWrite.buffers.size() == 1);
    const VkBufferMemoryBarrier2& barrier = finalWrite.buffers[0];
    // The final write waits for both readers and for the earlier write whose content it overwrites.
    CHECK((barrier.srcStageMask & kComputeStage) != 0);
    CHECK((barrier.srcStageMask & kFragmentStage) != 0);
    CHECK((barrier.srcAccessMask & kShaderWrite) != 0);
    CHECK(barrier.dstStageMask == kComputeStage);
    CHECK(barrier.dstAccessMask == kShaderWrite);

    // The same rule when the readers are the first uses of the resource (no earlier write in this execution):
    // both reader stages are still in the source scope, and a barrier is emitted for the write (WAR).
    std::unordered_map<ResourceHandle, BarrierPriorState> freshStates;
    RecordNode(freshStates, {readAtCompute});
    RecordNode(freshStates, {readAtFragment});
    const BarrierBatch firstWrite = RecordNode(freshStates, {write2});
    REQUIRE(firstWrite.buffers.size() == 1);
    CHECK((firstWrite.buffers[0].srcStageMask & kComputeStage) != 0);
    CHECK((firstWrite.buffers[0].srcStageMask & kFragmentStage) != 0);
    CHECK(firstWrite.buffers[0].dstStageMask == kComputeStage);
    CHECK(firstWrite.buffers[0].dstAccessMask == kShaderWrite);
}

TEST_CASE("RenderGraphBarrier: a reader at a different stage after a read-only start gets a barrier",
          "[RenderGraphBarrier]")
{
    // #359: `bNeeded` compared access, layout, write-on-either-side, host-write and acquire, but not a
    // stage change. A persistent resource whose content predates the execution - or a driver that does not
    // extend the first barrier's destination scope - needs the second reader's stage in a destination scope.
    const ResolvedResourceUse first = MakeBufferUse("ReadOnly", ResourceIOType::READ, kComputeStage, kShaderRead);
    const ResolvedResourceUse second = MakeBufferUse("ReadOnly", ResourceIOType::READ, kFragmentStage, kShaderRead);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    const BarrierBatch firstBatch = RecordNode(states, {first});
    REQUIRE(firstBatch.buffers.size() == 1);
    CHECK(firstBatch.buffers[0].dstStageMask == kComputeStage);

    const BarrierBatch secondBatch = RecordNode(states, {second});
    REQUIRE(secondBatch.buffers.size() == 1);
    CHECK((secondBatch.buffers[0].dstStageMask & kFragmentStage) != 0);
    CHECK(secondBatch.buffers[0].dstAccessMask == kShaderRead);
    CHECK((secondBatch.buffers[0].srcStageMask & kComputeStage) != 0);
}

TEST_CASE("RenderGraphBarrier: a multi-reader image chain keeps each layout transition and source scope",
          "[RenderGraphBarrier]")
{
    // Layout state and the reader union together: a colour write, a sampled read, a transfer read (which
    // changes layout from SHADER_READ_ONLY to TRANSFER_SRC_OPTIMAL), then another colour write. Each barrier's
    // old layout must be the layout the previous use left, and the final write must wait for the write and
    // both readers - pre-fix its source was the transfer reader alone.
    const ResourceUse writeUse{.handle = ResourceHandle("Target"),
                               .io = ResourceIOType::WRITE,
                               .usage = ResourceUsage::COLOR_ATTACHMENT,
                               .kind = ResourceKind::IMAGE};
    const ResourceUse sampledUse{.handle = ResourceHandle("Target"),
                                 .io = ResourceIOType::READ,
                                 .usage = ResourceUsage::SAMPLED,
                                 .kind = ResourceKind::IMAGE};
    const ResourceUse transferUse{.handle = ResourceHandle("Target"),
                                  .io = ResourceIOType::READ,
                                  .usage = ResourceUsage::TRANSFER_SOURCE,
                                  .kind = ResourceKind::IMAGE};
    const ResolvedResourceUse colorWrite = ResolveResourceUse(writeUse);
    const ResolvedResourceUse sampledRead = ResolveResourceUse(sampledUse);
    const ResolvedResourceUse transferRead = ResolveResourceUse(transferUse);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;

    const BarrierBatch firstWrite = RecordNode(states, {colorWrite});
    REQUIRE(firstWrite.images.size() == 1);
    CHECK(firstWrite.images[0].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    CHECK(firstWrite.images[0].newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

    const BarrierBatch sampled = RecordNode(states, {sampledRead});
    REQUIRE(sampled.images.size() == 1);
    CHECK(sampled.images[0].oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    CHECK(sampled.images[0].newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(sampled.images[0].dstAccessMask == kShaderRead);
    CHECK((sampled.images[0].srcStageMask & kColorOutputStage) != 0);

    const BarrierBatch transfer = RecordNode(states, {transferRead});
    REQUIRE(transfer.images.size() == 1);
    CHECK(transfer.images[0].oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(transfer.images[0].newLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CHECK(transfer.images[0].dstStageMask == kTransferStage);
    CHECK(transfer.images[0].dstAccessMask == kTransferRead);
    // The layout transition and the transfer read are ordered after the colour write as well as after the
    // sampled read: the reader union is the source, not the most recent use alone.
    CHECK((transfer.images[0].srcStageMask & kColorOutputStage) != 0);
    CHECK((transfer.images[0].srcStageMask & sampledRead.stages) == sampledRead.stages);
    CHECK((transfer.images[0].srcAccessMask & kColorWrite) != 0);

    const BarrierBatch secondWrite = RecordNode(states, {colorWrite});
    REQUIRE(secondWrite.images.size() == 1);
    CHECK(secondWrite.images[0].oldLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CHECK(secondWrite.images[0].newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    CHECK(secondWrite.images[0].dstStageMask == kColorOutputStage);
    CHECK(secondWrite.images[0].dstAccessMask == kColorWrite);
    CHECK((secondWrite.images[0].srcStageMask & kTransferStage) != 0);
    CHECK((secondWrite.images[0].srcStageMask & kColorOutputStage) != 0);
    CHECK((secondWrite.images[0].srcAccessMask & kColorWrite) != 0);
}

TEST_CASE("RenderGraphBarrier: a release barrier covers every access in its handover domain", "[RenderGraphBarrier]")
{
    // #359 for the queue-family handover: the release operation's first scope is what makes the source
    // queue's writes available to the destination family, and it has to happen after all of the source
    // queue's accesses. Pre-fix it used `lastStages`/`lastAccess`, so a write followed by readers handed over
    // neither the write's availability nor the earlier readers' completion.
    const ResolvedResourceUse write = MakeBufferUse("Shared", ResourceIOType::WRITE, kComputeStage, kShaderWrite);
    const ResolvedResourceUse readAtTransfer =
        MakeBufferUse("Shared", ResourceIOType::READ, kTransferStage, kTransferRead);
    const ResolvedResourceUse readAtFragment =
        MakeBufferUse("Shared", ResourceIOType::READ, kFragmentStage, kShaderRead);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    RecordNode(states, {write});
    RecordNode(states, {readAtTransfer});
    RecordNode(states, {readAtFragment});

    const auto kFakeBuffer = FakeBuffer();
    QueueTransferBarriers release;
    AppendReleaseTransfer(release, "Shared", ResourceKind::BUFFER, VK_NULL_HANDLE, kFakeBuffer,
                          VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, states["Shared"], 1, 0);
    REQUIRE(release.buffers.size() == 1);
    const VkBufferMemoryBarrier2& barrier = release.buffers[0];
    CHECK((barrier.srcStageMask & kComputeStage) != 0);
    CHECK((barrier.srcStageMask & kTransferStage) != 0);
    CHECK((barrier.srcStageMask & kFragmentStage) != 0);
    CHECK((barrier.srcAccessMask & kShaderWrite) != 0);
    CHECK(barrier.dstStageMask == VK_PIPELINE_STAGE_2_NONE);
    CHECK(barrier.dstAccessMask == 0);
    CHECK(barrier.srcQueueFamilyIndex == 1);
    CHECK(barrier.dstQueueFamilyIndex == 0);
    CHECK(barrier.buffer == kFakeBuffer);
    CHECK(barrier.offset == 0);
    CHECK(barrier.size == VK_WHOLE_SIZE);

    // An image release keeps the layout the last use left and carries the union of the source accesses.
    const ResourceUse colorUse{.handle = ResourceHandle("Target"),
                               .io = ResourceIOType::WRITE,
                               .usage = ResourceUsage::COLOR_ATTACHMENT,
                               .kind = ResourceKind::IMAGE};
    const ResourceUse sampledUse{.handle = ResourceHandle("Target"),
                                 .io = ResourceIOType::READ,
                                 .usage = ResourceUsage::SAMPLED,
                                 .kind = ResourceKind::IMAGE};
    std::unordered_map<ResourceHandle, BarrierPriorState> imageStates;
    RecordNode(imageStates, {ResolveResourceUse(colorUse)});
    RecordNode(imageStates, {ResolveResourceUse(sampledUse)});
    QueueTransferBarriers imageRelease;
    AppendReleaseTransfer(imageRelease, "Target", ResourceKind::IMAGE, VK_NULL_HANDLE, VK_NULL_HANDLE,
                          VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, imageStates["Target"], 1, 0);
    REQUIRE(imageRelease.images.size() == 1);
    CHECK(imageRelease.images[0].oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK(imageRelease.images[0].newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    CHECK((imageRelease.images[0].srcStageMask & kColorOutputStage) != 0);
    CHECK((imageRelease.images[0].srcAccessMask & kColorWrite) != 0);
}

TEST_CASE("RenderGraphBarrier: a queue-family release barrier never names the host stage", "[RenderGraphBarrier]")
{
    // Self-review finding on #367. A GPU node's HOST_WRITE use was accumulated into performedStages and
    // performedAccess and copied straight into a queue-family release barrier. With distinct families,
    // HOST_BIT in srcStageMask violates VUID-VkBufferMemoryBarrier2-srcStageMask-03851, and HOST_WRITE_BIT in
    // srcAccessMask without HOST stage violates VUID-VkBufferMemoryBarrier2-srcAccessMask-03917. The host write
    // is ordered by its in-family barrier and queue submission; the release carries only queue-family accesses.
    const auto kFakeBuffer = FakeBuffer();
    const auto hostWrite =
        MakeBufferUse("Shared", ResourceIOType::HOST_WRITE, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT);
    const auto deviceWrite = MakeBufferUse("Shared", ResourceIOType::WRITE, kComputeStage, kShaderWrite);
    const auto deviceRead = MakeBufferUse("Shared", ResourceIOType::READ, kComputeStage, kShaderRead);

    const auto appendRelease = [kFakeBuffer](const BarrierPriorState& state)
    {
        QueueTransferBarriers release;
        AppendReleaseTransfer(release, "Shared", ResourceKind::BUFFER, VK_NULL_HANDLE, kFakeBuffer,
                              VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, state, 1, 0);
        REQUIRE(release.buffers.size() == 1);
        return release.buffers[0];
    };
    const auto checkNoHostScope = [](const VkBufferMemoryBarrier2& barrier)
    {
        CHECK((barrier.srcStageMask & VK_PIPELINE_STAGE_2_HOST_BIT) == 0);
        CHECK((barrier.srcAccessMask & VK_ACCESS_2_HOST_WRITE_BIT) == 0);
        CHECK((barrier.srcAccessMask & VK_ACCESS_2_HOST_READ_BIT) == 0);
    };

    SECTION("A host write followed by a device write hands over the device write")
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        RecordNode(states, {hostWrite});
        RecordNode(states, {deviceWrite});
        const VkBufferMemoryBarrier2 barrier = appendRelease(states["Shared"]);
        checkNoHostScope(barrier);
        // The in-family barrier ordered the host write; the device write is what crosses the family boundary.
        CHECK((barrier.srcStageMask & kComputeStage) != 0);
        CHECK((barrier.srcAccessMask & kShaderWrite) != 0);
        CHECK(barrier.srcQueueFamilyIndex == 1);
        CHECK(barrier.dstQueueFamilyIndex == 0);
    }

    SECTION("A host write followed by a device read hands over the read scope")
    {
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        RecordNode(states, {hostWrite});
        RecordNode(states, {deviceRead});
        const VkBufferMemoryBarrier2 barrier = appendRelease(states["Shared"]);
        checkNoHostScope(barrier);
        CHECK((barrier.srcStageMask & kComputeStage) != 0);
        CHECK((barrier.srcAccessMask & kShaderRead) != 0);
    }

    SECTION("A host-only producer releases with an empty source scope")
    {
        // No device command touched the bytes in this family, so there is no queue access to release. The
        // host write is ordered by queue submission and the acquire transfers ownership; the release cannot
        // name HOST, and an empty source scope is valid for that transfer.
        std::unordered_map<ResourceHandle, BarrierPriorState> states;
        RecordNode(states, {hostWrite});
        const VkBufferMemoryBarrier2 barrier = appendRelease(states["Shared"]);
        checkNoHostScope(barrier);
        CHECK(barrier.srcStageMask == VK_PIPELINE_STAGE_2_NONE);
        CHECK(barrier.srcAccessMask == 0);
        CHECK(barrier.dstStageMask == VK_PIPELINE_STAGE_2_NONE);
        CHECK(barrier.dstAccessMask == 0);
    }
}

TEST_CASE("RenderGraphBarrier: a cross-family acquire rejects a host-side first use", "[RenderGraphBarrier]")
{
    // A HOST_WRITE as the first use in the consumer family has no valid acquire barrier: a cross-family
    // barrier cannot name the HOST stage or host access (VUID-VkBufferMemoryBarrier2-srcStageMask-03851,
    // VUID-VkImageMemoryBarrier2-srcStageMask-03854, VUID-VkBufferMemoryBarrier2-srcAccessMask-03917). It is
    // reported by name instead of emitting a barrier validation rejects.
    BarrierPriorState pending;
    pending.pendingAcquireFamily = 1;
    const auto hostWrite =
        MakeBufferUse("Shared", ResourceIOType::HOST_WRITE, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT);
    CHECK_THROWS_WITH(DeriveBarrierMasks(pending, hostWrite, 0), Catch::Matchers::ContainsSubstring("'Shared'") &&
                                                                     Catch::Matchers::ContainsSubstring("host-side"));
}

TEST_CASE("RenderGraphBarrier: a host write followed by readers keeps the host source in each reader barrier",
          "[RenderGraphBarrier]")
{
    // A CPU node writes a buffer, then two GPU nodes read it at different stages. The first GPU use has to
    // wait on HOST; the second reader is at a stage the first barrier's destination scope did not name, so it
    // needs its own barrier, and its source keeps HOST so the host write is made available/visible to it too.
    const ResourceUse hostWrite{.handle = ResourceHandle("Shared"),
                                .io = ResourceIOType::HOST_WRITE,
                                .usage = ResourceUsage::STORAGE_BUFFER,
                                .kind = ResourceKind::BUFFER};
    const ResolvedResourceUse readAtCompute = MakeBufferUse("Shared", ResourceIOType::READ, kComputeStage, kShaderRead);
    const ResolvedResourceUse readAtFragment =
        MakeBufferUse("Shared", ResourceIOType::READ, kFragmentStage, kShaderRead);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    ApplyHostWrites({ResolveResourceUse(hostWrite)}, states);

    const BarrierBatch firstReader = RecordNode(states, {readAtCompute});
    REQUIRE(firstReader.buffers.size() == 1);
    CHECK(firstReader.buffers[0].srcStageMask == VK_PIPELINE_STAGE_2_HOST_BIT);
    CHECK(firstReader.buffers[0].srcAccessMask == VK_ACCESS_2_HOST_WRITE_BIT);
    CHECK(firstReader.buffers[0].dstStageMask == kComputeStage);

    const BarrierBatch secondReader = RecordNode(states, {readAtFragment});
    REQUIRE(secondReader.buffers.size() == 1);
    CHECK((secondReader.buffers[0].srcStageMask & VK_PIPELINE_STAGE_2_HOST_BIT) != 0);
    CHECK((secondReader.buffers[0].srcAccessMask & VK_ACCESS_2_HOST_WRITE_BIT) != 0);
    CHECK((secondReader.buffers[0].dstStageMask & kFragmentStage) != 0);
    CHECK(secondReader.buffers[0].dstAccessMask == kShaderRead);
}

TEST_CASE("RenderGraphBarrier: a pending queue acquire is consumed once and later readers order normally",
          "[RenderGraphBarrier]")
{
    // The acquire is a queue-family handover, not a per-reader barrier: the first use in the consumer family
    // carries the family pair; a later reader must not repeat the acquire, but it still gets an ordinary
    // barrier when its stage is outside the acquire's destination scope.
    const ResolvedResourceUse readAtCompute = MakeBufferUse("Shared", ResourceIOType::READ, kComputeStage, kShaderRead);
    const ResolvedResourceUse readAtFragment =
        MakeBufferUse("Shared", ResourceIOType::READ, kFragmentStage, kShaderRead);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    states["Shared"].pendingAcquireFamily = 1;
    // Producer state: the resource was written on the other family and left in that layout/state.
    states["Shared"].bSeen = true;
    states["Shared"].lastStages = kComputeStage;
    states["Shared"].lastAccess = kShaderWrite;
    states["Shared"].lastIo = ResourceIOType::WRITE;

    const BarrierBatch acquire = RecordNode(states, {readAtCompute});
    REQUIRE(acquire.buffers.size() == 1);
    CHECK(acquire.buffers[0].srcQueueFamilyIndex == 1);
    CHECK(acquire.buffers[0].dstQueueFamilyIndex == 0);
    CHECK(acquire.buffers[0].dstStageMask == kComputeStage);

    // The acquired content stays the pending writer: a second reader at the same stage still gets its own
    // barrier (carrying ALL_COMMANDS as the producer's external-content source), without repeating the
    // queue-family handover.
    const BarrierBatch sameStageReader = RecordNode(states, {readAtCompute});
    REQUIRE(sameStageReader.buffers.size() == 1);
    CHECK(sameStageReader.buffers[0].srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    CHECK(sameStageReader.buffers[0].dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    CHECK((sameStageReader.buffers[0].srcStageMask & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) != 0);
    CHECK(sameStageReader.buffers[0].dstStageMask == kComputeStage);
    CHECK(sameStageReader.buffers[0].dstAccessMask == kShaderRead);

    const BarrierBatch laterReader = RecordNode(states, {readAtFragment});
    REQUIRE(laterReader.buffers.size() == 1);
    CHECK(laterReader.buffers[0].srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    CHECK(laterReader.buffers[0].dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED);
    CHECK((laterReader.buffers[0].dstStageMask & kFragmentStage) != 0);
    CHECK(laterReader.buffers[0].dstAccessMask == kShaderRead);
    CHECK((laterReader.buffers[0].srcStageMask & kComputeStage) != 0);
}

TEST_CASE("RenderGraphBarrier: a second acceleration-structure trace reader gets a memory barrier too",
          "[RenderGraphBarrier]")
{
    // The acceleration-structure build/trace pair is a device-wide memory barrier, so the multi-reader rule
    // has to reach it as well: the first trace after the build gets the build->trace barrier, and a later
    // trace at another stage gets its own. The batch merges the in-family memory barriers, so both are still
    // represented by one VkMemoryBarrier2 with the union of their scopes.
    const ResourceUse build{.handle = ResourceHandle("TLAS"),
                            .io = ResourceIOType::WRITE,
                            .usage = ResourceUsage::ACCEL_STRUCTURE,
                            .kind = ResourceKind::ACCELERATION_STRUCTURE};
    const ResolvedResourceUse buildUse = ResolveResourceUse(build);
    const ResolvedResourceUse traceAtRt =
        MakeUse("TLAS", ResourceKind::ACCELERATION_STRUCTURE, ResourceIOType::READ, ResourceUsage::ACCEL_STRUCTURE,
                VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    const ResolvedResourceUse traceAtCompute =
        MakeUse("TLAS", ResourceKind::ACCELERATION_STRUCTURE, ResourceIOType::READ, ResourceUsage::ACCEL_STRUCTURE,
                kComputeStage, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    RecordNode(states, {buildUse});
    const BarrierBatch firstTrace = RecordNode(states, {traceAtRt});
    REQUIRE(firstTrace.memory.has_value());
    CHECK(firstTrace.memory->srcAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    CHECK(firstTrace.memory->dstStageMask == VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);

    const BarrierBatch secondTrace = RecordNode(states, {traceAtCompute});
    REQUIRE(secondTrace.memory.has_value());
    CHECK((secondTrace.memory->srcStageMask & VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR) != 0);
    CHECK((secondTrace.memory->srcAccessMask & VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR) != 0);
    CHECK(secondTrace.memory->dstStageMask == kComputeStage);
    CHECK(secondTrace.memory->dstAccessMask == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
}

TEST_CASE("RenderGraphBarrier: every reader's barrier reaches the observer with its resource name",
          "[RenderGraphBarrier]")
{
    // The trace observer is told at derivation time, where the resource name and the barrier are in scope
    // together. With per-reader barriers every reader must be reported, not only the first one.
    const ResolvedResourceUse write = MakeBufferUse("Observed", ResourceIOType::WRITE, kComputeStage, kShaderWrite);
    const ResolvedResourceUse readAtCompute =
        MakeBufferUse("Observed", ResourceIOType::READ, kComputeStage, kShaderRead);
    const ResolvedResourceUse readAtFragment =
        MakeBufferUse("Observed", ResourceIOType::READ, kFragmentStage, kShaderRead);

    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    RecordingObserver observer;
    RecordNode(states, {write}, &observer);
    RecordNode(states, {readAtCompute}, &observer);
    RecordNode(states, {readAtFragment}, &observer);

    REQUIRE(observer.m_reports.size() == 3);
    for (const RecordingObserver::Report& report : observer.m_reports)
    {
        CHECK(report.handle == "Observed");
        CHECK(report.buffers.size() == 1);
        CHECK(report.images.empty());
        CHECK_FALSE(report.bMemory);
    }
    CHECK(observer.m_reports[0].buffers[0].dstAccessMask == kShaderWrite);
    CHECK(observer.m_reports[1].buffers[0].dstStageMask == kComputeStage);
    CHECK(observer.m_reports[2].buffers[0].dstStageMask == kFragmentStage);
    CHECK(observer.m_reports[2].buffers[0].dstAccessMask == kShaderRead);
}

// ── Aliasing hand-over (#366) ────────────────────────────────────────────────────────────────────────

TEST_CASE("RenderGraphBarrier: an aliased first use waits for the previous occupant's last use", "[RenderGraphBarrier]")
{
    // #366. A transient that shares a slot with an earlier occupant must wait for that occupant's last use
    // explicitly: the first-use barrier's default TOP_OF_PIPE source is equivalent to no source in the first
    // synchronization scope, so the two resources' uses on the same bytes could overlap. The previous
    // occupant's scope is seeded into the successor's state; the successor's own layout is unchanged.
    SECTION("A write as the first use is ordered after a previous write")
    {
        BarrierPriorState prior;
        SeedAliasHandover(prior, kComputeStage, kShaderWrite);
        const ResolvedResourceUse firstWrite =
            MakeBufferUse("Shared", ResourceIOType::WRITE, kComputeStage, kShaderWrite);
        const BarrierMasks masks = DeriveBarrierMasks(prior, firstWrite, 0);
        CHECK(masks.bNeeded);
        CHECK(masks.srcStage == kComputeStage);
        CHECK(masks.srcAccess == kShaderWrite);
        CHECK(masks.dstStage == kComputeStage);
        CHECK(masks.dstAccess == kShaderWrite);
        CHECK(masks.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    }

    SECTION("A read as the first use waits on the same source and keeps its own destination scope")
    {
        BarrierPriorState prior;
        SeedAliasHandover(prior, kTransferStage, kTransferRead);
        const ResolvedResourceUse firstRead =
            MakeBufferUse("Shared", ResourceIOType::READ, kFragmentStage, kShaderRead);
        const BarrierMasks masks = DeriveBarrierMasks(prior, firstRead, 0);
        CHECK(masks.bNeeded);
        CHECK(masks.srcStage == kTransferStage);
        CHECK(masks.srcAccess == kTransferRead);
        CHECK((masks.dstStage & kFragmentStage) != 0);
        CHECK(masks.dstAccess == kShaderRead);
    }

    SECTION("A host-written first use unions the host source with the previous occupant")
    {
        BarrierPriorState prior;
        prior.bWrittenByHost = true;
        SeedAliasHandover(prior, kTransferStage, kTransferRead);
        const ResolvedResourceUse firstRead =
            MakeBufferUse("Shared", ResourceIOType::READ, kFragmentStage, kShaderRead);
        const BarrierMasks masks = DeriveBarrierMasks(prior, firstRead, 0);
        CHECK(masks.bNeeded);
        CHECK((masks.srcStage & VK_PIPELINE_STAGE_2_HOST_BIT) != 0);
        CHECK((masks.srcStage & kTransferStage) != 0);
        CHECK((masks.srcAccess & VK_ACCESS_2_HOST_WRITE_BIT) != 0);
        CHECK((masks.srcAccess & kTransferRead) != 0);
        CHECK((masks.dstStage & kFragmentStage) != 0);
        CHECK(masks.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    }

    SECTION("A host write declared as the first GPU use is ordered after the previous occupant")
    {
        // A GPU node can declare a mapped write instead of a CPU node doing it; that path has no
        // `bWrittenByHost` state, so the alias hand-over source is the first-use source and the destination
        // scope is the host stage.
        BarrierPriorState prior;
        SeedAliasHandover(prior, kTransferStage, kTransferRead);
        const ResolvedResourceUse hostWrite = MakeBufferUse("Shared", ResourceIOType::HOST_WRITE,
                                                            VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT);
        const BarrierMasks masks = DeriveBarrierMasks(prior, hostWrite, 0);
        CHECK(masks.bNeeded);
        CHECK(masks.srcStage == kTransferStage);
        CHECK(masks.srcAccess == kTransferRead);
        CHECK(masks.dstStage == VK_PIPELINE_STAGE_2_HOST_BIT);
        CHECK(masks.dstAccess == VK_ACCESS_2_HOST_WRITE_BIT);
        CHECK(masks.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    }

    SECTION("An aliased image still transitions from its own UNDEFINED layout")
    {
        // The previous occupant wrote the bytes as a colour attachment. That image may have left its memory
        // in COLOR_ATTACHMENT_OPTIMAL, but a fresh aliased image has its own layout state and has never been
        // in any layout: its transition must start from UNDEFINED, or it would claim to preserve content it
        // does not own. The execution dependency on the old occupant is separate from the layout transition.
        BarrierPriorState prior;
        SeedAliasHandover(prior, kColorOutputStage, kColorWrite);
        const ResourceUse colorWrite{.handle = ResourceHandle("AliasedTarget"),
                                     .io = ResourceIOType::WRITE,
                                     .usage = ResourceUsage::COLOR_ATTACHMENT,
                                     .kind = ResourceKind::IMAGE};
        const BarrierMasks masks = DeriveBarrierMasks(prior, ResolveResourceUse(colorWrite), 0);
        CHECK(masks.bNeeded);
        CHECK(masks.srcStage == kColorOutputStage);
        CHECK((masks.srcAccess & kColorWrite) != 0);
        CHECK(masks.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
        CHECK(masks.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        CHECK(masks.dstStage == kColorOutputStage);
        CHECK(masks.dstAccess == kColorWrite);
    }

    SECTION("The hand-over source is consumed by the first use")
    {
        BarrierPriorState prior;
        SeedAliasHandover(prior, kTransferStage, kTransferRead);
        const ResolvedResourceUse firstWrite =
            MakeBufferUse("Shared", ResourceIOType::WRITE, kComputeStage, kShaderWrite);
        const ResolvedResourceUse nextRead = MakeBufferUse("Shared", ResourceIOType::READ, kFragmentStage, kShaderRead);

        const BarrierPriorState afterFirst = RecordAccess(prior, firstWrite);
        CHECK(afterFirst.aliasStages == VK_PIPELINE_STAGE_2_NONE);
        CHECK(afterFirst.aliasAccess == 0);

        // The next barrier is derived from this resource's own history: the pending write, not the old
        // occupant's read.
        const BarrierMasks next = DeriveBarrierMasks(afterFirst, nextRead, 0);
        CHECK(next.bNeeded);
        CHECK((next.srcStage & kComputeStage) != 0);
        CHECK((next.srcAccess & kShaderWrite) != 0);
        CHECK((next.srcStage & kTransferStage) == 0);
    }
}

TEST_CASE("RenderGraphBarrier: a compute-written indirect count buffer is ordered before the mesh draw",
          "[RenderGraphBarrier]")
{
    // #397 M1. The culling compute node declares the command and count buffers as DRAW_COMMAND_BUFFER
    // WRITE, which resolves to the compute stage and a shader store; the mesh node declares them as
    // INDIRECT_BUFFER READ, which resolves to DRAW_INDIRECT and an indirect-command read. The barrier
    // between them is what makes a GPU-written count visible to vkCmdDrawMeshTasksIndirectCountEXT.
    const ResourceUse countWrite{.handle = ResourceHandle("MeshDrawCount"),
                                 .io = ResourceIOType::WRITE,
                                 .usage = ResourceUsage::DRAW_COMMAND_BUFFER,
                                 .kind = ResourceKind::BUFFER};
    const ResourceUse countRead{.handle = ResourceHandle("MeshDrawCount"),
                                .io = ResourceIOType::READ,
                                .usage = ResourceUsage::INDIRECT_BUFFER,
                                .kind = ResourceKind::BUFFER};
    const ResourceUse commandWrite{.handle = ResourceHandle("MeshDrawCommands"),
                                   .io = ResourceIOType::WRITE,
                                   .usage = ResourceUsage::DRAW_COMMAND_BUFFER,
                                   .kind = ResourceKind::BUFFER};
    const ResourceUse commandRead{.handle = ResourceHandle("MeshDrawCommands"),
                                  .io = ResourceIOType::READ,
                                  .usage = ResourceUsage::INDIRECT_BUFFER,
                                  .kind = ResourceKind::BUFFER};

    const ResolvedResourceUse resolvedWrite = ResolveResourceUse(countWrite);
    CHECK(resolvedWrite.stages == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    CHECK(resolvedWrite.access == VK_ACCESS_2_SHADER_WRITE_BIT);
    const ResolvedResourceUse resolvedRead = ResolveResourceUse(countRead);
    CHECK(resolvedRead.stages == VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT);
    CHECK(resolvedRead.access == VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);

    // The decision the compute node records is the write's, and the mesh node's read waits at DRAW_INDIRECT
    // for the compute shader's store.
    BarrierPriorState state = RecordAccess(BarrierPriorState{}, resolvedWrite);
    const BarrierMasks masks = DeriveBarrierMasks(state, resolvedRead, 0, kAllStages);
    CHECK(masks.bNeeded);
    CHECK(masks.srcStage == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    CHECK(masks.srcAccess == VK_ACCESS_2_SHADER_WRITE_BIT);
    CHECK(masks.dstStage == VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT);
    CHECK(masks.dstAccess == VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);

    // Both buffers get the same compute-write -> draw-indirect dependency, and the recorded state keeps
    // the read's stage for a later consumer.
    std::unordered_map<ResourceHandle, BarrierPriorState> states;
    DeriveBarrierBatch({ResolveResourceUse(commandWrite), ResolveResourceUse(countWrite)}, states, 0, kAllStages,
                       ResolveAnyTarget);
    const BarrierBatch batch = DeriveBarrierBatch({ResolveResourceUse(commandRead), ResolveResourceUse(countRead)},
                                                  states, 0, kAllStages, ResolveAnyTarget);
    REQUIRE(batch.buffers.size() == 2);
    for (const VkBufferMemoryBarrier2& barrier : batch.buffers)
    {
        CHECK(barrier.srcStageMask == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
        CHECK(barrier.srcAccessMask == VK_ACCESS_2_SHADER_WRITE_BIT);
        CHECK(barrier.dstStageMask == VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT);
        CHECK(barrier.dstAccessMask == VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    }
    CHECK(states[ResourceHandle("MeshDrawCommands")].lastStages == VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT);
    CHECK(states[ResourceHandle("MeshDrawCount")].lastStages == VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT);
}
