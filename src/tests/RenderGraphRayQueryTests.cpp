// M4 (#398): a compute ray-query node in the render graph, without the ray-tracing pipeline.
//
// The node traces a one-triangle TLAS that a preceding AS-build node records. The TLAS is built from a
// test-owned acceleration structure and its address reaches the shader through push data
// (`OpConvertUToAccelerationStructureKHR`), so this exercises M4's stage and tier work - the compute
// AS-read stage and the AS-build stage - without the graph-owned acceleration-structure representation
// that M5 owns. The same graph runs with the RT pipeline absent and present; neither configuration may
// compile the ray-query node differently or require the RT pipeline.
//
// Negative cases run on a device where the RT pipeline is enabled but ray query is not, and on a
// ray-query-only device with a RAY_TRACING node reading the TLAS. Both must fail at AddNode naming the
// missing tier rather than reaching a validation error.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "Debug.h"
#include "DescriptorHeapService.h"
#include "LibraryTestDevice.h"
#include "RayQueryTestShaders.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/RenderGraphNodeResource.h"
#include "RenderGraph/RenderGraphResources.h"
#include "RenderGraph/ShaderSourceProvider.h"
#include "TestShaderSources.h"
#include "VkExtFuncsLoader.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

constexpr VkDeviceAddress kAccelerationStructureAlignment = 256;
constexpr uint32_t kExpectedHit = 1;

class RayQueryShaderSource final : public IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "rayQuery.comp") return WordsOf(Muyo::TestShaders::RayQueryWords);
        return std::nullopt;
    }
};

/// A buffer the acceleration-structure fixture allocated and will free.
struct FixtureBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    VkDeviceAddress address = 0;
};

/// A test-owned acceleration structure exposed to the graph through `IGraphAccelerationStructure`.
///
/// The graph only uses it for the build/read barrier and the import contract; the shader gets the TLAS
/// address through push data, not through an acceleration-structure heap descriptor.
class TestAccelerationStructure final : public IGraphAccelerationStructure
{
public:
    void Reset(VkAccelerationStructureKHR accelerationStructure, VkDeviceAddress address, VkBuffer backingBuffer)
    {
        m_accelerationStructure = accelerationStructure;
        m_address = address;
        m_backingBuffer = backingBuffer;
    }

    const VkAccelerationStructureKHR& GetAccelerationStructure() const override { return m_accelerationStructure; }
    VkDeviceAddress GetDeviceAddress() const override { return m_address; }
    VkBuffer GetBackingBuffer() const override { return m_backingBuffer; }
    ResourceKind GetResourceKind() const override { return ResourceKind::ACCELERATION_STRUCTURE; }
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR; }
    void SetDebugName(const std::string&) const override {}

private:
    VkAccelerationStructureKHR m_accelerationStructure = VK_NULL_HANDLE;
    VkDeviceAddress m_address = 0;
    VkBuffer m_backingBuffer = VK_NULL_HANDLE;
};

