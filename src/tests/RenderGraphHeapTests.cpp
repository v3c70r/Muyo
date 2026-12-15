// Descriptor-heap hardening: device scope, Build-time validation and capacity diagnostics (#336, #337,
// #339, #340, #351, #352).
//
// These cases need a real device because the failures are about device features and device limits. The
// fixture requests the descriptor-heap extensions only when the physical device exposes both extensions
// and both features; otherwise the device is still created and every heap case skips with a loud reason,
// while the [heap test device] line records which capability was missing.
//
// No shader compiler is required: the GLSL descriptor-heap compute modules live in HeapTestShaders.h as
// SPIR-V words, with their source and compile command recorded there.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "Debug.h"
#include "DescriptorHeapService.h"
#include "HeapTestShaders.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeResource.h"
#include "RenderGraph/ShaderSourceProvider.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using Catch::Matchers::ContainsSubstring;

/// What the selected physical device reports for the heap path and its GLSL array-indexing prerequisites.
struct DeviceHeapCapabilities
{
    bool bHeapExtensionsSupported = false;               ///< Both extensions and both features are present.
    bool bStorageBufferArrayNonUniformIndexing = false;  ///< The Vulkan 1.2 feature GLSL heap arrays need.
    bool bRayTracingSupported = false;                   ///< RT extensions and features, when compiled in.
};

DeviceHeapCapabilities QueryDeviceHeapCapabilities(VkPhysicalDevice physicalDevice)
{
    uint32_t nExtensionCount = 0;
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, nullptr));
    std::vector<VkExtensionProperties> extensions(nExtensionCount);
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, extensions.data()));
    const bool bExtensions = HasDeviceExtension(extensions, VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME) &&
                             HasDeviceExtension(extensions, VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME);

    VkPhysicalDeviceDescriptorHeapFeaturesEXT heapFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 heapQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    heapQuery.pNext = &heapFeatures;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &heapQuery);

    VkPhysicalDeviceShaderUntypedPointersFeaturesKHR untypedFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_UNTYPED_POINTERS_FEATURES_KHR};
    VkPhysicalDeviceFeatures2 untypedQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    untypedQuery.pNext = &untypedFeatures;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &untypedQuery);

    VkPhysicalDeviceVulkan12Features features12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 features12Query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features12Query.pNext = &features12;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &features12Query);

    DeviceHeapCapabilities capabilities;
    capabilities.bHeapExtensionsSupported =
        bExtensions && heapFeatures.descriptorHeap == VK_TRUE && untypedFeatures.shaderUntypedPointers == VK_TRUE;
    capabilities.bStorageBufferArrayNonUniformIndexing =
        features12.shaderStorageBufferArrayNonUniformIndexing == VK_TRUE;
#ifdef FEATURE_RAY_TRACING
    // A ray-tracing build's VkMemoryAllocator creates SBT/BVH pools during Initialize, and their buffer
    // usage bits require the ray-tracing extensions to be enabled on the device (#287). Query before
    // enabling, the same way the heap extensions are checked.
    const bool bRayTracingExtensions = HasDeviceExtension(extensions, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                                       HasDeviceExtension(extensions, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) &&
                                       HasDeviceExtension(extensions, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
    VkPhysicalDeviceFeatures2 rtQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    rtQuery.pNext = &asFeatures;
    asFeatures.pNext = &rtFeatures;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &rtQuery);
    capabilities.bRayTracingSupported = bRayTracingExtensions && asFeatures.accelerationStructure == VK_TRUE &&
                                        rtFeatures.rayTracingPipeline == VK_TRUE;
#endif
    return capabilities;
}

/// Prints a loud, self-describing scope line once per process, then lets a case skip without pretending
/// it ran.
void SkipHeapCase(const std::string& reason)
{
    std::cerr << "[heap test] SKIP: " << reason << std::endl;
    SKIP(reason);
}

