#pragma once
// Library-only device fixtures shared by the `rg_tests` device suite.
//
// No renderer type and no engine global: every fixture constructs the device the way a library client
// does. Two capabilities decide what a fixture requests:
//
// - The descriptor-heap fixture requests `VK_EXT_descriptor_heap` + `VK_KHR_shader_untyped_pointers`
//   only when the selected physical device exposes both extensions and both features. Otherwise the
//   device is still created and every heap case skips loudly, while the `[heap test device]` line
//   records which capability was missing.
// - Mesh shading is requested when the selected physical device exposes `VK_EXT_mesh_shader` with
//   `meshShader`, so the mesh-pipeline cases can run; `taskShader` stays off unless a case asks for it.
// - In a ray-tracing build, the VMA allocator creates SBT/BVH pools during initialize whose buffer
//   usage bits require the ray-tracing extensions to be enabled (#287). The heap and allocator
//   fixtures therefore query the ray-tracing extensions before enabling them and skip with the named
//   reason when the device cannot provide them; a non-RT build ignores that axis.
//
// Device scope is stated through `LogTestDevice`, which delegates to `DeviceClaimLog` (#157): the first
// fixture prints the opening claim, and a later one prints again when the selected device or the
// validation scope changed, so a green run states which device, validation state and heap capability it
// actually proved and a mid-run fallback cannot hide behind the opening line.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "Debug.h"
#include "DeviceEvidence.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace Muyo::TestSupport
{
/// What the selected physical device reports for the heap path and its GLSL array-indexing prerequisites.
struct DeviceHeapCapabilities
{
    bool bHeapExtensionsSupported = false;               ///< Both extensions and both features are present.
    bool bStorageBufferArrayNonUniformIndexing = false;  ///< The Vulkan 1.2 feature GLSL heap arrays need.
    bool bMeshShaderSupported = false;                   ///< `VK_EXT_mesh_shader` with `meshShader` is present.
    bool bTaskShaderSupported = false;                   ///< `VK_EXT_mesh_shader` with `taskShader` is present.
    bool bRayTracingSupported = false;                   ///< RT extensions and features, when compiled in.
};

/// Query the physical device without enabling anything: the caller decides what to request.
inline DeviceHeapCapabilities QueryDeviceHeapCapabilities(VkPhysicalDevice physicalDevice)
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

    if (HasDeviceExtension(extensions, VK_EXT_MESH_SHADER_EXTENSION_NAME))
    {
        VkPhysicalDeviceMeshShaderFeaturesEXT meshFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 meshQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        meshQuery.pNext = &meshFeatures;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &meshQuery);
        capabilities.bMeshShaderSupported = meshFeatures.meshShader == VK_TRUE;
        capabilities.bTaskShaderSupported = meshFeatures.taskShader == VK_TRUE;
    }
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
inline void SkipHeapCase(const std::string& reason)
{
    std::cerr << "[heap test] SKIP: " << reason << std::endl;
    SKIP(reason);
}