/// A one-triangle BLAS and one-instance TLAS built by a graph node, owned by the test.
///
/// The fixture owns every buffer and acceleration structure; `RecordBuild` records the BLAS build, the
/// BLAS-to-TLAS barrier and the TLAS build into a command buffer. The ray the test shader casts travels
/// along +z from the origin and hits the triangle at z = 2, so an unbuilt or corrupted TLAS reports no hit.
class AccelerationStructureFixture
{
public:
    AccelerationStructureFixture(VkRenderDevice& device, VkMemoryAllocator& allocator)
        : m_device(device), m_allocator(allocator)
    {
        VkDevice vkDevice = m_device.GetDevice();
        REQUIRE(VkExt::vkCreateAccelerationStructureKHR != nullptr);
        REQUIRE(VkExt::vkDestroyAccelerationStructureKHR != nullptr);
        REQUIRE(VkExt::vkCmdBuildAccelerationStructuresKHR != nullptr);
        REQUIRE(VkExt::vkGetAccelerationStructureBuildSizesKHR != nullptr);
        REQUIRE(VkExt::vkGetAccelerationStructureDeviceAddressKHR != nullptr);

        // A triangle at z = 2 facing the ray along +z. Vertex data is host-visible and written before the
        // build node records; the build node's first command is a HOST_WRITE -> AS_BUILD barrier.
        constexpr float kVertices[3][3] = {{-1.0F, -1.0F, 2.0F}, {1.0F, -1.0F, 2.0F}, {0.0F, 1.0F, 2.0F}};
        constexpr uint32_t kIndices[3] = {0, 1, 2};
        constexpr VkBufferUsageFlags kGeometryUsage =
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        m_vertex = AllocateBuffer(sizeof(kVertices), kGeometryUsage, VMA_MEMORY_USAGE_CPU_TO_GPU, "RayQueryVertices",
                                  PoolType::Default);
        m_index = AllocateBuffer(sizeof(kIndices), kGeometryUsage, VMA_MEMORY_USAGE_CPU_TO_GPU, "RayQueryIndices",
                                 PoolType::Default);
        WriteMapped(m_vertex, kVertices, sizeof(kVertices));
        WriteMapped(m_index, kIndices, sizeof(kIndices));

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

        m_blasBacking = AllocateAsBacking(blasSizes.accelerationStructureSize, "RayQueryBlas");
        m_blas = CreateAccelerationStructure(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, m_blasBacking,
                                             blasSizes.accelerationStructureSize);
        m_blasAddress = GetAccelerationStructureAddress(m_blas);

        // The instance buffer references the built BLAS. Writing it is a host write in CPU_TO_GPU memory;
        // the build node's host barrier makes it visible to the TLAS build.
        VkAccelerationStructureInstanceKHR instance{};
        instance.transform.matrix[0][0] = 1.0F;
        instance.transform.matrix[1][1] = 1.0F;
        instance.transform.matrix[2][2] = 1.0F;
        instance.mask = 0xFF;
        instance.accelerationStructureReference = m_blasAddress;
        m_instance = AllocateBuffer(sizeof(instance), kGeometryUsage, VMA_MEMORY_USAGE_CPU_TO_GPU, "RayQueryInstance",
                                    PoolType::Default);
        WriteMapped(m_instance, &instance, sizeof(instance));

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

        m_tlasBacking = AllocateAsBacking(tlasSizes.accelerationStructureSize, "RayQueryTlas");
        m_tlas = CreateAccelerationStructure(VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, m_tlasBacking,
                                             tlasSizes.accelerationStructureSize);
        m_tlasAddress = GetAccelerationStructureAddress(m_tlas);

        // Scratch is reused for the BLAS and TLAS builds; the BLAS-to-TLAS barrier orders the two. The BVH
        // pool aligns allocations to at least the scratch alignment (256 on RADV), which the build needs.
        VkPhysicalDeviceAccelerationStructurePropertiesKHR asProperties{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        m_device.GetPhysicalDeviceProperties(asProperties);
        const VkDeviceSize scratchSize = std::max(blasSizes.buildScratchSize, tlasSizes.buildScratchSize);
        m_scratch =
            AllocateBuffer(scratchSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                           VMA_MEMORY_USAGE_GPU_ONLY, "RayQueryScratch", PoolType::BVH);
        const VkDeviceAddress scratchAlignment = std::max<VkDeviceAddress>(
            asProperties.minAccelerationStructureScratchOffsetAlignment, kAccelerationStructureAlignment);
        if ((m_scratch.address % scratchAlignment) != 0)
        {
            throw std::runtime_error("RayQuery fixture: BVH-pool scratch address " + std::to_string(m_scratch.address) +
                                     " is not aligned to " + std::to_string(scratchAlignment));
        }
        m_tlasAccessor.Reset(m_tlas, m_tlasAddress, m_tlasBacking.buffer);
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

    /// @return The TLAS wrapper to import into the graph.
    IGraphAccelerationStructure* TlasResource() { return &m_tlasAccessor; }
    /// @return The TLAS address the shader casts to an acceleration structure.
    VkDeviceAddress TlasAddress() const { return m_tlasAddress; }

private:
    FixtureBuffer AllocateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VmaMemoryUsage memoryUsage,
                                 const char* sName, PoolType poolType)
    {
        FixtureBuffer result;
        m_allocator.AllocateBuffer(size, usage, memoryUsage, result.buffer, result.allocation, sName, poolType);
        if ((usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0)
        {
            result.address = m_device.GetBufferDeviceAddress(result.buffer);
        }
        return result;
    }

    FixtureBuffer AllocateAsBacking(VkDeviceSize size, const char* sName)
    {
        const FixtureBuffer result = AllocateBuffer(
            size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VMA_MEMORY_USAGE_GPU_ONLY, sName, PoolType::BVH);
        if ((result.address % kAccelerationStructureAlignment) != 0)
        {
            throw std::runtime_error("RayQuery fixture: acceleration-structure backing address " +
                                     std::to_string(result.address) + " is not 256-byte aligned");
        }
        return result;
    }

    VkAccelerationStructureKHR CreateAccelerationStructure(VkAccelerationStructureTypeKHR type,
                                                           const FixtureBuffer& backing, VkDeviceSize size)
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

    void WriteMapped(FixtureBuffer& fixtureBuffer, const void* pData, size_t size)
    {
        void* pMapped = nullptr;
        m_allocator.MapBuffer(fixtureBuffer.allocation, &pMapped);
        std::memcpy(pMapped, pData, size);
        m_allocator.UnmapBuffer(fixtureBuffer.allocation);
    }

    void FreeBuffer(FixtureBuffer& fixtureBuffer)
    {
        if (fixtureBuffer.buffer == VK_NULL_HANDLE && fixtureBuffer.allocation == nullptr) return;
        m_allocator.FreeBuffer(fixtureBuffer.buffer, fixtureBuffer.allocation);
        fixtureBuffer.address = 0;
    }

    VkRenderDevice& m_device;
    VkMemoryAllocator& m_allocator;

    FixtureBuffer m_vertex;
    FixtureBuffer m_index;
    FixtureBuffer m_instance;
    FixtureBuffer m_scratch;
    FixtureBuffer m_blasBacking;
    FixtureBuffer m_tlasBacking;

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
    TestAccelerationStructure m_tlasAccessor;
};

/// Declares the BuildTLAS -> RayQuery graph over `asFixture`'s TLAS and one output buffer.
void DeclareRayQueryGraph(RenderGraphBuilder& builder, AccelerationStructureFixture& asFixture)
{
    builder.ImportResource("RayQueryTLAS", asFixture.TlasResource());
    builder.AddResource("RayQueryOutput", BufferResourceDesc{.count = 4,
                                                             .stride = sizeof(uint32_t),
                                                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                             .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                             .lifetime = ResourceLifetime::Persistent});

    // The build node declares the acceleration-structure write; the graph places the build stage and
    // emits its build -> read barrier. It has no pipeline, so it also needs no heap descriptor.
    builder.AddNode(
        {.nodeName = "BuildTLAS",
         .queueType = QueueType::COMPUTE,
         .resourceUses = {{.handle = ResourceHandle("RayQueryTLAS"),
                           .io = ResourceIOType::WRITE,
                           .usage = ResourceUsage::ACCEL_STRUCTURE,
                           .kind = ResourceKind::ACCELERATION_STRUCTURE}},
         .execute = [&asFixture](RenderGraphNodeContext& context) { asFixture.RecordBuild(context.commandBuffer); }});

    // The ray-query pass reads the structure at the compute stage (rayQuery enabled, RT pipeline not
    // required) and writes the committed-hit flag through the heap.
    builder.AddNode({.nodeName = "RayQuery",
                     .queueType = QueueType::COMPUTE,
                     .resourceUses = {{.handle = ResourceHandle("RayQueryTLAS"),
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                                       .kind = ResourceKind::ACCELERATION_STRUCTURE},
                                      {.handle = ResourceHandle("RayQueryOutput"),
                                       .io = ResourceIOType::WRITE,
                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                       .kind = ResourceKind::BUFFER}},
                     .shaderNames = {"rayQuery.comp"},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         const std::optional<uint32_t> outputIndex =
                             context.GetHeapIndex(ResourceHandle("RayQueryOutput"), ResourceUsage::STORAGE_BUFFER);
                         REQUIRE(outputIndex.has_value());
                         const auto* pTlas = context.GetResource<IGraphAccelerationStructure>("RayQueryTLAS");
                         REQUIRE(pTlas != nullptr);
                         struct Push
                         {
                             uint32_t outputIndex;
                             uint32_t padding;
                             VkDeviceAddress tlasAddress;
                         };
                         static_assert(sizeof(Push) == 16);
                         const Push push{*outputIndex, 0, pTlas->GetDeviceAddress()};
                         context.PushData(0, std::as_bytes(std::span{&push, 1}));
                         vkCmdDispatch(context.commandBuffer, 1, 1, 1);
                     }});
    builder.AddDependency("BuildTLAS", "RayQuery");
}

const CompiledRenderGraphNode* FindNode(RenderGraphBuilder& builder, const std::string& name)
{
    for (const CompiledRenderGraphNode& node : builder.GetCompiledGraph().GetNodes())
    {
        if (node.name == name) return &node;
    }
    return nullptr;
}

const ResolvedResourceUse* FindUse(const CompiledRenderGraphNode& node, const ResourceHandle& handle, ResourceIOType io)
{
    for (const ResolvedResourceUse& use : node.resourceUses)
    {
        if (use.handle == handle && use.io == io) return &use;
    }
    return nullptr;
}

/// Builds, runs and checks the ray-query graph on a device with heap + ray query, optionally with the
/// RT pipeline requested alongside it.
void RunRayQueryGraph(bool bWithRayTracingPipeline)
{
    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = bWithRayTracingPipeline;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();
    if (bWithRayTracingPipeline)
    {
        fixture.RequireRayTracingPipeline();
        REQUIRE(fixture.device.IsRayQueryEnabled());
    }
    else
    {
        CHECK_FALSE(fixture.device.IsRayTracingPipelineEnabled());
    }
    REQUIRE(fixture.device.IsAccelerationStructureEnabled());

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const RayQueryShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    DeclareRayQueryGraph(builder, asFixture);
    builder.Build();

    // The graph resolved the AS uses to the stages M4 requires: build for the writer, compute for the
    // ray-query reader. The pipeline is a compute pipeline even when the RT pipeline is enabled.
    const CompiledRenderGraphNode* pBuildNode = FindNode(builder, "BuildTLAS");
    REQUIRE(pBuildNode != nullptr);
    const ResolvedResourceUse* pBuildUse = FindUse(*pBuildNode, "RayQueryTLAS", ResourceIOType::WRITE);
    REQUIRE(pBuildUse != nullptr);
    CHECK(pBuildUse->stages == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(pBuildUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);

    const CompiledRenderGraphNode* pQueryNode = FindNode(builder, "RayQuery");
    REQUIRE(pQueryNode != nullptr);
    REQUIRE(pQueryNode->pipeline != VK_NULL_HANDLE);
    CHECK(pQueryNode->bindingPoint == VK_PIPELINE_BIND_POINT_COMPUTE);
    CHECK_FALSE(pQueryNode->isRayTracing);
    const ResolvedResourceUse* pReadUse = FindUse(*pQueryNode, "RayQueryTLAS", ResourceIOType::READ);
    REQUIRE(pReadUse != nullptr);
    CHECK(pReadUse->stages == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    CHECK(pReadUse->access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    // Zero the output so a node that never ran cannot report the expected hit by accident.
    IGraphBuffer* pOutput = static_cast<IGraphBuffer*>(builder.ResolveResource("RayQueryOutput"));
    REQUIRE(pOutput != nullptr);
    const uint32_t zero = 0;
    pOutput->SetData(&zero, sizeof(zero));

    builder.Execute();
    builder.WaitIdle();

    uint32_t hit = 0;
    const auto* pMapped = static_cast<const uint32_t*>(pOutput->Map());
    REQUIRE(pMapped != nullptr);
    std::memcpy(&hit, pMapped, sizeof(hit));
    pOutput->Unmap();
    INFO("ray-query committed-hit flag: " << hit);
    CHECK(hit == kExpectedHit);
}
}  // namespace

TEST_CASE("RenderGraph ray query: a compute node traces a TLAS without requiring the RT pipeline",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // M4 acceptance: the same compute ray-query graph runs in a ray-query-only configuration and in one
    // where the RT pipeline is also enabled. RT-pipeline presence must not change the compute stage or
    // make ray query depend on it.
    SECTION("ray query only (RT pipeline absent)") { RunRayQueryGraph(/*bWithRayTracingPipeline=*/false); }
    SECTION("ray query with the RT pipeline enabled") { RunRayQueryGraph(/*bWithRayTracingPipeline=*/true); }
}

TEST_CASE("RenderGraph ray query: a ray-query shader and AS read are rejected without the ray-query tier",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // The RT pipeline being enabled does not make ray query legal. A compute node whose shader requires
    // rayQuery is rejected at AddNode by name, before the module reaches vkCreateShaderModule; an AS read
    // on a compute node is rejected by the stage/tier policy with the node and resource named.
    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = false;
    request.bRayTracingPipeline = true;
    HeapTestDevice fixture(request);
    fixture.RequireHeap();
    if (!fixture.capabilities.bRayTracingPipelineSupported)
    {
        SkipHeapCase(
            "this device does not expose VK_KHR_ray_tracing_pipeline, so the RT-pipeline-without-ray-"
            "query configuration cannot be created");
    }
    fixture.RequireRayTracingPipeline();
    REQUIRE_FALSE(fixture.device.IsRayQueryEnabled());

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const RayQueryShaderSource shaderSource;
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

    RenderGraphBuilder shaderBuilder(RenderGraphServices{.device = &fixture.device,
                                                         .resourceAllocator = &graphAllocator,
                                                         .descriptorHeap = &heap,
                                                         .shaderSource = &shaderSource});
    shaderBuilder.AddResource("RayQueryOutput", BufferResourceDesc{.count = 4,
                                                                   .stride = sizeof(uint32_t),
                                                                   .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                   .memoryProperties = GraphMemoryUsage::CpuToGpu});
    RenderGraphNodeCreateInfo deniedShader;
    deniedShader.nodeName = "RayQueryDenied";
    deniedShader.queueType = QueueType::COMPUTE;
    deniedShader.resourceUses = {{.handle = ResourceHandle("RayQueryOutput"),
                                  .io = ResourceIOType::WRITE,
                                  .usage = ResourceUsage::STORAGE_BUFFER,
                                  .kind = ResourceKind::BUFFER}};
    deniedShader.shaderNames = {"rayQuery.comp"};
    deniedShader.execute = [](RenderGraphNodeContext&) {};
    CHECK_THROWS_WITH(shaderBuilder.AddNode(deniedShader), ContainsSubstring("Node 'RayQueryDenied'") &&
                                                               ContainsSubstring("rayQuery") &&
                                                               ContainsSubstring("VK_KHR_ray_query"));

    RenderGraphBuilder barrierBuilder(RenderGraphServices{.device = &fixture.device,
                                                          .resourceAllocator = &graphAllocator,
                                                          .descriptorHeap = &heap,
                                                          .shaderSource = &shaderSource});
    barrierBuilder.ImportResource("RayQueryTLAS", asFixture.TlasResource());
    RenderGraphNodeCreateInfo deniedRead;
    deniedRead.nodeName = "RayQueryReadDenied";
    deniedRead.queueType = QueueType::COMPUTE;
    deniedRead.resourceUses = {{.handle = ResourceHandle("RayQueryTLAS"),
                                .io = ResourceIOType::READ,
                                .usage = ResourceUsage::ACCEL_STRUCTURE,
                                .kind = ResourceKind::ACCELERATION_STRUCTURE}};
    deniedRead.execute = [](RenderGraphNodeContext&) {};
    CHECK_THROWS_WITH(barrierBuilder.AddNode(deniedRead),
                      ContainsSubstring("Node 'RayQueryReadDenied'") && ContainsSubstring("'RayQueryTLAS'") &&
                          ContainsSubstring("VK_KHR_ray_query") && ContainsSubstring("rayQuery"));
}

TEST_CASE("RenderGraph ray query: a ray-tracing AS read still requires the RT pipeline tier",
          "[RenderGraphBuilder][RayQuery][DescriptorHeap]")
{
    // The other half of the stage policy: a RAY_TRACING node reading an acceleration structure depends on
    // the RT pipeline tier even when ray query is enabled. On a ray-query-only device AddNode names the
    // missing VK_KHR_ray_tracing_pipeline feature before any pipeline is built.
    HeapDeviceFeatureRequest request;
    request.bMeshShader = false;
    request.bRayQuery = true;
    request.bRayTracingPipeline = false;
    HeapTestDevice fixture(request);
    fixture.RequireRayQuery();
    REQUIRE_FALSE(fixture.device.IsRayTracingPipelineEnabled());
    REQUIRE(fixture.device.IsAccelerationStructureEnabled());

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    AccelerationStructureFixture asFixture(fixture.device, fixture.allocator);

    RenderGraphBuilder builder(
        RenderGraphServices{.device = &fixture.device, .resourceAllocator = &graphAllocator, .descriptorHeap = &heap});
    builder.ImportResource("RayQueryTLAS", asFixture.TlasResource());
    RenderGraphNodeCreateInfo traceNode;
    traceNode.nodeName = "TraceDenied";
    traceNode.queueType = QueueType::RAY_TRACING;
    traceNode.resourceUses = {{.handle = ResourceHandle("RayQueryTLAS"),
                               .io = ResourceIOType::READ,
                               .usage = ResourceUsage::ACCEL_STRUCTURE,
                               .kind = ResourceKind::ACCELERATION_STRUCTURE}};
    traceNode.execute = [](RenderGraphNodeContext&) {};
    CHECK_THROWS_WITH(builder.AddNode(traceNode),
                      ContainsSubstring("Node 'TraceDenied'") && ContainsSubstring("'RayQueryTLAS'") &&
                          ContainsSubstring("VK_KHR_ray_tracing_pipeline") && ContainsSubstring("rayTracingPipeline"));
}
