#pragma once
/// @file
/// @brief The allocator interface the graph owns and the device implements: graph buffers, images,
///        acceleration structures and aliasing memory blocks (RenderGraph).

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "RenderGraphNodeResource.h"

namespace Muyo::RenderGraph
{
/// The byte alignment an acceleration structure's device address must satisfy.
///
/// The graph passes an acceleration structure to a shader as a root-data device address converted by
/// `OpConvertUToAccelerationStructureKHR`, and the same address is what a heap acceleration-structure
/// descriptor carries; both require a 256-byte-aligned structure address. The address must therefore be
/// created at a 256-byte-aligned `VkAccelerationStructureCreateInfoKHR::offset` from a buffer whose base
/// address is 256-byte aligned. The device allocator's `PoolType::BVH` pool enforces this bound for the
/// buffers it allocates, and the graph validates every imported structure's device address against it at
/// import and before every use (M5, #399; M6, #400).
inline constexpr VkDeviceAddress kAccelerationStructureAlignment = 256;

/// The backing-buffer usage flags an imported acceleration structure must carry.
///
/// A `VkAccelerationStructureCreateInfoKHR` requires its buffer to carry
/// `VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR`, and the graph's root-data path needs the
/// structure's device address, which requires `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`. The graph checks
/// both bits on `IGraphAccelerationStructure::GetBackingBufferUsage()` at import and before every use, so a
/// structure created in a buffer without them is a named error rather than a validation failure at build
/// time (M6, #400).
inline constexpr VkBufferUsageFlags kAccelerationStructureBackingBufferUsage =
    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

/// Reports whether a format can be a depth or stencil attachment with optimal tiling.
/// @param physicalDevice Physical device to ask.
/// @param format         Image format.
/// @return True when the format supports an optimal-tiling depth/stencil attachment.
///
/// Device-level format facts used to be reachable only through the consumer's resource manager, which is
/// one of the things that kept the graph on that header. They take the physical device as an argument so
/// the graph's own image paths and the consumer's agree on one implementation.
inline bool FormatSupportsOptimalTilingDepthAttachment(VkPhysicalDevice physicalDevice, VkFormat format)
{
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(physicalDevice, format, &properties);
    return (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0U;
}

/// Reports whether a format can be a colour attachment with optimal tiling.
/// @param physicalDevice Physical device to ask.
/// @param format         Image format.
/// @return True when the format supports an optimal-tiling colour attachment.
inline bool FormatSupportsOptimalTilingColorAttachment(VkPhysicalDevice physicalDevice, VkFormat format)
{
    VkFormatProperties properties{};
    vkGetPhysicalDeviceFormatProperties(physicalDevice, format, &properties);
    return (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0U;
}

/// Returns the number of samples a Vulkan sample-count bit names.
/// @param sampleCount A Vulkan sample-count bit.
/// @return The number of samples that bit names, or 0 when it is not one of the seven single-bit counts.
inline uint8_t SampleCountValue(VkSampleCountFlagBits sampleCount)
{
    switch (sampleCount)
    {
        case VK_SAMPLE_COUNT_1_BIT:
            return 1;
        case VK_SAMPLE_COUNT_2_BIT:
            return 2;
        case VK_SAMPLE_COUNT_4_BIT:
            return 4;
        case VK_SAMPLE_COUNT_8_BIT:
            return 8;
        case VK_SAMPLE_COUNT_16_BIT:
            return 16;
        case VK_SAMPLE_COUNT_32_BIT:
            return 32;
        case VK_SAMPLE_COUNT_64_BIT:
            return 64;
        case VK_SAMPLE_COUNT_FLAG_BITS_MAX_ENUM:
            return 0;
    }
    return 0;
}

/// Reports whether a value names one of Vulkan's seven sample counts.
/// @param sampleCount The value to check.
/// @return True when `sampleCount` is one of `VK_SAMPLE_COUNT_1_BIT` through `VK_SAMPLE_COUNT_64_BIT`; false
///         for zero, a multi-bit mask or any value outside the enumeration.
inline bool IsValidSampleCount(VkSampleCountFlagBits sampleCount) { return SampleCountValue(sampleCount) != 0; }

/// Returns the diagnostic spelling of a Vulkan sample-count bit.
/// @param sampleCount A Vulkan sample-count bit.
/// @return The spelling used in diagnostics, for example `VK_SAMPLE_COUNT_4_BIT`; an invalid value is named
///         as such rather than printed as a number.
inline const char* NameOfSampleCount(VkSampleCountFlagBits sampleCount)
{
    switch (sampleCount)
    {
        case VK_SAMPLE_COUNT_1_BIT:
            return "VK_SAMPLE_COUNT_1_BIT";
        case VK_SAMPLE_COUNT_2_BIT:
            return "VK_SAMPLE_COUNT_2_BIT";
        case VK_SAMPLE_COUNT_4_BIT:
            return "VK_SAMPLE_COUNT_4_BIT";
        case VK_SAMPLE_COUNT_8_BIT:
            return "VK_SAMPLE_COUNT_8_BIT";
        case VK_SAMPLE_COUNT_16_BIT:
            return "VK_SAMPLE_COUNT_16_BIT";
        case VK_SAMPLE_COUNT_32_BIT:
            return "VK_SAMPLE_COUNT_32_BIT";
        case VK_SAMPLE_COUNT_64_BIT:
            return "VK_SAMPLE_COUNT_64_BIT";
        case VK_SAMPLE_COUNT_FLAG_BITS_MAX_ENUM:
            break;
    }
    return "(invalid VkSampleCountFlagBits)";
}

/// Query the sample counts a 2D optimal-tiling image format supports for a usage.
/// @param physicalDevice Physical device to ask.
/// @param format         Image format.
/// @param usage          Image usage flags the image would be created with.
/// @return The `VkImageFormatProperties::sampleCounts` mask for that format/usage combination, or 0 when the
///         combination is unsupported or the query fails. A 1x-only combination reports
///         `VK_SAMPLE_COUNT_1_BIT`.
inline VkSampleCountFlags QueryOptimalTilingImageSampleCounts(VkPhysicalDevice physicalDevice, VkFormat format,
                                                              VkImageUsageFlags usage)
{
    VkPhysicalDeviceImageFormatInfo2 formatInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
    formatInfo.format = format;
    formatInfo.type = VK_IMAGE_TYPE_2D;
    formatInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    formatInfo.usage = usage;
    formatInfo.flags = 0;
    VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    if (vkGetPhysicalDeviceImageFormatProperties2(physicalDevice, &formatInfo, &properties) != VK_SUCCESS)
    {
        return 0;
    }
    return properties.imageFormatProperties.sampleCounts;
}

/// The usage flags an image of this format is created with, before the caller's own are added.
///
/// A shared function rather than a line inside one allocator because two paths create images: the consumer's
/// resource manager and the graph allocating a transient unbound so it can be bound into a shared block.
/// If those two disagreed about the usage flags, the same declaration would produce two different create
/// infos - which is exactly what the graph's aliasing classes assume cannot happen, since they key an
/// image on its create info.
///
/// @param physicalDevice        Physical device the format is queried against.
/// @param format                Image format.
/// @param additionalUsageFlags  Usage flags the caller asked for.
/// @return The flags to create the image with.
inline VkImageUsageFlags EffectiveImageUsageFlags(VkPhysicalDevice physicalDevice, VkFormat format,
                                                  VkImageUsageFlags additionalUsageFlags)
{
    const bool isColorAttachment = FormatSupportsOptimalTilingColorAttachment(physicalDevice, format) &&
                                   !FormatSupportsOptimalTilingDepthAttachment(physicalDevice, format);
    return additionalUsageFlags |
           (isColorAttachment ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT
                              : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
}

/// The view type a graph-owned whole-image view of a 2D image uses.
///
/// Vulkan requires a `VK_IMAGE_VIEW_TYPE_2D` view to have `subresourceRange.layerCount == 1`
/// (`VUID-VkImageViewCreateInfo-imageViewType-04973`), so a 2D image with more than one array layer needs a
/// 2D-array view. Graph-owned images are created as `VK_IMAGE_TYPE_2D` without
/// `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`, so a six-layer image is a 2D array rather than a cube.
///
/// @param arrayLayers Array layer count of the image; at least 1.
/// @return `VK_IMAGE_VIEW_TYPE_2D_ARRAY` when `arrayLayers` is greater than 1; otherwise
///         `VK_IMAGE_VIEW_TYPE_2D`.
inline VkImageViewType ImageViewTypeForArrayLayers(uint32_t arrayLayers)
{
    return arrayLayers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
}

/// An opaque handle to memory the injected allocator owns.
///
/// The graph plans aliasing - which resources share a block and at what offsets - but it does not own the
/// memory. A block therefore crosses the boundary as this handle rather than as an allocator type, and the
/// concrete allocator is the only thing that interprets `pImpl`. Together with `GraphMemoryUsage`, this
/// keeps `IGraphResourceAllocator` implementable without including an allocator header such as
/// `vk_mem_alloc.h` (#293).
struct GraphMemoryBlock
{
    void* pImpl = nullptr;  ///< Allocator-private identity; null means "no block".
    /// Reports whether this handle names no block.
    /// @return True when this handle names no block.
    bool IsNull() const { return pImpl == nullptr; }
};

/// The kind of memory a graph resource or aliasing block is allocated from.
///
/// A graph-owned vocabulary rather than VMA's memory-usage enum, so the graph's public headers can be
/// included and `IGraphResourceAllocator` implemented without `vk_mem_alloc.h` (#293). The VMA-backed
/// `VkGraphResourceAllocator` maps each value one-to-one to the VMA usage of the same name; the table is
/// in `docs/RenderDevice.md` ("Graph resources"). A custom allocator decides what each value means for its
/// own memory manager. The values are:
///
/// - `Unknown`: no intended usage; the allocator chooses from the rest of the declaration.
/// - `GpuOnly`: device-local memory, not intended to be mapped by the host.
/// - `CpuOnly`: host-visible, host-coherent memory; one of the graph's two host-visible usages.
/// - `CpuToGpu`: host-visible memory preferring device-local; the graph's other host-visible usage.
/// - `GpuToCpu`: memory intended for host reads, preferring host-cached; not one of the graph's
///   host-visible usages.
/// - `CpuCopy`: memory intended for copies, not preferring device-local; not one of the graph's
///   host-visible usages.
/// - `GpuLazilyAllocated`: lazily allocated device memory for transient attachments.
/// - `Auto`: the allocator picks the best memory type for the resource.
/// - `AutoPreferDevice`: like `Auto`, preferring device-local memory.
/// - `AutoPreferHost`: like `Auto`, preferring host-visible memory; not a host-visibility promise.
///
/// `Unknown` is the default when a declaration states no usage. The graph's host-visible promise is the
/// two-value set `CpuToGpu` and `CpuOnly`: a `ResourceIOType::HOST_WRITE` on a declared buffer with any
/// other value is rejected when the node is added (throwing `std::runtime_error`), and a transient buffer
/// with no `TRANSFER_DST` usage bit throws from `SetData()` unless its usage is one of those two. No other
/// value carries that promise regardless of what an allocator maps it to: the VMA-backed allocator maps
/// `GpuToCpu` to a mode that guarantees `HOST_VISIBLE` memory and `CpuCopy` to one that does not prefer
/// device-local memory, yet the graph still does not treat either as host-visible.
///
/// Failure modes belong to the allocator implementation. The VMA-backed allocator aborts via `VK_ASSERT`
/// when an allocation fails; `GpuLazilyAllocated` needs a lazily allocated memory type to exist on the
/// device, and VMA's `Auto*` modes are accepted only where the allocator has the resource's create info:
/// the graph-owned aliasing path (`AllocateAliasingBlock`) does not have one, so `AddResource` rejects an
/// `Auto*` usage on a transient buffer by name (#381) while `CreateBuffer`, `CreateImage` and
/// `AllocateBuffer` still pass `Auto*` through to VMA.
enum class GraphMemoryUsage : uint8_t
{
    Unknown,             ///< No intended usage; the allocator chooses from the rest of the declaration.
    GpuOnly,             ///< Device-local memory, not intended to be mapped by the host.
    CpuOnly,             ///< Host-visible, host-coherent memory; one of the graph's two host-visible usages.
    CpuToGpu,            ///< Host-visible memory preferring device-local; the graph's other host-visible usage.
    GpuToCpu,            ///< Memory intended for host reads, preferring host-cached; not graph host-visible.
    CpuCopy,             ///< Memory intended for copies, not preferring device-local; not graph host-visible.
    GpuLazilyAllocated,  ///< Lazily allocated device memory for transient attachments.
    Auto,                ///< The allocator picks the best memory type for the resource.
    AutoPreferDevice,    ///< Like `Auto`, preferring device-local memory.
    AutoPreferHost,      ///< Like `Auto`, preferring host-visible memory; not a host-visibility promise.
};

/// The one thing every resource answers: what kind of Vulkan object it is.
///
/// The graph's barrier, descriptor and binding paths switch on `GetResourceKind()` instead of casting to
/// a concrete consumer class. The kind is a property of the resource rather than of its C++ type, which is
/// what lets an imported consumer resource and a graph-owned transient be handled by the same code.
class IGraphResource
{
public:
    /// Destroy the resource. A consumer-owned resource is destroyed by its owner, not by the graph.
    virtual ~IGraphResource() = default;
    /// The concrete kind of resource behind this interface.
    /// @return The concrete Vulkan object kind behind this resource.
    virtual ResourceKind GetResourceKind() const = 0;
    /// The Vulkan object type, for debug labels and validation messages.
    /// @return The Vulkan object type, for debug labels and validation messages.
    virtual VkObjectType GetVkObjectType() const = 0;
    /// Labels the Vulkan object for the validation layer and a capture tool.
    /// @param name Debug name to attach to the Vulkan object.
    virtual void SetDebugName(const std::string& name) const = 0;
};

/// A buffer the graph can address, look at and map without knowing whose class it is.
///
/// Implemented by the graph's own transients, by the device's VMA-backed resources
/// (`VkGraphResourceAllocator`) and by the consumer's `BufferResource`, so an imported buffer and a
/// graph-allocated one are the same thing to the barrier, descriptor and binding paths. This is what
/// replaces the graph's old cast to the consumer's concrete buffer class: the graph asks a resource what
/// it is instead of asking whether it is one particular consumer class.
class IGraphBuffer : public IGraphResource
{
public:
    /// The Vulkan buffer handle, or `VK_NULL_HANDLE` before one has been adopted.
    /// @return The Vulkan buffer handle, or `VK_NULL_HANDLE` before one has been adopted.
    virtual VkBuffer buffer() const = 0;
    /// The size the buffer was declared with, in bytes.
    /// @return The declared size in bytes.
    virtual size_t GetSize() const = 0;
    /// The allocated capacity in bytes, which is at least `GetSize()`.
    /// @return The allocated capacity in bytes, which is at least `GetSize()`.
    virtual size_t GetCapacity() const = 0;
    /// The Vulkan usage flags the buffer was created with.
    /// @return The Vulkan usage flags the buffer was created with.
    virtual VkBufferUsageFlags GetBufferUsage() const = 0;
    /// The memory usage the buffer was created with.
    /// @return The memory usage the buffer was created with.
    virtual GraphMemoryUsage GetMemoryUsage() const = 0;
    /// Map this resource's memory on the host.
    /// @return A host pointer to the start of its storage, or nullptr when it has none.
    virtual void* Map() = 0;
    /// Release a mapping `Map` took.
    virtual void Unmap() = 0;
    /// Upload content into this buffer.
    /// @param pData Source bytes, or `nullptr` to size the buffer without uploading.
    /// @param size  Byte count, at most the storage the resource has.
    virtual void SetData(const void* pData, size_t size) = 0;
};

/// An image the graph can barrier, describe and bind without knowing whose class it is.
///
/// The image counterpart of `IGraphBuffer`, and the reason the graph no longer casts to the consumer's
/// `ImageResource`: an imported swapchain image, a consumer render target and a graph transient all answer
/// these questions.
class IGraphImage : public IGraphResource
{
public:
    /// The Vulkan image handle.
    /// @return The Vulkan image handle.
    virtual VkImage getImage() const = 0;
    /// The image's whole-image view, as an attachment use without an `imageRange` attaches it.
    ///
    /// A sampled or storage use with a partial `imageRange` does not use this handle: the graph derives a
    /// per-use view create info from `GetImageViewCreateInfo` for the descriptor, and a graph-owned rendered
    /// attachment with a partial range gets a view created through `IGraphResourceAllocator::CreateImageView`.
    /// @return The image's whole-image view.
    virtual VkImageView getView() const = 0;
    /// The create info of the whole-image view, as the descriptor-heap and per-use view paths read it.
    ///
    /// The graph narrows `subresourceRange` and chooses `viewType` from this description when a use declares
    /// an `imageRange`; the view must therefore be a 2D or 2D-array view for a partial range to be usable.
    /// @return The create-info used for the whole-image view.
    virtual const VkImageViewCreateInfo& GetImageViewCreateInfo() const = 0;
    /// The image's format.
    /// @return The image's format.
    virtual VkFormat GetImageFormat() const = 0;
    /// The image's extent.
    /// @return The image's extent.
    virtual VkExtent2D GetImageExtent() const = 0;
    /// The usage flags the image was created with.
    /// @return The usage flags the image was created with.
    virtual VkImageUsageFlags GetImageUsage() const = 0;
    /// The mip level count the image was created with.
    /// @return The created mip level count.
    virtual uint32_t GetImageMipCount() const = 0;
    /// The array layer count the image was created with.
    /// @return The created array layer count.
    virtual uint32_t GetImageLayerCount() const = 0;
    /// The sample count the image was created with.
    /// @return The created sample count.
    virtual VkSampleCountFlagBits GetImageSampleCount() const = 0;
};

/// An acceleration structure the graph can barrier and hand to a shader through root data.
///
/// The graph binds an acceleration structure by **device address in root data**, not through a
/// descriptor-heap slot (M5, #399): a node reads `GetDeviceAddress()` through
/// `RenderGraphNodeContext::GetAccelerationStructureAddress()` and puts it in `PushData` or an
/// `AllocateRoot` slice, and the shader converts it with `OpConvertUToAccelerationStructureKHR`. That
/// representation does not depend on the implementation's acceleration-structure descriptor width.
///
/// A `vkCmdPipelineBarrier2` has no barrier type for an acceleration structure, so a queue-family handover
/// is expressed as a buffer barrier on `GetBackingBuffer()`. That is why the interface exposes the backing
/// buffer and not only the structure handle.
///
/// The imported structure must be created from a backing buffer with
/// `VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR` and
/// `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`, with a 256-byte-aligned offset, so its handle, backing
/// buffer and device address are all present and aligned. `ImportResource()` validates an acceleration
/// structure's handle, backing buffer, device address and backing-buffer usage bits by name when it is
/// imported; `Build()`, `Execute()` and `GetAccelerationStructureAddress()` re-check them, so a structure
/// re-pointed or mutated after import is still rejected before a barrier or shader can use it.
///
/// Acceleration structures are **host-owned** in the phase-3 contract (M6, #400): the graph allocates,
/// creates, builds, refits and compacts none of them. A host imports each structure it wants the graph to
/// barrier, hand over or track, records build and refit commands in its node callbacks, and owns the
/// geometry, instance, scratch and backing buffers. An in-place refit
/// (`VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR`) keeps the structure and its address; a recreated structure must
/// be re-imported because the graph keeps the imported object, not a cached address. The graph rejects building or
/// overwriting a structure that an in-flight execution of the same builder is using, so rebuilds are double-buffered
/// with two imports or serialized with `inFlightCount = 1`. Re-importing a handle bound to an acceleration structure
/// with a resource of another kind is rejected. Full graph-owned acceleration structures remain a P2 follow-up
/// (#400).
class IGraphAccelerationStructure : public IGraphResource
{
public:
    /// The acceleration-structure handle.
    /// @return The structure handle.
    virtual const VkAccelerationStructureKHR& GetAccelerationStructure() const = 0;
    /// The device address of the structure, as a root-data shader reference and a descriptor heap take it.
    /// @return The device address used to reference the structure from a shader or a descriptor heap.
    virtual VkDeviceAddress GetDeviceAddress() const = 0;
    /// The buffer the structure's memory lives in; the graph barriers and hands over this buffer.
    /// @return The buffer the structure's memory lives in.
    virtual VkBuffer GetBackingBuffer() const = 0;
    /// The Vulkan usage flags the backing buffer was created with.
    ///
    /// The graph checks that the flags include `kAccelerationStructureBackingBufferUsage`
    /// (`VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR` and
    /// `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`) when the structure is imported and before every use.
    /// The host also owns the geometry and instance buffers a build reads
    /// (`VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR` and
    /// `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`); the graph never sees those buffers.
    /// @return The usage flags the structure's backing buffer was created with.
    virtual VkBufferUsageFlags GetBackingBufferUsage() const = 0;
};

/// Which allocation pool a buffer belongs to.
///
/// A graph-owned enum rather than the device allocator's `PoolType`, so the graph can ask for the
/// shader-binding-table alignment without including a device header. VMA's SBT pool exists because a
/// shader binding table's device address must meet `shaderGroupBaseAlignment`; the caller states the
/// intent and the implementation maps it.
enum class GraphBufferPool : uint8_t
{
    Default,            ///< VMA's default allocation path.
    ShaderBindingTable  ///< Aligned for ray-tracing shader groups.
};

/// What the graph needs from a resource allocator, and nothing more.
///
/// The graph owns the **policy** - transient lifetimes, aliasing, which resource is reused - and receives
/// the **mechanism** as this interface. `muyo_device`'s `VkGraphResourceAllocator` is the VMA-backed
/// implementation; a consumer with its own memory manager implements the same interface instead
/// (`docs/RenderGraph-Library-Design.md` section 4).
///
/// Every method is on the allocator rather than on the resource because the graph's transients create a
/// resource *unbound*, query its requirements, decide the aliasing offsets and only then bind it. A helper
/// that allocated resource and memory together could not do that.
class IGraphResourceAllocator
{
public:
    /// Destroy the allocator. Resources it created must already be destroyed.
    virtual ~IGraphResourceAllocator() = default;

    // ── Owned resources ──────────────────────────────────────────────────────
    /// Create a buffer and the memory it owns.
    /// @param size        Buffer size in bytes.
    /// @param usage       Vulkan buffer usage flags.
    /// @param memoryUsage Intended memory usage (`GraphMemoryUsage`).
    /// @param debugName   Name used for the Vulkan debug label; may be empty.
    /// @param pool        Allocation pool the buffer needs.
    /// @return The buffer, owned by the caller.
    virtual std::unique_ptr<IGraphBuffer> CreateBuffer(size_t size, VkBufferUsageFlags usage,
                                                       GraphMemoryUsage memoryUsage, const std::string& debugName,
                                                       GraphBufferPool pool = GraphBufferPool::Default) = 0;
    /// Create an image and the memory it owns.
    /// @param imageInfo   Image create info, without a memory binding.
    /// @param memoryUsage Intended memory usage (`GraphMemoryUsage`).
    /// @param debugName   Name used for the Vulkan debug label; may be empty.
    /// @return The image, owned by the caller.
    virtual std::unique_ptr<IGraphImage> CreateImage(const VkImageCreateInfo& imageInfo, GraphMemoryUsage memoryUsage,
                                                     const std::string& debugName) = 0;

    // ── Aliasing ─────────────────────────────────────────────────────────────
    /// Create a buffer with no memory bound to it.
    /// @param size  Buffer size in bytes.
    /// @param usage Vulkan buffer usage flags.
    /// @return The unbound buffer. Destroy it with `DestroyUnboundBuffer`.
    virtual VkBuffer CreateUnboundBuffer(VkDeviceSize size, VkBufferUsageFlags usage) = 0;
    /// Destroy a buffer created by `CreateUnboundBuffer`; its memory belongs to a block.
    /// @param buffer Buffer to destroy.
    virtual void DestroyUnboundBuffer(VkBuffer buffer) = 0;
    /// Queries the memory requirements of an unbound buffer.
    /// @param buffer A buffer created by `CreateUnboundBuffer`.
    /// @return Its memory requirements.
    virtual VkMemoryRequirements QueryBufferRequirements(VkBuffer buffer) const = 0;
    /// Create an image with no memory bound to it.
    /// @param imageInfo Image create info.
    /// @return The unbound image. Destroy it with `DestroyUnboundImage`.
    virtual VkImage CreateUnboundImage(const VkImageCreateInfo& imageInfo) = 0;
    /// Destroy an image created by `CreateUnboundImage`; its memory belongs to a block.
    /// @param image Image to destroy.
    virtual void DestroyUnboundImage(VkImage image) = 0;
    /// Queries the memory requirements of an unbound image.
    /// @param image An image created by `CreateUnboundImage`.
    /// @return Its memory requirements.
    virtual VkMemoryRequirements QueryImageRequirements(VkImage image) const = 0;
    /// Allocate memory with no resource bound to it.
    /// @param requirements Combined requirements of everything that will alias this block.
    /// @param memoryUsage  Intended usage of the block (`GraphMemoryUsage`).
    /// @return The block. Free it with `FreeAliasingBlock` once everything bound to it is destroyed.
    virtual GraphMemoryBlock AllocateAliasingBlock(const VkMemoryRequirements& requirements,
                                                   GraphMemoryUsage memoryUsage) = 0;
    /// Bind an already-created buffer to a byte offset of an aliasing block.
    /// @param buffer Buffer to bind.
    /// @param block  The block.
    /// @param offset Byte offset inside the block.
    virtual void BindBufferToBlock(VkBuffer buffer, GraphMemoryBlock block, VkDeviceSize offset) = 0;
    /// Bind an already-created image to a byte offset of an aliasing block.
    /// @param image  Image to bind.
    /// @param block  The block.
    /// @param offset Byte offset inside the block.
    virtual void BindImageToBlock(VkImage image, GraphMemoryBlock block, VkDeviceSize offset) = 0;
    /// Free an aliasing block. Every resource bound to it must already be destroyed.
    /// @param[in,out] block The block to free; left null on return. A null block is ignored.
    virtual void FreeAliasingBlock(GraphMemoryBlock& block) = 0;

    // ── Owned memory for the graph's root arenas ─────────────────────────────
    /// Allocate a buffer and the memory it owns, through out-parameters.
    /// @param size        Size in bytes.
    /// @param usage       Vulkan buffer usage flags.
    /// @param memoryUsage Intended memory usage (`GraphMemoryUsage`).
    /// @param[out] buffer Receives the buffer.
    /// @param[out] memory Receives the block owning its memory.
    virtual void AllocateBuffer(size_t size, VkBufferUsageFlags usage, GraphMemoryUsage memoryUsage, VkBuffer& buffer,
                                GraphMemoryBlock& memory) = 0;
    /// Free a buffer and its memory.
    /// @param[in,out] buffer Buffer to destroy; left null on return.
    /// @param[in,out] memory Memory to free; left null on return.
    virtual void FreeBuffer(VkBuffer& buffer, GraphMemoryBlock& memory) = 0;
    /// Maps a block on the host.
    /// @param block  Block to map.
    /// @param offset Byte offset inside the block; zero maps its start.
    /// @return A host pointer to the requested bytes.
    virtual void* MapMemory(GraphMemoryBlock block, VkDeviceSize offset = 0) = 0;
    /// Release a mapping taken by `MapMemory`.
    /// @param block The mapped block.
    virtual void UnmapMemory(GraphMemoryBlock block) = 0;

    // ── Views ────────────────────────────────────────────────────────────────
    /// Create an image view.
    /// @param createInfo View create info.
    /// @return The view.
    virtual VkImageView CreateImageView(const VkImageViewCreateInfo& createInfo) = 0;
    /// Destroy a view created by `CreateImageView`.
    /// @param view View to destroy.
    virtual void DestroyImageView(VkImageView view) = 0;
};
}  // namespace Muyo::RenderGraph
