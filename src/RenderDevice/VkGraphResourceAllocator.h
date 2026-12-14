/// @file
/// @brief The VMA-backed graph resources and the allocator that creates them (device layer).
#pragma once
#include <memory>
#include <string>

#include "RenderGraphResources.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace Muyo
{
/// A VMA-backed buffer owned by the graph but implemented by the device.
///
/// The graph holds it through `RenderGraph::IGraphBuffer`; the concrete class lives here because the
/// memory is the device's (`docs/RenderGraph-Library-Design.md` section 4, #272). `muyo_device` includes
/// the graph-owned interface header, not the other way round: the interface is pure virtual and
/// header-only, so this is an implementation edge with no link edge back to `muyo_rg`.
class VkGraphBuffer final : public RenderGraph::IGraphBuffer
{
public:
    /// Allocate the buffer and its memory.
    /// @param device    Device to allocate on and label.
    /// @param allocator Allocator that owns the memory.
    /// @param size      Size in bytes.
    /// @param usage     Vulkan buffer usage flags.
    /// @param memoryUsage Graph memory usage; mapped one-to-one to `VmaMemoryUsage`.
    /// @param name      Debug name; may be empty.
    /// @param pool      Allocation pool.
    /// @note Aborts via `VK_ASSERT` if the allocation fails.
    VkGraphBuffer(VkRenderDevice& device, VkMemoryAllocator& allocator, size_t size, VkBufferUsageFlags usage,
                  RenderGraph::GraphMemoryUsage memoryUsage, const std::string& name,
                  PoolType pool = PoolType::Default);
    /// Destroy the buffer and its memory.
    ~VkGraphBuffer() override;

    /// Owns Vulkan handles, so copying would double-destroy the buffer.
    VkGraphBuffer(const VkGraphBuffer&) = delete;
    /// See the copy constructor.
    VkGraphBuffer& operator=(const VkGraphBuffer&) = delete;

    /// Returns the handle of the Vulkan buffer this object owns.
    /// @return The Vulkan buffer handle.
    VkBuffer buffer() const override { return m_buffer; }
    /// Returns the size declared for the buffer's content, which is at most `GetCapacity`.
    /// @return The declared size in bytes.
    size_t GetSize() const override { return m_nSize; }
    /// Returns the size the buffer can hold without being reallocated.
    /// @return The allocated capacity in bytes.
    size_t GetCapacity() const override { return m_nCapacity; }
    /// Returns the usage flags the buffer was created with.
    /// @return The Vulkan usage flags.
    VkBufferUsageFlags GetBufferUsage() const override { return m_usage; }
    /// Returns the memory usage the buffer was created with.
    /// @return The memory usage.
    RenderGraph::GraphMemoryUsage GetMemoryUsage() const override { return m_memoryUsage; }
    /// Map the buffer's memory.
    /// @return A host pointer to its storage.
    void* Map() override;
    /// Release a mapping `Map` took.
    void Unmap() override;
    /// Upload content, growing the allocation when the request no longer fits.
    /// @param pData Source bytes, or `nullptr` to size the buffer without uploading.
    /// @param size  Byte count.
    void SetData(const void* pData, size_t size) override;
    /// Returns the kind of resource this object is, for the graph's switches on resource kind.
    /// @return `ResourceKind::BUFFER`.
    RenderGraph::ResourceKind GetResourceKind() const override { return RenderGraph::ResourceKind::BUFFER; }
    /// Returns the Vulkan object type, for debug labels and validation messages.
    /// @return `VK_OBJECT_TYPE_BUFFER`.
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_BUFFER; }
    /// Label the buffer for the validation layer and a capture tool.
    /// @param name Debug name to attach.
    void SetDebugName(const std::string& name) const override;

private:
    /// Allocate (or reallocate) this buffer's memory.
    /// @param size Bytes to allocate.
    void Allocate(size_t size);

    VkRenderDevice& m_device;                                 ///< Device the buffer belongs to.
    VkMemoryAllocator& m_allocator;                           ///< Allocator that owns the memory.
    VkBuffer m_buffer = VK_NULL_HANDLE;                       ///< The buffer.
    VmaAllocation m_allocation = VK_NULL_HANDLE;              ///< Its memory.
    size_t m_nSize = 0;                                       ///< Declared size in bytes.
    size_t m_nCapacity = 0;                                   ///< Allocated capacity in bytes.
    VkBufferUsageFlags m_usage = 0;                           ///< Vulkan usage flags.
    RenderGraph::GraphMemoryUsage m_memoryUsage = RenderGraph::GraphMemoryUsage::Unknown;  ///< Memory usage.
    PoolType m_pool = PoolType::Default;                      ///< Allocation pool.
    std::string m_name;                                       ///< Debug name.
    void* m_pMapped = nullptr;  ///< The host mapping `Map` returned, or null when unmapped.
};