/// A validated device with the descriptor-heap chain requested when the device supports it, plus the VMA
/// allocator the graph allocator needs. No engine, no globals: the same construction the standalone
/// graph tests use, with the heap extensions added for this suite.
class HeapTestDevice
{
public:
    HeapTestDevice()
    {
        device.Initialize({GetValidationExtensionName()}, {GetValidationLayerName()});
        device.InitializeDebugMessenger();
        capabilities = QueryDeviceHeapCapabilities(device.GetPhysicalDevice());
        vkGetPhysicalDeviceProperties(device.GetPhysicalDevice(), &properties);

        std::vector<const char*> deviceExtensions;
        if (capabilities.bHeapExtensionsSupported)
        {
            deviceExtensions.push_back(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME);
            deviceExtensions.push_back(VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME);
        }
#ifdef FEATURE_RAY_TRACING
        bAllocatorAvailable = capabilities.bRayTracingSupported;
        VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingPipelineFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
        std::vector<void*> deviceFeatures;
        if (capabilities.bRayTracingSupported)
        {
            deviceExtensions.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
            deviceExtensions.push_back(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
            deviceExtensions.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
            accelerationStructureFeatures.accelerationStructure = VK_TRUE;
            rayTracingPipelineFeatures.rayTracingPipeline = VK_TRUE;
            deviceFeatures.push_back(&accelerationStructureFeatures);
            deviceFeatures.push_back(&rayTracingPipelineFeatures);
        }
        device.CreateDevice(deviceExtensions, {}, nullptr, deviceFeatures);
#else
        device.CreateDevice(deviceExtensions, {});
#endif
        device.CreateCommandPools();
        // In a ray-tracing build the VMA allocator cannot initialise without the RT extensions enabled.
        if (bAllocatorAvailable)
        {
            allocator.Initalize(&device);
        }
        LogDevice();
    }

    ~HeapTestDevice()
    {
        device.DestroyCommandPools();
        if (bAllocatorAvailable) allocator.Unintialize();
        device.DestroyDevice();
        device.Unintialize();
    }

    HeapTestDevice(const HeapTestDevice&) = delete;
    HeapTestDevice& operator=(const HeapTestDevice&) = delete;

    /// Skip the case loudly unless this device supports and enabled the heap path.
    void RequireHeap() const
    {
        if (!bAllocatorAvailable)
        {
            SkipHeapCase("this ray-tracing build requires VK_KHR_ray_tracing_pipeline for the VMA allocator, and " +
                         std::string(properties.deviceName) +
                         " does not expose it; the heap cases did not run in this configuration");
        }
        if (!capabilities.bHeapExtensionsSupported)
        {
            SkipHeapCase("descriptor heap unsupported on " + std::string(properties.deviceName) +
                         " (VK_EXT_descriptor_heap + VK_KHR_shader_untyped_pointers and both features are "
                         "required); this case did not exercise the heap path");
        }
        REQUIRE(device.IsDescriptorHeapEnabled());
        REQUIRE(device.IsShaderUntypedPointersEnabled());
    }

    VkRenderDevice device;
    VkMemoryAllocator allocator;
    VkPhysicalDeviceProperties properties{};
    DeviceHeapCapabilities capabilities;

private:
    bool bAllocatorAvailable = true;

    void LogDevice()
    {
        static bool bLogged = false;
        if (bLogged) return;
        bLogged = true;
        VkPhysicalDeviceDriverProperties driverProperties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties2.pNext = &driverProperties;
        vkGetPhysicalDeviceProperties2(device.GetPhysicalDevice(), &properties2);

        std::cerr << "[heap test device] " << properties.deviceName << " (Vulkan "
                  << VK_VERSION_MAJOR(properties.apiVersion) << "." << VK_VERSION_MINOR(properties.apiVersion) << "."
                  << VK_VERSION_PATCH(properties.apiVersion) << ", driver=" << driverProperties.driverName << " "
                  << driverProperties.driverInfo
                  << ") - validation: " << (device.IsValidationLayerEnabled() ? "layer enabled" : "layer NOT enabled")
                  << ", messenger=" << (device.HasDebugMessenger() ? "installed" : "NOT installed")
                  << "; heap: descriptorHeap=" << (capabilities.bHeapExtensionsSupported ? "supported" : "unsupported")
                  << " (" << (device.IsDescriptorHeapEnabled() ? "enabled" : "not enabled")
                  << "), shaderStorageBufferArrayNonUniformIndexing="
                  << (capabilities.bStorageBufferArrayNonUniformIndexing ? "supported" : "unsupported") << " ("
                  << (device.IsShaderStorageBufferArrayNonUniformIndexingEnabled() ? "enabled" : "not enabled")
                  << "); limits: maxStorageBufferRange=" << properties.limits.maxStorageBufferRange
                  << ", maxUniformBufferRange=" << properties.limits.maxUniformBufferRange
                  << ", maxPushDataSize=" << device.GetDescriptorHeapProperties().maxPushDataSize << std::endl;
    }
};

/// The two embedded GLSL modules, served through the public shader-source provider so the test needs no
/// `shaders/` directory and no compiler.
class MemoryShaderSource final : public IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "heapCopy")
        {
            return std::vector<uint32_t>(std::begin(TestShaders::HeapCopyWords), std::end(TestShaders::HeapCopyWords));
        }
        if (shaderName == "heapDynIndex")
        {
            return std::vector<uint32_t>(std::begin(TestShaders::HeapDynIndexWords),
                                         std::end(TestShaders::HeapDynIndexWords));
        }
        return std::nullopt;
    }
};

