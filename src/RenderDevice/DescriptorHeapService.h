/// @file
/// @brief `DescriptorSlot` and `DescriptorHeapService`: descriptor heap allocation, writes and
///        lifetime (device layer).
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <vector>

namespace Muyo
{
class VkRenderDevice;

/// Identifies one descriptor in a heap region.
///
/// The generation is checked by `IndexOf` so a slot retired and reused cannot be read through a stale
/// handle in debug (and, cheaply enough, in release too). `index` is the value a shader uses with
/// `.Handle(uint2(index, 0))`; it is the byte offset divided by the region's shader-visible stride.
struct DescriptorSlot
{
    uint32_t index = 0;       ///< Shader-visible descriptor index within `region`.
    uint32_t generation = 0;  ///< Bumped whenever the slot is reused; `IndexOf` rejects a stale value.
    uint32_t region = 0;      ///< Region id the index belongs to; a slot is only valid in its own region.
    uint32_t ring = 0;        ///< Execution slot that owns a ring allocation; unused for static slots.
    bool bRing = false;       ///< True when the slot is released by the execution reset rather than `Release`.
};

/// Descriptor heap allocation, writes and lifetime (B1a).
///
/// One resource heap and one sampler heap, split into typed regions: images and texel buffers in the
/// image-sized region, buffers in the buffer-sized region, acceleration structures in their own
/// per-type region, and samplers in the sampler heap. Each region has a static free-list and a ring per
/// in-flight execution. The service writes through host staging and copies the staging buffer into the
/// device-local heaps in `Upload`, then binds both heaps in `Bind`.
///
/// It deliberately knows nothing about RenderGraph: B1b injects it through `RenderGraphServices`.
class DescriptorHeapService
{
public:
    /// Holds the region capacities and the number of in-flight executions a `DescriptorHeapService`
    /// is created with.
    struct Config
    {
        uint32_t imageSlots = 256;        ///< Static slots for images and texel buffers.
        uint32_t bufferSlots = 256;       ///< Static slots for uniform and storage buffers.
        uint32_t accelerationSlots = 16;  ///< Static slots for acceleration structures (direct callers; the graph
                                          ///< binds them through root data since M5, #399).
        uint32_t samplerSlots = 64;       ///< Slots in the sampler heap.
        uint32_t ringSlots = 32;          ///< Slots reserved per execution slot for ring allocations.
        uint32_t inFlightCount = 2;       ///< Execution slots; every region keeps one ring cursor per slot.
                                          ///< Must be at least 1; `Initialize` rejects 0 rather than clamping.
    };

    /// Creates a service without heaps; `Initialize` allocates them.
    DescriptorHeapService() = default;

    /// Shuts the heaps down, releasing any descriptors still registered.
    ~DescriptorHeapService();

    /// Copying would alias the heap handles and the staging buffers.
    DescriptorHeapService(const DescriptorHeapService&) = delete;
    /// Copying would alias the heap handles and the staging buffers.
    DescriptorHeapService& operator=(const DescriptorHeapService&) = delete;

    /// Create the heaps with the default capacities.
    /// @param device Device with `VK_EXT_descriptor_heap` and `descriptorHeap` enabled; must outlive this
    ///        service.
    /// @note Aborts via `VK_ASSERT` / throws when the device lacks the feature; see `Initialize(device,
    ///       config)`.
    void Initialize(VkRenderDevice* device) { Initialize(device, Config{}); }

