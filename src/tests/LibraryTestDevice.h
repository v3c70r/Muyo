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
// - The VMA allocator creates its SBT/BVH pools only for the ray-tracing capabilities the device enabled
//   (#287), so every fixture initializes it in every build configuration. The `FEATURE_RAY_TRACING` build
//   flag controls only whether the pre-M4 fixtures ask for the RT pipeline; ray query, the RT pipeline and
//   the other optional tiers are queried and requested at runtime. M4 cases use `HeapDeviceFeatureRequest`
//   to choose the tier configuration explicitly.
//
// Device scope is stated through `LogTestDevice`, which delegates to `DeviceClaimLog` (#157): the first
// fixture prints the opening claim, and a later one prints again when the selected device or the
// validation scope changed, so a green run states which device, validation state and heap capability it
// actually proved and a mid-run fallback cannot hide behind the opening line.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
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
    bool bVertexInputDynamicStateSupported = false;      ///< `VK_EXT_vertex_input_dynamic_state` with its feature.
    bool bCustomBorderColorSupported = false;  ///< `VK_EXT_custom_border_color` with `customBorderColors` present.
    bool bAccelerationStructureSupported = false;        ///< `VK_KHR_acceleration_structure` with its feature.
    bool bRayQuerySupported = false;                     ///< Ray query and its acceleration-structure dependencies.
    bool bRayTracingPipelineSupported = false;           ///< RT pipeline and its acceleration-structure dependencies.
    bool bRayTracingSupported = false;  ///< Alias for `bRayTracingPipelineSupported`, kept for callers.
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
    if (HasDeviceExtension(extensions, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME))
    {
        VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vertexInputFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 vertexInputQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        vertexInputQuery.pNext = &vertexInputFeatures;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &vertexInputQuery);
        capabilities.bVertexInputDynamicStateSupported = vertexInputFeatures.vertexInputDynamicState == VK_TRUE;
    }
    if (HasDeviceExtension(extensions, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME))
    {
        VkPhysicalDeviceCustomBorderColorFeaturesEXT customBorderFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 customBorderQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        customBorderQuery.pNext = &customBorderFeatures;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &customBorderQuery);
        capabilities.bCustomBorderColorSupported = customBorderFeatures.customBorderColors == VK_TRUE;
    }
    // Ray-query, RT-pipeline and acceleration-structure support are queried at runtime in every build
    // configuration; the build flag only decides whether the older fixtures ask for the RT pipeline. A
    // fixture that requests them must know their dependencies are exposed first.
    const bool bAccelerationStructureExtensions =
        HasDeviceExtension(extensions, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
        HasDeviceExtension(extensions, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    const bool bAccelerationStructureExtension =
        HasDeviceExtension(extensions, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
    const bool bRayQueryExtension = HasDeviceExtension(extensions, VK_KHR_RAY_QUERY_EXTENSION_NAME);
    const bool bRayTracingPipelineExtension =
        HasDeviceExtension(extensions, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
    VkPhysicalDeviceFeatures2 rtQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    // Chain only the feature structs whose extensions the physical device exposes: querying an extension's
    // feature struct for an extension the loader does not report is not meaningful.
    void* pNextFeature = nullptr;
    if (bAccelerationStructureExtension)
    {
        asFeatures.pNext = pNextFeature;
        pNextFeature = &asFeatures;
    }
    if (bRayQueryExtension)
    {
        rayQueryFeatures.pNext = pNextFeature;
        pNextFeature = &rayQueryFeatures;
    }
    if (bRayTracingPipelineExtension)
    {
        rtFeatures.pNext = pNextFeature;
        pNextFeature = &rtFeatures;
    }
    rtQuery.pNext = pNextFeature;
    if (pNextFeature != nullptr) vkGetPhysicalDeviceFeatures2(physicalDevice, &rtQuery);
    capabilities.bAccelerationStructureSupported =
        bAccelerationStructureExtensions && asFeatures.accelerationStructure == VK_TRUE;
    capabilities.bRayQuerySupported =
        capabilities.bAccelerationStructureSupported && bRayQueryExtension && rayQueryFeatures.rayQuery == VK_TRUE;
    capabilities.bRayTracingPipelineSupported = capabilities.bAccelerationStructureSupported &&
                                                bRayTracingPipelineExtension &&
                                                rtFeatures.rayTracingPipeline == VK_TRUE;
    capabilities.bRayTracingSupported = capabilities.bRayTracingPipelineSupported;
    return capabilities;
}

/// Formats the optional feature tiers as one comma-separated list for a device line.
///
/// @param device Device whose recorded tier answers are reported.
/// @return One entry per `FeatureTier`: `name=unsupported`, `name=supported/not-enabled` or
///         `name=supported+enabled`, in enum order.
inline std::string FormatFeatureTiers(const VkRenderDevice& device)
{
    std::string report;
    for (uint8_t i = 0; i < static_cast<uint8_t>(FeatureTier::COUNT); ++i)
    {
        const FeatureTier tier = static_cast<FeatureTier>(i);
        const FeatureTierStatus status = device.GetFeatureTierStatus(tier);
        if (i != 0) report += ", ";
        report += FeatureTierName(tier);
        report += "=";
        if (!status.bSupported)
        {
            report += "unsupported";
        }
        else
        {
            report += status.bEnabled ? "supported+enabled" : "supported/not-enabled";
        }
    }
    return report;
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

/// Formats every queue family the device reported and the queue selection the graph will use.
///
/// The run record needs the whole topology, not only the selected families: RDNA2 and RDNA3/RDNA4 both
/// report three or five families, llvmpipe one, AMDVLK includes a transfer-only family, and "single queue
/// family" was wrong whenever a device had non-compute families beside its graphics family. The transfer
/// selection is named by its mode, family and queue index so a reader can see which queue COPY work uses.
/// @param device Device whose topology to format.
/// @return A one-line topology report: every family with flags, queue count and timestamp bits, the
///         compute selection and the transfer selection.
inline std::string FormatQueueTopology(const VkRenderDevice& device)
{
    std::string out = "families:";
    bool bFirstFamily = true;
    for (const QueueFamilyTopology& family : device.GetQueueFamilyTopology())
    {
        out += bFirstFamily ? " " : "; ";
        bFirstFamily = false;
        out += std::to_string(family.index);
        out += '[';
        bool bAnyFlag = false;
        const auto addFlag = [&out, &bAnyFlag, &family](const char* sName, VkQueueFlags flag)
        {
            if ((family.flags & flag) == 0) return;
            if (bAnyFlag) out += '+';
            out += sName;
            bAnyFlag = true;
        };
        addFlag("graphics", VK_QUEUE_GRAPHICS_BIT);
        addFlag("compute", VK_QUEUE_COMPUTE_BIT);
        addFlag("transfer", VK_QUEUE_TRANSFER_BIT);
        addFlag("sparse", VK_QUEUE_SPARSE_BINDING_BIT);
        addFlag("protected", VK_QUEUE_PROTECTED_BIT);
        if (!bAnyFlag) out += "none";
        out += "]x" + std::to_string(family.queueCount) + "(ts=" + std::to_string(family.timestampValidBits) + ")";
    }
    out += "; compute=" + std::to_string(device.GetComputeQueueFamily());
    if (device.IsComputeQueueDedicated())
    {
        out += " (dedicated compute family, COMPUTE segments run on it)";
    }
    else
    {
        out += " (same family as graphics, COMPUTE segments run on the graphics family)";
    }
    out += "; transfer=" + std::to_string(device.GetTransferQueueFamily()) + "/queue" +
           std::to_string(device.GetTransferQueueIndex()) +
           " mode=" + TransferQueueModeName(device.GetTransferQueueMode());
    if (device.HasAsyncTransferQueue())
    {
        out += " (async transfer queue, COPY runs on it)";
    }
    else
    {
        out += " (COPY falls back to the graphics queue)";
    }
    return out;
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
              << ", independentBlend=" << (device.IsIndependentBlendEnabled() ? "on" : "off")
              << ", logicOp=" << (device.IsLogicOpEnabled() ? "on" : "off")
              << ", dualSrcBlend=" << (device.IsDualSrcBlendEnabled() ? "on" : "off")
              << ", depthBiasClamp=" << (device.IsDepthBiasClampEnabled() ? "on" : "off") << ", depthResolveModes=0x"
              << std::hex << static_cast<uint32_t>(device.GetDepthStencilResolveProperties().supportedDepthResolveModes)
              << ", stencilResolveModes=0x"
              << static_cast<uint32_t>(device.GetDepthStencilResolveProperties().supportedStencilResolveModes)
              << std::dec << ", independentResolve="
              << static_cast<uint32_t>(device.GetDepthStencilResolveProperties().independentResolve)
              << ", independentResolveNone="
              << static_cast<uint32_t>(device.GetDepthStencilResolveProperties().independentResolveNone)
              << ", maintenance10=" << (device.IsMaintenance10Enabled() ? "enabled" : "not enabled")
              << ", mesh: meshShader=" << (device.IsMeshShaderSupported() ? "supported" : "unsupported")
              << (device.IsMeshShaderEnabled() ? " (enabled)" : " (not enabled)")
              << ", taskShader=" << (device.IsTaskShaderSupported() ? "supported" : "unsupported")
              << (device.IsTaskShaderEnabled() ? " (enabled)" : " (not enabled)")
              << ", timestamps: validBits gfx=" << device.GetTimestampCapabilities().validBitsGraphics
              << " compute=" << device.GetTimestampCapabilities().validBitsCompute
              << " transfer=" << device.GetTimestampCapabilities().validBitsTransfer
              << ", period=" << device.GetTimestampCapabilities().periodNs << " ns" << ", calibrated="
              << (device.GetTimestampCapabilities().bCalibratedTimestampsEnabled
                      ? "enabled"
                      : (device.GetTimestampCapabilities().bCalibratedTimestampsSupported ? "supported/not-requested"
                                                                                          : "unsupported"))
              << ", shared-clock=" << (device.GetTimestampCapabilities().bSharedClockDomain ? "yes" : "no")
              << ", graphics-family=" << device.GetGraphicsQueueFamily() << ", " << FormatQueueTopology(device)
              << FormatDeviceClaimChange(*change, claim) << std::endl;
    // The optional feature-tier report on its own line, so the main device line stays readable. Every tier
    // M4 covers is stated with both its supported and enabled state whether or not this fixture requested
    // it; `FeatureTierName` gives the Vulkan feature name.
    std::cerr << "[test device] " << properties.deviceName << " feature tiers: " << FormatFeatureTiers(device)
              << std::endl;
}

/// What `HeapTestDevice` asks its device to enable.
///
/// The older two-argument constructor keeps the pre-M4 behaviour: the ray-tracing pipeline is requested
/// only in an `FEATURE_RAY_TRACING` build. This struct lets an M4 case choose ray query and the RT pipeline
/// independently at runtime in either build configuration, with the dependencies and feature structs the
/// device verifies.
struct HeapDeviceFeatureRequest
{
    bool bMeshShader = true;               ///< Request `VK_EXT_mesh_shader` when supported.
    bool bTaskShader = false;              ///< Also request `taskShader` when supported and mesh is requested.
    bool bVertexInputDynamicState = true;  ///< Request `VK_EXT_vertex_input_dynamic_state` when supported.
    bool bCustomBorderColor = false;       ///< Request `VK_EXT_custom_border_color` when supported (#385 follow-up).
    bool bRayQuery = false;                ///< Request `VK_KHR_ray_query` (with AS + deferred host operations).
    bool bRayTracingPipeline = false;      ///< Request `VK_KHR_ray_tracing_pipeline` (with AS + deferred host ops).
};

/// The feature request the historical two-boolean constructor means: RT pipeline only in an RT build.
/// @param requestMeshShader Request mesh shading.
/// @param requestTaskShader Request task shading as well.
/// @return The request, with the RT pipeline gated by `FEATURE_RAY_TRACING`.
inline HeapDeviceFeatureRequest LegacyHeapFeatureRequest(bool requestMeshShader, bool requestTaskShader)
{
    HeapDeviceFeatureRequest request;
    request.bMeshShader = requestMeshShader;
    request.bTaskShader = requestTaskShader;
#ifdef FEATURE_RAY_TRACING
    request.bRayTracingPipeline = true;
#endif
    return request;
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
        : HeapTestDevice(LegacyHeapFeatureRequest(requestMeshShader, requestTaskShader))
    {
    }

    /// Creates the device with explicit feature requests, independent of the build configuration.
    /// @param request Which optional extension tiers to request when the physical device supports them.
    explicit HeapTestDevice(HeapDeviceFeatureRequest request)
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
        if (request.bMeshShader && capabilities.bMeshShaderSupported)
        {
            deviceExtensions.push_back(VK_EXT_MESH_SHADER_EXTENSION_NAME);
            meshShaderFeatures.meshShader = VK_TRUE;
            if (request.bTaskShader && capabilities.bTaskShaderSupported) meshShaderFeatures.taskShader = VK_TRUE;
            deviceFeatures.push_back(&meshShaderFeatures);
        }
        if (request.bVertexInputDynamicState && capabilities.bVertexInputDynamicStateSupported)
        {
            deviceExtensions.push_back(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
        }
        VkPhysicalDeviceCustomBorderColorFeaturesEXT customBorderColorFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
        if (request.bCustomBorderColor && capabilities.bCustomBorderColorSupported)
        {
            deviceExtensions.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
            customBorderColorFeatures.customBorderColors = VK_TRUE;
            deviceFeatures.push_back(&customBorderColorFeatures);
        }
        VkPhysicalDeviceAccelerationStructureFeaturesKHR accelerationStructureFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rayTracingPipelineFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
        const bool bWantRayQuery = request.bRayQuery && capabilities.bRayQuerySupported;
        const bool bWantRayTracingPipeline = request.bRayTracingPipeline && capabilities.bRayTracingPipelineSupported;
        if (bWantRayQuery || bWantRayTracingPipeline)
        {
            deviceExtensions.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
            deviceExtensions.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
            accelerationStructureFeatures.accelerationStructure = VK_TRUE;
            deviceFeatures.push_back(&accelerationStructureFeatures);
            if (bWantRayQuery)
            {
                deviceExtensions.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
                rayQueryFeatures.rayQuery = VK_TRUE;
                deviceFeatures.push_back(&rayQueryFeatures);
            }
            if (bWantRayTracingPipeline)
            {
                deviceExtensions.push_back(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
                rayTracingPipelineFeatures.rayTracingPipeline = VK_TRUE;
                deviceFeatures.push_back(&rayTracingPipelineFeatures);
            }
        }
        device.CreateDevice(deviceExtensions, {}, nullptr, deviceFeatures);
        device.CreateCommandPools();
        // #287: the allocator creates its SBT/BVH pools only for capabilities the device enabled, so it
        // initializes validation-clean on a non-RT, ray-query-only or RT device in every build configuration.
        allocator.Initalize(&device);
        LogDevice();
    }

    ~HeapTestDevice()
    {
        device.DestroyCommandPools();
        allocator.Unintialize();
        device.DestroyDevice();
        device.Unintialize();
    }

    HeapTestDevice(const HeapTestDevice&) = delete;
    HeapTestDevice& operator=(const HeapTestDevice&) = delete;

    /// Skip the case loudly unless this device supports and enabled the heap path.
    void RequireHeap() const
    {
        if (!capabilities.bHeapExtensionsSupported)
        {
            SkipHeapCase("descriptor heap unsupported on " + std::string(properties.deviceName) +
                         " (VK_EXT_descriptor_heap + VK_KHR_shader_untyped_pointers and both features are "
                         "required); this case did not exercise the heap path");
        }
        REQUIRE(device.IsDescriptorHeapEnabled());
        REQUIRE(device.IsShaderUntypedPointersEnabled());
    }

    /// Skip the case loudly unless this device enabled `VK_EXT_vertex_input_dynamic_state`.
    void RequireVertexInputDynamicState() const
    {
        RequireHeap();
        if (!capabilities.bVertexInputDynamicStateSupported)
        {
            SkipHeapCase("VK_EXT_vertex_input_dynamic_state with vertexInputDynamicState is unsupported on " +
                         std::string(properties.deviceName) + "; the dynamic vertex-input case did not run");
        }
        REQUIRE(device.IsVertexInputDynamicStateEnabled());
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

    /// Skip the case loudly unless this device enabled ray queries.
    void RequireRayQuery() const
    {
        RequireHeap();
        if (!capabilities.bRayQuerySupported)
        {
            SkipHeapCase("VK_KHR_ray_query with rayQuery is unsupported on " + std::string(properties.deviceName) +
                         "; the ray-query case did not run");
        }
        REQUIRE(device.IsRayQueryEnabled());
    }

    /// Skip the case loudly unless this device enabled the ray-tracing pipeline.
    void RequireRayTracingPipeline() const
    {
        RequireHeap();
        if (!capabilities.bRayTracingPipelineSupported)
        {
            SkipHeapCase("VK_KHR_ray_tracing_pipeline with rayTracingPipeline is unsupported on " +
                         std::string(properties.deviceName) + "; the RT-pipeline case did not run");
        }
        REQUIRE(device.IsRayTracingPipelineEnabled());
    }

    /// #287: the VMA allocator initializes on every device now, including a non-RT one in an RT build.
    /// Kept as an explicit precondition for the cases that use it.
    void RequireAllocator() { REQUIRE(device.GetDevice() != VK_NULL_HANDLE); }

    VkRenderDevice device;
    VkMemoryAllocator allocator;
    VkPhysicalDeviceProperties properties{};
    DeviceHeapCapabilities capabilities;

private:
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
            bool bVertexInputDynamicStateEnabled = false;
            bool bRayQueryEnabled = false;
            bool bRayTracingPipelineEnabled = false;
            bool bAccelerationStructureEnabled = false;
        };
        static LastDeviceLog lastLog;
        const bool bSameCapabilities =
            lastLog.bLogged && lastLog.deviceName == properties.deviceName &&
            lastLog.bHeapEnabled == device.IsDescriptorHeapEnabled() &&
            lastLog.bMeshEnabled == device.IsMeshShaderEnabled() &&
            lastLog.bTaskEnabled == device.IsTaskShaderEnabled() &&
            lastLog.bVertexInputDynamicStateEnabled == device.IsVertexInputDynamicStateEnabled() &&
            lastLog.bRayQueryEnabled == device.IsRayQueryEnabled() &&
            lastLog.bRayTracingPipelineEnabled == device.IsRayTracingPipelineEnabled() &&
            lastLog.bAccelerationStructureEnabled == device.IsAccelerationStructureEnabled();
        if (bSameCapabilities) return;
        lastLog = LastDeviceLog{.bLogged = true,
                                .deviceName = properties.deviceName,
                                .bHeapEnabled = device.IsDescriptorHeapEnabled(),
                                .bMeshEnabled = device.IsMeshShaderEnabled(),
                                .bTaskEnabled = device.IsTaskShaderEnabled(),
                                .bVertexInputDynamicStateEnabled = device.IsVertexInputDynamicStateEnabled(),
                                .bRayQueryEnabled = device.IsRayQueryEnabled(),
                                .bRayTracingPipelineEnabled = device.IsRayTracingPipelineEnabled(),
                                .bAccelerationStructureEnabled = device.IsAccelerationStructureEnabled()};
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
        std::cerr << ", vertexInputDynamicState="
                  << (capabilities.bVertexInputDynamicStateSupported ? "supported" : "unsupported") << " ("
                  << (device.IsVertexInputDynamicStateEnabled() ? "enabled" : "not enabled") << ")";
        if (device.IsMeshShaderSupported())
        {
            std::cerr << ", maxMeshOutputVertices=" << device.GetMeshShaderProperties().maxMeshOutputVertices
                      << ", maxMeshOutputPrimitives=" << device.GetMeshShaderProperties().maxMeshOutputPrimitives;
        }
        std::cerr << "; limits: maxStorageBufferRange=" << properties.limits.maxStorageBufferRange
                  << ", maxUniformBufferRange=" << properties.limits.maxUniformBufferRange
                  << ", maxPushDataSize=" << device.GetDescriptorHeapProperties().maxPushDataSize << "; "
                  << "maintenance10=" << (device.IsMaintenance10Enabled() ? "enabled" : "not enabled") << "; "
                  << FormatQueueTopology(device) << std::endl;
        std::cerr << "[heap test device] " << properties.deviceName << " feature tiers: " << FormatFeatureTiers(device)
                  << std::endl;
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
/// It deliberately does **not** construct a `VkMemoryAllocator`: these are device-capability cases that
/// need no memory or graph, and keeping the allocator out keeps what they exercise to the device alone.
/// (`VkMemoryAllocator` itself initializes on every device since #287, so this is a scope choice rather
/// than a workaround; `ValidatedGraphDevice` carries the allocator.)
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
/// validation. `ValidatedDevice` carries no allocator; this fixture does, and the allocator initializes on
/// every device now (#287): its ray-tracing pools are created only for capabilities the device enabled. In
/// an RT build this fixture requests the ray-tracing extensions when the device supports them, so the RT
/// pools are exercised too. `bAllocatorReady` is kept for the existing callers and is always true.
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

        const bool bRayTracingAvailable = asFeatures.accelerationStructure == VK_TRUE &&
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