/// A VMA-backed image owned by the graph but implemented by the device.
///
/// The image and its view are created together; the graph only ever reads the handles and the create
/// info out of it.
class VkGraphImage final : public RenderGraph::IGraphImage
{
public:
    /// Allocate the image, its memory and its view.
    /// @param device      Device to allocate on and label.
    /// @param allocator   Allocator that owns the memory.
    /// @param imageInfo   Image create info; copied, so the caller's object need not outlive the image.
    /// @param memoryUsage Graph memory usage; mapped one-to-one to `VmaMemoryUsage`.
    /// @param name        Debug name; may be empty.
    /// @note Aborts via `VK_ASSERT` if the memory allocation or `vkCreateImageView` fails.
    VkGraphImage(VkRenderDevice& device, VkMemoryAllocator& allocator, const VkImageCreateInfo& imageInfo,
                 RenderGraph::GraphMemoryUsage memoryUsage, const std::string& name);
    /// Destroy the view, the image and its memory.
    ~VkGraphImage() override;

    /// Owns Vulkan handles, so copying would double-destroy the image.
    VkGraphImage(const VkGraphImage&) = delete;
    /// See the copy constructor.
    VkGraphImage& operator=(const VkGraphImage&) = delete;

    /// Returns the handle of the Vulkan image this object owns.
    /// @return The Vulkan image handle.
    VkImage getImage() const override { return m_image; }
    /// Returns the 2D view created together with the image.
    /// @return The image's view.
    VkImageView getView() const override { return m_view; }
    /// Returns the create info of the view, which names the image and its full mip and layer range.
    /// @return The create-info used for the view.
    const VkImageViewCreateInfo& GetImageViewCreateInfo() const override { return m_imageViewInfo; }
    /// Returns the format the image was created with.
    /// @return The image's format.
    VkFormat GetImageFormat() const override { return m_imageInfo.format; }
    /// Returns the width and height the image was created with.
    /// @return The image's extent.
    VkExtent2D GetImageExtent() const override { return {m_imageInfo.extent.width, m_imageInfo.extent.height}; }
    /// Returns the usage flags from the image's create info.
    /// @return The usage flags the image was created with.
    VkImageUsageFlags GetImageUsage() const override { return m_imageInfo.usage; }
    /// Returns the mip level count the image was created with.
    /// @return The created mip level count.
    uint32_t GetImageMipCount() const override { return m_imageInfo.mipLevels; }
    /// Returns the array layer count the image was created with.
    /// @return The created array layer count.
    uint32_t GetImageLayerCount() const override { return m_imageInfo.arrayLayers; }
    /// Returns the kind of resource this object is, for the graph's switches on resource kind.
    /// @return `ResourceKind::IMAGE`.
    RenderGraph::ResourceKind GetResourceKind() const override { return RenderGraph::ResourceKind::IMAGE; }
    /// Returns the Vulkan object type, for debug labels and validation messages.
    /// @return `VK_OBJECT_TYPE_IMAGE`.
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_IMAGE; }
    /// Label the image for the validation layer and a capture tool.
    /// @param name Debug name to attach.
    void SetDebugName(const std::string& name) const override;

private:
    VkRenderDevice& m_device;         ///< Device the image belongs to.
    VkMemoryAllocator& m_allocator;   ///< Allocator that owns the memory.
    VkImageCreateInfo m_imageInfo{};  ///< The create info it was made with.
    VkImageViewCreateInfo m_imageViewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};  ///< The view create info.
    VkImage m_image = VK_NULL_HANDLE;                                                 ///< The image.
    VmaAllocation m_allocation = VK_NULL_HANDLE;                                      ///< Its memory.
    VkImageView m_view = VK_NULL_HANDLE;                                              ///< Its view.
    std::string m_name;                                                               ///< Debug name.
};

