#pragma once
/// @file
/// @brief The context a node's `execute` callback receives: its command buffer, heap indices, root data and
///        resources (RenderGraph).

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>

#include "DescriptorHeapService.h"
#include "RenderGraphNodeResource.h"
#include "RenderGraphResources.h"
#include "VkExtFuncsLoader.h"

namespace Muyo::RenderGraph
{
/// Host-writable, device-addressable root slice for one node/execution.
struct RenderGraphRootSlice
{
    std::byte* host = nullptr;          ///< Host mapping of the slice.
    VkDeviceAddress deviceAddress = 0;  ///< Device address of the same bytes.
    size_t size = 0;                    ///< Slice size in bytes.
};

/// Context handed to a node's execute callback.
///
/// The graph has already recorded the barriers, opened the render pass (graphics nodes) and bound
/// the pipeline and heaps, so most callbacks only issue draw/dispatch/trace commands.
struct RenderGraphNodeContext
{
    QueueType queueType = QueueType::GRAPHICS;  ///< Queue this node is running on.
    /// Resolve a handle the way the graph does: an imported resource first, then the execution slot's
    /// transient copy, then a graph-owned persistent resource. Set by the builder; a context built without
    /// it resolves nothing.
    ///
    /// This is not decoration. A node callback reaches its resources through `GetResource`, and the graph
    /// moved its own transients outside any resource manager - so asking a manager got a null and the
    /// callback dereferenced it. Every resource the graph can see now answers through this one function,
    /// whatever class implements it (#272). The returned pointer is mutable, so a node that fills or
    /// reads back a buffer goes directly through `IGraphBuffer`'s `Map`/`SetData` without casting.
    std::function<IGraphResource*(const ResourceHandle&)> resolveResource;
    /// Name of the node this context belongs to, for diagnostics. Set by the builder; empty for a
    /// hand-built context.
    std::string nodeName;
    /// Reports whether the current node declared a use, set by the builder; null for a hand-built
    /// context. `GetAccelerationStructureAddress` uses it to require the matching `ACCEL_STRUCTURE`
    /// READ use.
    std::function<bool(const ResourceHandle&, ResourceUsage, ResourceIOType)> hasResourceUse;
    // No mesh manager here. It was a reference the graph had to fill from the renderer's singleton for
    // every node, including compute ones, and no caller ever read it - a node callback that needs mesh
    // buffers captures them itself (consumer finding F5, #53). Carrying it made the graph require a
    // renderer-shaped service it has no use for.

    // GPU-side fields (valid only for GPU nodes)
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;                      ///< Command buffer to record into.
    VkPipeline pipeline = VK_NULL_HANDLE;                                ///< Bound pipeline.
    VkPipelineBindPoint bindingPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;  ///< Bind point for the pipeline.
    /// Allocator for optional root memory. B1b-4 gives each execution a host-visible, device-addressable
    /// arena; the host owns the layout and the bytes.
    std::function<RenderGraphRootSlice(size_t, size_t)> allocateRoot;
    /// Resolve a graph-declared resource to its descriptor-heap index for this node, if the service
    /// registered the use. The third argument is the use's `imageRange`, or nothing for a whole-image use.
    std::function<std::optional<uint32_t>(const ResourceHandle&, ResourceUsage, std::optional<ImageSubresourceRange>)>
        getHeapIndex;

    /// Non-null for every GPU node. The executor uploads and binds the heaps once per segment command
    /// buffer, before any render pass starts (B1b-5b-4).
    DescriptorHeapService* descriptorHeap = nullptr;
    /// The device's `maxPushDataSize`; zero for a CPU node.
    uint32_t maxPushDataSize = 0;
    /// Ranges pushed for the current node, for the builder's record-time coverage check.
    std::vector<std::pair<uint32_t, uint32_t>> pushedRanges;

    /// Allocate root memory for this node from the execution's arena.
    /// @param size      The number of bytes to allocate.
    /// @param alignment The required alignment in bytes.
    /// @return The allocated slice. It belongs to the execution's arena and stays valid until the
    ///         execution is reset.
    /// @throws std::runtime_error when the node has no root allocator or the arena is exhausted.
    RenderGraphRootSlice AllocateRoot(size_t size, size_t alignment)
    {
        if (!allocateRoot) throw std::runtime_error("RenderGraphNodeContext::AllocateRoot: no root arena");
        return allocateRoot(size, alignment);
    }

    /// Write a 32-bit heap index into a root slice.
    /// @param slice  The root slice to write into.
    /// @param offset The byte offset of the index within the slice.
    /// @param index  The heap index to store.
    /// @throws std::runtime_error when the write would leave the slice.
    void WriteRootIndex(RenderGraphRootSlice& slice, size_t offset, uint32_t index)
    {
        if (offset > slice.size || sizeof(uint32_t) > slice.size - offset)
        {
            throw std::runtime_error("RenderGraphNodeContext::WriteRootIndex: write leaves the root slice");
        }
        std::memcpy(slice.host + offset, &index, sizeof(index));
    }