/// The node's push layout must match the GLSL `Push` block: two 32-bit heap indices.
struct HeapCopyPush
{
    uint32_t inputIndex;
    uint32_t outputIndex;
};

/// The eager form of `ResolveResource`'s IGraphBuffer view: the callback/readback side of the public
/// surface takes non-const `IGraphBuffer*`, while `ResolveResource` returns const (#341).
IGraphBuffer* ResolveMutableBuffer(RenderGraphBuilder& builder, const ResourceHandle& handle)
{
    const IGraphResource* pResource = builder.ResolveResource(handle);
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
    return const_cast<IGraphBuffer*>(static_cast<const IGraphBuffer*>(pResource));
}

/// A node callback that records the two heap indices as the shader's push block and dispatches one workgroup.
RenderGraphNodeCallback MakeHeapCopyExecute(const ResourceHandle& inputHandle, const ResourceHandle& outputHandle)
{
    return [inputHandle, outputHandle](RenderGraphNodeContext& context)
    {
        const std::optional<uint32_t> inputIndex = context.GetHeapIndex(inputHandle, ResourceUsage::STORAGE_BUFFER);
        const std::optional<uint32_t> outputIndex = context.GetHeapIndex(outputHandle, ResourceUsage::STORAGE_BUFFER);
        REQUIRE(inputIndex.has_value());
        REQUIRE(outputIndex.has_value());
        const HeapCopyPush push{*inputIndex, *outputIndex};
        context.PushData(0, std::as_bytes(std::span{&push, 1}));
        vkCmdDispatch(context.commandBuffer, 1, 1, 1);
    };
}

/// A fake imported buffer for checks that must run before any Vulkan call touches it (an oversize range
/// would otherwise require allocating a buffer larger than the device's own descriptor limit).
class FakeImportedBuffer final : public IGraphBuffer
{
public:
    FakeImportedBuffer(size_t size, VkBufferUsageFlags usage) : m_size(size), m_usage(usage) {}

    VkBuffer buffer() const override { return VK_NULL_HANDLE; }
    size_t GetSize() const override { return m_size; }
    size_t GetCapacity() const override { return m_size; }
    VkBufferUsageFlags GetBufferUsage() const override { return m_usage; }
    VmaMemoryUsage GetMemoryUsage() const override { return VMA_MEMORY_USAGE_GPU_ONLY; }
    ResourceKind GetResourceKind() const override { return ResourceKind::BUFFER; }
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_BUFFER; }
    void SetDebugName(const std::string&) const override {}
    void* Map() override { return nullptr; }
    void Unmap() override {}
    void SetData(const void*, size_t) override {}

private:
    size_t m_size;
    VkBufferUsageFlags m_usage;
};

/// A small persistent graph-owned buffer declaration for the capacity and usage cases.
BufferResourceDesc PersistentStorageBuffer(uint64_t count = 1, uint64_t stride = sizeof(uint32_t))
{
    return BufferResourceDesc{.count = count,
                              .stride = stride,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              .memoryProperties = VMA_MEMORY_USAGE_CPU_TO_GPU,
                              .lifetime = ResourceLifetime::Persistent};
}
}  // namespace

