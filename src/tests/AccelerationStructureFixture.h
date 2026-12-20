#pragma once
// Shared ray-tracing fixture for the M4 ray-query and M5 acceleration-structure tests (#398, #399).
//
// One test-owned triangle BLAS and one-instance TLAS, built by a graph node, plus a CPU reference for
// the fixture's ray. The graph only sees the structure through `IGraphAccelerationStructure` (for the
// build -> read barrier, queue handover and backing-buffer lifetime); the shader gets the TLAS address
// through root data (`RenderGraphNodeContext::GetAccelerationStructureAddress`) and converts it with
// `OpConvertUToAccelerationStructureKHR`, so this fixture exercises the M5 representation directly.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#include "Debug.h"
#include "RenderGraph/RenderGraphResources.h"
#include "VkExtFuncsLoader.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace Muyo::TestSupport
{
/// The fixture's single triangle, at z = 2, facing the ray along +z.
inline constexpr float kAccelerationStructureTriangleVertices[3][3] = {
    {-1.0F, -1.0F, 2.0F}, {1.0F, -1.0F, 2.0F}, {0.0F, 1.0F, 2.0F}};
/// The fixture's triangle index list.
inline constexpr uint32_t kAccelerationStructureTriangleIndices[3] = {0, 1, 2};
/// The fixture shaders' ray origin; all ray-query and RT test shaders hard-code the same origin.
inline constexpr float kAccelerationStructureRayOrigin[3] = {0.0F, 0.0F, 0.0F};
/// The fixture shaders' ray direction (+z), aimed at the triangle.
inline constexpr float kAccelerationStructureRayDirection[3] = {0.0F, 0.0F, 1.0F};
/// The fixture shaders' ray TMin.
inline constexpr float kAccelerationStructureRayTMin = 0.001F;
/// The fixture shaders' ray TMax.
inline constexpr float kAccelerationStructureRayTMax = 1000.0F;

/// The CPU reference result for the fixture's ray and triangle.
struct RayHitReference
{
    bool bHit = false;  ///< True when the ray intersects the triangle.
    float t = -1.0F;    ///< Committed ray distance along +z; -1 when the ray misses.
};

/// Intersects the fixture's ray against the fixture's triangle on the CPU (Möller–Trumbore).
/// @param fInstanceTranslationZ The fixture instance's +z translation; 0 for the base triangle at z = 2.
/// @return The CPU reference hit and distance, used to check that a shader's committed hit matches.
inline RayHitReference CpuReferenceRayHit(float fInstanceTranslationZ = 0.0F)
{
    float v0[3] = {kAccelerationStructureTriangleVertices[0][0], kAccelerationStructureTriangleVertices[0][1],
                   kAccelerationStructureTriangleVertices[0][2] + fInstanceTranslationZ};
    float v1[3] = {kAccelerationStructureTriangleVertices[1][0], kAccelerationStructureTriangleVertices[1][1],
                   kAccelerationStructureTriangleVertices[1][2] + fInstanceTranslationZ};
    float v2[3] = {kAccelerationStructureTriangleVertices[2][0], kAccelerationStructureTriangleVertices[2][1],
                   kAccelerationStructureTriangleVertices[2][2] + fInstanceTranslationZ};
    const float* pV0 = v0;
    const float* pV1 = v1;
    const float* pV2 = v2;
    const float* pOrigin = kAccelerationStructureRayOrigin;
    const float* pDirection = kAccelerationStructureRayDirection;
    const float edge1[3] = {pV1[0] - pV0[0], pV1[1] - pV0[1], pV1[2] - pV0[2]};
    const float edge2[3] = {pV2[0] - pV0[0], pV2[1] - pV0[1], pV2[2] - pV0[2]};
    const auto cross = [](const float a[3], const float b[3])
    { return std::array<float, 3>{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; };
    const auto dot = [](const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    const auto pVec = cross(pDirection, edge2);
    const float det = dot(edge1, pVec.data());
    RayHitReference reference;
    if (std::fabs(det) < 1e-8F) return reference;
    const float tVec[3] = {pOrigin[0] - pV0[0], pOrigin[1] - pV0[1], pOrigin[2] - pV0[2]};
    const float u = dot(tVec, pVec.data()) / det;
    if (u < 0.0F || u > 1.0F) return reference;
    const auto qVec = cross(tVec, edge1);
    const float v = dot(pDirection, qVec.data()) / det;
    if (v < 0.0F || u + v > 1.0F) return reference;
    const float t = dot(edge2, qVec.data()) / det;
    if (t < kAccelerationStructureRayTMin || t > kAccelerationStructureRayTMax) return reference;
    reference.bHit = true;
    reference.t = t;
    return reference;
}

/// A buffer the acceleration-structure fixture allocated and will free.
struct AccelerationFixtureBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;    ///< Created buffer.
    VmaAllocation allocation = nullptr;  ///< VMA allocation.
    VkDeviceAddress address = 0;         ///< Device address when the buffer carries the address bit.
    VkBufferUsageFlags usage = 0;        ///< Usage flags the buffer was created with.
};

/// A test-owned acceleration structure exposed to the graph through `IGraphAccelerationStructure`.
///
/// The graph uses it for the build/read barrier, queue handover and backing-buffer lifetime; the shader
/// receives the TLAS address through root data, not through an acceleration-structure heap descriptor.
class TestAccelerationStructure final : public Muyo::RenderGraph::IGraphAccelerationStructure
{
public:
    /// Point the accessor at an acceleration structure.
    /// @param accelerationStructure Structure handle reported to the graph.
    /// @param address               Device address reported to the graph.
    /// @param backingBuffer         Backing buffer used by the graph's barriers.
    /// @param backingUsage          Usage flags the backing buffer was created with.
    void Reset(VkAccelerationStructureKHR accelerationStructure, VkDeviceAddress address, VkBuffer backingBuffer,
               VkBufferUsageFlags backingUsage)
    {
        m_accelerationStructure = accelerationStructure;
        m_address = address;
        m_backingBuffer = backingBuffer;
        m_backingUsage = backingUsage;
    }

    /// @return The structure handle.
    const VkAccelerationStructureKHR& GetAccelerationStructure() const override { return m_accelerationStructure; }
    /// @return The structure's device address.
    VkDeviceAddress GetDeviceAddress() const override { return m_address; }
    /// @return The structure's backing buffer.
    VkBuffer GetBackingBuffer() const override { return m_backingBuffer; }
    /// @return The usage flags the backing buffer was created with.
    VkBufferUsageFlags GetBackingBufferUsage() const override { return m_backingUsage; }
    /// @return `ResourceKind::ACCELERATION_STRUCTURE`.
    Muyo::RenderGraph::ResourceKind GetResourceKind() const override
    {
        return Muyo::RenderGraph::ResourceKind::ACCELERATION_STRUCTURE;
    }
    /// @return `VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR`.
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR; }
    /// @param name Ignored by this test accessor.
    void SetDebugName(const std::string& name) const override { (void)name; }

private:
    VkAccelerationStructureKHR m_accelerationStructure = VK_NULL_HANDLE;
    VkDeviceAddress m_address = 0;
    VkBuffer m_backingBuffer = VK_NULL_HANDLE;
    VkBufferUsageFlags m_backingUsage = 0;
};

/// A one-triangle BLAS and one-instance TLAS built by a graph node, owned by the test.
///
/// The fixture owns every buffer and acceleration structure; `RecordBuild` records the BLAS build, the
/// BLAS-to-TLAS barrier and the TLAS build into a command buffer. The ray the test shaders cast travels
/// along +z from the origin and hits the triangle at z = 2, so an unbuilt or corrupted TLAS reports no hit.
class AccelerationStructureFixture
{
public:
    /// @param device    Validated device with acceleration structures enabled.
    /// @param allocator Allocator the fixture allocates its backing, scratch and geometry buffers from.
    /// @param fInstanceTranslationZ Optional +z translation of the triangle instance; a non-zero value makes
    ///        two fixtures distinguishable by their committed t, which gives an in-flight test teeth.
    AccelerationStructureFixture(VkRenderDevice& device, VkMemoryAllocator& allocator,
                                 float fInstanceTranslationZ = 0.0F)
        : m_device(device), m_allocator(allocator)
    {
        VkDevice vkDevice = m_device.GetDevice();
        REQUIRE(VkExt::vkCreateAccelerationStructureKHR != nullptr);
        REQUIRE(VkExt::vkDestroyAccelerationStructureKHR != nullptr);
        REQUIRE(VkExt::vkCmdBuildAccelerationStructuresKHR != nullptr);
        REQUIRE(VkExt::vkGetAccelerationStructureBuildSizesKHR != nullptr);
        REQUIRE(VkExt::vkGetAccelerationStructureDeviceAddressKHR != nullptr);

        constexpr VkBufferUsageFlags kGeometryUsage =
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        m_vertex = AllocateBuffer(sizeof(kAccelerationStructureTriangleVertices), kGeometryUsage,
                                  VMA_MEMORY_USAGE_CPU_TO_GPU, "AsFixtureVertices", PoolType::Default);
        m_index = AllocateBuffer(sizeof(kAccelerationStructureTriangleIndices), kGeometryUsage,
                                 VMA_MEMORY_USAGE_CPU_TO_GPU, "AsFixtureIndices", PoolType::Default);
        WriteMapped(m_vertex, kAccelerationStructureTriangleVertices, sizeof(kAccelerationStructureTriangleVertices));
        WriteMapped(m_index, kAccelerationStructureTriangleIndices, sizeof(kAccelerationStructureTriangleIndices));

        VkAccelerationStructureGeometryTrianglesDataKHR triangles{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        triangles.vertexData.deviceAddress = m_vertex.address;
        triangles.vertexStride = 3 * sizeof(float);
        triangles.maxVertex = 2;
        triangles.indexType = VK_INDEX_TYPE_UINT32;
        triangles.indexData.deviceAddress = m_index.address;
        m_blasGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        m_blasGeometry.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        m_blasGeometry.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        m_blasGeometry.geometry.triangles = triangles;

        m_blasBuildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        m_blasBuildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        m_blasBuildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        m_blasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        m_blasBuildInfo.geometryCount = 1;
        m_blasBuildInfo.pGeometries = &m_blasGeometry;
        VkAccelerationStructureBuildSizesInfoKHR blasSizes{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        const uint32_t blasPrimitiveCount = 1;
        VkExt::vkGetAccelerationStructureBuildSizesKHR(vkDevice, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                       &m_blasBuildInfo, &blasPrimitiveCount, &blasSizes);
        m_blasRange.primitiveCount = blasPrimitiveCount;

        m_blasBacking = AllocateAsBacking(blasSizes.accelerationStructureSize, "AsFixtureBlas");
        m_blas = CreateAccelerationStructure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, m_blasBacking,
                                             blasSizes.accelerationStructureSize);
        m_blasAddress = GetAccelerationStructureAddress(m_blas);

        // The instance buffer references the built BLAS. Writing it is a host write in CPU_TO_GPU memory;
        // the build node's host barrier makes it visible to the TLAS build.
        m_instanceData.transform.matrix[0][0] = 1.0F;
        m_instanceData.transform.matrix[1][1] = 1.0F;
        m_instanceData.transform.matrix[2][2] = 1.0F;
        m_instanceData.transform.matrix[2][3] = fInstanceTranslationZ;
        m_instanceData.mask = 0xFF;
        m_instanceData.accelerationStructureReference = m_blasAddress;
        m_instance = AllocateBuffer(sizeof(m_instanceData), kGeometryUsage, VMA_MEMORY_USAGE_CPU_TO_GPU,
                                    "AsFixtureInstance", PoolType::Default);
        WriteMapped(m_instance, &m_instanceData, sizeof(m_instanceData));

        VkAccelerationStructureGeometryInstancesDataKHR instances{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
        instances.arrayOfPointers = VK_FALSE;
        instances.data.deviceAddress = m_instance.address;
        m_tlasGeometry.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        m_tlasGeometry.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        m_tlasGeometry.flags = 0;
        m_tlasGeometry.geometry.instances = instances;

        m_tlasBuildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        m_tlasBuildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        m_tlasBuildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        m_tlasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        m_tlasBuildInfo.geometryCount = 1;
        m_tlasBuildInfo.pGeometries = &m_tlasGeometry;
        VkAccelerationStructureBuildSizesInfoKHR tlasSizes{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        const uint32_t tlasPrimitiveCount = 1;
        VkExt::vkGetAccelerationStructureBuildSizesKHR(vkDevice, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                       &m_tlasBuildInfo, &tlasPrimitiveCount, &tlasSizes);
        m_tlasRange.primitiveCount = tlasPrimitiveCount;

        m_tlasBacking = AllocateAsBacking(tlasSizes.accelerationStructureSize, "AsFixtureTlas");
        m_tlas = CreateAccelerationStructure(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, m_tlasBacking,
                                             tlasSizes.accelerationStructureSize);
        m_tlasAddress = GetAccelerationStructureAddress(m_tlas);

        // Scratch is reused for the BLAS and TLAS builds; the BLAS-to-TLAS barrier orders the two. The BVH
        // pool aligns allocations to at least the scratch alignment (256 on RADV), which the build needs.
        VkPhysicalDeviceAccelerationStructurePropertiesKHR asProperties{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        m_device.GetPhysicalDeviceProperties(asProperties);
        // Build and update (refit) scratch are separate sizes; the host owns one allocation covering both.
        const VkDeviceSize scratchSize = std::max({blasSizes.buildScratchSize, blasSizes.updateScratchSize,
                                                   tlasSizes.buildScratchSize, tlasSizes.updateScratchSize});
        m_scratch =
            AllocateBuffer(scratchSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                           VMA_MEMORY_USAGE_GPU_ONLY, "AsFixtureScratch", PoolType::BVH);
        const VkDeviceAddress scratchAlignment =
            std::max<VkDeviceAddress>(asProperties.minAccelerationStructureScratchOffsetAlignment,
                                      static_cast<VkDeviceAddress>(Muyo::RenderGraph::kAccelerationStructureAlignment));
        if ((m_scratch.address % scratchAlignment) != 0)
        {
            throw std::runtime_error("AccelerationStructureFixture: BVH-pool scratch address " +
                                     std::to_string(m_scratch.address) + " is not aligned to " +
                                     std::to_string(scratchAlignment));
        }
        m_tlasAccessor.Reset(m_tlas, m_tlasAddress, m_tlasBacking.buffer, m_tlasBacking.usage);
    }

    ~AccelerationStructureFixture()
    {
        VkDevice vkDevice = m_device.GetDevice();
        if (vkDevice != VK_NULL_HANDLE)
        {
            if (m_tlas != VK_NULL_HANDLE)
            {
                VkExt::vkDestroyAccelerationStructureKHR(vkDevice, m_tlas, nullptr);
                m_tlas = VK_NULL_HANDLE;
            }
            if (m_blas != VK_NULL_HANDLE)
            {
                VkExt::vkDestroyAccelerationStructureKHR(vkDevice, m_blas, nullptr);
                m_blas = VK_NULL_HANDLE;
            }
        }
        FreeBuffer(m_scratch);
        FreeBuffer(m_tlasBacking);
        FreeBuffer(m_blasBacking);
        FreeBuffer(m_instance);
        FreeBuffer(m_index);
        FreeBuffer(m_vertex);
    }

    AccelerationStructureFixture(const AccelerationStructureFixture&) = delete;
    AccelerationStructureFixture& operator=(const AccelerationStructureFixture&) = delete;

    /// Records the BLAS build, the BLAS-to-TLAS dependency and the TLAS build into `commandBuffer`.
    /// @param commandBuffer Command buffer the build node records into; it must be in the recording state.
    void RecordBuild(VkCommandBuffer commandBuffer)
    {
        // Host writes (vertices, indices, instance) are made available before the topology build reads
        // them. `HOST` is legal in an in-family barrier; the destination is the acceleration-structure build
        // stage with the acceleration-structure read access.
        VkMemoryBarrier2 hostBarrier{};
        hostBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        hostBarrier.srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        hostBarrier.srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT;
        hostBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        hostBarrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        VkDependencyInfo hostDependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        hostDependency.memoryBarrierCount = 1;
        hostDependency.pMemoryBarriers = &hostBarrier;
        vkCmdPipelineBarrier2(commandBuffer, &hostDependency);

        VkAccelerationStructureBuildGeometryInfoKHR blasInfo = m_blasBuildInfo;
        blasInfo.dstAccelerationStructure = m_blas;
        blasInfo.scratchData.deviceAddress = m_scratch.address;
        const VkAccelerationStructureBuildRangeInfoKHR* pBlasRange = &m_blasRange;
        VkExt::vkCmdBuildAccelerationStructuresKHR(commandBuffer, 1, &blasInfo, &pBlasRange);

        // The TLAS build reads the BLAS the first command wrote.
        VkMemoryBarrier2 blasBarrier{};
        blasBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        blasBarrier.srcStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        blasBarrier.srcAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        blasBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        blasBarrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        VkDependencyInfo blasDependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        blasDependency.memoryBarrierCount = 1;
        blasDependency.pMemoryBarriers = &blasBarrier;
        vkCmdPipelineBarrier2(commandBuffer, &blasDependency);

        VkAccelerationStructureBuildGeometryInfoKHR tlasInfo = m_tlasBuildInfo;
        tlasInfo.dstAccelerationStructure = m_tlas;
        tlasInfo.scratchData.deviceAddress = m_scratch.address;
        const VkAccelerationStructureBuildRangeInfoKHR* pTlasRange = &m_tlasRange;
        VkExt::vkCmdBuildAccelerationStructuresKHR(commandBuffer, 1, &tlasInfo, &pTlasRange);
    }

    /// Records an in-place TLAS refit (`VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR`) into `commandBuffer`.
    ///
    /// The structure handle, backing buffer and device address stay the same; only the instance transform
    /// written by `SetInstanceTranslationZ()` changes. The host write to the instance buffer is made visible
    /// to the acceleration-structure build stage, as in `RecordBuild`.
    /// @param commandBuffer Command buffer the refit node records into; it must be in the recording state.
    void RecordRefit(VkCommandBuffer commandBuffer)
    {
        VkMemoryBarrier2 hostBarrier{};
        hostBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        hostBarrier.srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        hostBarrier.srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT;
        hostBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
        hostBarrier.dstAccessMask = VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        VkDependencyInfo hostDependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        hostDependency.memoryBarrierCount = 1;
        hostDependency.pMemoryBarriers = &hostBarrier;
        vkCmdPipelineBarrier2(commandBuffer, &hostDependency);

        VkAccelerationStructureBuildGeometryInfoKHR tlasInfo = m_tlasBuildInfo;
        tlasInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        tlasInfo.srcAccelerationStructure = m_tlas;
        tlasInfo.dstAccelerationStructure = m_tlas;
        tlasInfo.scratchData.deviceAddress = m_scratch.address;
        const VkAccelerationStructureBuildRangeInfoKHR* pTlasRange = &m_tlasRange;
        VkExt::vkCmdBuildAccelerationStructuresKHR(commandBuffer, 1, &tlasInfo, &pTlasRange);
    }

    /// Rewrite the instance transform with a new +z translation, ready for a `RecordRefit` build.
    ///
    /// The write goes straight into the mapped instance buffer; `RecordRefit`'s host barrier makes it visible
    /// to the update build. The TLAS and its device address do not change.
    /// @param fInstanceTranslationZ New +z translation of the fixture's triangle instance.
    void SetInstanceTranslationZ(float fInstanceTranslationZ)
    {
        m_instanceData.transform.matrix[2][3] = fInstanceTranslationZ;
        WriteMapped(m_instance, &m_instanceData, sizeof(m_instanceData));
    }

    /// Build the BLAS and TLAS immediately on the device, for tests that need a prebuilt structure.
    void BuildImmediately()
    {
        m_device.ExecuteImmediateCommand([this](VkCommandBuffer commandBuffer) { RecordBuild(commandBuffer); });
    }

    /// @return The TLAS wrapper to import into the graph.
    Muyo::RenderGraph::IGraphAccelerationStructure* TlasResource() { return &m_tlasAccessor; }
    /// @return The TLAS address the shader casts to an acceleration structure.
    VkDeviceAddress TlasAddress() const { return m_tlasAddress; }
    /// @return The TLAS backing buffer; queued handovers and barriers address this buffer.
    VkBuffer TlasBackingBuffer() const { return m_tlasBacking.buffer; }

private:
    AccelerationFixtureBuffer AllocateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VmaMemoryUsage memoryUsage,
                                             const char* sName, PoolType poolType)
    {
        AccelerationFixtureBuffer result;
        m_allocator.AllocateBuffer(size, usage, memoryUsage, result.buffer, result.allocation, sName, poolType);
        result.usage = usage;
        if ((usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0)
        {
            result.address = m_device.GetBufferDeviceAddress(result.buffer);
        }
        return result;
    }

    AccelerationFixtureBuffer AllocateAsBacking(VkDeviceSize size, const char* sName)
    {
        const AccelerationFixtureBuffer result = AllocateBuffer(
            size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VMA_MEMORY_USAGE_GPU_ONLY, sName, PoolType::BVH);
        if ((result.address % Muyo::RenderGraph::kAccelerationStructureAlignment) != 0)
        {
            throw std::runtime_error("AccelerationStructureFixture: acceleration-structure backing address " +
                                     std::to_string(result.address) + " is not 256-byte aligned");
        }
        return result;
    }

    VkAccelerationStructureKHR CreateAccelerationStructure(VkAccelerationStructureTypeKHR type,
                                                           const AccelerationFixtureBuffer& backing, VkDeviceSize size)
    {
        VkAccelerationStructureCreateInfoKHR createInfo{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        createInfo.buffer = backing.buffer;
        createInfo.offset = 0;
        createInfo.size = size;
        createInfo.type = type;
        VkAccelerationStructureKHR accelerationStructure = VK_NULL_HANDLE;
        VK_ASSERT(VkExt::vkCreateAccelerationStructureKHR(m_device.GetDevice(), &createInfo, nullptr,
                                                          &accelerationStructure));
        return accelerationStructure;
    }

    VkDeviceAddress GetAccelerationStructureAddress(VkAccelerationStructureKHR accelerationStructure) const
    {
        VkAccelerationStructureDeviceAddressInfoKHR addressInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        addressInfo.accelerationStructure = accelerationStructure;
        return VkExt::vkGetAccelerationStructureDeviceAddressKHR(m_device.GetDevice(), &addressInfo);
    }

    void WriteMapped(AccelerationFixtureBuffer& fixtureBuffer, const void* pData, size_t size)
    {
        void* pMapped = nullptr;
        m_allocator.MapBuffer(fixtureBuffer.allocation, &pMapped);
        std::memcpy(pMapped, pData, size);
        m_allocator.UnmapBuffer(fixtureBuffer.allocation);
    }

    void FreeBuffer(AccelerationFixtureBuffer& fixtureBuffer)
    {
        if (fixtureBuffer.buffer == VK_NULL_HANDLE && fixtureBuffer.allocation == nullptr) return;
        m_allocator.FreeBuffer(fixtureBuffer.buffer, fixtureBuffer.allocation);
        fixtureBuffer.address = 0;
    }

    VkRenderDevice& m_device;
    VkMemoryAllocator& m_allocator;

    AccelerationFixtureBuffer m_vertex;
    AccelerationFixtureBuffer m_index;
    AccelerationFixtureBuffer m_instance;
    AccelerationFixtureBuffer m_scratch;
    AccelerationFixtureBuffer m_blasBacking;
    AccelerationFixtureBuffer m_tlasBacking;

    VkAccelerationStructureKHR m_blas = VK_NULL_HANDLE;
    VkAccelerationStructureKHR m_tlas = VK_NULL_HANDLE;
    VkDeviceAddress m_blasAddress = 0;
    VkDeviceAddress m_tlasAddress = 0;

    VkAccelerationStructureGeometryKHR m_blasGeometry{};
    VkAccelerationStructureGeometryKHR m_tlasGeometry{};
    VkAccelerationStructureBuildGeometryInfoKHR m_blasBuildInfo{};
    VkAccelerationStructureBuildGeometryInfoKHR m_tlasBuildInfo{};
    VkAccelerationStructureBuildRangeInfoKHR m_blasRange{};
    VkAccelerationStructureBuildRangeInfoKHR m_tlasRange{};
    VkAccelerationStructureInstanceKHR m_instanceData{};
    TestAccelerationStructure m_tlasAccessor;
};
}  // namespace Muyo::TestSupport