    /// Create the heaps with explicit capacities.
    /// @param device Device with `VK_EXT_descriptor_heap` and `descriptorHeap` enabled; must outlive this
    ///        service.
    /// @param config Region and ring sizes. `inFlightCount` must be at least 1; a 0 is rejected with the
    ///        field named rather than clamped.
    /// @throws std::runtime_error if the device was not created with the descriptor heap feature, the
    ///         heap entry points are not loaded, `config.inFlightCount` is 0, an implementation descriptor
    ///         size is zero, or the requested sizes exceed the implementation's heap maxima.
    /// @throws std::invalid_argument if `device` is null.
    /// @note A call that fails by throwing leaves the service shut down: no heap is owned,
    ///       `IsInitialized()` is false, `GetInFlightCount()` is 0 and `GetConfig()` is a default-constructed
    ///       `Config`, so the service can be initialized again.
    /// @note Aborts via `VK_ASSERT` if a Vulkan allocation fails.
    void Initialize(VkRenderDevice* device, const Config& config);

    /// Destroy the heaps and any registered custom-border indices. Safe to call repeatedly. Resets the
    /// service to the same uninitialized state it has after construction.
    void Shutdown();

    /// Reports whether the service currently owns its heaps.
    /// @return True after a successful `Initialize` and before `Shutdown`.
    bool IsInitialized() const { return m_device != nullptr; }
    /// Reports the number of execution slots the service was configured with.
    /// @return How many execution slots the rings and staging layout were configured for; 0 until the
    ///         first `Initialize` and after `Shutdown`.
    uint32_t GetInFlightCount() const { return m_inFlightCount; }
    /// Reports the capacities and in-flight count the service was last initialized with.
    /// @return The `Config` passed to the last successful `Initialize`, or a default-constructed `Config`
    ///         before the first `Initialize` and after `Shutdown` (check `IsInitialized()`: the in-flight
    ///         count is 0 then even though the default `Config` names 2).
    const Config& GetConfig() const { return m_config; }

    /// Register an image view descriptor.
    /// @param view View description; its image view must outlive the slot.
    /// @param layout Layout the image is in when the shader reads it.
    /// @param type Sampled or storage image. Defaults to `VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE`.
    /// @param bRing True to allocate from the ring of the execution selected by `BeginExecution`; false
    ///        to allocate a static slot. Defaults to false.
    /// @return The slot. `IndexOf` gives the shader-visible index.
    /// @throws std::runtime_error if the service is not initialized, no slot is free, `bRing` is true
    ///         before `BeginExecution`, the view info is unsupported, or the device reports a zero
    ///         descriptor size for `type`.
    /// @note Aborts via `VK_ASSERT` if `vkWriteResourceDescriptorsEXT` rejects the descriptor.
    DescriptorSlot AcquireImage(const VkImageViewCreateInfo& view, VkImageLayout layout,
                                VkDescriptorType type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, bool bRing = false);

    /// Register a texel-buffer descriptor by device address.
    /// @param format Texel format.
    /// @param address Buffer device address.
    /// @param size Buffer size in bytes.
    /// @param type Uniform or storage texel buffer. Defaults to `VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER`.
    /// @param bRing True to allocate from the ring of the execution selected by `BeginExecution`; false
    ///        to allocate a static slot. Defaults to false.
    /// @return The slot.
    /// @throws std::runtime_error if the service is not initialized, `type` is unsupported, no slot is
    ///         free, `bRing` is true before `BeginExecution`, or the device reports a zero descriptor
    ///         size for `type`.
    /// @note Aborts via `VK_ASSERT` if `vkWriteResourceDescriptorsEXT` rejects the descriptor.
    DescriptorSlot AcquireTexelBuffer(VkFormat format, VkDeviceAddress address, VkDeviceSize size,
                                      VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
                                      bool bRing = false);

    /// Register a buffer descriptor by device address.
    /// @param address Buffer device address.
    /// @param size Buffer size in bytes.
    /// @param type Uniform or storage buffer. Defaults to `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER`.
    /// @param bRing True to allocate from the ring of the execution selected by `BeginExecution`; false
    ///        to allocate a static slot. Defaults to false.
    /// @return The slot.
    /// @throws std::runtime_error if the service is not initialized, `type` is unsupported, no slot is
    ///         free, `bRing` is true before `BeginExecution`, or the device reports a zero descriptor
    ///         size for `type`.
    /// @note Aborts via `VK_ASSERT` if `vkWriteResourceDescriptorsEXT` rejects the descriptor.
    DescriptorSlot AcquireBuffer(VkDeviceAddress address, VkDeviceSize size,
                                 VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, bool bRing = false);