TEST_CASE("Descriptor heap: a dynamically indexed GLSL heap buffer array creates its module and runs",
          "[DescriptorHeap][GLSL]")
{
    // #336. On the old device chain, creating this module under validation aborted with
    // "SPIR-V Capability StorageBufferArrayNonUniformIndexing was declared, but ... requires
    // VkPhysicalDeviceVulkan12Features::shaderStorageBufferArrayNonUniformIndexing".
    HeapTestDevice fixture;
    fixture.RequireHeap();
    if (!fixture.capabilities.bStorageBufferArrayNonUniformIndexing)
    {
        SkipHeapCase("device " + std::string(fixture.properties.deviceName) +
                     " lacks VkPhysicalDeviceVulkan12Features::shaderStorageBufferArrayNonUniformIndexing; a GLSL "
                     "heap client is limited to constant indices on it");
    }
    REQUIRE(fixture.device.IsShaderStorageBufferArrayNonUniformIndexingEnabled());

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const MemoryShaderSource shaderSource;

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    // The imported input carries the address bit itself; the graph-owned output deliberately does not
    // declare it, so the same run proves the graph adds it (#337) and the GLSL dynamic index works (#336).
    std::unique_ptr<IGraphBuffer> pInput = graphAllocator.CreateBuffer(
        sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VMA_MEMORY_USAGE_CPU_TO_GPU, "HeapDynInput", GraphBufferPool::Default);
    const uint32_t inputValue = 41;
    pInput->SetData(&inputValue, sizeof(inputValue));
    builder.ImportResource("HeapDynInput", pInput.get());
    builder.AddResource("HeapDynOutput", PersistentStorageBuffer());
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "HeapDynCopy",
                                              .queueType = QueueType::COMPUTE,
                                              .resourceUses = {{.handle = ResourceHandle("HeapDynInput"),
                                                                .io = ResourceIOType::READ,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER},
                                                               {.handle = ResourceHandle("HeapDynOutput"),
                                                                .io = ResourceIOType::WRITE,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER}},
                                              .shaderNames = {"heapDynIndex"},
                                              .execute = MakeHeapCopyExecute("HeapDynInput", "HeapDynOutput")});

    builder.Build();
    IGraphBuffer* pOutput = ResolveMutableBuffer(builder, "HeapDynOutput");
    CHECK((pOutput->GetBufferUsage() & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0);
    builder.Execute();
    builder.WaitIdle();

    const auto* pMapped = static_cast<const uint32_t*>(pOutput->Map());
    REQUIRE(pMapped != nullptr);
    CHECK(*pMapped == inputValue + 1);
    pOutput->Unmap();
}

TEST_CASE("Descriptor heap: graph-owned heap buffers gain the device-address bit and imports must carry it",
          "[DescriptorHeap][Usage]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const MemoryShaderSource shaderSource;
    const RenderGraphServices services{.device = &fixture.device,
                                       .resourceAllocator = &graphAllocator,
                                       .descriptorHeap = &heap,
                                       .shaderSource = &shaderSource};

    SECTION("a graph-owned buffer declared without the bit is allocated with it")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("OwnedHeapBuffer", PersistentStorageBuffer());
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "OwnedHeapNode",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("OwnedHeapBuffer"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});
        CHECK_NOTHROW(builder.Build());

        IGraphBuffer* pBuffer = ResolveMutableBuffer(builder, "OwnedHeapBuffer");
        CHECK((pBuffer->GetBufferUsage() & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0);
        CHECK((pBuffer->GetBufferUsage() & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) != 0);
    }

    SECTION("an imported buffer without the bit is rejected at Build naming resource and usage")
    {
        std::unique_ptr<IGraphBuffer> pNoAddress =
            graphAllocator.CreateBuffer(sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                        VMA_MEMORY_USAGE_CPU_TO_GPU, "ImportedNoAddress", GraphBufferPool::Default);
        RenderGraphBuilder builder(services);
        builder.ImportResource("ImportedNoAddress", pNoAddress.get());
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "ImportedNoAddressNode",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("ImportedNoAddress"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("ImportedNoAddress") &&
                                               ContainsSubstring("VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT"));
    }

    SECTION("an imported buffer that already carries the bit builds")
    {
        std::unique_ptr<IGraphBuffer> pWithAddress = graphAllocator.CreateBuffer(
            sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU, "ImportedWithAddress", GraphBufferPool::Default);
        RenderGraphBuilder builder(services);
        builder.ImportResource("ImportedWithAddress", pWithAddress.get());
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "ImportedWithAddressNode",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("ImportedWithAddress"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_NOTHROW(builder.Build());
    }

    SECTION("a graph-owned transient heap buffer is allocated with the bit")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("TransientHeapBuffer", BufferResourceDesc{.count = 1,
                                                                      .stride = sizeof(uint32_t),
                                                                      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                      .memoryProperties = VMA_MEMORY_USAGE_CPU_TO_GPU,
                                                                      .lifetime = ResourceLifetime::Transient});
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "TransientHeapNode",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("TransientHeapBuffer"),
                                                                    .io = ResourceIOType::WRITE,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});
        CHECK_NOTHROW(builder.Build());

        IGraphBuffer* pBuffer = ResolveMutableBuffer(builder, "TransientHeapBuffer");
        CHECK((pBuffer->GetBufferUsage() & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0);
    }
}