    /// Write a 64-bit device address into a root slice.
    /// @param slice   The root slice to write into.
    /// @param offset  The byte offset of the address within the slice.
    /// @param address The device address to store.
    /// @throws std::runtime_error when the write would leave the slice.
    void WriteRootAddress(RenderGraphRootSlice& slice, size_t offset, VkDeviceAddress address)
    {
        if (offset > slice.size || sizeof(address) > slice.size - offset)
        {
            throw std::runtime_error("RenderGraphNodeContext::WriteRootAddress: write leaves the root slice");
        }
        std::memcpy(slice.host + offset, &address, sizeof(address));
    }

    /// Make host root writes visible to this command buffer's shader reads.
    void FlushRoot()
    {
        VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(commandBuffer, &dependency);
    }

    /// Looks up the heap index a resource use of this node was given.
    ///
    /// A node may use one image several times with the same role over different subresource ranges - two
    /// mips on separate sampled descriptors, for example. The range identifies which use is meant, and must
    /// be the range the use declared: pass nothing for a whole-image use. A use that declared an explicit
    /// range equal to the whole image may be looked up with either spelling.
    ///
    /// @param handle     The resource the use names.
    /// @param usage      The usage that tells the uses of one resource apart.
    /// @param imageRange The use's `imageRange`, or nothing for a whole-image or non-image use.
    /// @return The heap index for a use, if this node registered it.
    /// @throws std::runtime_error when `usage` is `ACCEL_STRUCTURE`: the graph passes acceleration structures
    ///         to shaders through root data (`GetAccelerationStructureAddress`), never as descriptor-heap
    ///         slots (M5, #399), so a legacy `RaytracingAccelerationStructure.Handle` shader cannot be bound.
    ///         Throwing here turns that shader into a named error rather than a read of an unallocated slot
    ///         that reports zero hits.
    std::optional<uint32_t> GetHeapIndex(const ResourceHandle& handle, ResourceUsage usage,
                                         std::optional<ImageSubresourceRange> imageRange = std::nullopt) const
    {
        if (usage == ResourceUsage::ACCEL_STRUCTURE)
        {
            const std::string sNode = nodeName.empty() ? std::string() : "Node '" + nodeName + "': ";
            throw std::runtime_error(sNode + "GetHeapIndex('" + handle +
                                     "', ACCEL_STRUCTURE): acceleration structures are passed through root data "
                                     "as device addresses, not through descriptor-heap slots (M5, #399). Call "
                                     "GetAccelerationStructureAddress() and put the address in PushData or an "
                                     "AllocateRoot slice; a RaytracingAccelerationStructure.Handle shader cannot be "
                                     "bound on the graph path.");
        }
        if (!getHeapIndex) return std::nullopt;
        return getHeapIndex(handle, usage, imageRange);
    }