    /// Register an acceleration-structure descriptor.
    /// Direct consumers use this when the implementation's AS descriptor matches the shader's
    /// representation; the render graph does not, because it passes acceleration structures as root-data
    /// device addresses (`RenderGraphNodeContext::GetAccelerationStructureAddress`, M5, #399).
    /// @param address Acceleration-structure device address; must be a multiple of 256.
    /// @param bRing True to allocate from the ring of the execution selected by `BeginExecution`; false
    ///        to allocate a static slot. Defaults to false.
    /// @return The slot.
    /// @throws std::runtime_error if the service is not initialized, `address` is not a multiple of 256,
    ///         no slot is free, `bRing` is true before `BeginExecution`, or the device reports a zero
    ///         descriptor size for acceleration structures.
    /// @note Aborts via `VK_ASSERT` if `vkWriteResourceDescriptorsEXT` rejects the descriptor.
    DescriptorSlot AcquireAccelerationStructure(VkDeviceAddress address, bool bRing = false);

    /// Register a sampler descriptor.
    ///
    /// A static request whose create info has no `pNext` chain and no custom border colour is served
    /// from the sampler cache when a matching sampler is already registered, and is added to the cache
    /// otherwise; every other request writes a new slot.
    /// @param createInfo Sampler description, applied when the slot is written. Its `pNext` chain is
    ///        read during the call and not kept.
    /// @param bRing True to allocate from the ring of the execution selected by `BeginExecution`; false
    ///        to allocate a static slot. Defaults to false. A custom border colour cannot be combined
    ///        with the ring.
    /// @return The slot.
    /// @throws std::runtime_error if the service is not initialized, `createInfo.pNext` carries a
    ///         `VkSamplerYcbcrConversionInfo`, a custom border colour is requested with `bRing` true,
    ///         the device does not enable `VK_EXT_custom_border_color` with `customBorderColors` or
    ///         reports zero `maxCustomBorderColorSamplers`, a custom border colour carries no
    ///         `VkSamplerCustomBorderColorCreateInfoEXT` in `pNext`, no slot is free, `bRing` is true
    ///         before `BeginExecution`, or the device reports a zero sampler descriptor size.
    /// @note Aborts via `VK_ASSERT` if `vkRegisterCustomBorderColorEXT` or
    ///       `vkWriteSamplerDescriptorsEXT` returns an error.
    DescriptorSlot AcquireSampler(const VkSamplerCreateInfo& createInfo, bool bRing = false);

    /// Raw form used by the B0 probe: the type selects the region and the host write size, and `info`
    /// carries the already-built image/texel/buffer/AS payload.
    /// @param type Descriptor type: sampled or storage image, uniform or storage texel buffer, uniform
    ///        or storage buffer, or acceleration structure.
    /// @param info Resource descriptor whose payload has the form `type` selects: an image, a texel
    ///        buffer or an address range. Borrowed for the call: its content is written to the staging
    ///        heap during the call and the pointer is not kept.
    /// @param bRing True to allocate from the ring of the execution selected by `BeginExecution`; false
    ///        to allocate a static slot. Defaults to false.
    /// @return The slot.
    /// @throws std::runtime_error if the service is not initialized, `type` is none of the listed types,
    ///         no slot is free, `bRing` is true before `BeginExecution`, or the device reports a zero
    ///         descriptor size for `type`.
    /// @note Aborts via `VK_ASSERT` if `vkWriteResourceDescriptorsEXT` rejects the descriptor.
    DescriptorSlot AcquireResource(VkDescriptorType type, const VkResourceDescriptorInfoEXT& info, bool bRing = false);