/// The VMA-backed implementation of the graph's resource allocator.
///
/// This is where the graph's resources really come from in this repository: one block of code that knows
/// about VMA, so `muyo_rg` itself does not. A consumer with another memory manager implements
/// `RenderGraph::IGraphResourceAllocator` instead.
///
/// The graph speaks `RenderGraph::GraphMemoryUsage`; this class maps each value one-to-one to the
/// `VmaMemoryUsage` of the same name (`Unknown` to `VMA_MEMORY_USAGE_UNKNOWN`, `GpuOnly` to
/// `VMA_MEMORY_USAGE_GPU_ONLY`, and so on through `AutoPreferHost`). The table is in
/// `docs/RenderGraph.md` ("Memory usage"). The mapping is mechanical rather than a widening of the
/// graph's contract: the graph still treats only `CpuToGpu` and `CpuOnly` as host-visible, so VMA's
/// `GPU_TO_CPU` - which does guarantee `HOST_VISIBLE` - is not accepted for a host write or a transient
/// upload. VMA's `Auto*` modes are accepted only where VMA has the resource's create info, so
/// `CreateBuffer`, `CreateImage` and `AllocateBuffer` pass them through while `AllocateAliasingBlock` -
/// generic memory with no create info - is rejected by VMA for an `Auto*` usage; a transient buffer with
/// an `Auto*` usage therefore aborts at `Build()` rather than failing as a named declaration error (#381).
class VkGraphResourceAllocator final : public RenderGraph::IGraphResourceAllocator
{
public:
    /// Stores the device every resource is created on and the allocator its memory comes from.
    /// @param device    Device resources are created on; must outlive this allocator.
    /// @param allocator Allocator that owns the memory; must outlive this allocator.
    VkGraphResourceAllocator(VkRenderDevice& device, VkMemoryAllocator& allocator);

