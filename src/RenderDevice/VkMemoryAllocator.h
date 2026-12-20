/// @file
/// @brief The VMA allocator wrapper, its allocation pools and the aliasing primitives (device layer).
#pragma once
#include <vk_mem_alloc.h>

#include <string>

namespace Muyo
{
class VkRenderDevice;

/// The VMA pool a buffer is allocated from.
///
/// `Default` leaves the choice to VMA; `SBT` and `BVH` select the two ray-tracing pools
/// `VkMemoryAllocator::Initalize` creates when the device actually enabled the matching capability:
/// `SBT` when `IsRayTracingPipelineEnabled()` is true and `BVH` when `IsAccelerationStructureEnabled()`
/// is true. Neither pool depends on a compile-time feature macro (#287), so an allocator on a non-RT or
/// ray-query-only device initializes validation-clean.
enum class PoolType
{
    Default,  ///< VMA's default allocation path.
    SBT,      ///< The shader-binding-table pool, aligned for ray-tracing groups.
    BVH,      ///< The acceleration-structure pool, aligned for scratch offsets and 256-byte structure addresses.
};

/// The VMA allocator this repository's resources allocate through.
///
/// Wraps a `VmaAllocator` and, when the logical device enabled the matching ray-tracing capability, the
/// shader-binding-table and acceleration-structure pools its buffers are allocated from. Every method that
/// allocates or maps a resource checks its VMA/Vulkan `VkResult` with `VK_ASSERT` and aborts on failure, so
/// there is no error code to inspect: an out-of-memory is a hard stop rather than a null handle used a few
/// lines later. The destroy/free methods return `void`; every `Free*` leaves its reference handles null on
/// return (#361).
class VkMemoryAllocator
{
public:
    /// Create the VMA allocator for `pDevice` and the ray-tracing pools the device's enabled tiers allow.
    ///
    /// The shader-binding-table pool is created only when `pDevice->IsRayTracingPipelineEnabled()`, because
    /// its buffer usage requires `VK_KHR_ray_tracing_pipeline`; the acceleration-structure pool is created
    /// only when `pDevice->IsAccelerationStructureEnabled()`, because its usage requires
    /// `VK_KHR_acceleration_structure`. On a device without those capabilities no pool is created and
    /// initialization issues only the always-legal allocations, so a non-RT or ray-query-only device is
    /// validation-clean in every build configuration (#287).
    /// @param pDevice Device to allocate from; must outlive this allocator.
    /// @throws std::runtime_error if `pDevice` is null.
    /// @note Aborts via `VK_ASSERT` if VMA allocation or pool creation fails.
    void Initalize(VkRenderDevice *pDevice);

    /// Destroy the pools and the VMA allocator. Safe to call when uninitialised.
    void Unintialize();

