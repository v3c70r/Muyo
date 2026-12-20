#include <algorithm>
#include <cassert>
#include <stdexcept>
#include <string>

#define VMA_IMPLEMENTATION
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace Muyo
{

VkMemoryAllocator::VkMemoryAllocator() {}
void VkMemoryAllocator::Initalize(VkRenderDevice* pDevice)
{
    // A null device is fatal, and a plain assert is compiled out in Release.
    if (pDevice == nullptr)
    {
        throw std::runtime_error("VkMemoryAllocator::Initalize: the render device is null.");
    }
    VmaAllocatorCreateInfo allocatorInfo = {};
    allocatorInfo.physicalDevice = pDevice->GetPhysicalDevice();
    allocatorInfo.device = pDevice->GetDevice();
    allocatorInfo.instance = pDevice->GetInstance();
    allocatorInfo.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    VK_ASSERT(vmaCreateAllocator(&allocatorInfo, &m_allocator));

    // Each pool's buffer usage requires the device extension that makes it legal. Creating both
    // unconditionally in an RT build made allocator initialization a validation failure on a non-RT
    // device (#287); creating them from the device's enabled tiers makes the build configuration
    // irrelevant. A ray-query-only device has the acceleration-structure extension (and gets the BVH
    // pool) but not the ray-tracing pipeline extension (and gets no SBT pool).
    if (pDevice->IsRayTracingPipelineEnabled())
    {
        // Initialize SBT pool
        VkBufferCreateInfo bufferCreateInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferCreateInfo.size = 4ULL * 1024 * 1024;
        bufferCreateInfo.usage =
            VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT_EXT;

        VmaAllocationCreateInfo sampleAllocCreateInfo = {};
        sampleAllocCreateInfo.usage = VMA_MEMORY_USAGE_CPU_TO_GPU;

        uint32_t memTypeIndex;
        VK_ASSERT(
            vmaFindMemoryTypeIndexForBufferInfo(m_allocator, &bufferCreateInfo, &sampleAllocCreateInfo, &memTypeIndex));

        VkPhysicalDeviceRayTracingPipelinePropertiesKHR raytracingProperties = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR, nullptr};
        pDevice->GetPhysicalDeviceProperties(raytracingProperties);

        VmaPoolCreateInfo poolCreateInfo = {};
        poolCreateInfo.memoryTypeIndex = memTypeIndex;
        poolCreateInfo.minAllocationAlignment = raytracingProperties.shaderGroupBaseAlignment;

        VK_ASSERT(vmaCreatePool(m_allocator, &poolCreateInfo, &m_SBTPool));
    }

    if (pDevice->IsAccelerationStructureEnabled())
    {
        // Initialize BVH Pool
        VkBufferCreateInfo bufferCreateInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferCreateInfo.size = 512ULL * 1024 * 1024;
        bufferCreateInfo.usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT_EXT |
                                 VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

        VmaAllocationCreateInfo sampleAllocCreateInfo = {};
        sampleAllocCreateInfo.usage = VMA_MEMORY_USAGE_GPU_ONLY;

        // Get BVH property
        VkPhysicalDeviceAccelerationStructurePropertiesKHR bvhProperty = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR, nullptr};
        pDevice->GetPhysicalDeviceProperties(bvhProperty);

        uint32_t memTypeIndex;
        VK_ASSERT(
            vmaFindMemoryTypeIndexForBufferInfo(m_allocator, &bufferCreateInfo, &sampleAllocCreateInfo, &memTypeIndex));
        VmaPoolCreateInfo poolCreateInfo = {};
        poolCreateInfo.memoryTypeIndex = memTypeIndex;
        // Both a heap acceleration-structure descriptor and a root-data device-address reference
        // (`OpConvertUToAccelerationStructureKHR`, M5 #399) need a 256-byte-aligned structure address, while
        // this property can be smaller (llvmpipe reports 8); the pool and its allocations meet the stricter
        // bound.
        poolCreateInfo.minAllocationAlignment =
            std::max<uint32_t>(bvhProperty.minAccelerationStructureScratchOffsetAlignment, 256);
        VK_ASSERT(vmaCreatePool(m_allocator, &poolCreateInfo, &m_BVHPool));
    }
}