TEST_CASE("Descriptor heap: a buffer range above the device limit fails at Build naming resource, size and limit",
          "[DescriptorHeap][Range]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const MemoryShaderSource shaderSource;
    const RenderGraphServices services{.device = &fixture.device,
                                       .resourceAllocator = &graphAllocator,
                                       .descriptorHeap = &heap,
                                       .shaderSource = &shaderSource};

    SECTION("graph-owned storage buffer declared larger than maxStorageBufferRange")
    {
        const uint64_t nLimit = fixture.properties.limits.maxStorageBufferRange;
        const uint64_t nOversize = nLimit + 1;
        RenderGraphBuilder builder(services);
        builder.AddResource("HugeStorageBuffer", PersistentStorageBuffer(nOversize, 1));
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindHugeStorageBuffer",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("HugeStorageBuffer"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(),
                          ContainsSubstring("HugeStorageBuffer") && ContainsSubstring(std::to_string(nOversize)) &&
                              ContainsSubstring("maxStorageBufferRange") && ContainsSubstring(std::to_string(nLimit)));
    }

    SECTION("imported storage buffer whose size is above maxStorageBufferRange")
    {
        const uint64_t nLimit = fixture.properties.limits.maxStorageBufferRange;
        const uint64_t nOversize = nLimit + 1;
        const FakeImportedBuffer oversizeBuffer(
            static_cast<size_t>(nOversize),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        RenderGraphBuilder builder(services);
        builder.ImportResource("OversizeImportedBuffer", &oversizeBuffer);
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindOversizeImportedBuffer",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("OversizeImportedBuffer"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("OversizeImportedBuffer") &&
                                               ContainsSubstring(std::to_string(nOversize)) &&
                                               ContainsSubstring("maxStorageBufferRange"));
    }

    SECTION("graph-owned uniform buffer declared larger than maxUniformBufferRange")
    {
        const uint64_t nLimit = fixture.properties.limits.maxUniformBufferRange;
        const uint64_t nOversize = nLimit + 1;
        BufferResourceDesc desc = PersistentStorageBuffer(nOversize, 1);
        desc.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        RenderGraphBuilder builder(services);
        builder.AddResource("HugeUniformBuffer", desc);
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindHugeUniformBuffer",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("HugeUniformBuffer"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::UNIFORM_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(),
                          ContainsSubstring("HugeUniformBuffer") && ContainsSubstring(std::to_string(nOversize)) &&
                              ContainsSubstring("maxUniformBufferRange") && ContainsSubstring(std::to_string(nLimit)));
    }

    SECTION("a bufferRange outside the declared buffer is rejected at Build")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("SmallBuffer", PersistentStorageBuffer(4, sizeof(uint32_t)));
        builder.AddNode(
            RenderGraphNodeCreateInfo{.nodeName = "OutOfBoundsRange",
                                      .queueType = QueueType::COMPUTE,
                                      .resourceUses = {{.handle = ResourceHandle("SmallBuffer"),
                                                        .io = ResourceIOType::READ,
                                                        .usage = ResourceUsage::STORAGE_BUFFER,
                                                        .kind = ResourceKind::BUFFER,
                                                        .bufferRange = BufferRange{.offset = 0, .size = 32}}},
                                      .shaderNames = {"heapCopy"},
                                      .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(),
                          ContainsSubstring("SmallBuffer") && ContainsSubstring("outside the buffer's 16 bytes"));
    }
}