    /// Construct an uninitialised allocator; call `Initalize` before allocating.
    VkMemoryAllocator();
    /// Creates a buffer and its memory together on VMA's default allocation path.
    /// @param size              Buffer size in bytes.
    /// @param nBufferUsageFlags Vulkan buffer usage flags.
    /// @param nMemoryUsageFlags Intended memory usage, as VMA interprets it.
    /// @param[out] buffer       Receives the created buffer.
    /// @param[out] allocation   Receives its allocation.
    /// @note Aborts via `VK_ASSERT` if the allocation fails (for example out of device memory).
    void AllocateBuffer(size_t size, VkBufferUsageFlags nBufferUsageFlags, VmaMemoryUsage nMemoryUsageFlags,
                        VkBuffer &buffer, VmaAllocation &allocation);
    /// Creates a buffer and its memory together, with a name VMA stores on the allocation and a pool to
    /// allocate from.
    /// @param size              Buffer size in bytes.
    /// @param nBufferUsageFlags Vulkan buffer usage flags.
    /// @param nMemoryUsageFlags Intended memory usage, as VMA interprets it.
    /// @param[out] buffer       Receives the created buffer.
    /// @param[out] allocation   Receives its allocation.
    /// @param bufferName        Name VMA copies into the allocation's user data; may be empty.
    /// @param ePoolType         Pool to allocate from. Defaults to `PoolType::Default`.
    /// @throws std::runtime_error if `ePoolType` names a ray-tracing pool the device did not enable, naming
    ///         the pool and the capability it needs.
    /// @note Aborts via `VK_ASSERT` if the allocation fails (for example out of device memory).
    void AllocateBuffer(size_t size, VkBufferUsageFlags nBufferUsageFlags, VmaMemoryUsage nMemoryUsageFlags,
                        VkBuffer &buffer, VmaAllocation &allocation, std::string bufferName,
                        PoolType ePoolType = PoolType::Default);
    /// Free a buffer and its allocation. Handles a null allocation (an unbound buffer). Both arguments are
    /// left null on return.
    /// @param[in,out] buffer Buffer to destroy; left null on return.
    /// @param[in,out] allocation Allocation to free; may be null for an unbound buffer; left null on return.
    void FreeBuffer(VkBuffer &buffer, VmaAllocation &allocation);
    /// Maps an allocation's memory and stores a host pointer to its first byte.
    /// @param allocation Allocation to map.
    /// @param[out] ppData Receives a host pointer to the first byte of the mapped memory.
    /// @note Aborts via `VK_ASSERT` if the mapping fails.
    void MapBuffer(VmaAllocation &allocation, void **ppData);
    /// Unmap an allocation previously mapped by `MapBuffer`.
    /// @param allocation Allocation to unmap; must currently be mapped.
    void UnmapBuffer(VmaAllocation &allocation);

    /// Allocate an image and its memory.
    /// @param pImageInfo Image create info; must not be null.
    /// @param nMemoryUsageFlags Intended memory usage, as VMA interprets it.
    /// @param[out] image Receives the image handle.
    /// @param[out] allocation Receives the allocation.
    /// @note Aborts via `VK_ASSERT` if the allocation fails (for example out of device memory).
    void AllocateImage(const VkImageCreateInfo *pImageInfo, VmaMemoryUsage nMemoryUsageFlags, VkImage &image,
                       VmaAllocation &allocation);
    /// Free an image and its allocation. Handles a null allocation (an unbound image). Both arguments are
    /// left null on return.
    /// @param[in,out] image Image to destroy; left null on return.
    /// @param[in,out] allocation Allocation to free; may be null for an unbound image; left null on return.
    void FreeImage(VkImage &image, VmaAllocation &allocation);

    // ── Aliasing ─────────────────────────────────────────────────────────────
    //
    // One block of memory, several resources bound into it at chosen offsets. This is what lets a graph
    // reuse memory across resources whose uses do not overlap in time, and it is deliberately the manual
    // path VMA documents for it: the *caller* creates the resources unbound, queries their memory
    // requirements, decides the offsets, and only then binds. VMA's usual helpers pick offsets for you,
    // which is exactly what aliasing cannot have.

    /// Allocate memory with no resource bound to it.
    ///
    /// @param requirements Combined requirements of everything that will alias this block: size and
    ///                     alignment are the maxima, `memoryTypeBits` the bitwise AND. That combination is
    ///                     VMA's own recipe, and the AND is what makes the block valid for all of them.
    /// @param nMemoryUsage Intended usage of the block.
    /// @return The block. Free it with `FreeAliasingBlock` once everything bound to it is destroyed.
    /// @note Aborts via `VK_ASSERT` if `vmaAllocateMemory` fails (for example out of device memory).
    VmaAllocation AllocateAliasingBlock(const VkMemoryRequirements &requirements, VmaMemoryUsage nMemoryUsage);