void VkMemoryAllocator::Unintialize()
{
    if (m_SBTPool != VK_NULL_HANDLE)
    {
        vmaDestroyPool(m_allocator, m_SBTPool);
        m_SBTPool = VK_NULL_HANDLE;
    }
    if (m_BVHPool != VK_NULL_HANDLE)
    {
        vmaDestroyPool(m_allocator, m_BVHPool);
        m_BVHPool = VK_NULL_HANDLE;
    }
    if (m_allocator != VK_NULL_HANDLE)
    {
        vmaDestroyAllocator(m_allocator);
        m_allocator = VK_NULL_HANDLE;
    }
}

void VkMemoryAllocator::AllocateBuffer(VkDeviceSize nSize, VkBufferUsageFlags nBufferUsageFlags,
                                       VmaMemoryUsage nMemoryUsageFlags, VkBuffer& buffer, VmaAllocation& allocation)
{
    VkBufferCreateInfo bufferInfo = {};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = nSize;
    bufferInfo.usage = nBufferUsageFlags;

    VmaAllocationCreateInfo allocInfo = {};
    allocInfo.usage = nMemoryUsageFlags;

    VK_ASSERT(vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo, &buffer, &allocation, nullptr));
}

void VkMemoryAllocator::AllocateBuffer(VkDeviceSize nSize, VkBufferUsageFlags nBufferUsageFlags,
                                       VmaMemoryUsage nMemoryUsageFlags, VkBuffer& buffer, VmaAllocation& allocation,
                                       std::string bufferName, PoolType ePoolType)
{
    VkBufferCreateInfo bufferInfo = {};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = nSize;
    bufferInfo.usage = nBufferUsageFlags;

    VmaAllocationCreateInfo allocInfo = {};
    allocInfo.usage = nMemoryUsageFlags;
    allocInfo.flags = VMA_ALLOCATION_CREATE_USER_DATA_COPY_STRING_BIT;
    allocInfo.pUserData = bufferName.data();

    switch (ePoolType)
    {
        case PoolType::SBT:
            if (m_SBTPool == VK_NULL_HANDLE)
            {
                throw std::runtime_error(
                    "VkMemoryAllocator::AllocateBuffer: PoolType::SBT was requested, but the device did not "
                    "enable VK_KHR_ray_tracing_pipeline (rayTracingPipeline), so the shader-binding-table pool "
                    "was not created (#287).");
            }
            allocInfo.pool = m_SBTPool;
            break;
        case PoolType::BVH:
            if (m_BVHPool == VK_NULL_HANDLE)
            {
                throw std::runtime_error(
                    "VkMemoryAllocator::AllocateBuffer: PoolType::BVH was requested, but the device did not "
                    "enable VK_KHR_acceleration_structure (accelerationStructure), so the acceleration-structure "
                    "pool was not created (#287).");
            }
            allocInfo.pool = m_BVHPool;
            // A 256-byte-aligned structure address is required both for a heap acceleration-structure
            // descriptor and for a root-data device-address reference (OpConvertUToAccelerationStructureKHR,
            // M5 #399), even where the scratch bound is smaller.
            allocInfo.minAlignment = 256;
            break;
        default:
            break;
    }

    VK_ASSERT(vmaCreateBuffer(m_allocator, &bufferInfo, &allocInfo, &buffer, &allocation, nullptr));
}

void VkMemoryAllocator::FreeBuffer(VkBuffer& buffer, VmaAllocation& allocation)
{
    vmaDestroyBuffer(m_allocator, buffer, allocation);
    // vmaDestroyBuffer takes both handles by value, so reset the caller's references to follow the one
    // Free* rule: a freed handle is null on return (#361).
    buffer = VK_NULL_HANDLE;
    allocation = nullptr;
}

void VkMemoryAllocator::MapBuffer(VmaAllocation& allocation, void** ppData)
{
    VK_ASSERT(vmaMapMemory(m_allocator, allocation, ppData));
}

void VkMemoryAllocator::UnmapBuffer(VmaAllocation& allocation) { vmaUnmapMemory(m_allocator, allocation); }