TEST_CASE("Descriptor heap: an over-capacity graph reports needed and configured static and ring counts",
          "[DescriptorHeap][Capacity]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const MemoryShaderSource shaderSource;

    SECTION("static region: two distinct buffers against Config::bufferSlots = 1")
    {
        DescriptorHeapService heap;
        DescriptorHeapService::Config config;
        config.bufferSlots = 1;
        heap.Initialize(&fixture.device, config);
        CHECK(heap.GetConfig().bufferSlots == 1);

        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        builder.AddResource("StaticA", PersistentStorageBuffer());
        builder.AddResource("StaticB", PersistentStorageBuffer());
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindTwoStaticBuffers",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("StaticA"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER},
                                                                   {.handle = ResourceHandle("StaticB"),
                                                                    .io = ResourceIOType::WRITE,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("needs 2 static buffer descriptor") &&
                                               ContainsSubstring("Config::bufferSlots is 1"));
    }

    SECTION("ring: two per-execution uses against Config::ringSlots = 1")
    {
        DescriptorHeapService heap;
        DescriptorHeapService::Config config;
        config.ringSlots = 1;
        heap.Initialize(&fixture.device, config);

        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        builder.AddResource("Scratch", BufferResourceDesc{.count = 1,
                                                          .stride = sizeof(uint32_t),
                                                          .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                          .memoryProperties = VMA_MEMORY_USAGE_CPU_TO_GPU,
                                                          .lifetime = ResourceLifetime::Transient});
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "WriteScratch",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("Scratch"),
                                                                    .io = ResourceIOType::WRITE,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "ReadScratch",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("Scratch"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});
        builder.AddDependency("WriteScratch", "ReadScratch");

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("needs 2 ring descriptor") &&
                                               ContainsSubstring("buffer region") &&
                                               ContainsSubstring("Config::ringSlots is 1"));
    }
}