    /// Bind an already-created buffer to a byte offset of an aliasing block.
    /// The offset must satisfy the buffer's own memory alignment, which is why the requirements are
    /// queried before the offsets are chosen.
    /// @param buffer  The unbound buffer to bind.
    /// @param block   The aliasing block, from `AllocateAliasingBlock`.
    /// @param nOffset Byte offset inside the block; zero binds its start.
    /// @note Aborts via `VK_ASSERT` if `vmaBindBufferMemory2` fails.
    void BindBufferToBlock(VkBuffer buffer, VmaAllocation block, VkDeviceSize nOffset);

    /// Bind an already-created image to a byte offset of an aliasing block.
    /// @param image   The unbound image to bind.
    /// @param block   The aliasing block, from `AllocateAliasingBlock`.
    /// @param nOffset Byte offset inside the block; zero binds its start.
    /// @note Aborts via `VK_ASSERT` if `vmaBindImageMemory2` fails.
    void BindImageToBlock(VkImage image, VmaAllocation block, VkDeviceSize nOffset);

    /// Free an aliasing block. Every resource bound to it must already be destroyed: memory is not
    /// released while something is still bound, and the validation layer says so.
    /// @param[in,out] block The block to free; left null on return. A null block is ignored.
    void FreeAliasingBlock(VmaAllocation &block);

    /// Create a buffer with no memory bound to it, for a caller that will bind it into a block itself.
    ///
    /// `AllocateBuffer` creates a buffer and its memory together, which is right for a resource that owns
    /// its memory. Aliasing needs the two separated: every member's size must be known before the offsets
    /// are chosen, and the memory is chosen after that. The buffer made here is destroyed by
    /// `vmaDestroyBuffer(allocator, buffer, VK_NULL_HANDLE)` - the call `FreeBuffer` already makes when
    /// the allocation is null - which is why a resource wrapping one needs no separate destructor.
    /// @param nSize              Buffer size in bytes.
    /// @param nBufferUsageFlags  Vulkan buffer usage flags.
    /// @param buffer             Receives the created, unbound buffer.
    /// @note Aborts via `VK_ASSERT` if `vkCreateBuffer` fails.
    void CreateUnboundBuffer(VkDeviceSize nSize, VkBufferUsageFlags nBufferUsageFlags, VkBuffer &buffer);

    /// Returns the size, alignment and memory types a block must offer for this buffer.
    /// @param buffer A buffer created by `CreateUnboundBuffer`.
    /// @return Its memory requirements, which is what a block has to satisfy for it.
    VkMemoryRequirements QueryBufferRequirements(VkBuffer buffer) const;

    /// Create an image with no memory bound to it, for a caller that will bind it into a block itself.
    ///
    /// The image counterpart of `CreateUnboundBuffer`, and for the same reason: aliasing needs the
    /// requirements of every member before it can choose any of their offsets. The returned image is
    /// destroyed by `vmaDestroyImage(allocator, image, VK_NULL_HANDLE)` - what `FreeImage` already does
    /// when the allocation is null - so a resource wrapping one needs no separate destructor.
    /// @param imageInfo Vulkan image create info.
    /// @param image     Receives the created, unbound image.
    /// @note Aborts via `VK_ASSERT` if `vkCreateImage` fails.
    void CreateUnboundImage(const VkImageCreateInfo &imageInfo, VkImage &image);

    /// Returns the size, alignment and memory types a block must offer for this image.
    /// @param image An image created by `CreateUnboundImage`.
    /// @return Its memory requirements, which is what a block has to satisfy for it.
    VkMemoryRequirements QueryImageRequirements(VkImage image) const;

private:
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    /// Shader-binding-table pool; created only when the device enabled the ray-tracing pipeline tier.
    VmaPool m_SBTPool = VK_NULL_HANDLE;
    /// Acceleration-structure pool, aligned to at least 256 bytes so a structure's device address meets the
    /// root-data and heap-descriptor alignment; created only when the device enabled the
    /// acceleration-structure tier.
    VmaPool m_BVHPool = VK_NULL_HANDLE;
};

}  // namespace Muyo