    /// Checks that a slot is still current and returns the heap index a shader reads it through.
    /// @param slot Slot returned by an Acquire* call.
    /// @return The shader-visible heap index for `slot`.
    /// @throws std::runtime_error if the service is not initialized, or the slot is stale, out of range or
    ///         from another region.
    uint32_t IndexOf(DescriptorSlot slot) const;

    /// Retire a static slot after `timelineValue`; the slot returns to the free-list when
    /// `ResetExecution` observes a completed value at least this large.
    /// @param slot Slot returned by an Acquire* call. A ring slot is ignored: the execution reset
    ///        releases ring slots.
    /// @param timelineValue Timeline value after which the slot may be reused; the slot is released by
    ///        the first `ResetExecution` whose `completedTimeline` is at least this value.
    void Retire(DescriptorSlot slot, uint64_t timelineValue);
    /// Release a static slot immediately. Only safe once every execution that recorded with it has
    /// completed; a slot whose content is still needed by in-flight work must be `Retire`d instead.
    /// Ring slots are released by the execution reset and are ignored here.
    /// @param slot Slot returned by an Acquire* call.
    /// @throws std::runtime_error if the slot is static and the service is not initialized.
    void Release(DescriptorSlot slot)
    {
        if (!slot.bRing) ReleaseStaticSlot(slot);
    }

    /// Select the execution slot that subsequent ring acquisitions use.
    /// @param slot Execution slot index, below `GetInFlightCount()`.
    /// @throws std::runtime_error if `slot` is not below the configured in-flight count.
    void BeginExecution(uint32_t slot);
    /// Reset `slot`'s ring cursors without processing retires. Only safe once every execution that used
    /// the slot has completed (the graph calls it after AcquireSlot waited for that slot).
    /// @param slot Execution slot whose rings are recycled.
    /// @throws std::runtime_error if `slot` is not below the configured in-flight count.
    void ResetRing(uint32_t slot);
    /// Reset the ring for `slot` and release retired static slots whose timeline has completed.
    /// @param slot Execution slot whose ring cursors are reset.
    /// @param completedTimeline Highest timeline value known to have completed; every slot retired with
    ///        a `timelineValue` at most this large returns to its free-list.
    /// @throws std::runtime_error if `slot` is not below the configured in-flight count.
    void ResetExecution(uint32_t slot, uint64_t completedTimeline);

    /// Copy host-written descriptors into the device-local heaps, make them visible to heap reads and
    /// bind both heaps. Safe to call once per command buffer; a later call re-copies the staging buffers.
    /// @param commandBuffer Command buffer that receives the staging copies, the barrier and the heap
    ///        binds. Borrowed for the call.
    /// @throws std::runtime_error if the service is not initialized.
    void Upload(VkCommandBuffer commandBuffer);
    /// Bind both heaps without uploading (used after a previous `Upload` on the same command buffer).
    /// @param commandBuffer Command buffer that receives the resource-heap and sampler-heap binds.
    ///        Borrowed for the call.
    /// @throws std::runtime_error if the service is not initialized.
    void Bind(VkCommandBuffer commandBuffer) const;

    /// Reports whether acceleration-structure descriptors can use Slang's direct handle representation.
    /// @return True when the implementation's AS descriptor is 8 bytes, matching Slang's direct
    ///         `RaytracingAccelerationStructure.Handle` representation. False means direct `.Handle` shaders
    ///         cannot index a heap AS slot on this implementation; the graph does not rely on this path,
    ///         because it passes acceleration structures through root data (M5, #399).
    bool CanUseDirectAccelerationStructure() const { return m_accelerationStride == 8; }