/// @param physicalDevice Physical device to inspect.
/// @return The calibrated-timestamps extension to request (the ratified KHR name first, then EXT), or
///         nullptr when the device exposes neither.
inline const char* FindCalibratedTimestampsExtension(VkPhysicalDevice physicalDevice)
{
    uint32_t extensionCount = 0;
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, nullptr));
    std::vector<VkExtensionProperties> extensions(extensionCount);
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, extensions.data()));
    if (HasDeviceExtension(extensions, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
    {
        return VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
    }
    if (HasDeviceExtension(extensions, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
    {
        return VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
    }
    return nullptr;
}

/// Prints the device a fixture actually ran on, in the shape the engine suite uses (AGENTS.md section 4):
/// a green run on a software rasteriser is not evidence about a driver, and a single-family device does
/// not take the cross-queue path. Both of those are facts about the run, so the run states them instead
/// of leaving them to be assumed.
///
/// Every fixture built on `ValidatedDevice`/`StandaloneDevice`/`ValidatedGraphDevice` reports here, and
/// the capability cases that use them do; `HeapTestDevice` keeps its own `[heap test device]` line naming
/// its heap capabilities. The first claim prints the opening line; a later claim prints again only when
/// the selected device moved (#157's mid-run fallback) or the validation scope changed, so a fixture
/// after a fallback says on its own stderr line that it moved and names both devices instead of letting
/// the opening claim stand for a run that finished somewhere else.
inline void LogTestDevice(VkRenderDevice& device)
{
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(device.GetPhysicalDevice(), &properties);
    const DeviceClaim claim{.deviceName = properties.deviceName,
                            .bValidationLayerEnabled = device.IsValidationLayerEnabled(),
                            .bDebugMessengerInstalled = device.HasDebugMessenger()};
    static DeviceClaimLog claimLog;
    const auto change = claimLog.Observe(claim);
    if (!change) return;

    VkPhysicalDeviceDriverProperties driverProperties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties2.pNext = &driverProperties;
    vkGetPhysicalDeviceProperties2(device.GetPhysicalDevice(), &properties2);

    const uint32_t loaderVersion = device.GetInstanceVersion();
    std::cerr << "[test device] " << properties.deviceName << " (Vulkan " << VK_VERSION_MAJOR(properties.apiVersion)
              << "." << VK_VERSION_MINOR(properties.apiVersion) << "." << VK_VERSION_PATCH(properties.apiVersion)
              << ", driver=" << driverProperties.driverName << " " << driverProperties.driverInfo
              << ", loader=" << VK_VERSION_MAJOR(loaderVersion) << "." << VK_VERSION_MINOR(loaderVersion) << "."
              << VK_VERSION_PATCH(loaderVersion)
              << ") - validation: layer=" << (device.IsValidationLayerEnabled() ? "enabled" : "NOT enabled")
              << ", messenger=" << (device.HasDebugMessenger() ? "installed" : "NOT installed")
              << ", heap: descriptorHeap=" << (device.IsDescriptorHeapSupported() ? "supported" : "unsupported")
              << (device.IsDescriptorHeapEnabled() ? " (enabled)" : " (not enabled)")
              << ", shaderStorageBufferArrayNonUniformIndexing="
              << (device.IsShaderStorageBufferArrayNonUniformIndexingEnabled() ? "enabled" : "not enabled")
              << ", optional-raster: depthClamp=" << (device.IsDepthClampEnabled() ? "on" : "off")
              << ", fillModeNonSolid=" << (device.IsFillModeNonSolidEnabled() ? "on" : "off")
              << ", sampleRateShading=" << (device.IsSampleRateShadingEnabled() ? "on" : "off")
              << ", mesh: meshShader=" << (device.IsMeshShaderSupported() ? "supported" : "unsupported")
              << (device.IsMeshShaderEnabled() ? " (enabled)" : " (not enabled)")
              << ", taskShader=" << (device.IsTaskShaderSupported() ? "supported" : "unsupported")
              << (device.IsTaskShaderEnabled() ? " (enabled)" : " (not enabled)")
              << ", timestamps: validBits gfx=" << device.GetTimestampCapabilities().validBitsGraphics
              << " compute=" << device.GetTimestampCapabilities().validBitsCompute
              << ", period=" << device.GetTimestampCapabilities().periodNs << " ns" << ", calibrated="
              << (device.GetTimestampCapabilities().bCalibratedTimestampsEnabled
                      ? "enabled"
                      : (device.GetTimestampCapabilities().bCalibratedTimestampsSupported ? "supported/not-requested"
                                                                                          : "unsupported"))
              << ", shared-clock=" << (device.GetTimestampCapabilities().bSharedClockDomain ? "yes" : "no")
              << ", families graphics=" << device.GetGraphicsQueueFamily()
              << (device.IsComputeQueueDedicated()
                      ? ", compute=" + std::to_string(device.GetComputeQueueFamily()) +
                            " (dedicated compute family present, the COMPUTE segment runs on it)"
                      : " (single queue family, the COMPUTE segment runs on the graphics family)")
              << FormatDeviceClaimChange(*change, claim) << std::endl;
}

/// A validated device with the descriptor-heap chain requested when the device supports it, plus the VMA
/// allocator the graph allocator needs. No engine, no globals: the same construction the standalone
/// graph tests use, with the heap extensions added for the heap suite.
class HeapTestDevice
{
public:
    /// @param requestMeshShader Request `VK_EXT_mesh_shader` when the device exposes `meshShader` (default
    ///        true, so mesh-pipeline cases can run). Pass false to create a heap-enabled device with mesh
    ///        shading off, which is what the "mesh node without the feature" cases need.
    /// @param requestTaskShader Also request `taskShader` when the device exposes it. Off by default.
    explicit HeapTestDevice(bool requestMeshShader = true, bool requestTaskShader = false)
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
        std::vector<void*> deviceFeatures;
        VkPhysicalDeviceMeshShaderFeaturesEXT meshShaderFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
        if (requestMeshShader && capabilities.bMeshShaderSupported)
        {
            deviceExtensions.push_back(VK_EXT_MESH_SHADER_EXTENSION_NAME);
            meshShaderFeatures.meshShader = VK_TRUE;
            if (requestTaskShader && capabilities.bTaskShaderSupported) meshShaderFeatures.taskShader = VK_TRUE;
            deviceFeatures.push_back(&meshShaderFeatures);
        }
#ifdef FEATURE_RAY_TRACING
        bAllocatorAvailable = capabilities.bRayTracingSupported;
        VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingPipelineFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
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
#endif
        device.CreateDevice(deviceExtensions, {}, nullptr, deviceFeatures);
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

    /// Skip the case loudly unless this device enabled mesh shading, and optionally the task stage.
    /// @param bRequireTaskShader Also require `taskShader` to be enabled.
    void RequireMesh(bool bRequireTaskShader = false) const
    {
        RequireHeap();
        if (!capabilities.bMeshShaderSupported)
        {
            SkipHeapCase("VK_EXT_mesh_shader with meshShader is unsupported on " + std::string(properties.deviceName) +
                         "; the mesh-pipeline case did not run");
        }
        REQUIRE(device.IsMeshShaderEnabled());
        if (bRequireTaskShader)
        {
            if (!capabilities.bTaskShaderSupported)
            {
                SkipHeapCase("VK_EXT_mesh_shader taskShader is unsupported on " + std::string(properties.deviceName) +
                             "; the task-shader case did not run");
            }
            REQUIRE(device.IsTaskShaderEnabled());
        }
    }

    /// Skip the case loudly unless the VMA allocator initialized; the heap itself is not required.
    void RequireAllocator() const
    {
        if (!bAllocatorAvailable)
        {
            SkipHeapCase("this ray-tracing build requires VK_KHR_ray_tracing_pipeline for the VMA allocator, and " +
                         std::string(properties.deviceName) +
                         " does not expose it; the allocator case did not run in this configuration");
        }
    }

    VkRenderDevice device;
    VkMemoryAllocator allocator;
    VkPhysicalDeviceProperties properties{};
    DeviceHeapCapabilities capabilities;

private:
    bool bAllocatorAvailable = true;

    void LogDevice()
    {
        // Print the opening line once, and again when a fixture asks for a different feature set on the
        // same physical device: the mesh-disabled negative cases run on a device whose `[heap test device]`
        // line must not be left claiming mesh shading is enabled.
        struct LastDeviceLog
        {
            bool bLogged = false;
            std::string deviceName;
            bool bHeapEnabled = false;
            bool bMeshEnabled = false;
            bool bTaskEnabled = false;
        };
        static LastDeviceLog lastLog;
        const bool bSameCapabilities = lastLog.bLogged && lastLog.deviceName == properties.deviceName &&
                                       lastLog.bHeapEnabled == device.IsDescriptorHeapEnabled() &&
                                       lastLog.bMeshEnabled == device.IsMeshShaderEnabled() &&
                                       lastLog.bTaskEnabled == device.IsTaskShaderEnabled();
        if (bSameCapabilities) return;
        lastLog = LastDeviceLog{.bLogged = true,
                                .deviceName = properties.deviceName,
                                .bHeapEnabled = device.IsDescriptorHeapEnabled(),
                                .bMeshEnabled = device.IsMeshShaderEnabled(),
                                .bTaskEnabled = device.IsTaskShaderEnabled()};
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
                  << "); mesh: VK_EXT_mesh_shader=" << (capabilities.bMeshShaderSupported ? "supported" : "unsupported")
                  << " (" << (device.IsMeshShaderEnabled() ? "enabled" : "not enabled")
                  << "), taskShader=" << (capabilities.bTaskShaderSupported ? "supported" : "unsupported") << " ("
                  << (device.IsTaskShaderEnabled() ? "enabled" : "not enabled") << ")";
        if (device.IsMeshShaderSupported())
        {
            std::cerr << ", maxMeshOutputVertices=" << device.GetMeshShaderProperties().maxMeshOutputVertices
                      << ", maxMeshOutputPrimitives=" << device.GetMeshShaderProperties().maxMeshOutputPrimitives;
        }
        std::cerr << "; limits: maxStorageBufferRange=" << properties.limits.maxStorageBufferRange
                  << ", maxUniformBufferRange=" << properties.limits.maxUniformBufferRange
                  << ", maxPushDataSize=" << device.GetDescriptorHeapProperties().maxPushDataSize << std::endl;
    }
};

/// A headless device, its VMA allocator and a clean teardown, all constructed here rather than taken
/// from any process-wide state.
class StandaloneDevice
{
public:
    StandaloneDevice()
    {
        device.Initialize({}, {});
        device.CreateDevice({}, {});
        device.CreateCommandPools();
        LogTestDevice(device);
        allocator.Initalize(&device);
    }
    ~StandaloneDevice()
    {
        device.DestroyCommandPools();
        allocator.Unintialize();
        device.DestroyDevice();
        device.Unintialize();
    }

    StandaloneDevice(const StandaloneDevice&) = delete;
    StandaloneDevice& operator=(const StandaloneDevice&) = delete;

    VkRenderDevice device;
    VkMemoryAllocator allocator;
};

/// A validated headless device for the execution-path cases, which need no allocator.
///
/// The host opts in to validation (#58) through `muyo_device`'s own hooks, so a validation ERROR aborts
/// the run in every build configuration. That is what makes "validation-clean" a property of the run
/// rather than a claim about stderr, and it needs no engine header, no process-wide device and no `muyo`
/// link.
///
/// It deliberately does **not** construct a `VkMemoryAllocator`: in a ray-tracing build that class
/// creates its SBT/BVH pools during initialization, and those pools name ray-tracing usage bits that
/// require the device to have the extension enabled (#287). The cases that need neither the allocator nor
/// ray tracing stay on the device alone.
class ValidatedDevice
{
public:
    /// @param bRequestCalibratedTimestamps Request the calibrated-timestamps extension when the device reports
    ///        one, so a timing case can exercise clock calibration. False keeps the historical extension list.
    explicit ValidatedDevice(bool bRequestCalibratedTimestamps = false)
    {
        device.Initialize({GetValidationExtensionName()}, {GetValidationLayerName()});
        device.InitializeDebugMessenger();
        std::vector<const char*> extensions;
        if (bRequestCalibratedTimestamps)
        {
            if (const char* extension = FindCalibratedTimestampsExtension(device.GetPhysicalDevice()))
            {
                extensions.push_back(extension);
            }
        }
        device.CreateDevice(extensions, {});
        device.CreateCommandPools();
        LogTestDevice(device);
    }
    ~ValidatedDevice()
    {
        device.DestroyCommandPools();
        device.DestroyDevice();
        device.Unintialize();
    }

    ValidatedDevice(const ValidatedDevice&) = delete;
    ValidatedDevice& operator=(const ValidatedDevice&) = delete;

    VkRenderDevice device;
};

/// A validated headless device plus the graph allocator, for a graph case that needs real memory and
/// validation. `ValidatedDevice` carries no allocator because the ray-tracing allocator creates pools that
/// need the ray-tracing extensions; this fixture enables them when the device supports them and leaves
/// `bAllocatorReady` false when it does not, so a caller can skip rather than trip a validation error.
class ValidatedGraphDevice
{
public:
    /// @param bRequestCalibratedTimestamps Request the calibrated-timestamps extension when the device reports
    ///        one. False keeps the historical extension list.
    explicit ValidatedGraphDevice(bool bRequestCalibratedTimestamps = false)
    {
        device.Initialize({GetValidationExtensionName()}, {GetValidationLayerName()});
        device.InitializeDebugMessenger();
        std::vector<const char*> extensions;
        std::vector<void*> featureChain;
        bool bRayTracingAvailable = true;
#ifdef FEATURE_RAY_TRACING
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtPipelineFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        query.pNext = &asFeatures;
        asFeatures.pNext = &rtPipelineFeatures;
        vkGetPhysicalDeviceFeatures2(device.GetPhysicalDevice(), &query);

        uint32_t extensionCount = 0;
        VK_ASSERT(vkEnumerateDeviceExtensionProperties(device.GetPhysicalDevice(), nullptr, &extensionCount, nullptr));
        std::vector<VkExtensionProperties> supportedExtensions(extensionCount);
        VK_ASSERT(vkEnumerateDeviceExtensionProperties(device.GetPhysicalDevice(), nullptr, &extensionCount,
                                                       supportedExtensions.data()));
        const auto supportsExtension = [&supportedExtensions](const char* name)
        {
            return std::any_of(supportedExtensions.begin(), supportedExtensions.end(),
                               [name](const VkExtensionProperties& extension)
                               { return std::strcmp(extension.extensionName, name) == 0; });
        };

        bRayTracingAvailable = asFeatures.accelerationStructure == VK_TRUE &&
                               rtPipelineFeatures.rayTracingPipeline == VK_TRUE &&
                               supportsExtension(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) &&
                               supportsExtension(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                               supportsExtension(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
        if (bRayTracingAvailable)
        {
            extensions = {VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
                          VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME};
            featureChain = {&asFeatures, &rtPipelineFeatures};
        }
#endif
        if (bRequestCalibratedTimestamps)
        {
            if (const char* extension = FindCalibratedTimestampsExtension(device.GetPhysicalDevice()))
            {
                extensions.push_back(extension);
            }
        }
        device.CreateDevice(extensions, {}, nullptr, featureChain);
        device.CreateCommandPools();
        LogTestDevice(device);
        if (!bRayTracingAvailable)
        {
            return;
        }
        allocator.Initalize(&device);
        bAllocatorReady = true;
    }
    ~ValidatedGraphDevice()
    {
        if (bAllocatorReady) allocator.Unintialize();
        device.DestroyCommandPools();
        device.DestroyDevice();
        device.Unintialize();
    }

    ValidatedGraphDevice(const ValidatedGraphDevice&) = delete;
    ValidatedGraphDevice& operator=(const ValidatedGraphDevice&) = delete;

    VkRenderDevice device;
    VkMemoryAllocator allocator;
    bool bAllocatorReady = false;
};
}  // namespace Muyo::TestSupport