void VkMemoryAllocator::AllocateImage(const VkImageCreateInfo* pImageInfo, VmaMemoryUsage nMemoryUsageFlags,
                                      VkImage& image, VmaAllocation& allocation)
{
    VmaAllocationCreateInfo allocInfo = {};
    allocInfo.usage = nMemoryUsageFlags;

    VK_ASSERT(vmaCreateImage(m_allocator, pImageInfo, &allocInfo, &image, &allocation, nullptr));
}
void VkMemoryAllocator::FreeImage(VkImage& image, VmaAllocation& allocation)
{
    vmaDestroyImage(m_allocator, image, allocation);
    // Same rule as FreeBuffer: vmaDestroyImage takes both handles by value (#361).
    image = VK_NULL_HANDLE;
    allocation = nullptr;
}

VmaAllocation VkMemoryAllocator::AllocateAliasingBlock(const VkMemoryRequirements& requirements,
                                                       VmaMemoryUsage nMemoryUsage)
{
    VmaAllocationCreateInfo allocInfo = {};
    allocInfo.usage = nMemoryUsage;
    // VMA's documented requirement for memory that will hold aliasing resources: without it a dedicated
    // allocation may be handed out, and a dedicated allocation carries VkMemoryDedicatedAllocateInfo -
    // which by its own contract belongs to a single resource and cannot be shared with another.
    allocInfo.flags = VMA_ALLOCATION_CREATE_CAN_ALIAS_BIT;

    VmaAllocation block = nullptr;
    VK_ASSERT(vmaAllocateMemory(m_allocator, &requirements, &allocInfo, &block, nullptr));
    return block;
}

void VkMemoryAllocator::BindBufferToBlock(VkBuffer buffer, VmaAllocation block, VkDeviceSize nOffset)
{
    VK_ASSERT(vmaBindBufferMemory2(m_allocator, block, nOffset, buffer, nullptr));
}

void VkMemoryAllocator::BindImageToBlock(VkImage image, VmaAllocation block, VkDeviceSize nOffset)
{
    VK_ASSERT(vmaBindImageMemory2(m_allocator, block, nOffset, image, nullptr));
}

void VkMemoryAllocator::FreeAliasingBlock(VmaAllocation& block)
{
    if (block == nullptr) return;
    vmaFreeMemory(m_allocator, block);
    block = nullptr;
}

void VkMemoryAllocator::CreateUnboundBuffer(VkDeviceSize nSize, VkBufferUsageFlags nBufferUsageFlags, VkBuffer& buffer)
{
    VkBufferCreateInfo bufferInfo = {};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = nSize;
    bufferInfo.usage = nBufferUsageFlags;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    // The device comes from the allocator itself rather than from a caller-supplied handle: this file
    // owns the allocator, and a buffer created on a device the allocator does not use is the wrong kind
    // of failure to debug.
    VmaAllocatorInfo allocatorInfo = {};
    vmaGetAllocatorInfo(m_allocator, &allocatorInfo);
    VK_ASSERT(vkCreateBuffer(allocatorInfo.device, &bufferInfo, nullptr, &buffer));
}

VkMemoryRequirements VkMemoryAllocator::QueryBufferRequirements(VkBuffer buffer) const
{
    VmaAllocatorInfo allocatorInfo = {};
    vmaGetAllocatorInfo(m_allocator, &allocatorInfo);
    VkMemoryRequirements requirements = {};
    vkGetBufferMemoryRequirements(allocatorInfo.device, buffer, &requirements);
    return requirements;
}

void VkMemoryAllocator::CreateUnboundImage(const VkImageCreateInfo& imageInfo, VkImage& image)
{
    VmaAllocatorInfo allocatorInfo = {};
    vmaGetAllocatorInfo(m_allocator, &allocatorInfo);
    VK_ASSERT(vkCreateImage(allocatorInfo.device, &imageInfo, nullptr, &image));
}

VkMemoryRequirements VkMemoryAllocator::QueryImageRequirements(VkImage image) const
{
    VmaAllocatorInfo allocatorInfo = {};
    vmaGetAllocatorInfo(m_allocator, &allocatorInfo);
    VkMemoryRequirements requirements = {};
    vkGetImageMemoryRequirements(allocatorInfo.device, image, &requirements);
    return requirements;
}

}  // namespace Muyo