    /// Creates a graph-owned buffer and the memory it owns.
    /// @param size        Buffer size in bytes.
    /// @param usage       Vulkan buffer usage flags.
    /// @param memoryUsage Graph memory usage; mapped one-to-one to `VmaMemoryUsage`.
    /// @param debugName   Name used for the Vulkan debug label; may be empty.
    /// @param pool        Allocation pool the buffer needs: `GraphBufferPool::ShaderBindingTable` selects the
    ///                   shader-binding-table pool and any other value the default path.
    /// @return A buffer and the memory it owns.
    /// @note Aborts via `VK_ASSERT` if the allocation fails.
    std::unique_ptr<RenderGraph::IGraphBuffer> CreateBuffer(size_t size, VkBufferUsageFlags usage,
                                                            RenderGraph::GraphMemoryUsage memoryUsage,
                                                            const std::string& debugName,
                                                            RenderGraph::GraphBufferPool pool) override;
    /// Creates a graph-owned image together with its memory and a 2D view of it.
    /// @param imageInfo   Image create info; copied, so the caller's object need not outlive the image.
    /// @param memoryUsage Graph memory usage; mapped one-to-one to `VmaMemoryUsage`.
    /// @param debugName   Name used for the Vulkan debug label; may be empty.
    /// @return An image, its memory and its view.
    /// @note Aborts via `VK_ASSERT` if the allocation or view creation fails.
    std::unique_ptr<RenderGraph::IGraphImage> CreateImage(const VkImageCreateInfo& imageInfo,
                                                          RenderGraph::GraphMemoryUsage memoryUsage,
                                                          const std::string& debugName) override;
    /// Creates a buffer with no memory bound to it, for the graph to bind into an aliasing block itself.
    /// @param size  Buffer size in bytes.
    /// @param usage Vulkan buffer usage flags.
    /// @return An unbound buffer.
    VkBuffer CreateUnboundBuffer(VkDeviceSize size, VkBufferUsageFlags usage) override;
    /// Destroy an unbound buffer.
    /// @param buffer The buffer to destroy; a null handle is ignored.
    void DestroyUnboundBuffer(VkBuffer buffer) override;
    /// Returns the memory requirements of a buffer, which is what an aliasing block has to satisfy for it.
    /// @param buffer An unbound buffer.
    /// @return Its memory requirements.
    VkMemoryRequirements QueryBufferRequirements(VkBuffer buffer) const override;
    /// Creates an image with no memory bound to it, for the graph to bind into an aliasing block itself.
    /// @param imageInfo Image create info of the image to create.
    /// @return An unbound image.
    VkImage CreateUnboundImage(const VkImageCreateInfo& imageInfo) override;
    /// Destroy an unbound image.
    /// @param image The image to destroy; a null handle is ignored.
    void DestroyUnboundImage(VkImage image) override;
    /// Returns the memory requirements of an image, which is what an aliasing block has to satisfy for it.
    /// @param image An unbound image.
    /// @return Its memory requirements.
    VkMemoryRequirements QueryImageRequirements(VkImage image) const override;
    /// Allocates memory with no resource bound to it, for the graph to bind aliased resources into.
    /// @param requirements Combined requirements of everything that will alias the block: the largest size and
    ///                    alignment, and the `memoryTypeBits` they share.
    /// @param memoryUsage  Graph memory usage; mapped one-to-one to `VmaMemoryUsage`. VMA's `Auto*` modes
    ///                     are not valid for a block: VMA requires the resource's create info, which a
    ///                     block does not have, so they assert in a debug build and fail the allocation
    ///                     (aborting via `VK_ASSERT`) in a release build (#381).
    /// @return An aliasing block. Free it with `FreeAliasingBlock` once everything bound to it is destroyed.
    /// @note Aborts via `VK_ASSERT` if `vmaAllocateMemory` fails.
    RenderGraph::GraphMemoryBlock AllocateAliasingBlock(const VkMemoryRequirements& requirements,
                                                        RenderGraph::GraphMemoryUsage memoryUsage) override;
    /// Bind a buffer into an aliasing block.
    /// @param buffer The unbound buffer to bind.
    /// @param block  The aliasing block, from `AllocateAliasingBlock`.
    /// @param offset Byte offset into the block; zero binds its start. It must satisfy the buffer's own
    ///               memory alignment.
    void BindBufferToBlock(VkBuffer buffer, RenderGraph::GraphMemoryBlock block, VkDeviceSize offset) override;
    /// Bind an image into an aliasing block.
    /// @param image  The unbound image to bind.
    /// @param block  The aliasing block, from `AllocateAliasingBlock`.
    /// @param offset Byte offset into the block; zero binds its start. It must satisfy the image's own
    ///               memory alignment.
    void BindImageToBlock(VkImage image, RenderGraph::GraphMemoryBlock block, VkDeviceSize offset) override;
    /// Free an aliasing block. Every resource bound to it must already be destroyed.
    /// @param block The block to free.
    void FreeAliasingBlock(RenderGraph::GraphMemoryBlock block) override;
    /// Allocate a buffer and the memory it owns.
    /// @param size        Size in bytes.
    /// @param usage       Vulkan buffer usage flags.
    /// @param memoryUsage Graph memory usage; mapped one-to-one to `VmaMemoryUsage`.
    /// @param[out] buffer Receives the buffer.
    /// @param[out] memory Receives the block owning its memory.
    /// @note Aborts via `VK_ASSERT` if the allocation fails.
    void AllocateBuffer(size_t size, VkBufferUsageFlags usage, RenderGraph::GraphMemoryUsage memoryUsage,
                        VkBuffer& buffer, RenderGraph::GraphMemoryBlock& memory) override;
    /// Free a buffer and its memory. Both arguments are left null on return.
    /// @param[in,out] buffer The buffer to destroy; left null on return.
    /// @param[in,out] memory The block that owns its memory; left null on return.
    void FreeBuffer(VkBuffer& buffer, RenderGraph::GraphMemoryBlock& memory) override;
    /// Map a block.
    /// @param block  Block to map.
    /// @param offset Byte offset inside the block; zero maps its start.
    /// @return A host pointer to the requested bytes.
    void* MapMemory(RenderGraph::GraphMemoryBlock block, VkDeviceSize offset) override;
    /// Unmap a block.
    /// @param block The mapped block.
    void UnmapMemory(RenderGraph::GraphMemoryBlock block) override;
    /// Creates an image view on the allocator's device.
    /// @param createInfo View create info.
    /// @return A new image view.
    /// @note Aborts via `VK_ASSERT` if `vkCreateImageView` fails.
    VkImageView CreateImageView(const VkImageViewCreateInfo& createInfo) override;
    /// Destroy an image view.
    /// @param view View to destroy; a null handle is ignored.
    void DestroyImageView(VkImageView view) override;

private:
    VkRenderDevice& m_device;        ///< Device resources are created on.
    VkMemoryAllocator& m_allocator;  ///< Allocator that owns the memory.
};

/// Create the device's graph resource allocator for `device`.
///
/// The convenience the graph's `RenderGraphBuilder(VkRenderDevice*)` constructor and the in-tree hosts
/// use. A consumer that keeps its own `VkMemoryAllocator` should construct `VkGraphResourceAllocator`
/// directly instead. Its memory comes from the allocator `GetMemoryAllocator` returns.
/// @param device Device to allocate on.
/// @return The allocator, owned by the caller.
/// @throws std::runtime_error if `device` is null.
std::unique_ptr<RenderGraph::IGraphResourceAllocator> CreateVkGraphResourceAllocator(VkRenderDevice* device);
}  // namespace Muyo