TEST_CASE("DescriptorHeapService: static and ring exhaustion report needed and configured counts",
          "[DescriptorHeap][Capacity]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pBuffer =
        graphAllocator.CreateBuffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                    VMA_MEMORY_USAGE_CPU_TO_GPU, "HeapCapacityBuffer", GraphBufferPool::Default);
    const VkDeviceAddress address = fixture.device.GetBufferDeviceAddress(pBuffer->buffer());

    DescriptorHeapService::Config config;
    config.bufferSlots = 1;
    config.ringSlots = 1;
    config.inFlightCount = 1;

    SECTION("static region")
    {
        DescriptorHeapService heap;
        heap.Initialize(&fixture.device, config);
        CHECK(heap.GetConfig().bufferSlots == 1);
        CHECK(heap.GetConfig().ringSlots == 1);
        CHECK(heap.GetConfig().inFlightCount == 1);
        CHECK(heap.GetInFlightCount() == 1);

        CHECK_NOTHROW(heap.AcquireBuffer(address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
        CHECK_THROWS_WITH(heap.AcquireBuffer(address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
                          ContainsSubstring("static buffer descriptor region exhausted") &&
                              ContainsSubstring("needs 2") && ContainsSubstring("capacity is 1") &&
                              ContainsSubstring("Config::bufferSlots"));
    }

    SECTION("execution ring")
    {
        DescriptorHeapService heap;
        heap.Initialize(&fixture.device, config);
        heap.BeginExecution(0);
        CHECK_NOTHROW(heap.AcquireBuffer(address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, true));
        CHECK_THROWS_WITH(heap.AcquireBuffer(address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, true),
                          ContainsSubstring("descriptor ring for the buffer region exhausted") &&
                              ContainsSubstring("needs at least 2") && ContainsSubstring("capacity is 1") &&
                              ContainsSubstring("Config::ringSlots"));
    }
}

TEST_CASE("Descriptor heap: a graph above the default Config reports both counts",
          "[DescriptorHeap][Capacity][Defaults]")
{
    // Issue #340: the defaults are frame-sized (256 static buffer slots, 32 ring slots per execution). A
    // graph larger than the defaults must fail with what it needs and what is configured, not with a bare
    // "exhausted".
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const MemoryShaderSource shaderSource;

    SECTION("static: 257 distinct persistent buffers against the default 256")
    {
        DescriptorHeapService heap;
        heap.Initialize(&fixture.device);
        CHECK(heap.GetConfig().bufferSlots == 256);

        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        constexpr uint32_t kStaticBufferCount = 257;
        std::vector<ResourceUse> uses;
        uses.reserve(kStaticBufferCount);
        for (uint32_t i = 0; i < kStaticBufferCount; ++i)
        {
            const std::string name = "DefaultStaticBuffer" + std::to_string(i);
            builder.AddResource(name, PersistentStorageBuffer());
            uses.push_back({.handle = ResourceHandle(name),
                            .io = ResourceIOType::READ,
                            .usage = ResourceUsage::STORAGE_BUFFER,
                            .kind = ResourceKind::BUFFER});
        }
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindDefaultStaticBuffers",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = std::move(uses),
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("needs 257 static buffer descriptor") &&
                                               ContainsSubstring("Config::bufferSlots is 256"));
    }

    SECTION("ring: 33 per-execution uses against the default 32")
    {
        DescriptorHeapService heap;
        heap.Initialize(&fixture.device);
        CHECK(heap.GetConfig().ringSlots == 32);

        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        builder.AddResource("DefaultRingScratch", BufferResourceDesc{.count = 1,
                                                                     .stride = sizeof(uint32_t),
                                                                     .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                     .memoryProperties = VMA_MEMORY_USAGE_CPU_TO_GPU,
                                                                     .lifetime = ResourceLifetime::Transient});
        constexpr uint32_t kRingUseCount = 33;
        for (uint32_t i = 0; i < kRingUseCount; ++i)
        {
            builder.AddNode(
                RenderGraphNodeCreateInfo{.nodeName = "DefaultRingUser" + std::to_string(i),
                                          .queueType = QueueType::COMPUTE,
                                          .resourceUses = {{.handle = ResourceHandle("DefaultRingScratch"),
                                                            .io = i == 0 ? ResourceIOType::WRITE : ResourceIOType::READ,
                                                            .usage = ResourceUsage::STORAGE_BUFFER,
                                                            .kind = ResourceKind::BUFFER}},
                                          .shaderNames = {"heapCopy"},
                                          .execute = [](RenderGraphNodeContext&) {}});
        }

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("needs 33 ring descriptor") &&
                                               ContainsSubstring("Config::ringSlots is 32"));
    }
}