    /// Resolve an acceleration structure to the device address a shader reads from root data.
    ///
    /// This is the graph's acceleration-structure representation (M5, #399): a node puts the 64-bit
    /// address in `PushData` or an `AllocateRoot` slice and its shader converts it with
    /// `OpConvertUToAccelerationStructureKHR`; the graph acquires no descriptor-heap acceleration-structure
    /// slot. The node must declare an `ACCEL_STRUCTURE` READ use of `handle`, so the graph emits the
    /// build-to-read barrier and keeps the structure alive; a builder-created context checks that
    /// declaration. Every context also checks that `handle` resolves to an acceleration structure with a
    /// non-null handle and backing buffer, backing-buffer usage bits `kAccelerationStructureBackingBufferUsage`,
    /// and a non-zero, 256-byte-aligned device address, so an absent, half-initialised or misaligned
    /// structure is a named error rather than a silent zero-hit trace.
    /// @param handle Resource name the node declared as an `ACCEL_STRUCTURE` READ use.
    /// @return The acceleration structure's device address.
    /// @throws std::runtime_error if the context has no resource resolver; the node declared no
    ///         `ACCEL_STRUCTURE` READ use of `handle`; `handle` resolves to nothing or to a resource that is
    ///         not an acceleration structure; the structure handle or backing buffer is null; the backing
    ///         buffer was created without `VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR` or
    ///         `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`; the device address is zero; or the address is
    ///         not a multiple of `kAccelerationStructureAlignment` (256).
    VkDeviceAddress GetAccelerationStructureAddress(const ResourceHandle& handle) const
    {
        const std::string sPrefix = nodeName.empty()
                                        ? "RenderGraphNodeContext::GetAccelerationStructureAddress: "
                                        : "Node '" + nodeName + "' GetAccelerationStructureAddress('" + handle + "'): ";
        if (hasResourceUse && !hasResourceUse(handle, ResourceUsage::ACCEL_STRUCTURE, ResourceIOType::READ))
        {
            throw std::runtime_error(sPrefix +
                                     "the node declares no ACCEL_STRUCTURE READ use of that resource; "
                                     "the graph would not order its build or keep it alive. Declare the "
                                     "use with usage ACCEL_STRUCTURE and IO READ.");
        }
        if (!resolveResource)
        {
            throw std::runtime_error(sPrefix + "the context has no resource resolver");
        }
        const IGraphResource* pResource = resolveResource(handle);
        if (pResource == nullptr)
        {
            throw std::runtime_error(sPrefix + "the resource does not resolve");
        }
        if (pResource->GetResourceKind() != ResourceKind::ACCELERATION_STRUCTURE)
        {
            throw std::runtime_error(sPrefix + "the resource is not an acceleration structure");
        }
        const auto* pAccelerationStructure = static_cast<const IGraphAccelerationStructure*>(pResource);
        if (pAccelerationStructure->GetAccelerationStructure() == VK_NULL_HANDLE)
        {
            throw std::runtime_error(sPrefix +
                                     "the acceleration structure has a null VkAccelerationStructureKHR "
                                     "handle");
        }
        if (pAccelerationStructure->GetBackingBuffer() == VK_NULL_HANDLE)
        {
            throw std::runtime_error(sPrefix + "the acceleration structure has no backing buffer");
        }
        const VkBufferUsageFlags missingBackingUsage =
            kAccelerationStructureBackingBufferUsage & ~pAccelerationStructure->GetBackingBufferUsage();
        if (missingBackingUsage != 0)
        {
            std::string sMissing;
            if ((missingBackingUsage & VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR) != 0)
            {
                sMissing = "VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR";
            }
            if ((missingBackingUsage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0)
            {
                if (!sMissing.empty()) sMissing += " and ";
                sMissing += "VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT";
            }
            throw std::runtime_error(sPrefix + "the acceleration structure's backing buffer was created without " +
                                     sMissing +
                                     "; create it with both bits so the structure has storage and a device address");
        }
        const VkDeviceAddress address = pAccelerationStructure->GetDeviceAddress();
        if (address == 0)
        {
            throw std::runtime_error(sPrefix + "the acceleration structure's device address is zero");
        }
        if ((address % kAccelerationStructureAlignment) != 0)
        {
            throw std::runtime_error(sPrefix + "the acceleration structure's device address " +
                                     std::to_string(address) + " is not a multiple of " +
                                     std::to_string(kAccelerationStructureAlignment) +
                                     "; create it from a 256-byte-aligned backing-buffer offset");
        }
        return address;
    }

    /// Record opaque root data for this node. Offsets are host-defined; the graph only bounds them by
    /// the device's push-data limit. The pipeline has no layout, so this backs the shader's push block.
    /// @param offset The byte offset of the data within the node's root data.
    /// @param bytes  The root data to record.
    /// @throws std::runtime_error when the node is not a heap node, the entry point is not loaded, or the
    ///         range exceeds the device limit.
    void PushData(uint32_t offset, std::span<const std::byte> bytes)
    {
        if (descriptorHeap == nullptr)
        {
            throw std::runtime_error("RenderGraphNodeContext::PushData: the node is not a descriptor-heap node");
        }
        if (offset > maxPushDataSize || bytes.size() > maxPushDataSize - offset)
        {
            throw std::runtime_error("RenderGraphNodeContext::PushData: offset + size exceeds maxPushDataSize");
        }
        if (VkExt::vkCmdPushDataEXT == nullptr)
        {
            throw std::runtime_error("RenderGraphNodeContext::PushData: vkCmdPushDataEXT is not loaded");
        }
        VkPushDataInfoEXT pushInfo{VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT};
        pushInfo.offset = offset;
        pushInfo.data.address = bytes.data();
        pushInfo.data.size = bytes.size();
        VkExt::vkCmdPushDataEXT(commandBuffer, &pushInfo);
        pushedRanges.emplace_back(offset, offset + static_cast<uint32_t>(bytes.size()));
    }

    /// Resolve a graph-declared resource to its concrete mutable pointer (allocated at Build()).
    ///
    /// The returned pointer is mutable, so a callback that fills or reads back a buffer calls
    /// `IGraphBuffer::Map`/`SetData` on it directly without a `const_cast`.
    ///
    /// @tparam T Concrete resource type. For a graph-declared buffer or image that is `IGraphBuffer` or
    ///           `IGraphImage`; for an imported one it may be the consumer's own class (the engine's
    ///           `VertexBuffer<Vertex>`, `RenderTarget`, ...), because a consumer resource implements the
    ///           graph interface and keeps its derived type.
    /// @param handle Resource name used in the node's `resourceUses`.
    /// @return The resource as a mutable pointer, or `nullptr` if it is not of type `T`.
    template <class T>
    T* GetResource(const ResourceHandle& handle) const
    {
        if (!resolveResource) return nullptr;
        // The resolver returns a mutable pointer: a callback that fills a resource uses it directly, and
        // nothing here owns a resource through a const reference.
        IGraphResource* pResource = resolveResource(handle);
        return pResource == nullptr ? nullptr : dynamic_cast<T*>(pResource);
    }
};

/// Callback a node provides to record its GPU or host work.
using RenderGraphNodeCallback = std::function<void(RenderGraphNodeContext&)>;
}  // namespace Muyo::RenderGraph