    /// Reports the descriptor-heap properties the service was initialized with.
    /// @return The queried heap properties, borrowed for the service's lifetime. Read sizes from the
    ///         implementation rather than assuming them; a zeroed struct means `Initialize` has not run,
    ///         failed, or `Shutdown` has reset the service.
    const VkPhysicalDeviceDescriptorHeapPropertiesEXT& GetProperties() const { return m_properties; }
    /// Reports the size of the allocated resource heap.
    /// @return The allocated resource heap size in bytes; 0 before `Initialize` and after `Shutdown`.
    VkDeviceSize GetResourceHeapSize() const { return m_resourceSize; }
    /// Reports the size of the allocated sampler heap.
    /// @return The allocated sampler heap size in bytes; 0 before `Initialize` and after `Shutdown`.
    VkDeviceSize GetSamplerHeapSize() const { return m_samplerSize; }

private:
    enum RegionId : uint32_t
    {
        REGION_IMAGE = 0,
        REGION_BUFFER = 1,
        REGION_ACCELERATION = 2,
        REGION_SAMPLER = 3,
        REGION_COUNT = 4,
    };

    struct Region
    {
        VkDeviceSize offset = 0;
        VkDeviceSize stride = 0;
        uint32_t staticSlots = 0;
        uint32_t ringSlots = 0;
        uint32_t cursor = 0;
        std::vector<uint32_t> freeSlots;
        std::vector<uint32_t> generations;
        std::vector<uint32_t> ringCursor;
    };

    struct Heap
    {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
        void* stagingMap = nullptr;
        VkDeviceAddress base = 0;
        VkDeviceSize baseOffset = 0;
        VkDeviceSize size = 0;
        VkDeviceSize reserved = 0;
        VkDeviceSize alignment = 1;
    };

    struct SamplerEntry
    {
        VkSamplerCreateInfo createInfo{};
        DescriptorSlot slot{};
        uint32_t customBorderIndex = 0;
        bool bHasCustomBorder = false;
    };

    struct PendingRetire
    {
        DescriptorSlot slot{};
        uint64_t timeline = 0;
    };

    DescriptorSlot Acquire(VkDescriptorType type, const VkResourceDescriptorInfoEXT& info, bool bRing);
    DescriptorSlot AllocateSlot(RegionId region, bool bRing);
    VkDeviceSize HostDescriptorSize(VkDescriptorType type) const;
    VkDeviceSize RegionStride(RegionId region) const;
    Region& GetRegion(RegionId region);
    const Region& GetRegion(RegionId region) const;
    void WriteResource(DescriptorSlot slot, VkDescriptorType type, const VkResourceDescriptorInfoEXT& info);
    void WriteSampler(DescriptorSlot slot, const VkSamplerCreateInfo& createInfo);
    void CreateHeap(Heap& heap, VkDeviceSize size, VkDeviceSize alignment, VkBufferUsageFlags usage);
    void DestroyHeap(Heap& heap);
    bool SamplerMatches(const SamplerEntry& entry, const VkSamplerCreateInfo& createInfo) const;
    bool IsCustomBorderColor(VkBorderColor color) const;
    void ReleaseStaticSlot(DescriptorSlot slot);

    VkRenderDevice* m_device = nullptr;
    VkPhysicalDeviceDescriptorHeapPropertiesEXT m_properties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT};
    Region m_regions[REGION_COUNT];
    Heap m_resourceHeap;
    Heap m_samplerHeap;
    VkDeviceSize m_resourceSize = 0;
    VkDeviceSize m_samplerSize = 0;
    VkDeviceSize m_imageStride = 0;
    VkDeviceSize m_bufferStride = 0;
    VkDeviceSize m_accelerationStride = 0;
    VkDeviceSize m_samplerStride = 0;
    Config m_config{};
    uint32_t m_inFlightCount = 0;
    uint32_t m_currentExecution = 0;
    bool m_bHasExecution = false;
    std::vector<SamplerEntry> m_samplers;
    std::vector<PendingRetire> m_pendingRetires;
    std::vector<uint32_t> m_customBorderIndices;
};
}  // namespace Muyo