TEST_CASE("Descriptor heap: a failed Initialize leaves the service shut down", "[DescriptorHeap][State]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    const VkPhysicalDeviceDescriptorHeapPropertiesEXT& properties = fixture.device.GetDescriptorHeapProperties();
    if (properties.maxResourceHeapSize == 0)
    {
        SkipHeapCase("device reports no finite maxResourceHeapSize; cannot force the late Initialize failure");
    }

    // A ringSlots value that pushes the resource-region requirement past maxResourceHeapSize without
    // allocating a per-slot vector: ringSlots only sizes the heap bytes, not generations. With zero static
    // slots and one in-flight execution, the heap is at least ringSlots * (three region strides).
    const VkDeviceSize nImageStride = std::max(properties.imageDescriptorSize, properties.imageDescriptorAlignment);
    const VkDeviceSize nBufferStride = std::max(properties.bufferDescriptorSize, properties.bufferDescriptorAlignment);
    const VkDeviceSize nAccelerationStride =
        std::max(fixture.device.GetDescriptorSize(VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR),
                 properties.bufferDescriptorAlignment);
    const VkDeviceSize nTotalStride = nImageStride + nBufferStride + nAccelerationStride;
    constexpr uint64_t kMaxRingSlots = std::numeric_limits<uint32_t>::max();
    if (nTotalStride == 0 || properties.maxResourceHeapSize / nTotalStride >= kMaxRingSlots)
    {
        SkipHeapCase("device's maxResourceHeapSize is too large to exceed with a uint32 ringSlots on " +
                     std::string(fixture.properties.deviceName));
    }

    DescriptorHeapService::Config oversized;
    oversized.imageSlots = 0;
    oversized.bufferSlots = 0;
    oversized.accelerationSlots = 0;
    oversized.samplerSlots = 0;
    oversized.inFlightCount = 1;
    oversized.ringSlots = static_cast<uint32_t>(properties.maxResourceHeapSize / nTotalStride + 1);

    DescriptorHeapService service;
    // Start from an initialized service, so the failure must also tear down the old heaps and clear the
    // cached properties rather than merely leave a fresh object untouched.
    service.Initialize(&fixture.device);
    REQUIRE(service.IsInitialized());
    CHECK_THROWS_WITH(service.Initialize(&fixture.device, oversized), ContainsSubstring("maxResourceHeapSize"));

    const DescriptorHeapService::Config defaultConfig;
    CHECK_FALSE(service.IsInitialized());
    CHECK(service.GetInFlightCount() == 0);
    CHECK(service.GetConfig().imageSlots == defaultConfig.imageSlots);
    CHECK(service.GetConfig().bufferSlots == defaultConfig.bufferSlots);
    CHECK(service.GetConfig().accelerationSlots == defaultConfig.accelerationSlots);
    CHECK(service.GetConfig().samplerSlots == defaultConfig.samplerSlots);
    CHECK(service.GetConfig().ringSlots == defaultConfig.ringSlots);
    CHECK(service.GetConfig().inFlightCount == defaultConfig.inFlightCount);
    CHECK(service.GetResourceHeapSize() == 0);
    CHECK(service.GetSamplerHeapSize() == 0);
    CHECK(service.GetProperties().maxResourceHeapSize == 0);
    CHECK_FALSE(service.CanUseDirectAccelerationStructure());

    // The shutdown state is retryable.
    CHECK_NOTHROW(service.Initialize(&fixture.device));
    CHECK(service.IsInitialized());
    CHECK(service.GetConfig().bufferSlots == defaultConfig.bufferSlots);
}

TEST_CASE("Descriptor heap: the ring ledger resolves an imported use's current kind",
          "[DescriptorHeap][Capacity][Imports]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    DescriptorHeapService::Config config;
    config.ringSlots = 1;
    heap.Initialize(&fixture.device, config);
    const MemoryShaderSource shaderSource;

    std::unique_ptr<IGraphBuffer> pBuffer = graphAllocator.CreateBuffer(
        sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        VMA_MEMORY_USAGE_CPU_TO_GPU, "RingLedgerBuffer", GraphBufferPool::Default);
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {4, 4, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::unique_ptr<IGraphImage> pImage =
        graphAllocator.CreateImage(imageInfo, VMA_MEMORY_USAGE_GPU_ONLY, "RingLedgerImage");

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("Repointed", pBuffer.get());
    builder.ImportResource("StillABuffer", pBuffer.get());
    const auto makeBufferNode = [](const std::string& nodeName, const std::string& handle)
    {
        return RenderGraphNodeCreateInfo{.nodeName = nodeName,
                                         .queueType = QueueType::COMPUTE,
                                         .resourceUses = {{.handle = ResourceHandle(handle),
                                                           .io = ResourceIOType::READ,
                                                           .usage = ResourceUsage::STORAGE_BUFFER,
                                                           .kind = ResourceKind::BUFFER}},
                                         .shaderNames = {"heapCopy"},
                                         .execute = [](RenderGraphNodeContext&) {}};
    };
    builder.AddNode(makeBufferNode("UseRepointed", "Repointed"));
    builder.AddNode(makeBufferNode("UseStillABuffer", "StillABuffer"));

    // AddNode validated both uses as buffers. Re-point "Repointed" to an image before Build: the node's
    // declared kind stays BUFFER, while Execute would resolve an IMAGE and skip its ring descriptor. The
    // old declared-kind ledger counted two uses against ringSlots=1 and failed here.
    builder.ImportResource("Repointed", pImage.get());
    CHECK_NOTHROW(builder.Build());
}
