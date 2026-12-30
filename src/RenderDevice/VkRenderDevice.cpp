#include "VkRenderDevice.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "Debug.h"
#include "ResourceBarrier.h"
#include "VkExtFuncsLoader.h"

namespace Muyo
{
namespace
{
/// Picks the host time domain to calibrate against: a monotonic clock first, then the performance counter.
/// @param domains Domains the physical device reports as calibrateable.
/// @param hostDomain Receives the chosen domain when true is returned.
/// @return True when one of the known host domains is calibrateable.
bool PickCalibrationHostDomain(const std::vector<VkTimeDomainKHR>& domains, VkTimeDomainKHR& hostDomain)
{
    constexpr VkTimeDomainKHR kPreferredDomains[] = {VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR,
                                                     VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR,
                                                     VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR};
    for (const VkTimeDomainKHR candidate : kPreferredDomains)
    {
        if (std::find(domains.begin(), domains.end(), candidate) != domains.end())
        {
            hostDomain = candidate;
            return true;
        }
    }
    return false;
}

/// Enumerates the physical device's calibrateable time domains through the enabled extension.
/// @param instance Instance that owns the physical device.
/// @param physicalDevice Physical device to query.
/// @param bUseKhr True to resolve the KHR entry point; false for EXT.
/// @param domains Receives the reported domains.
/// @return True when the query succeeded and reported at least one domain.
bool QueryCalibrateableTimeDomains(VkInstance instance, VkPhysicalDevice physicalDevice, bool bUseKhr,
                                   std::vector<VkTimeDomainKHR>& domains)
{
    const char* sEntryPoint =
        bUseKhr ? "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR" : "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT";
    const auto pfnDomains = reinterpret_cast<PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsKHR>(
        vkGetInstanceProcAddr(instance, sEntryPoint));
    if (pfnDomains == nullptr) return false;

    uint32_t domainCount = 0;
    if (pfnDomains(physicalDevice, &domainCount, nullptr) != VK_SUCCESS || domainCount == 0) return false;
    domains.resize(domainCount);
    if (pfnDomains(physicalDevice, &domainCount, domains.data()) != VK_SUCCESS) return false;
    domains.resize(domainCount);
    return !domains.empty();
}
}  // namespace

bool HasInstanceExtension(const std::vector<VkExtensionProperties>& vSupportedExtensions, const char* sName)
{
    for (const auto& extensionProperty : vSupportedExtensions)
    {
        // strcmp returns 0 for a match; testing its result directly is true when the names *differ*,
        // which made this return true for any name once the list was non-empty.
        if (strcmp(extensionProperty.extensionName, sName) == 0) return true;
    }
    return false;
}

bool HasLayer(const std::vector<VkLayerProperties>& vSupportedLayers, const char* sName)
{
    for (const auto& layerProperty : vSupportedLayers)
    {
        if (strcmp(layerProperty.layerName, sName) == 0) return true;
    }
    return false;
}

bool HasDeviceExtension(const std::vector<VkExtensionProperties>& vSupportedExtensions, const char* sName)
{
    if (sName == nullptr) return false;
    for (const auto& extensionProperty : vSupportedExtensions)
    {
        if (strcmp(extensionProperty.extensionName, sName) == 0) return true;
    }
    return false;
}

const char* FindUnsupportedDeviceExtension(const std::vector<const char*>& vRequestedExtensions,
                                           const std::vector<VkExtensionProperties>& vSupportedExtensions)
{
    for (const char* sRequested : vRequestedExtensions)
    {
        if (!HasDeviceExtension(vSupportedExtensions, sRequested)) return sRequested;
    }
    return nullptr;
}

const char* FeatureTierName(FeatureTier tier)
{
    switch (tier)
    {
        case FeatureTier::MeshShader:
            return "meshShader";
        case FeatureTier::TaskShader:
            return "taskShader";
        case FeatureTier::AccelerationStructure:
            return "accelerationStructure";
        case FeatureTier::RayQuery:
            return "rayQuery";
        case FeatureTier::RayTracingPipeline:
            return "rayTracingPipeline";
        case FeatureTier::StorageBuffer16BitAccess:
            return "storageBuffer16BitAccess";
        case FeatureTier::UniformAndStorageBuffer16BitAccess:
            return "uniformAndStorageBuffer16BitAccess";
        case FeatureTier::Float16Arithmetic:
            return "shaderFloat16";
        case FeatureTier::Int16:
            return "shaderInt16";
        case FeatureTier::Int8:
            return "shaderInt8";
        case FeatureTier::StorageBuffer8BitAccess:
            return "storageBuffer8BitAccess";
        case FeatureTier::UniformAndStorageBuffer8BitAccess:
            return "uniformAndStorageBuffer8BitAccess";
        case FeatureTier::IntegerDotProduct:
            return "shaderIntegerDotProduct";
        case FeatureTier::BufferInt64Atomics:
            return "shaderBufferInt64Atomics";
        case FeatureTier::SharedInt64Atomics:
            return "shaderSharedInt64Atomics";
        case FeatureTier::CooperativeMatrix:
            return "cooperativeMatrix";
        case FeatureTier::VertexInputDynamicState:
            return "vertexInputDynamicState";
        case FeatureTier::COUNT:
            break;
    }
    return "(unknown feature tier)";
}

std::optional<FeatureTier> FindFeatureTier(const std::string& sFeatureName)
{
    for (uint8_t i = 0; i < static_cast<uint8_t>(FeatureTier::COUNT); ++i)
    {
        const FeatureTier tier = static_cast<FeatureTier>(i);
        if (sFeatureName == FeatureTierName(tier)) return tier;
    }
    return std::nullopt;
}

const char* TransferQueueModeName(TransferQueueMode mode)
{
    switch (mode)
    {
        case TransferQueueMode::GraphicsFallback:
            return "graphics-fallback";
        case TransferQueueMode::NonGraphicsQueue:
            return "non-graphics-queue";
        case TransferQueueMode::TransferOnlyFamily:
            return "transfer-only-family";
    }
    return "(unknown transfer queue mode)";
}

void VkRenderDevice::Initialize(const std::vector<const char*>& vExtensionNames,
                                const std::vector<const char*>& vLayerNames)
{
    // An initialized device owns an instance, a physical device and possibly a messenger, and the caller
    // may own children of the instance (a surface, for example) that this class cannot see. Destroying the
    // instance here would be invalid usage in that case, so require an explicit teardown. The previous
    // behaviour overwrote the handle and leaked the old instance; this is loud instead of silent.
    if (m_instance != VK_NULL_HANDLE)
    {
        FatalError(
            "VkRenderDevice::Initialize called on an initialized device; call DestroyDevice (if needed) and "
            "Unintialize first");
    }
    m_vInstanceLayers.clear();
    m_vInstanceExtensions.clear();
    m_bIsValidationLayerEnabled = false;

    // Runtime checks, not asserts (#35): a requested layer or extension that is not available is an
    // input error, and under NDEBUG the assert vanished, so a release build went on to create the
    // instance without the request and failed later with nothing naming what caused it.
    HWInfo info;
    for (const auto& slayerName : vLayerNames)
    {
        if (!info.IsLayerSupported(slayerName))
        {
            FatalError(std::string("requested Vulkan layer is not available: ") + slayerName);
        }
    }
    for (const auto& sInstanceExtensionName : vExtensionNames)
    {
        if (!info.IsInstanceExtensionSupported(sInstanceExtensionName))
        {
            FatalError(std::string("requested Vulkan instance extension is not available: ") + sInstanceExtensionName);
        }
    }

    // Create instance
    // set physical device
    // Populate application info structure
    //
    // B0 raises the floor to Vulkan 1.4 (docs/DescriptorHeap-Bindless-Design.md D2). The loader is
    // checked rather than assumed: a 1.3 loader cannot create a 1.4 instance, and failing here names the
    // loader version instead of surfacing as an unrelated `VK_ERROR_INCOMPATIBLE_DRIVER` later.
    VK_ASSERT(vkEnumerateInstanceVersion(&m_uInstanceVersion));
    if (m_uInstanceVersion < VK_API_VERSION_1_4)
    {
        FatalError("Vulkan 1.4 is required (the descriptor-heap floor); the loader supports " +
                   std::to_string(VK_VERSION_MAJOR(m_uInstanceVersion)) + "." +
                   std::to_string(VK_VERSION_MINOR(m_uInstanceVersion)) + "." +
                   std::to_string(VK_VERSION_PATCH(m_uInstanceVersion)));
    }

    // Record what the host asked for, only once everything that can throw before instance creation has
    // passed. The device appends nothing: validation is enabled only if the caller named the layer, and
    // no messenger is created here (#58). Owned strings, because a caller's list may be temporary.
    m_vInstanceLayers.assign(vLayerNames.begin(), vLayerNames.end());
    m_vInstanceExtensions.assign(vExtensionNames.begin(), vExtensionNames.end());
    m_bIsValidationLayerEnabled = std::find(m_vInstanceLayers.begin(), m_vInstanceLayers.end(),
                                            GetValidationLayerName()) != m_vInstanceLayers.end();

    VkApplicationInfo appInfo = {};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "Muyo";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 4, 0);
    appInfo.pEngineName = "Muyo";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 4, 0);
    appInfo.apiVersion = VK_API_VERSION_1_4;

    // Derive the create-info lists from the recorded state rather than the caller's vectors: what the
    // device reports as enabled is then exactly what `vkCreateInstance` was given, and a later edit
    // cannot make the two disagree.
    std::vector<const char*> vEnabledExtensions;
    vEnabledExtensions.reserve(m_vInstanceExtensions.size());
    for (const std::string& sExtension : m_vInstanceExtensions) vEnabledExtensions.push_back(sExtension.c_str());
    std::vector<const char*> vEnabledLayers;
    vEnabledLayers.reserve(m_vInstanceLayers.size());
    for (const std::string& sLayer : m_vInstanceLayers) vEnabledLayers.push_back(sLayer.c_str());

    VkInstanceCreateInfo createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;
    createInfo.enabledExtensionCount = static_cast<uint32_t>(vEnabledExtensions.size());
    createInfo.ppEnabledExtensionNames = vEnabledExtensions.data();

    createInfo.enabledLayerCount = static_cast<uint32_t>(vEnabledLayers.size());
    createInfo.ppEnabledLayerNames = vEnabledLayers.data();

    VK_ASSERT(vkCreateInstance(&createInfo, nullptr, &m_instance));

    // Create

    // Enumerate physical device supports these extensions and layers
    PickPhysicalDevice();
}

void VkRenderDevice::InitializeDebugMessenger()
{
    if (m_instance == VK_NULL_HANDLE)
    {
        FatalError("InitializeDebugMessenger called before Initialize");
    }
    if (m_debugMessenger.IsCreated()) return;  // idempotent: a host may call this from two setup paths
    if (!IsInstanceExtensionEnabled(VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
    {
        FatalError(std::string("InitializeDebugMessenger requires the instance extension ") +
                   VK_EXT_DEBUG_UTILS_EXTENSION_NAME + " to have been enabled at Initialize");
    }
    // The messenger's callback aborts on a validation ERROR in every build configuration (AGENTS.md
    // section 4). Installing it is the host's choice; the device does not infer it from the layer.
    m_debugMessenger.Initialize(m_instance);
}

void VkRenderDevice::DestroyDebugMessenger()
{
    if (m_instance == VK_NULL_HANDLE || !m_debugMessenger.IsCreated()) return;
    m_debugMessenger.Uninitialize(m_instance);
}

void VkRenderDevice::TransitImageLayout(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout oldLayout,
                                        VkImageLayout newLayout, uint32_t nMipCount, uint32_t nLayerCount)
{
    VkPipelineStageFlags2 sourceStage;
    VkPipelineStageFlags2 destinationStage;

    VkImageMemoryBarrier2 barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    if (newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
    {
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    }
    else
    {
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    }
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = nMipCount;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = nLayerCount;

    // UNDEFINED -> DST
    if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED && newLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
    {
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;

        sourceStage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        destinationStage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    }
    // DST -> SHADER READ ONLY
    else if (oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
    {
        barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;

        sourceStage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        destinationStage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    }
    // UNDEFINED -> DEPTH_ATTACHMENT
    else if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED && newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
    {
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask =
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

        sourceStage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        destinationStage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT;
    }
    // UNDEFINED -> COLOR_ATTACHMENT
    else if (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED && newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
    {
        barrier.srcAccessMask = 0;
        barrier.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;

        sourceStage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        destinationStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    else
    {
        throw std::invalid_argument("unsupported layout transition!");
    }

    barrier.srcStageMask = sourceStage;
    barrier.dstStageMask = destinationStage;

    VkDependencyInfo dependencyInfo = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependencyInfo.imageMemoryBarrierCount = 1;
    dependencyInfo.pImageMemoryBarriers = &barrier;

    if (commandBuffer == VK_NULL_HANDLE)
    {
        ExecuteImmediateCommand([&](VkCommandBuffer cmdBuf) { vkCmdPipelineBarrier2(cmdBuf, &dependencyInfo); });
    }
    else
    {
        vkCmdPipelineBarrier2(commandBuffer, &dependencyInfo);
    }
}

bool VkRenderDevice::IsInstanceExtensionEnabled(const char* sName) const
{
    return std::any_of(m_vInstanceExtensions.begin(), m_vInstanceExtensions.end(),
                       [sName](const std::string& sEnabled) { return sEnabled == sName; });
}

void VkRenderDevice::PickPhysicalDevice()
{
    uint32_t deviceCount = 0;
    vkEnumeratePhysicalDevices(m_instance, &deviceCount, nullptr);
    // Not an assert: with no device, devices[0] below is out of bounds, so a release build crashed in
    // the next call rather than reporting that this machine has no usable GPU.
    if (deviceCount == 0)
    {
        FatalError("no Vulkan physical device was found - check the loader and the installed ICDs");
    }
    // assert(deviceCount == 1 && "Has more than 1 physical device, need compatibility check");
    std::vector<VkPhysicalDevice> devices(deviceCount);
    vkEnumeratePhysicalDevices(m_instance, &deviceCount, devices.data());

    // Pin by name across instance re-creations. Enumeration order is not guaranteed, and a caller that
    // re-creates the instance - the test host does, once per fixture - would otherwise silently move to a
    // different device mid-process: a suite that starts on a real GPU and finishes on llvmpipe reports one
    // device while running two (#141).
    if (!m_pinnedPhysicalDeviceName.empty())
    {
        for (VkPhysicalDevice device : devices)
        {
            VkPhysicalDeviceProperties deviceProperties{};
            vkGetPhysicalDeviceProperties(device, &deviceProperties);
            if (m_pinnedPhysicalDeviceName == deviceProperties.deviceName)
            {
                m_physicalDevice = device;
                return;
            }
        }

        // The pinned device is gone. Fall back, but say so loudly: the run is no longer single-device, and
        // a silent pick here is exactly the failure this pin exists to make visible.
        VkPhysicalDeviceProperties fallbackProperties{};
        vkGetPhysicalDeviceProperties(devices[0], &fallbackProperties);
        std::cerr << "[WARNING]: this process started on '" << m_initialPhysicalDeviceName
                  << "', which is no longer enumerated; falling back to '" << fallbackProperties.deviceName
                  << "'. Fixtures from here on run on the new device, so per-device claims cover only the "
                     "part of the run before this point."
                  << std::endl;
    }

    m_physicalDevice = devices[0];
    VkPhysicalDeviceProperties selectedProperties{};
    vkGetPhysicalDeviceProperties(m_physicalDevice, &selectedProperties);
    m_pinnedPhysicalDeviceName = selectedProperties.deviceName;
    // #386: keep the first pick separate from the pin. The pin is re-pinned to the fallback device below
    // and on every later pick, so the fallback warning - which names the device the process started on -
    // reads this instead, or reports the first fallback device as the original.
    if (m_initialPhysicalDeviceName.empty())
    {
        m_initialPhysicalDeviceName = selectedProperties.deviceName;
    }
}

namespace
{
/// Enough of a feature struct to walk a `pNext` chain: every Vulkan feature struct starts this way.
struct FeatureChainHeader
{
    VkStructureType sType;
    void* pNext;
};

/// One `VkBool32` field of a feature struct, named for diagnostics and addressed by byte offset.
struct FeatureFieldRef
{
    const char* sName;
    size_t nOffset;
};

/// A feature struct the device verifies but does not own.
///
/// The device owns the core 1.1/1.2/1.3 structs and the extension feature structs it appends, so it can
/// copy and verify those itself. A struct a caller owns (custom border colour today) is verified field by
/// field against a fresh physical-device query before it is chained. Structs this table does not name are
/// passed through unchanged, as before; the table is the set of caller-owned feature structs the graph and
/// descriptor heap rely on.
struct VerifiedFeatureStruct
{
    VkStructureType sType;
    const char* sName;
    const char* sExtension;
    size_t nSize;
    const FeatureFieldRef* pFields;
    size_t nFieldCount;
};

constexpr FeatureFieldRef kAccelerationStructureFeatureFields[] = {
    {"accelerationStructure", offsetof(VkPhysicalDeviceAccelerationStructureFeaturesKHR, accelerationStructure)},
    {"accelerationStructureCaptureReplay",
     offsetof(VkPhysicalDeviceAccelerationStructureFeaturesKHR, accelerationStructureCaptureReplay)},
    {"accelerationStructureIndirectBuild",
     offsetof(VkPhysicalDeviceAccelerationStructureFeaturesKHR, accelerationStructureIndirectBuild)},
    {"accelerationStructureHostCommands",
     offsetof(VkPhysicalDeviceAccelerationStructureFeaturesKHR, accelerationStructureHostCommands)},
    {"descriptorBindingAccelerationStructureUpdateAfterBind",
     offsetof(VkPhysicalDeviceAccelerationStructureFeaturesKHR, descriptorBindingAccelerationStructureUpdateAfterBind)},
};

constexpr FeatureFieldRef kRayQueryFeatureFields[] = {
    {"rayQuery", offsetof(VkPhysicalDeviceRayQueryFeaturesKHR, rayQuery)},
};

constexpr FeatureFieldRef kRayTracingPipelineFeatureFields[] = {
    {"rayTracingPipeline", offsetof(VkPhysicalDeviceRayTracingPipelineFeaturesKHR, rayTracingPipeline)},
    {"rayTracingPipelineShaderGroupHandleCaptureReplay",
     offsetof(VkPhysicalDeviceRayTracingPipelineFeaturesKHR, rayTracingPipelineShaderGroupHandleCaptureReplay)},
    {"rayTracingPipelineShaderGroupHandleCaptureReplayMixed",
     offsetof(VkPhysicalDeviceRayTracingPipelineFeaturesKHR, rayTracingPipelineShaderGroupHandleCaptureReplayMixed)},
    {"rayTracingPipelineTraceRaysIndirect",
     offsetof(VkPhysicalDeviceRayTracingPipelineFeaturesKHR, rayTracingPipelineTraceRaysIndirect)},
    {"rayTraversalPrimitiveCulling",
     offsetof(VkPhysicalDeviceRayTracingPipelineFeaturesKHR, rayTraversalPrimitiveCulling)},
};

constexpr FeatureFieldRef kCustomBorderColorFeatureFields[] = {
    {"customBorderColors", offsetof(VkPhysicalDeviceCustomBorderColorFeaturesEXT, customBorderColors)},
    {"customBorderColorWithoutFormat",
     offsetof(VkPhysicalDeviceCustomBorderColorFeaturesEXT, customBorderColorWithoutFormat)},
};

template <typename T, size_t N>
constexpr size_t FeatureFieldCount(const T (&)[N])
{
    return N;
}

constexpr VerifiedFeatureStruct kVerifiedFeatureStructs[] = {
    {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
     "VkPhysicalDeviceAccelerationStructureFeaturesKHR", VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
     sizeof(VkPhysicalDeviceAccelerationStructureFeaturesKHR), kAccelerationStructureFeatureFields,
     FeatureFieldCount(kAccelerationStructureFeatureFields)},
    {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, "VkPhysicalDeviceRayQueryFeaturesKHR",
     VK_KHR_RAY_QUERY_EXTENSION_NAME, sizeof(VkPhysicalDeviceRayQueryFeaturesKHR), kRayQueryFeatureFields,
     FeatureFieldCount(kRayQueryFeatureFields)},
    {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR,
     "VkPhysicalDeviceRayTracingPipelineFeaturesKHR", VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME,
     sizeof(VkPhysicalDeviceRayTracingPipelineFeaturesKHR), kRayTracingPipelineFeatureFields,
     FeatureFieldCount(kRayTracingPipelineFeatureFields)},
    {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, "VkPhysicalDeviceCustomBorderColorFeaturesEXT",
     VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME, sizeof(VkPhysicalDeviceCustomBorderColorFeaturesEXT),
     kCustomBorderColorFeatureFields, FeatureFieldCount(kCustomBorderColorFeatureFields)},
};

/// @param sType A feature-struct `sType`.
/// @return Its verified-struct description, or nullptr for a struct this table does not name.
const VerifiedFeatureStruct* FindVerifiedFeatureSpec(VkStructureType sType)
{
    for (const VerifiedFeatureStruct& spec : kVerifiedFeatureStructs)
    {
        if (spec.sType == sType) return &spec;
    }
    return nullptr;
}

/// @param sType A feature-struct `sType`.
/// @return The name of a feature struct the device itself owns, or nullptr for any other `sType`.
///
/// Includes the promoted 1.1/1.2/1.3 structs and the standalone structs whose fields they carry: chaining
/// one of those beside the device's promoted struct is invalid usage (VUIDs `pNext-02829`, `pNext-02830`
/// and `pNext-06532`), so a caller gets a named rejection here instead of a validation-layer abort later.
const char* DeviceOwnedFeatureStructName(VkStructureType sType)
{
    switch (sType)
    {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2:
            return "VkPhysicalDeviceFeatures2";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES:
            return "VkPhysicalDeviceVulkan11Features";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
            return "VkPhysicalDeviceVulkan12Features";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
            return "VkPhysicalDeviceVulkan13Features";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES:
            return "VkPhysicalDevice16BitStorageFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES:
            return "VkPhysicalDeviceMultiviewFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES:
            return "VkPhysicalDeviceVariablePointersFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES:
            return "VkPhysicalDeviceProtectedMemoryFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES:
            return "VkPhysicalDeviceSamplerYcbcrConversionFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES:
            return "VkPhysicalDeviceShaderDrawParametersFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES:
            return "VkPhysicalDevice8BitStorageFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES:
            return "VkPhysicalDeviceShaderAtomicInt64Features";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES:
            return "VkPhysicalDeviceShaderFloat16Int8Features";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES:
            return "VkPhysicalDeviceDescriptorIndexingFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES:
            return "VkPhysicalDeviceScalarBlockLayoutFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES:
            return "VkPhysicalDeviceImagelessFramebufferFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES:
            return "VkPhysicalDeviceUniformBufferStandardLayoutFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES:
            return "VkPhysicalDeviceVulkanMemoryModelFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES:
            return "VkPhysicalDeviceTimelineSemaphoreFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES:
            return "VkPhysicalDeviceBufferDeviceAddressFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES:
            return "VkPhysicalDeviceShaderIntegerDotProductFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES:
            return "VkPhysicalDeviceMaintenance4Features";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES:
            return "VkPhysicalDeviceSynchronization2Features";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES:
            return "VkPhysicalDeviceDynamicRenderingFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES:
            return "VkPhysicalDeviceInlineUniformBlockFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES:
            return "VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES:
            return "VkPhysicalDeviceShaderTerminateInvocationFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES:
            return "VkPhysicalDevicePrivateDataFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES:
            return "VkPhysicalDeviceTextureCompressionASTC_HDRFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES:
            return "VkPhysicalDevicePipelineCreationCacheControlFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES:
            return "VkPhysicalDeviceSubgroupSizeControlFeatures";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR:
            return "VkPhysicalDeviceCooperativeMatrixFeaturesKHR";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT:
            return "VkPhysicalDeviceDescriptorHeapFeaturesEXT";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_UNTYPED_POINTERS_FEATURES_KHR:
            return "VkPhysicalDeviceShaderUntypedPointersFeaturesKHR";
        default:
            return nullptr;
    }
}

/// @param sType A feature-struct `sType`.
/// @return The struct's name for diagnostics; a readable fallback when it is not a known type.
std::string FeatureStructLabel(VkStructureType sType)
{
    if (const char* sOwned = DeviceOwnedFeatureStructName(sType)) return sOwned;
    switch (sType)
    {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT:
            return "VkPhysicalDeviceMeshShaderFeaturesEXT";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT:
            return "VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR:
            return "VkPhysicalDeviceAccelerationStructureFeaturesKHR";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR:
            return "VkPhysicalDeviceRayQueryFeaturesKHR";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR:
            return "VkPhysicalDeviceRayTracingPipelineFeaturesKHR";
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT:
            return "VkPhysicalDeviceCustomBorderColorFeaturesEXT";
        default:
            return "feature struct with sType " + std::to_string(static_cast<int32_t>(sType));
    }
}

/// Queries the physical device for `spec` and rejects every requested `VK_TRUE` field it does not report.
///
/// @param physicalDevice Physical device to query.
/// @param sDeviceName    Device name for the error message.
/// @param spec           The feature struct's description, including its complete field list.
/// @param pRequested     The caller's struct, read only.
/// @throws std::runtime_error if any field the caller set to `VK_TRUE` is reported `VK_FALSE`. The message
///         names the struct, field and device, so a caller learns what to clear rather than receiving a
///         bare `VkResult` from `vkCreateDevice`.
void VerifyRequestedFeatureFields(VkPhysicalDevice physicalDevice, const std::string& sDeviceName,
                                  const VerifiedFeatureStruct& spec, const void* pRequested)
{
    // A supported copy in 8-byte aligned storage: the struct's first two members are sType and pNext,
    // followed by VkBool32 fields, and the field offsets below address the rest. Allocating in 64-bit
    // words keeps a VkPhysicalDeviceFeatures2 pNext pointer aligned.
    const size_t nStorageWords = (spec.nSize + sizeof(uint64_t) - 1) / sizeof(uint64_t);
    std::vector<uint64_t> supportedStorage(nStorageWords, 0);
    auto* pSupportedHeader = reinterpret_cast<FeatureChainHeader*>(supportedStorage.data());
    pSupportedHeader->sType = spec.sType;
    pSupportedHeader->pNext = nullptr;
    VkPhysicalDeviceFeatures2 query = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    query.pNext = supportedStorage.data();
    vkGetPhysicalDeviceFeatures2(physicalDevice, &query);

    const auto* pRequestedBytes = static_cast<const uint8_t*>(pRequested);
    const auto* pSupportedBytes = reinterpret_cast<const uint8_t*>(supportedStorage.data());
    for (size_t i = 0; i < spec.nFieldCount; ++i)
    {
        const FeatureFieldRef& field = spec.pFields[i];
        VkBool32 requested = VK_FALSE;
        VkBool32 supported = VK_FALSE;
        std::memcpy(&requested, pRequestedBytes + field.nOffset, sizeof(VkBool32));
        std::memcpy(&supported, pSupportedBytes + field.nOffset, sizeof(VkBool32));
        if (requested == VK_TRUE && supported != VK_TRUE)
        {
            throw std::runtime_error("Device '" + sDeviceName + "' does not report " + spec.sName + "::" + field.sName +
                                     ", which was requested in features; clear it or use a device that reports it.");
        }
    }
}
}  // namespace

bool VkRenderDevice::IsRayTracingSupported() const { return IsRayTracingPipelineSupported(); }

FeatureTierStatus VkRenderDevice::GetFeatureTierStatus(FeatureTier tier) const
{
    const size_t index = static_cast<size_t>(tier);
    if (index >= m_featureTiers.size()) return FeatureTierStatus{};
    return m_featureTiers[index];
}

bool VkRenderDevice::IsRayQuerySupported() const { return GetFeatureTierStatus(FeatureTier::RayQuery).bSupported; }

bool VkRenderDevice::IsRayQueryEnabled() const { return GetFeatureTierStatus(FeatureTier::RayQuery).bEnabled; }

bool VkRenderDevice::IsRayTracingPipelineSupported() const
{
    return GetFeatureTierStatus(FeatureTier::RayTracingPipeline).bSupported;
}

bool VkRenderDevice::IsRayTracingPipelineEnabled() const
{
    return GetFeatureTierStatus(FeatureTier::RayTracingPipeline).bEnabled;
}

bool VkRenderDevice::IsAccelerationStructureSupported() const
{
    return GetFeatureTierStatus(FeatureTier::AccelerationStructure).bSupported;
}

bool VkRenderDevice::IsAccelerationStructureEnabled() const
{
    return GetFeatureTierStatus(FeatureTier::AccelerationStructure).bEnabled;
}

void VkRenderDevice::RecordEnabledStages(const void* pFeatureChain)
{
    // Everything the engine always requests is legal; the feature-gated bits are removed here and added back
    // below only when the assembled chain (device-owned and verified caller structs) enables the feature.
    VkPipelineStageFlags2 stages = ~static_cast<VkPipelineStageFlags2>(0);
    stages &= ~static_cast<VkPipelineStageFlags2>(
        VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
        VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT | VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT |
        VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR |
        VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);

    for (const auto* pHeader = static_cast<const FeatureChainHeader*>(pFeatureChain); pHeader != nullptr;
         pHeader = static_cast<const FeatureChainHeader*>(pHeader->pNext))
    {
        switch (pHeader->sType)
        {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2:
            {
                const auto& core = *reinterpret_cast<const VkPhysicalDeviceFeatures2*>(pHeader);
                if (core.features.geometryShader == VK_TRUE) stages |= VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT;
                if (core.features.tessellationShader == VK_TRUE)
                {
                    stages |= VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
                              VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT;
                }
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT:
            {
                const auto& mesh = *reinterpret_cast<const VkPhysicalDeviceMeshShaderFeaturesEXT*>(pHeader);
                if (mesh.taskShader == VK_TRUE) stages |= VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT;
                if (mesh.meshShader == VK_TRUE) stages |= VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR:
            {
                const auto& rt = *reinterpret_cast<const VkPhysicalDeviceRayTracingPipelineFeaturesKHR*>(pHeader);
                if (rt.rayTracingPipeline == VK_TRUE) stages |= VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR;
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR:
            {
                const auto& as = *reinterpret_cast<const VkPhysicalDeviceAccelerationStructureFeaturesKHR*>(pHeader);
                if (as.accelerationStructure == VK_TRUE)
                {
                    stages |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
                }
                break;
            }
            default:
                break;
        }
    }

    m_enabledStages = stages;
}

void VkRenderDevice::CreateDevice(const std::vector<const char*>& vDeviceExtensions,
                                  const std::vector<const char*>& layers,
                                  const VkSurfaceKHR* pSurface,  // surface for compatibility check
                                  const std::vector<void*>& vpFeatures)
{
    // Device layers were removed in Vulkan 1.0, and passing one fails device creation on a loader
    // that enforces VUID-VkDeviceCreateInfo-enabledLayerCount-12384 (Vulkan SDK 1.4.363 onwards).
    // Ignore any that a caller still supplies rather than forwarding them. Deliberately not an
    // assert: asserts compile out under NDEBUG, so the invariant would only hold in Debug builds,
    // and aborting a shipping build over a legacy argument is worse than dropping it. Validation
    // belongs to the *instance* layer list, which the host passes to VkRenderDevice::Initialize (or via
    // InitializeDeviceWithValidation, which is this repository's opt-in default).
    if (!layers.empty())
    {
        std::cerr << "[WARNING]: VkRenderDevice::CreateDevice ignoring " << layers.size()
                  << " device layer(s): device layers were removed in Vulkan 1.0 and validation is an "
                     "instance layer."
                  << std::endl;
    }

    // Start from an empty timestamp state so a failed creation cannot leave capabilities from an earlier
    // device behind.
    m_timestampCapabilities = TimestampCapabilities{};
    m_pfnGetCalibratedTimestamps = nullptr;
    m_calibrationHostDomain = VK_TIME_DOMAIN_MAX_ENUM_KHR;
    m_bCalibrationHostDomainValid = false;
    m_featureTiers = {};
    m_vCooperativeMatrixProperties.clear();
    m_bMaintenance10Enabled = false;
    m_maintenance10Features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_10_FEATURES_KHR};
    m_transferQueueMode = TransferQueueMode::GraphicsFallback;
    m_transferQueueFamily = UINT32_MAX;
    m_transferQueueIndex = 0;
    m_accelerationStructureFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    m_rayQueryFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    m_rayTracingPipelineFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
    m_meshShaderFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    m_vertexInputDynamicStateFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    m_bSampleLocationsSupported = false;
    m_bSampleLocationsEnabled = false;
    m_sampleLocationProperties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
    m_sampleLocationMaxGridSizes = {};

    // Find supported queue
    uint32_t queueFamilyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &queueFamilyCount, nullptr);
    std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &queueFamilyCount, queueFamilies.data());
    m_queueFamilyTopology.clear();
    m_queueFamilyTopology.reserve(queueFamilies.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(queueFamilies.size()); ++i)
    {
        const VkQueueFamilyProperties& family = queueFamilies[i];
        m_queueFamilyTopology.push_back(QueueFamilyTopology{.index = i,
                                                            .flags = family.queueFlags,
                                                            .queueCount = family.queueCount,
                                                            .timestampValidBits = family.timestampValidBits});
    }

    struct ExtensionHeader  // Helper struct to link extensions together
    {
        VkStructureType sType;
        void* pNext;
    };

    VkPhysicalDeviceFeatures2 features2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features2.features.multiDrawIndirect = VK_TRUE;
    // shaderInt64 has a consumer: the descriptor-heap ray-generation modules (`testPrimary.rgen.heap`,
    // `heapProbe.rgen.heap`) declare OpCapability Int64 because `RaytracingAccelerationStructure.Handle()`
    // lowers the 64-bit heap handle into an untyped pointer. Measured in this repository before the
    // shaders moved to `muyo-renderer` (#318), with
    //   for f in build/shaders/*.spv; do spirv-dis "$f" | grep -q 'OpCapability Int64' && echo "$f"; done
    // -> those two of 44 modules. Dropping this enable fails their vkCreateShaderModule with
    // VUID-VkShaderModuleCreateInfo-pCode-08740 ("SPIR-V Capability Int64 was declared, but ... shaderInt64"),
    // so the requirement is real rather than a carried-over enable (#265).
    // shaderStorageImageRead/WriteWithoutFormat are used by testPrimary.rgen (and its heap variant).
    features2.features.shaderInt64 = VK_TRUE;
    features2.features.shaderStorageImageReadWithoutFormat = VK_TRUE;
    features2.features.shaderStorageImageWriteWithoutFormat = VK_TRUE;

    VkPhysicalDeviceVulkan13Features features13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    features13.maintenance4 = VK_TRUE;
    features13.dynamicRendering = VK_TRUE;
    // sync2 (core in 1.3) is the only synchronization API the engine uses.
    features13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceVulkan12Features features12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    features12.bufferDeviceAddress = VK_TRUE;
    // Timeline semaphores back the render graph's internal cross-queue synchronization.
    features12.timelineSemaphore = VK_TRUE;
    features12.separateDepthStencilLayouts = VK_TRUE;
    features12.runtimeDescriptorArray = VK_TRUE;
    features12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
    features12.drawIndirectCount = VK_TRUE;
    // Shaders declare layout(scalar) / layout(buffer_reference, scalar); e.g. the packed
    // Vertex array in the legacy shaders has a 40-byte stride, which is only valid with
    // scalar block layout.
    features12.scalarBlockLayout = VK_TRUE;
    // 16-bit *arithmetic*, which is the other half of what a consumer's F16 kernels need and is a
    // separate feature from 16-bit *storage*: storageBuffer16BitAccess only lets a shader hold 16-bit
    // values in a buffer, while shaderFloat16 lets it compute with them. Found by creating a module
    // from a kernel-shaped shader rather than by reading: with only the storage flags set, validation
    // rejected it with "SPIR-V Capability Float16 was declared, but one of the following requirements
    // must be met (VkPhysicalDeviceVulkan12Features::shaderFloat16 OR VK_AMD_gpu_shader_half_float)".
    // The consumer requires GL_EXT_shader_explicit_arithmetic_types_float16, so it needs this too.
    features12.shaderFloat16 = VK_TRUE;
    VkPhysicalDeviceVulkan11Features features11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    features11.multiview = VK_TRUE;
    features11.shaderDrawParameters = VK_TRUE;
    // 16-bit storage. The renderer does not use it; a compute consumer's F16 kernels do, and that
    // consumer cannot turn it on from outside: the promoted struct is already in this chain, so
    // appending VkPhysicalDevice16BitStorageFeatures is VUID-VkDeviceCreateInfo-pNext-02829 and a
    // second copy of this struct is a duplicate. Both flags are needed because both appear in the
    // kernels - StorageBuffer16BitAccess for a runtime array of half, UniformAndStorageBuffer16BitAccess
    // for 16-bit inside a block. Deliberately the narrowest unblock (#78); the general answer is the
    // caller supplying these structs, which is the host's policy to set (#58).
    features11.storageBuffer16BitAccess = VK_TRUE;
    features11.uniformAndStorageBuffer16BitAccess = VK_TRUE;

    features2.pNext = &features11;
    features11.pNext = &features12;
    features12.pNext = &features13;

    // Scan the caller's feature list before touching the chain. Every struct in it is input, so a null
    // entry, a repeated sType or a struct the device owns is a caller error reported by name here rather
    // than a duplicate sType that only the validation layer could explain. The ray-query, ray-tracing
    // pipeline, acceleration-structure and mesh structs are *requests*: the device reads them, verifies
    // every field it sets and owns the struct it appends in their place. A struct the device does not name
    // is passed through as before.
    const VkPhysicalDeviceMeshShaderFeaturesEXT* pCallerMeshFeatures = nullptr;
    const VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT* pCallerVertexInputDynamicStateFeatures = nullptr;
    const VkPhysicalDeviceAccelerationStructureFeaturesKHR* pCallerAccelerationStructureFeatures = nullptr;
    const VkPhysicalDeviceRayQueryFeaturesKHR* pCallerRayQueryFeatures = nullptr;
    const VkPhysicalDeviceRayTracingPipelineFeaturesKHR* pCallerRayTracingPipelineFeatures = nullptr;
    std::vector<void*> callerFeatures;
    callerFeatures.reserve(vpFeatures.size());
    std::set<VkStructureType> seenCallerFeatureTypes;
    for (void* pFeature : vpFeatures)
    {
        if (pFeature == nullptr)
        {
            throw std::runtime_error(
                "VkRenderDevice::CreateDevice: vpFeatures contains a null feature struct pointer.");
        }
        auto* pHeader = reinterpret_cast<FeatureChainHeader*>(pFeature);
        if (pHeader->sType == 0)
        {
            throw std::runtime_error(
                "VkRenderDevice::CreateDevice: vpFeatures contains a feature struct with sType 0; set its sType.");
        }
        if (!seenCallerFeatureTypes.insert(pHeader->sType).second)
        {
            throw std::runtime_error("VkRenderDevice::CreateDevice: vpFeatures contains more than one " +
                                     FeatureStructLabel(pHeader->sType) +
                                     "; pass at most one feature struct of each sType.");
        }
        if (pHeader->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT ||
            pHeader->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_UNTYPED_POINTERS_FEATURES_KHR)
        {
            throw std::runtime_error(
                "VkRenderDevice::CreateDevice owns the descriptor-heap feature structs; do not pass "
                "VkPhysicalDeviceDescriptorHeapFeaturesEXT or VkPhysicalDeviceShaderUntypedPointersFeaturesKHR "
                "through vpFeatures");
        }
        if (const char* sOwned = DeviceOwnedFeatureStructName(pHeader->sType))
        {
            throw std::runtime_error(std::string("VkRenderDevice::CreateDevice owns ") + sOwned +
                                     "; do not pass it through vpFeatures.");
        }
        switch (pHeader->sType)
        {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT:
                pCallerMeshFeatures = reinterpret_cast<const VkPhysicalDeviceMeshShaderFeaturesEXT*>(pFeature);
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT:
                pCallerVertexInputDynamicStateFeatures =
                    reinterpret_cast<const VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT*>(pFeature);
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR:
                pCallerAccelerationStructureFeatures =
                    reinterpret_cast<const VkPhysicalDeviceAccelerationStructureFeaturesKHR*>(pFeature);
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR:
                pCallerRayQueryFeatures = reinterpret_cast<const VkPhysicalDeviceRayQueryFeaturesKHR*>(pFeature);
                break;
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR:
                pCallerRayTracingPipelineFeatures =
                    reinterpret_cast<const VkPhysicalDeviceRayTracingPipelineFeaturesKHR*>(pFeature);
                break;
            default:
                callerFeatures.push_back(pFeature);
                break;
        }
    }

    // Append a device-owned feature struct to the end of the create-info chain.
    const auto appendFeatureStruct = [&features2](void* pFeature)
    {
        auto* pLast = reinterpret_cast<FeatureChainHeader*>(&features2);
        while (pLast->pNext != nullptr) pLast = reinterpret_cast<FeatureChainHeader*>(pLast->pNext);
        pLast->pNext = pFeature;
    };

    // Requested device extensions. These used to be enabled blindly, so a name the device does not report
    // reached vkCreateDevice and came back as VK_ERROR_EXTENSION_NOT_PRESENT - a bare result naming neither
    // the extension nor the device. Checked here instead, so the failure says which of the two it was.
    uint32_t nSupportedDeviceExtensionCount = 0;
    VK_ASSERT(
        vkEnumerateDeviceExtensionProperties(m_physicalDevice, nullptr, &nSupportedDeviceExtensionCount, nullptr));
    std::vector<VkExtensionProperties> vSupportedDeviceExtensions(nSupportedDeviceExtensionCount);
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(m_physicalDevice, nullptr, &nSupportedDeviceExtensionCount,
                                                   vSupportedDeviceExtensions.data()));

    // Device-level extension entry points are resolved through vkGetDeviceProcAddr, so the instance-level
    // table has to be loaded first (it owns the physical-device query) and the device table after
    // vkCreateDevice below.
    VkExt::LoadInstanceFunctions(m_instance);

    VkPhysicalDeviceProperties deviceProperties{};
    vkGetPhysicalDeviceProperties(m_physicalDevice, &deviceProperties);
    // Core 1.2 depth/stencil resolve has no feature bit to enable: the supported resolve modes and the
    // independent-resolve flags are properties, queried once beside the device properties. A device whose
    // supportedDepthResolveModes is zero has no depth resolve at all, which the graph reports by name.
    {
        VkPhysicalDeviceProperties2 resolveProperties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        resolveProperties.pNext = &m_depthStencilResolveProperties;
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &resolveProperties);
    }

    if (const char* sUnsupported = FindUnsupportedDeviceExtension(vDeviceExtensions, vSupportedDeviceExtensions))
    {
        throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName +
                                 "' does not support the requested extension: " + sUnsupported);
    }

    const auto isRequested = [&vDeviceExtensions](const char* sName)
    {
        return std::find_if(vDeviceExtensions.begin(), vDeviceExtensions.end(), [sName](const char* sRequested)
                            { return sRequested != nullptr && strcmp(sRequested, sName) == 0; }) !=
               vDeviceExtensions.end();
    };
    const bool bDescriptorHeapRequested = isRequested(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME);
    const bool bUntypedPointersRequested = isRequested(VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME);
    const bool bMeshShaderRequested = isRequested(VK_EXT_MESH_SHADER_EXTENSION_NAME);
    const bool bAccelerationStructureRequested = isRequested(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
    const bool bDeferredHostOperationsRequested = isRequested(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    const bool bRayQueryRequested = isRequested(VK_KHR_RAY_QUERY_EXTENSION_NAME);
    const bool bRayTracingPipelineRequested = isRequested(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
    const bool bVertexInputDynamicStateRequested = isRequested(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    const bool bSampleLocationsRequested = isRequested(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);

    // Query support whether or not the caller asked, so the test/device line can state an unsupported row
    // rather than omit it (docs/DescriptorHeap-Bindless-Design.md §3). The extension and the feature are
    // two checks: a device may expose one without the other.
    const bool bDescriptorHeapExtension =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME);
    const bool bUntypedPointersExtension =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME);
    if (bDescriptorHeapExtension)
    {
        VkPhysicalDeviceDescriptorHeapFeaturesEXT supportedDescriptorHeap{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 descriptorHeapQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        descriptorHeapQuery.pNext = &supportedDescriptorHeap;
        vkGetPhysicalDeviceFeatures2(m_physicalDevice, &descriptorHeapQuery);
        m_bDescriptorHeapSupported = supportedDescriptorHeap.descriptorHeap == VK_TRUE;

        VkPhysicalDeviceProperties2 properties2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties2.pNext = &m_descriptorHeapProperties;
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties2);
    }
    if (bUntypedPointersExtension)
    {
        VkPhysicalDeviceShaderUntypedPointersFeaturesKHR supportedUntypedPointers{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_UNTYPED_POINTERS_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 untypedQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        untypedQuery.pNext = &supportedUntypedPointers;
        vkGetPhysicalDeviceFeatures2(m_physicalDevice, &untypedQuery);
        m_bShaderUntypedPointersSupported = supportedUntypedPointers.shaderUntypedPointers == VK_TRUE;
    }

    // Mesh-shader support is queried whether or not the caller asked, so the capability line records it
    // and a caller can ask before requesting. The extension and the feature are two checks: a device may
    // expose VK_EXT_mesh_shader without reporting meshShader, and taskShader is a separate feature.
    const bool bMeshExtensionSupported =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_EXT_MESH_SHADER_EXTENSION_NAME);
    bool bMeshShaderSupported = false;
    bool bTaskShaderSupported = false;
    if (bMeshExtensionSupported)
    {
        VkPhysicalDeviceMeshShaderFeaturesEXT supportedMesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 meshQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        meshQuery.pNext = &supportedMesh;
        vkGetPhysicalDeviceFeatures2(m_physicalDevice, &meshQuery);
        bMeshShaderSupported = supportedMesh.meshShader == VK_TRUE;
        bTaskShaderSupported = supportedMesh.taskShader == VK_TRUE;

        VkPhysicalDeviceProperties2 meshProperties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        meshProperties.pNext = &m_meshShaderProperties;
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &meshProperties);
    }
    m_featureTiers[static_cast<size_t>(FeatureTier::MeshShader)].bSupported = bMeshShaderSupported;
    m_featureTiers[static_cast<size_t>(FeatureTier::TaskShader)].bSupported = bTaskShaderSupported;

    // Dynamic vertex input is an optional extension (M13b, #405). Its extension and feature are queried
    // whether or not the caller asked, so the capability report states the supported-but-not-enabled case
    // and the graph can reject a declaration naming the feature by name. The extension feature struct is
    // chained only when the extension is exposed.
    const bool bVertexInputDynamicStateExtension =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME);
    bool bVertexInputDynamicStateSupported = false;
    if (bVertexInputDynamicStateExtension)
    {
        VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT supportedVertexInput{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
        VkPhysicalDeviceFeatures2 vertexInputQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        vertexInputQuery.pNext = &supportedVertexInput;
        vkGetPhysicalDeviceFeatures2(m_physicalDevice, &vertexInputQuery);
        bVertexInputDynamicStateSupported = supportedVertexInput.vertexInputDynamicState == VK_TRUE;
    }
    m_featureTiers[static_cast<size_t>(FeatureTier::VertexInputDynamicState)].bSupported =
        bVertexInputDynamicStateSupported;

    // Custom-border colors are queried whether or not the caller asked, so the descriptor-heap sampler
    // guard can tell what the device enabled from what the loader merely resolved (#385): the SDK's heap
    // block resolves vkRegisterCustomBorderColorEXT once VK_EXT_descriptor_heap is enabled even when
    // VK_EXT_custom_border_color stays off, and the register call then aborts under validation because
    // maxCustomBorderColorSamplers is 0.
    const bool bCustomBorderColorExtension =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (bCustomBorderColorExtension)
    {
        VkPhysicalDeviceProperties2 customBorderProperties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        customBorderProperties.pNext = &m_customBorderColorProperties;
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &customBorderProperties);
    }

    // Sample locations (M13c, #405) are an extension with no feature bit: requesting
    // VK_EXT_sample_locations is the enablement. Its capabilities are queried whether or not the caller
    // asked, so the device line and the graph can state them. The per-count maximum grid comes from
    // vkGetPhysicalDeviceMultisamplePropertiesEXT, an instance-level entry point resolved here; the grid
    // differs per sample count, so every count is queried rather than assumed equal.
    m_bSampleLocationsSupported =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);
    if (m_bSampleLocationsSupported)
    {
        VkPhysicalDeviceProperties2 sampleLocationQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        sampleLocationQuery.pNext = &m_sampleLocationProperties;
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &sampleLocationQuery);
        const auto pfnMultisampleProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMultisamplePropertiesEXT>(
            vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceMultisamplePropertiesEXT"));
        if (pfnMultisampleProperties != nullptr)
        {
            for (uint32_t i = 0; i < static_cast<uint32_t>(m_sampleLocationMaxGridSizes.size()); ++i)
            {
                VkMultisamplePropertiesEXT multisampleProperties{VK_STRUCTURE_TYPE_MULTISAMPLE_PROPERTIES_EXT};
                pfnMultisampleProperties(m_physicalDevice, static_cast<VkSampleCountFlagBits>(1u << i),
                                         &multisampleProperties);
                m_sampleLocationMaxGridSizes[i] = multisampleProperties.maxSampleLocationGridSize;
            }
        }
    }

    // Ray query, the ray-tracing pipeline and acceleration structures are three separate tiers, each with
    // its own extension and feature, and each queried whether or not the caller requests it. The
    // acceleration-structure extension depends on deferred host operations; ray query and the RT pipeline
    // depend on acceleration structures. A tier whose dependency is absent is unsupported, so a consumer
    // never requests an extension chain that cannot work.
    const bool bAccelerationStructureExtension =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
    const bool bDeferredHostOperationsExtension =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    const bool bRayQueryExtension = HasDeviceExtension(vSupportedDeviceExtensions, VK_KHR_RAY_QUERY_EXTENSION_NAME);
    const bool bRayTracingPipelineExtension =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);

    VkPhysicalDeviceAccelerationStructureFeaturesKHR supportedAccelerationStructure{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR supportedRayQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR supportedRayTracingPipeline{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
    {
        VkPhysicalDeviceFeatures2 rtQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        if (bAccelerationStructureExtension)
        {
            supportedAccelerationStructure.pNext = rtQuery.pNext;
            rtQuery.pNext = &supportedAccelerationStructure;
        }
        if (bRayQueryExtension)
        {
            supportedRayQuery.pNext = rtQuery.pNext;
            rtQuery.pNext = &supportedRayQuery;
        }
        if (bRayTracingPipelineExtension)
        {
            supportedRayTracingPipeline.pNext = rtQuery.pNext;
            rtQuery.pNext = &supportedRayTracingPipeline;
        }
        if (rtQuery.pNext != nullptr) vkGetPhysicalDeviceFeatures2(m_physicalDevice, &rtQuery);
    }
    const bool bAccelerationStructureSupported = bAccelerationStructureExtension && bDeferredHostOperationsExtension &&
                                                 supportedAccelerationStructure.accelerationStructure == VK_TRUE;
    const bool bRayQuerySupported =
        bRayQueryExtension && bAccelerationStructureSupported && supportedRayQuery.rayQuery == VK_TRUE;
    const bool bRayTracingPipelineSupported = bRayTracingPipelineExtension && bAccelerationStructureSupported &&
                                              supportedRayTracingPipeline.rayTracingPipeline == VK_TRUE;
    m_featureTiers[static_cast<size_t>(FeatureTier::AccelerationStructure)].bSupported =
        bAccelerationStructureSupported;
    m_featureTiers[static_cast<size_t>(FeatureTier::RayQuery)].bSupported = bRayQuerySupported;
    m_featureTiers[static_cast<size_t>(FeatureTier::RayTracingPipeline)].bSupported = bRayTracingPipelineSupported;

    // Optional arithmetic and atomic tiers. These are enabled where the device reports them (they are
    // independent optional features, not a requested extension), so the tier report says both what the
    // physical device can do and what this logical device enabled. 16-bit storage and F16 arithmetic are
    // also required by the floor below; querying them here lets the tier report state them uniformly.
    VkPhysicalDeviceVulkan13Features supportedArithmetic13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features supportedArithmetic12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features supportedArithmetic11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceFeatures2 supportedArithmetic{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    supportedArithmetic.pNext = &supportedArithmetic11;
    supportedArithmetic11.pNext = &supportedArithmetic12;
    supportedArithmetic12.pNext = &supportedArithmetic13;
    vkGetPhysicalDeviceFeatures2(m_physicalDevice, &supportedArithmetic);

    features2.features.shaderInt16 = supportedArithmetic.features.shaderInt16;
    features12.shaderInt8 = supportedArithmetic12.shaderInt8;
    features12.storageBuffer8BitAccess = supportedArithmetic12.storageBuffer8BitAccess;
    features12.uniformAndStorageBuffer8BitAccess = supportedArithmetic12.uniformAndStorageBuffer8BitAccess;
    features12.shaderBufferInt64Atomics = supportedArithmetic12.shaderBufferInt64Atomics;
    features12.shaderSharedInt64Atomics = supportedArithmetic12.shaderSharedInt64Atomics;
    features13.shaderIntegerDotProduct = supportedArithmetic13.shaderIntegerDotProduct;

    const auto setTierFromSupport = [this](FeatureTier tier, bool bSupported)
    {
        FeatureTierStatus& status = m_featureTiers[static_cast<size_t>(tier)];
        status.bSupported = bSupported;
        status.bEnabled = bSupported;
    };
    setTierFromSupport(FeatureTier::StorageBuffer16BitAccess,
                       supportedArithmetic11.storageBuffer16BitAccess == VK_TRUE);
    setTierFromSupport(FeatureTier::UniformAndStorageBuffer16BitAccess,
                       supportedArithmetic11.uniformAndStorageBuffer16BitAccess == VK_TRUE);
    setTierFromSupport(FeatureTier::Float16Arithmetic, supportedArithmetic12.shaderFloat16 == VK_TRUE);
    setTierFromSupport(FeatureTier::Int16, supportedArithmetic.features.shaderInt16 == VK_TRUE);
    setTierFromSupport(FeatureTier::Int8, supportedArithmetic12.shaderInt8 == VK_TRUE);
    setTierFromSupport(FeatureTier::StorageBuffer8BitAccess, supportedArithmetic12.storageBuffer8BitAccess == VK_TRUE);
    setTierFromSupport(FeatureTier::UniformAndStorageBuffer8BitAccess,
                       supportedArithmetic12.uniformAndStorageBuffer8BitAccess == VK_TRUE);
    setTierFromSupport(FeatureTier::IntegerDotProduct, supportedArithmetic13.shaderIntegerDotProduct == VK_TRUE);
    setTierFromSupport(FeatureTier::BufferInt64Atomics, supportedArithmetic12.shaderBufferInt64Atomics == VK_TRUE);
    setTierFromSupport(FeatureTier::SharedInt64Atomics, supportedArithmetic12.shaderSharedInt64Atomics == VK_TRUE);

    // The mesh feature struct is device-owned: it is appended only when VK_EXT_mesh_shader is requested.
    // A caller-supplied struct is a capability request, not a chain entry - it is read here and replaced by
    // the device's own struct below. Requesting the feature without the extension cannot enable anything,
    // and the fields this device does not support are rejected by name rather than silently dropped.
    if (pCallerMeshFeatures != nullptr)
    {
        if (!bMeshShaderRequested)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName +
                                     "': a VkPhysicalDeviceMeshShaderFeaturesEXT was supplied in features, but " +
                                     VK_EXT_MESH_SHADER_EXTENSION_NAME +
                                     " was not requested; request the extension to enable mesh shaders.");
        }
        if (pCallerMeshFeatures->multiviewMeshShader == VK_TRUE ||
            pCallerMeshFeatures->primitiveFragmentShadingRateMeshShader == VK_TRUE ||
            pCallerMeshFeatures->meshShaderQueries == VK_TRUE)
        {
            throw std::runtime_error(
                "VkRenderDevice::CreateDevice: only meshShader and taskShader are supported from "
                "VkPhysicalDeviceMeshShaderFeaturesEXT; set multiviewMeshShader, "
                "primitiveFragmentShadingRateMeshShader and meshShaderQueries to VK_FALSE.");
        }
    }
    const bool bTaskShaderRequested = pCallerMeshFeatures != nullptr && pCallerMeshFeatures->taskShader == VK_TRUE;
    if (pCallerVertexInputDynamicStateFeatures != nullptr && !bVertexInputDynamicStateRequested)
    {
        throw std::runtime_error(
            std::string("Device '") + deviceProperties.deviceName +
            "': a VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT was supplied in features, but " +
            VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME +
            " was not requested; request the extension to enable dynamic vertex input state.");
    }

    // The extension dependencies are part of the request: ray query and the ray-tracing pipeline need
    // acceleration structures, which in turn need deferred host operations. Refuse a chain missing one
    // by naming both the requested extension and its missing dependency, rather than enabling an
    // extension the device cannot use.
    if (bAccelerationStructureRequested && !bDeferredHostOperationsRequested)
    {
        throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName +
                                 "': " + VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME + " requires " +
                                 VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME +
                                 " to be requested as well; request both extensions.");
    }
    if (bRayQueryRequested || bRayTracingPipelineRequested)
    {
        if (!bAccelerationStructureRequested)
        {
            throw std::runtime_error(
                std::string("Device '") + deviceProperties.deviceName + "': " +
                (bRayQueryRequested ? VK_KHR_RAY_QUERY_EXTENSION_NAME : VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) +
                " requires " + VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME +
                " to be requested as well; request both extensions.");
        }
        if (!bDeferredHostOperationsRequested)
        {
            throw std::runtime_error(
                std::string("Device '") + deviceProperties.deviceName + "': " +
                (bRayQueryRequested ? VK_KHR_RAY_QUERY_EXTENSION_NAME : VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) +
                " requires " + VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME +
                " to be requested as well; request both extensions.");
        }
    }

    // A caller feature struct for one of the ray-tracing extension tiers is a request, like the mesh
    // struct: it needs its extension, its fields are verified against the physical device, and the device
    // owns the struct it appends. Supplying it without the extension cannot enable anything and is
    // reported by name.
    if (pCallerAccelerationStructureFeatures != nullptr && !bAccelerationStructureRequested)
    {
        throw std::runtime_error(
            std::string("Device '") + deviceProperties.deviceName +
            "': a VkPhysicalDeviceAccelerationStructureFeaturesKHR was supplied in features, but " +
            VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME +
            " was not requested; request the extension to enable acceleration structures.");
    }
    if (pCallerRayQueryFeatures != nullptr && !bRayQueryRequested)
    {
        throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName +
                                 "': a VkPhysicalDeviceRayQueryFeaturesKHR was supplied in features, but " +
                                 VK_KHR_RAY_QUERY_EXTENSION_NAME +
                                 " was not requested; request the extension to enable ray queries.");
    }
    if (pCallerRayTracingPipelineFeatures != nullptr && !bRayTracingPipelineRequested)
    {
        throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName +
                                 "': a VkPhysicalDeviceRayTracingPipelineFeaturesKHR was supplied in features, but " +
                                 VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME +
                                 " was not requested; request the extension to enable the ray-tracing pipeline.");
    }

    if (bAccelerationStructureRequested)
    {
        if (!bAccelerationStructureSupported)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' exposes " +
                                     VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME +
                                     " but reports accelerationStructure = VK_FALSE, so it cannot be enabled");
        }
        if (pCallerAccelerationStructureFeatures != nullptr)
        {
            VerifyRequestedFeatureFields(
                m_physicalDevice, deviceProperties.deviceName,
                *FindVerifiedFeatureSpec(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR),
                pCallerAccelerationStructureFeatures);
            m_accelerationStructureFeatures = *pCallerAccelerationStructureFeatures;
        }
        m_accelerationStructureFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
        m_accelerationStructureFeatures.pNext = nullptr;
        m_accelerationStructureFeatures.accelerationStructure = VK_TRUE;
        m_featureTiers[static_cast<size_t>(FeatureTier::AccelerationStructure)].bEnabled = true;
        appendFeatureStruct(&m_accelerationStructureFeatures);
    }

    if (bRayQueryRequested)
    {
        if (!bRayQuerySupported)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' exposes " +
                                     VK_KHR_RAY_QUERY_EXTENSION_NAME +
                                     " but reports rayQuery = VK_FALSE, so it cannot be enabled");
        }
        if (pCallerRayQueryFeatures != nullptr)
        {
            VerifyRequestedFeatureFields(
                m_physicalDevice, deviceProperties.deviceName,
                *FindVerifiedFeatureSpec(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR),
                pCallerRayQueryFeatures);
        }
        m_rayQueryFeatures.rayQuery = VK_TRUE;
        m_featureTiers[static_cast<size_t>(FeatureTier::RayQuery)].bEnabled = true;
        appendFeatureStruct(&m_rayQueryFeatures);
    }

    if (bRayTracingPipelineRequested)
    {
        if (!bRayTracingPipelineSupported)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' exposes " +
                                     VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME +
                                     " but reports rayTracingPipeline = VK_FALSE, so it cannot be enabled");
        }
        if (pCallerRayTracingPipelineFeatures != nullptr)
        {
            VerifyRequestedFeatureFields(
                m_physicalDevice, deviceProperties.deviceName,
                *FindVerifiedFeatureSpec(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR),
                pCallerRayTracingPipelineFeatures);
            m_rayTracingPipelineFeatures = *pCallerRayTracingPipelineFeatures;
        }
        m_rayTracingPipelineFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
        m_rayTracingPipelineFeatures.pNext = nullptr;
        m_rayTracingPipelineFeatures.rayTracingPipeline = VK_TRUE;
        m_featureTiers[static_cast<size_t>(FeatureTier::RayTracingPipeline)].bEnabled = true;
        appendFeatureStruct(&m_rayTracingPipelineFeatures);
    }

    // The heap path needs both: the heap capability and the SPIR-V untyped-pointer capability Slang emits
    // for a function-local `.Handle()`. Requesting one without the other is a caller error rather than a
    // half-enabled path.
    if (bDescriptorHeapRequested != bUntypedPointersRequested)
    {
        throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName +
                                 "': " + VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME + " and " +
                                 VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME +
                                 " must be requested together; the heap path needs both features");
    }
    // The Vulkan 1.2 array-indexing features the heap path admits. Sampled-image array indexing is already
    // always enabled and required above; the rest are enabled here when the heap is requested and the
    // device reports them (#336). The names stay in this table so the capability line and the verification
    // step below read the same list.
    struct HeapArrayIndexingFeature
    {
        const char* sName;
        VkBool32 VkPhysicalDeviceVulkan12Features::*pField;
    };
    const HeapArrayIndexingFeature heapArrayIndexingFeatures[] = {
        {"shaderUniformBufferArrayNonUniformIndexing",
         &VkPhysicalDeviceVulkan12Features::shaderUniformBufferArrayNonUniformIndexing},
        {"shaderStorageBufferArrayNonUniformIndexing",
         &VkPhysicalDeviceVulkan12Features::shaderStorageBufferArrayNonUniformIndexing},
        {"shaderStorageImageArrayNonUniformIndexing",
         &VkPhysicalDeviceVulkan12Features::shaderStorageImageArrayNonUniformIndexing},
        {"shaderUniformTexelBufferArrayNonUniformIndexing",
         &VkPhysicalDeviceVulkan12Features::shaderUniformTexelBufferArrayNonUniformIndexing},
        {"shaderStorageTexelBufferArrayNonUniformIndexing",
         &VkPhysicalDeviceVulkan12Features::shaderStorageTexelBufferArrayNonUniformIndexing},
    };
    std::vector<const char*> vUnsupportedHeapArrayIndexingFeatures;
    uint32_t nEnabledHeapArrayIndexingFeatures = 0;

    if (bDescriptorHeapRequested)
    {
        // The design's floor is a 1.4 device, not merely a 1.3 device that happens to expose the two
        // extensions: VK_EXT_descriptor_heap's core dependency path is Vulkan 1.4.
        if (deviceProperties.apiVersion < VK_API_VERSION_1_4)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' reports Vulkan " +
                                     std::to_string(VK_VERSION_MAJOR(deviceProperties.apiVersion)) + "." +
                                     std::to_string(VK_VERSION_MINOR(deviceProperties.apiVersion)) +
                                     "; the descriptor-heap path requires Vulkan 1.4");
        }
        if (!m_bDescriptorHeapSupported)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' exposes " +
                                     VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME +
                                     " but reports descriptorHeap = VK_FALSE, so it cannot be enabled");
        }
        if (!m_bShaderUntypedPointersSupported)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' exposes " +
                                     VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME +
                                     " but reports shaderUntypedPointers = VK_FALSE, so it cannot be enabled");
        }

        // #336: GLSL heap clients index a layout(descriptor_heap) array dynamically. glslang emits
        // ShaderNonUniform + StorageBufferArrayNonUniformIndexing for that, and vkCreateShaderModule then
        // requires the matching Vulkan 1.2 feature. A consumer cannot enable it because this function owns
        // the VkPhysicalDeviceVulkan12Features struct (the same ownership problem as #78), so the heap path
        // enables the array-indexing features it permits. Query first and set only what the device reports
        // (AGENTS.md section 3); the capability line below records any that are unsupported rather than
        // letting a module be accepted now and fail inside vkCreateShaderModule later.
        VkPhysicalDeviceVulkan12Features supportedHeapArrayIndexing{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 heapArrayIndexingQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        heapArrayIndexingQuery.pNext = &supportedHeapArrayIndexing;
        vkGetPhysicalDeviceFeatures2(m_physicalDevice, &heapArrayIndexingQuery);
        for (const HeapArrayIndexingFeature& feature : heapArrayIndexingFeatures)
        {
            if ((supportedHeapArrayIndexing.*(feature.pField)) == VK_TRUE)
            {
                features12.*(feature.pField) = VK_TRUE;
                ++nEnabledHeapArrayIndexingFeatures;
            }
            else
            {
                vUnsupportedHeapArrayIndexingFeatures.push_back(feature.sName);
            }
        }
        m_bShaderStorageBufferArrayNonUniformIndexingEnabled =
            features12.shaderStorageBufferArrayNonUniformIndexing == VK_TRUE;

        m_descriptorHeapFeatures.descriptorHeap = VK_TRUE;
        m_descriptorHeapFeatures.descriptorHeapCaptureReplay = VK_FALSE;
        m_shaderUntypedPointersFeatures.shaderUntypedPointers = VK_TRUE;
        m_bDescriptorHeapEnabled = true;
        m_bShaderUntypedPointersEnabled = true;

        // Append the two feature structs at the end of the chain the caller's feature structs left. The
        // members outlive vkCreateDevice; vpFeatures' own structs stay the caller's responsibility.
        ExtensionHeader* pLastFeature = reinterpret_cast<ExtensionHeader*>(&features2);
        while (pLastFeature->pNext != nullptr) pLastFeature = reinterpret_cast<ExtensionHeader*>(pLastFeature->pNext);
        pLastFeature->pNext = &m_descriptorHeapFeatures;
        m_descriptorHeapFeatures.pNext = &m_shaderUntypedPointersFeatures;
        m_shaderUntypedPointersFeatures.pNext = nullptr;
    }

    // Cooperative matrix is queried whether or not it is requested, so a consumer can ask before deciding
    // and so the answer is in the log. The extension query is not enough on its own: the feature gates it,
    // and a device may expose one without the other.
    const bool bCooperativeMatrixRequested =
        std::find_if(vDeviceExtensions.begin(), vDeviceExtensions.end(), [](const char* sName)
                     { return sName != nullptr && strcmp(sName, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) == 0; }) !=
        vDeviceExtensions.end();

    const bool bCooperativeMatrixExtension =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    bool bCooperativeMatrixSupported = false;
    if (bCooperativeMatrixExtension)
    {
        VkPhysicalDeviceCooperativeMatrixFeaturesKHR supportedCooperativeMatrix{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 cooperativeMatrixQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        cooperativeMatrixQuery.pNext = &supportedCooperativeMatrix;
        vkGetPhysicalDeviceFeatures2(m_physicalDevice, &cooperativeMatrixQuery);
        bCooperativeMatrixSupported = supportedCooperativeMatrix.cooperativeMatrix == VK_TRUE;
    }
    m_featureTiers[static_cast<size_t>(FeatureTier::CooperativeMatrix)].bSupported = bCooperativeMatrixSupported;

    if (bCooperativeMatrixRequested)
    {
        // Reaching here means the extension is present, because the check above throws otherwise. The
        // feature is what gates it, and a caller that asked has to hear about a feature that is false here
        // rather than discover it at the first dispatch - the extension case is loud, so this one is too.
        if (!bCooperativeMatrixSupported)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' exposes " +
                                     VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME +
                                     " but reports cooperativeMatrix = VK_FALSE, so it cannot be enabled");
        }

        // Enable rather than merely query: the feature that gates the extension has to be on the chain,
        // and this struct is the device's own so that it outlives vkCreateDevice.
        m_cooperativeMatrixFeatures.cooperativeMatrix = VK_TRUE;
        m_cooperativeMatrixFeatures.cooperativeMatrixRobustBufferAccess = VK_FALSE;
        m_cooperativeMatrixFeatures.pNext = nullptr;
        appendFeatureStruct(&m_cooperativeMatrixFeatures);
        m_featureTiers[static_cast<size_t>(FeatureTier::CooperativeMatrix)].bEnabled = true;

        // Property sets are fetched *only* here, for a caller that asked for the extension, and deliberately
        // not as part of the always-on support query. Enumerating them can dereference a NULL dispatch entry
        // in the validation chassis on some driver + layer combinations - a cross-stack fault reported on an
        // RTX 3090 with VVL 1.4.363 (see #72) - and there is no way to probe for that safely, because the
        // crash *is* the probe. A renderer that never requests cooperative matrix never runs it.
        const auto pfnGetCooperativeMatrixProperties =
            reinterpret_cast<PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR>(
                vkGetInstanceProcAddr(m_instance, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR"));
        if (pfnGetCooperativeMatrixProperties != nullptr)
        {
            uint32_t nPropertyCount = 0;
            if (pfnGetCooperativeMatrixProperties(m_physicalDevice, &nPropertyCount, nullptr) == VK_SUCCESS &&
                nPropertyCount > 0)
            {
                m_vCooperativeMatrixProperties.resize(nPropertyCount);
                for (VkCooperativeMatrixPropertiesKHR& properties : m_vCooperativeMatrixProperties)
                {
                    properties.sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
                }
                VK_ASSERT(pfnGetCooperativeMatrixProperties(m_physicalDevice, &nPropertyCount,
                                                            m_vCooperativeMatrixProperties.data()));
                m_vCooperativeMatrixProperties.resize(nPropertyCount);
            }
        }
    }

    if (bMeshShaderRequested)
    {
        if (!bMeshShaderSupported)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' exposes " +
                                     VK_EXT_MESH_SHADER_EXTENSION_NAME +
                                     " but reports meshShader = VK_FALSE, so it cannot be enabled");
        }
        if (bTaskShaderRequested && !bTaskShaderSupported)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' exposes " +
                                     VK_EXT_MESH_SHADER_EXTENSION_NAME +
                                     " but reports taskShader = VK_FALSE, so the requested task shader stage cannot "
                                     "be enabled");
        }

        m_meshShaderFeatures.meshShader = VK_TRUE;
        m_meshShaderFeatures.taskShader = bTaskShaderRequested ? VK_TRUE : VK_FALSE;
        m_meshShaderFeatures.multiviewMeshShader = VK_FALSE;
        m_meshShaderFeatures.primitiveFragmentShadingRateMeshShader = VK_FALSE;
        m_meshShaderFeatures.meshShaderQueries = VK_FALSE;
        m_meshShaderFeatures.pNext = nullptr;
        appendFeatureStruct(&m_meshShaderFeatures);
        m_featureTiers[static_cast<size_t>(FeatureTier::MeshShader)].bEnabled = true;
        m_featureTiers[static_cast<size_t>(FeatureTier::TaskShader)].bEnabled = bTaskShaderRequested;
    }

    // Dynamic vertex input state is extension-gated: requesting VK_EXT_vertex_input_dynamic_state verifies
    // its single feature and appends the device-owned feature struct. A caller-supplied feature struct is
    // read as a capability request and replaced by the device's struct, like the mesh one; the extension
    // request enables vertexInputDynamicState even if the caller's struct leaves the field false.
    if (bVertexInputDynamicStateRequested)
    {
        if (!bVertexInputDynamicStateSupported)
        {
            throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "' exposes " +
                                     VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME +
                                     " but reports vertexInputDynamicState = VK_FALSE, so it cannot be enabled");
        }
        m_vertexInputDynamicStateFeatures.vertexInputDynamicState = VK_TRUE;
        m_vertexInputDynamicStateFeatures.pNext = nullptr;
        appendFeatureStruct(&m_vertexInputDynamicStateFeatures);
        m_featureTiers[static_cast<size_t>(FeatureTier::VertexInputDynamicState)].bEnabled = true;
    }

    // Sample locations (M13c, #405) have no feature bit: the extension request is the enablement. The
    // request was verified against the extensions the device reported above, so a requested extension is
    // supported; there is no feature struct to append and no caller struct to verify.
    m_bSampleLocationsEnabled = bSampleLocationsRequested;

    // Verify caller-owned feature structs the device chains unchanged against a fresh physical-device query,
    // and link them after the device-owned structs. A known struct whose extension was not requested cannot
    // enable anything and is reported by name; a struct this device does not name is passed through as
    // before, because its size and fields are not known here.
    for (void* pFeature : callerFeatures)
    {
        const auto* pHeader = reinterpret_cast<const FeatureChainHeader*>(pFeature);
        if (const VerifiedFeatureStruct* pSpec = FindVerifiedFeatureSpec(pHeader->sType))
        {
            if (!isRequested(pSpec->sExtension))
            {
                throw std::runtime_error(std::string("Device '") + deviceProperties.deviceName + "': a " +
                                         pSpec->sName + " was supplied in features, but " + pSpec->sExtension +
                                         " was not requested; request the extension to enable it.");
            }
            VerifyRequestedFeatureFields(m_physicalDevice, deviceProperties.deviceName, *pSpec, pFeature);
            // #385: record what the caller's custom-border struct actually enables. Reaching here with
            // this sType means the extension was requested (the check above throws first), so the record
            // is the feature bit plus the physical device exposing the extension.
            if (pHeader->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT)
            {
                const auto* pCustomBorderColors =
                    reinterpret_cast<const VkPhysicalDeviceCustomBorderColorFeaturesEXT*>(pFeature);
                m_bCustomBorderColorEnabled =
                    pCustomBorderColors->customBorderColors == VK_TRUE && bCustomBorderColorExtension;
            }
        }
    }
    if (!callerFeatures.empty())
    {
        // Link the caller's remaining structs through their own pNext fields. This is the one place a
        // caller struct is modified; request structs the device replaces are never linked.
        for (size_t i = 0; i < callerFeatures.size(); ++i)
        {
            auto* pHeader = reinterpret_cast<FeatureChainHeader*>(callerFeatures[i]);
            pHeader->pNext = i + 1 < callerFeatures.size() ? callerFeatures[i + 1] : nullptr;
        }
        appendFeatureStruct(callerFeatures[0]);
    }

    // One line, because which device a run used is what makes a green result mean anything, and whether it
    // can do cooperative matrix is the difference between two branches of the same test. "Enabled" says the
    // caller asked and the feature was set, which is also when property sets were fetched.
    if (bCooperativeMatrixSupported)
    {
        std::cerr << "[device] " << deviceProperties.deviceName << ": VK_KHR_cooperative_matrix available";
        if (bCooperativeMatrixRequested)
        {
            std::cerr << ", enabled, " << m_vCooperativeMatrixProperties.size() << " property sets";
        }
        std::cerr << std::endl;
    }
    else
    {
        std::cerr << "[device] " << deviceProperties.deviceName << ": VK_KHR_cooperative_matrix not available"
                  << std::endl;
    }
    // The heap's capability line, beside the cooperative-matrix one: which array-indexing features the heap
    // path enabled (and any it could not) is what decides whether a GLSL heap client can dynamically index
    // its resource arrays (#336).
    if (m_bDescriptorHeapEnabled)
    {
        const size_t nHeapArrayIndexingFeatureCount =
            sizeof(heapArrayIndexingFeatures) / sizeof(heapArrayIndexingFeatures[0]);
        std::cerr << "[device] " << deviceProperties.deviceName << ": descriptor heap enabled; heap array-indexing "
                  << nEnabledHeapArrayIndexingFeatures << "/" << nHeapArrayIndexingFeatureCount << " features enabled";
        if (!vUnsupportedHeapArrayIndexingFeatures.empty())
        {
            std::cerr << " (unsupported:";
            for (const char* sName : vUnsupportedHeapArrayIndexingFeatures) std::cerr << " " << sName;
            std::cerr << ")";
        }
        if (!m_bShaderStorageBufferArrayNonUniformIndexingEnabled)
        {
            std::cerr << "; GLSL heap arrays with dynamic indices need shaderStorageBufferArrayNonUniformIndexing, "
                         "so a GLSL heap client is limited to constant indices on this device";
        }
        std::cerr << std::endl;
    }
    // Mesh-shader capability, beside the heap line: the mesh stages are on only when the caller requested
    // VK_EXT_mesh_shader, so this prints what the logical device enables rather than every unrequested
    // capability (the `[test device]` line states the supported-but-not-enabled case).
    if (m_featureTiers[static_cast<size_t>(FeatureTier::MeshShader)].bEnabled)
    {
        std::cerr << "[device] " << deviceProperties.deviceName << ": " << VK_EXT_MESH_SHADER_EXTENSION_NAME
                  << " enabled (meshShader=true, taskShader="
                  << (m_featureTiers[static_cast<size_t>(FeatureTier::TaskShader)].bEnabled ? "true" : "false")
                  << ", maxMeshOutputVertices=" << m_meshShaderProperties.maxMeshOutputVertices
                  << ", maxMeshOutputPrimitives=" << m_meshShaderProperties.maxMeshOutputPrimitives << ")" << std::endl;
    }
    // The optional feature tiers, one line per device: supported is what the physical device reported,
    // enabled is what this logical device's chain carries. This is the report a consumer reads before
    // choosing a shader path, and the `[test device]` line repeats it for the run record.
    {
        std::cerr << "[device] " << deviceProperties.deviceName << ": feature tiers:";
        for (uint8_t i = 0; i < static_cast<uint8_t>(FeatureTier::COUNT); ++i)
        {
            const FeatureTier tier = static_cast<FeatureTier>(i);
            const FeatureTierStatus status = GetFeatureTierStatus(tier);
            std::cerr << " " << FeatureTierName(tier) << "="
                      << (!status.bSupported ? "unsupported" : (status.bEnabled ? "enabled" : "supported"));
        }
        std::cerr << std::endl;
    }
    // Verify every core feature we are about to enable is actually supported. Query into a
    // dedicated chain: vkGetPhysicalDeviceFeatures2 overwrites the structs it is given with the
    // supported values, so querying the desired chain would silently enable whatever came back.
    VkPhysicalDeviceVulkan13Features supported13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features supported12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features supported11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceMeshShaderFeaturesEXT supportedMeshForVerify{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT supportedVertexInputForVerify{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 supported2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    supported2.pNext = &supported11;
    supported11.pNext = &supported12;
    supported12.pNext = &supported13;
    // Only chain an extension feature struct when that extension is exposed: the struct is queryable either
    // way, but a device without the extension has nothing to report and some loaders reject the chain.
    void* pVerifyNext = nullptr;
    if (bVertexInputDynamicStateExtension) pVerifyNext = &supportedVertexInputForVerify;
    if (bMeshExtensionSupported)
    {
        supportedMeshForVerify.pNext = pVerifyNext;
        pVerifyNext = &supportedMeshForVerify;
    }
    if (pVerifyNext != nullptr) supported13.pNext = pVerifyNext;
    vkGetPhysicalDeviceFeatures2(m_physicalDevice, &supported2);

    const auto require = [](VkBool32 bSupported, const char* sName)
    {
        if (!bSupported)
        {
            throw std::runtime_error(std::string("Required device feature is not supported: ") + sName);
        }
    };
    require(supported2.features.multiDrawIndirect, "multiDrawIndirect");
    require(supported2.features.shaderInt64, "shaderInt64");
    require(supported2.features.shaderStorageImageReadWithoutFormat, "shaderStorageImageReadWithoutFormat");
    require(supported2.features.shaderStorageImageWriteWithoutFormat, "shaderStorageImageWriteWithoutFormat");
    require(supported11.multiview, "multiview");
    require(supported11.shaderDrawParameters, "shaderDrawParameters");
    // #78. Required rather than enabled-when-available, because a consumer has no way to ask for it and
    // a device that lacks it would otherwise fail later, inside vkCreateShaderModule, naming neither the
    // feature nor the reason. Requiring it states the contract and fails here with the feature's name.
    require(supported11.storageBuffer16BitAccess, "storageBuffer16BitAccess");
    require(supported11.uniformAndStorageBuffer16BitAccess, "uniformAndStorageBuffer16BitAccess");
    require(supported12.bufferDeviceAddress, "bufferDeviceAddress");
    require(supported12.separateDepthStencilLayouts, "separateDepthStencilLayouts");
    require(supported12.runtimeDescriptorArray, "runtimeDescriptorArray");
    require(supported12.shaderSampledImageArrayNonUniformIndexing, "shaderSampledImageArrayNonUniformIndexing");
    // #336: the heap path enabled these only where the support query reported them; re-checking here
    // verifies the chain handed to vkCreateDevice agrees with the query that gated it.
    for (const HeapArrayIndexingFeature& feature : heapArrayIndexingFeatures)
    {
        if ((features12.*(feature.pField)) == VK_TRUE) require(supported12.*(feature.pField), feature.sName);
    }
    require(supported12.drawIndirectCount, "drawIndirectCount");
    require(supported12.scalarBlockLayout, "scalarBlockLayout");
    require(supported12.timelineSemaphore, "timelineSemaphore");
    require(supported12.shaderFloat16, "shaderFloat16");
    require(supported13.maintenance4, "maintenance4");
    require(supported13.dynamicRendering, "dynamicRendering");
    require(supported13.synchronization2, "synchronization2");
    // Optional tiers this device enabled because the physical device reported them. Re-checking each
    // enabled feature is part of the verification the always-on floor gets: enabled means supported, and
    // an unsupported optional feature stays off rather than being enabled blindly.
    if (features2.features.shaderInt16 == VK_TRUE) require(supported2.features.shaderInt16, "shaderInt16");
    if (features12.shaderInt8 == VK_TRUE) require(supported12.shaderInt8, "shaderInt8");
    if (features12.storageBuffer8BitAccess == VK_TRUE)
        require(supported12.storageBuffer8BitAccess, "storageBuffer8BitAccess");
    if (features12.uniformAndStorageBuffer8BitAccess == VK_TRUE)
        require(supported12.uniformAndStorageBuffer8BitAccess, "uniformAndStorageBuffer8BitAccess");
    if (features12.shaderBufferInt64Atomics == VK_TRUE)
        require(supported12.shaderBufferInt64Atomics, "shaderBufferInt64Atomics");
    if (features12.shaderSharedInt64Atomics == VK_TRUE)
        require(supported12.shaderSharedInt64Atomics, "shaderSharedInt64Atomics");
    if (features13.shaderIntegerDotProduct == VK_TRUE)
        require(supported13.shaderIntegerDotProduct, "shaderIntegerDotProduct");
    // Re-check the mesh features the chain enables against a fresh support query, the same way the heap
    // array-indexing flags above are verified rather than trusted.
    if (m_featureTiers[static_cast<size_t>(FeatureTier::MeshShader)].bEnabled)
        require(supportedMeshForVerify.meshShader, "meshShader");
    if (m_featureTiers[static_cast<size_t>(FeatureTier::TaskShader)].bEnabled)
        require(supportedMeshForVerify.taskShader, "taskShader");
    if (m_featureTiers[static_cast<size_t>(FeatureTier::VertexInputDynamicState)].bEnabled)
        require(supportedVertexInputForVerify.vertexInputDynamicState, "vertexInputDynamicState");
    // The ray-tracing extensions are verified when their request structs are processed; these checks
    // re-state that the chain agrees with the support query that gated each one.
    if (m_featureTiers[static_cast<size_t>(FeatureTier::AccelerationStructure)].bEnabled)
        require(supportedAccelerationStructure.accelerationStructure, "accelerationStructure");
    if (m_featureTiers[static_cast<size_t>(FeatureTier::RayQuery)].bEnabled)
        require(supportedRayQuery.rayQuery, "rayQuery");
    if (m_featureTiers[static_cast<size_t>(FeatureTier::RayTracingPipeline)].bEnabled)
        require(supportedRayTracingPipeline.rayTracingPipeline, "rayTracingPipeline");

    // Optional rasterization features the render graph's PSODesc can request. Each is enabled only when the
    // physical device reports it and recorded, so a PSODesc declaration that needs a feature this device
    // does not have is rejected at Build naming the node, field and feature rather than reaching a
    // pipeline-creation VUID. They are not required: a device without one still creates successfully.
    m_bDepthClampEnabled = supported2.features.depthClamp == VK_TRUE;
    m_bFillModeNonSolidEnabled = supported2.features.fillModeNonSolid == VK_TRUE;
    m_bSampleRateShadingEnabled = supported2.features.sampleRateShading == VK_TRUE;
    m_bIndependentBlendEnabled = supported2.features.independentBlend == VK_TRUE;
    m_bLogicOpEnabled = supported2.features.logicOp == VK_TRUE;
    m_bDualSrcBlendEnabled = supported2.features.dualSrcBlend == VK_TRUE;
    m_bDepthBiasClampEnabled = supported2.features.depthBiasClamp == VK_TRUE;
    m_bDepthBoundsEnabled = supported2.features.depthBounds == VK_TRUE;
    features2.features.depthClamp = supported2.features.depthClamp;
    features2.features.fillModeNonSolid = supported2.features.fillModeNonSolid;
    features2.features.sampleRateShading = supported2.features.sampleRateShading;
    features2.features.independentBlend = supported2.features.independentBlend;
    features2.features.logicOp = supported2.features.logicOp;
    features2.features.dualSrcBlend = supported2.features.dualSrcBlend;
    features2.features.depthBiasClamp = supported2.features.depthBiasClamp;
    features2.features.depthBounds = supported2.features.depthBounds;

    // Optional rasterization features, the core 1.2 depth/stencil resolve properties and the
    // VK_EXT_sample_locations enablement, on one line after the optional features have been recorded: a
    // depth/stencil resolve declaration is accepted or rejected by name from what this device reports, so
    // the run states it. Alpha-to-coverage is core Vulkan functionality with no feature bit and is not
    // reported.
    std::cerr << "[device] " << deviceProperties.deviceName
              << ": optional raster: depthClamp=" << (IsDepthClampEnabled() ? "on" : "off")
              << ", fillModeNonSolid=" << (IsFillModeNonSolidEnabled() ? "on" : "off")
              << ", sampleRateShading=" << (IsSampleRateShadingEnabled() ? "on" : "off")
              << ", independentBlend=" << (IsIndependentBlendEnabled() ? "on" : "off")
              << ", logicOp=" << (IsLogicOpEnabled() ? "on" : "off")
              << ", dualSrcBlend=" << (IsDualSrcBlendEnabled() ? "on" : "off")
              << ", depthBiasClamp=" << (IsDepthBiasClampEnabled() ? "on" : "off")
              << ", depthBounds=" << (IsDepthBoundsEnabled() ? "on" : "off") << "; depth/stencil resolve: depthModes=0x"
              << std::hex << static_cast<uint32_t>(m_depthStencilResolveProperties.supportedDepthResolveModes)
              << " stencilModes=0x"
              << static_cast<uint32_t>(m_depthStencilResolveProperties.supportedStencilResolveModes) << std::dec
              << " independentResolve=" << static_cast<uint32_t>(m_depthStencilResolveProperties.independentResolve)
              << " independentResolveNone="
              << static_cast<uint32_t>(m_depthStencilResolveProperties.independentResolveNone)
              << "; sample locations: " << (IsSampleLocationsEnabled() ? "on" : "off") << std::endl;

    // Handle queue family indices and add them to the device creation info

    float fQueuePriority = 1.0f;
    // Create a queue for each of the family

    // Find the first queue families support all the queues
    m_queueFamilyIndices.nGraphicsQueueFamily = -1;
    m_queueFamilyIndices.nPresentQueneFamily = -1;
    m_queueFamilyIndices.nComputeQueueFamily = -1;
    m_queueFamilyIndices.nTransferQueueFamily = -1;
    bool bComputeFamilyIsDedicated = false;
    for (uint32_t i = 0; i < static_cast<uint32_t>(queueFamilies.size()); ++i)
    {
        const auto& queueFamily = queueFamilies[i];
        const bool bSupportsGraphics = queueFamily.queueCount > 0 && (queueFamily.queueFlags & VK_QUEUE_GRAPHICS_BIT);
        const bool bSupportsCompute = queueFamily.queueCount > 0 && (queueFamily.queueFlags & VK_QUEUE_COMPUTE_BIT);

        // Check for graphics support
        if (bSupportsGraphics && m_queueFamilyIndices.nGraphicsQueueFamily < 0)
        {
            m_queueFamilyIndices.nGraphicsQueueFamily = static_cast<int>(i);
        }

        // Check for presentation support ( they can be in the same queeu family)
        if (pSurface && m_queueFamilyIndices.nPresentQueneFamily < 0)
        {
            VkBool32 presentSupport = false;
            vkGetPhysicalDeviceSurfaceSupportKHR(m_physicalDevice, i, *pSurface, &presentSupport);
            if (presentSupport)
            {
                m_queueFamilyIndices.nPresentQueneFamily = static_cast<int>(i);
            }
        }

        // Prefer a dedicated compute-only queue family so compute work can run asynchronously;
        // otherwise fall back to any compute-capable family (usually the graphics family).
        if (bSupportsCompute)
        {
            const bool bDedicated = !bSupportsGraphics;
            if (m_queueFamilyIndices.nComputeQueueFamily < 0 || (bDedicated && !bComputeFamilyIsDedicated))
            {
                m_queueFamilyIndices.nComputeQueueFamily = static_cast<int>(i);
                bComputeFamilyIsDedicated = bDedicated;
            }
        }
    }

    // We should at least have one graphics queue. FatalError rather than a check, so the block below
    // is unconditional: the two used to be separate `if`s and the second could no longer be false once
    // the first started failing the process, which read as if the graphics queue could be skipped.
    if (m_queueFamilyIndices.nGraphicsQueueFamily < 0)
    {
        FatalError("no graphics queue family was found on this device; Muyo cannot run without one");
    }

    // Select the transfer queue by flags, never by family index: family numbering differs between the
    // RADV rows (RDNA2 and RDNA3/RDNA4 put compute+transfer in family 1, but nothing guarantees it).
    // Order: a transfer-only family, then a second queue on a transfer-capable non-graphics family, then
    // the graphics queue as the fallback. On the RADV rows family 1 is compute+transfer with four queues:
    // queue 0 stays the compute queue and queue 1 becomes the transfer queue, so compute and transfer
    // share a family but are two queues that need an execution-order dependency rather than an ownership
    // transfer. llvmpipe reports one graphics+compute+transfer family, so it takes the fallback.
    m_transferQueueMode = TransferQueueMode::GraphicsFallback;
    m_transferQueueFamily = static_cast<uint32_t>(m_queueFamilyIndices.nGraphicsQueueFamily);
    m_transferQueueIndex = 0;
    for (uint32_t i = 0; i < static_cast<uint32_t>(queueFamilies.size()); ++i)
    {
        const VkQueueFamilyProperties& family = queueFamilies[i];
        if (family.queueCount == 0 || (family.queueFlags & VK_QUEUE_TRANSFER_BIT) == 0) continue;
        if ((family.queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == 0)
        {
            m_transferQueueMode = TransferQueueMode::TransferOnlyFamily;
            m_transferQueueFamily = i;
            m_transferQueueIndex = 0;
            break;
        }
    }
    if (m_transferQueueMode == TransferQueueMode::GraphicsFallback)
    {
        for (uint32_t i = 0; i < static_cast<uint32_t>(queueFamilies.size()); ++i)
        {
            const VkQueueFamilyProperties& family = queueFamilies[i];
            if (family.queueCount < 2 || (family.queueFlags & VK_QUEUE_TRANSFER_BIT) == 0 ||
                (family.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0)
            {
                continue;
            }
            m_transferQueueMode = TransferQueueMode::NonGraphicsQueue;
            m_transferQueueFamily = i;
            m_transferQueueIndex = 1;  // queue 0 is the compute queue whenever this family is the compute family
            break;
        }
    }
    m_queueFamilyIndices.nTransferQueueFamily = static_cast<int>(m_transferQueueFamily);

    // Request just enough queues per family: one for each of graphics, present and compute (which may
    // share a family), and queue index 1 for a same-family second transfer queue. Two queues of one
    // family were previously impossible to request because the set was keyed by family alone.
    std::map<uint32_t, uint32_t> queueCounts;
    const auto requestQueue = [&queueCounts](uint32_t family, uint32_t index)
    {
        auto [it, inserted] = queueCounts.emplace(family, index + 1);
        if (!inserted && it->second < index + 1) it->second = index + 1;
    };
    requestQueue(static_cast<uint32_t>(m_queueFamilyIndices.nGraphicsQueueFamily), 0);
    if (m_queueFamilyIndices.nPresentQueneFamily >= 0)
    {
        requestQueue(static_cast<uint32_t>(m_queueFamilyIndices.nPresentQueneFamily), 0);
    }
    if (m_queueFamilyIndices.nComputeQueueFamily >= 0)
    {
        requestQueue(static_cast<uint32_t>(m_queueFamilyIndices.nComputeQueueFamily), 0);
    }
    requestQueue(m_transferQueueFamily, m_transferQueueIndex);

    uint32_t maxQueueCount = 1;
    for (const auto& [familyIndex, count] : queueCounts) maxQueueCount = std::max(maxQueueCount, count);
    std::vector<float> vQueuePriorities(maxQueueCount, fQueuePriority);
    std::vector<VkDeviceQueueCreateInfo> vQueueCreateInfos;
    vQueueCreateInfos.reserve(queueCounts.size());
    for (const auto& [familyIndex, count] : queueCounts)
    {
        // One priority per requested queue: the queue create info reads `queueCount` floats.
        vQueueCreateInfos.push_back(VkDeviceQueueCreateInfo{
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .queueFamilyIndex = familyIndex,
            .queueCount = count,
            .pQueuePriorities = vQueuePriorities.data(),
        });
    }
    if (vQueueCreateInfos.empty())
    {
        FatalError("no queue was selected for device creation; Muyo cannot run without one");
    }

    // A transfer queue on a non-graphics family may not copy depth or stencil image aspects unless
    // VK_KHR_maintenance10's maintenance10 feature is enabled (VUID-vkCmdCopyImageToBuffer-commandBuffer-10216 and
    // its siblings). That is a correctness requirement of the queue this device just selected, not an
    // optional consumer feature, so the device enables it when the physical device reports both the
    // extension and the feature. A caller that supplied its own maintenance10 feature struct keeps control;
    // a device without the feature keeps the transfer queue for buffer, colour and compute work and the
    // graph routes a depth/stencil-aspect COPY node to the graphics queue instead.
    std::vector<const char*> vEnabledDeviceExtensions(vDeviceExtensions.begin(), vDeviceExtensions.end());
    m_maintenance10Features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_10_FEATURES_KHR};
    m_bMaintenance10Enabled = false;
    const VkPhysicalDeviceMaintenance10FeaturesKHR* pCallerMaintenance10 = nullptr;
    for (void* pFeature : callerFeatures)
    {
        const auto* pHeader = reinterpret_cast<const FeatureChainHeader*>(pFeature);
        if (pHeader->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_10_FEATURES_KHR)
        {
            pCallerMaintenance10 = reinterpret_cast<const VkPhysicalDeviceMaintenance10FeaturesKHR*>(pFeature);
        }
    }
    if (pCallerMaintenance10 != nullptr)
    {
        m_bMaintenance10Enabled = pCallerMaintenance10->maintenance10 == VK_TRUE;
    }
    else if (m_transferQueueMode != TransferQueueMode::GraphicsFallback)
    {
        const bool bMaintenance10Extension =
            HasDeviceExtension(vSupportedDeviceExtensions, VK_KHR_MAINTENANCE_10_EXTENSION_NAME);
        bool bMaintenance10Supported = false;
        if (bMaintenance10Extension)
        {
            VkPhysicalDeviceMaintenance10FeaturesKHR supportedMaintenance10{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_10_FEATURES_KHR};
            VkPhysicalDeviceFeatures2 maintenance10Query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            maintenance10Query.pNext = &supportedMaintenance10;
            vkGetPhysicalDeviceFeatures2(m_physicalDevice, &maintenance10Query);
            bMaintenance10Supported = supportedMaintenance10.maintenance10 == VK_TRUE;
        }
        if (bMaintenance10Supported)
        {
            const bool bAlreadyRequested =
                std::find_if(vEnabledDeviceExtensions.begin(), vEnabledDeviceExtensions.end(),
                             [](const char* sName) {
                                 return sName != nullptr && strcmp(sName, VK_KHR_MAINTENANCE_10_EXTENSION_NAME) == 0;
                             }) != vEnabledDeviceExtensions.end();
            if (!bAlreadyRequested) vEnabledDeviceExtensions.push_back(VK_KHR_MAINTENANCE_10_EXTENSION_NAME);
            m_maintenance10Features.maintenance10 = VK_TRUE;
            appendFeatureStruct(&m_maintenance10Features);
            m_bMaintenance10Enabled = true;
        }
    }

    VkDeviceCreateInfo createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;

    createInfo.pQueueCreateInfos = vQueueCreateInfos.data();
    createInfo.queueCreateInfoCount = static_cast<uint32_t>(vQueueCreateInfos.size());

    // Recorded from the chain that is about to be handed to `vkCreateDevice`, so a barrier mask can be
    // filtered by what this device really enables rather than by what this file assumes.
    RecordEnabledStages(&features2);

    createInfo.pEnabledFeatures = nullptr;
    createInfo.pNext = &features2;

    createInfo.enabledExtensionCount = static_cast<uint32_t>(vEnabledDeviceExtensions.size());
    createInfo.ppEnabledExtensionNames = vEnabledDeviceExtensions.data();

    // Always zero: device layers are not a thing since Vulkan 1.0 (see above).
    createInfo.enabledLayerCount = 0;
    createInfo.ppEnabledLayerNames = nullptr;

    VK_ASSERT(vkCreateDevice(m_physicalDevice, &createInfo, nullptr, &m_device));

    // Resolve device-level extension entry points against the created device. The instance-level loader
    // table is not sufficient here: it can return a trampoline for a command the device does not expose.
    VkExt::LoadDeviceFunctions(m_device);

    // Timestamp capabilities are recorded whether or not the caller asked for calibrated timestamps, so a
    // trace can state why cross-queue intervals are or are not comparable. Calibrated timestamps is
    // request-only, like the heap extension: nothing is enabled on the caller's behalf.
    m_timestampCapabilities.validBitsGraphics =
        queueFamilies[m_queueFamilyIndices.nGraphicsQueueFamily].timestampValidBits;
    if (m_queueFamilyIndices.nComputeQueueFamily >= 0)
    {
        m_timestampCapabilities.validBitsCompute =
            queueFamilies[m_queueFamilyIndices.nComputeQueueFamily].timestampValidBits;
    }
    // The transfer queue's own family valid bits. On RADV family 1 is compute+transfer, so this equals the
    // compute bits. A transfer-only family cannot execute query-pool commands at all
    // (`VUID-vkCmdResetQueryPool-commandBuffer-cmdpool` requires graphics, compute, video or optical-flow),
    // so its lane is reported as unmeasurable (0) even though the family advertises timestamp bits.
    m_timestampCapabilities.validBitsTransfer = m_transferQueueMode == TransferQueueMode::TransferOnlyFamily
                                                    ? 0
                                                    : queueFamilies[m_transferQueueFamily].timestampValidBits;
    m_timestampCapabilities.periodNs = static_cast<double>(deviceProperties.limits.timestampPeriod);
    m_timestampCapabilities.bTimestampComputeAndGraphics =
        deviceProperties.limits.timestampComputeAndGraphics == VK_TRUE;
    m_timestampCapabilities.bCalibratedTimestampsSupported =
        HasDeviceExtension(vSupportedDeviceExtensions, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME) ||
        HasDeviceExtension(vSupportedDeviceExtensions, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);

    const bool bCalibrationKhrRequested = isRequested(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    const bool bCalibrationExtRequested = isRequested(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
    if (bCalibrationKhrRequested || bCalibrationExtRequested)
    {
        // Prefer the ratified KHR spelling when both were requested. The entry point is a device command; the
        // time-domain query is an instance-level command resolved through vkGetInstanceProcAddr.
        const bool bUseKhr = bCalibrationKhrRequested;
        const char* sEntryPoint = bUseKhr ? "vkGetCalibratedTimestampsKHR" : "vkGetCalibratedTimestampsEXT";
        m_pfnGetCalibratedTimestamps =
            reinterpret_cast<PFN_vkGetCalibratedTimestampsKHR>(vkGetDeviceProcAddr(m_device, sEntryPoint));

        std::vector<VkTimeDomainKHR> calibrateableDomains;
        const bool bHasDeviceDomain =
            QueryCalibrateableTimeDomains(m_instance, m_physicalDevice, bUseKhr, calibrateableDomains) &&
            std::find(calibrateableDomains.begin(), calibrateableDomains.end(), VK_TIME_DOMAIN_DEVICE_KHR) !=
                calibrateableDomains.end();
        VkTimeDomainKHR hostDomain = VK_TIME_DOMAIN_MAX_ENUM_KHR;
        if (m_pfnGetCalibratedTimestamps != nullptr && bHasDeviceDomain &&
            PickCalibrationHostDomain(calibrateableDomains, hostDomain))
        {
            m_timestampCapabilities.bCalibratedTimestampsEnabled = true;
            m_calibrationHostDomain = hostDomain;
            m_bCalibrationHostDomainValid = true;
        }
    }
    // A calibrated-timestamps implementation uses one time domain for all of its queues, so enabling it
    // makes every queue lane comparable. Without it, only one queue family is one clock: compute must
    // resolve to the graphics family and the transfer queue must too (the fallback), or else at least one
    // lane is on a different family and the intervals are not comparable.
    const bool bComputeUsesGraphicsFamily =
        m_queueFamilyIndices.nComputeQueueFamily < 0 ||
        m_queueFamilyIndices.nComputeQueueFamily == m_queueFamilyIndices.nGraphicsQueueFamily;
    m_timestampCapabilities.bSharedClockDomain =
        (bComputeUsesGraphicsFamily &&
         m_transferQueueFamily == static_cast<uint32_t>(m_queueFamilyIndices.nGraphicsQueueFamily)) ||
        m_timestampCapabilities.bCalibratedTimestampsEnabled;

    {
        if (m_queueFamilyIndices.nGraphicsQueueFamily < 0)
        {
            FatalError("graphics queue family index is unset at queue retrieval");
        }
        // Naming uses an extension command, so only call it when the extension was enabled. The
        // headless/no-validation path enables no debug utils, and calling the entry point anyway is
        // loader-dependent rather than a name that gets dropped.
        const bool bCanNameObjects = IsInstanceExtensionEnabled(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        const auto nameQueue = [this, bCanNameObjects](VkQueue queue, const char* sName)
        {
            if (!bCanNameObjects) return;
            setDebugUtilsObjectName(m_device, m_instance, reinterpret_cast<uint64_t>(queue), VK_OBJECT_TYPE_QUEUE,
                                    sName);
        };

        vkGetDeviceQueue(m_device, m_queueFamilyIndices.nGraphicsQueueFamily, 0, &m_graphicsQueue);
        nameQueue(m_graphicsQueue, "Graphics Queue");

        if (m_queueFamilyIndices.nPresentQueneFamily != -1)
        {
            vkGetDeviceQueue(m_device, m_queueFamilyIndices.nPresentQueneFamily, 0, &m_presentQueue);
            if (m_presentQueue == m_graphicsQueue)
            {
                nameQueue(m_presentQueue, "Graphics/Present Queue");
            }
            else
            {
                nameQueue(m_presentQueue, "Present Queue");
            }
        }

        if (m_queueFamilyIndices.nComputeQueueFamily != -1)
        {
            vkGetDeviceQueue(m_device, m_queueFamilyIndices.nComputeQueueFamily, 0, &m_computeQueue);
            if (m_computeQueue == m_graphicsQueue)
            {
                if (m_computeQueue == m_presentQueue)
                {
                    nameQueue(m_computeQueue, "Graphics/Present/Compute Queue");
                }
                else
                {
                    nameQueue(m_computeQueue, "Graphics/Compute Queue");
                }
            }
            else if (m_computeQueue == m_presentQueue)
            {
                nameQueue(m_computeQueue, "Prsent/Compute Queue");
            }
            else
            {
                nameQueue(m_computeQueue, "Compute Queue");
            }
        }

        if (m_transferQueueMode == TransferQueueMode::GraphicsFallback)
        {
            m_transferQueue = m_graphicsQueue;
        }
        else
        {
            vkGetDeviceQueue(m_device, m_transferQueueFamily, m_transferQueueIndex, &m_transferQueue);
            nameQueue(m_transferQueue, "Transfer Queue");
        }
    }
}

void VkRenderDevice::DestroyDevice()
{
    if (m_device == VK_NULL_HANDLE) return;
    // `vkDestroyDevice` requires that no work is pending on the device. The test host creates and destroys
    // a device per fixture and could reach here with a submission still in flight, which leaves the
    // driver's worker threads racing their own teardown; on the CI software device that surfaced as
    // thread-rooted LeakSanitizer reports at exit (#189). Waiting first is what the specification requires
    // of a caller in any case. A lost device returns an error here and is destroyed anyway, so the drain is
    // best-effort rather than asserted.
    (void)vkDeviceWaitIdle(m_device);
    vkDestroyDevice(m_device, nullptr);
    m_device = VK_NULL_HANDLE;
    m_graphicsQueue = VK_NULL_HANDLE;
    m_presentQueue = VK_NULL_HANDLE;
    m_computeQueue = VK_NULL_HANDLE;
    m_transferQueue = VK_NULL_HANDLE;
    m_transferQueueFamily = UINT32_MAX;
    m_transferQueueIndex = 0;
    m_transferQueueMode = TransferQueueMode::GraphicsFallback;
    m_queueFamilyTopology.clear();
    m_queueFamilyIndices.nTransferQueueFamily = -1;
    m_bDescriptorHeapEnabled = false;
    m_bShaderUntypedPointersEnabled = false;
    m_bShaderStorageBufferArrayNonUniformIndexingEnabled = false;
    m_bMaintenance10Enabled = false;
    m_maintenance10Features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_10_FEATURES_KHR};
    m_bDepthClampEnabled = false;
    m_bFillModeNonSolidEnabled = false;
    m_bSampleRateShadingEnabled = false;
    m_bIndependentBlendEnabled = false;
    m_bLogicOpEnabled = false;
    m_bDualSrcBlendEnabled = false;
    m_bDepthBiasClampEnabled = false;
    m_bDepthBoundsEnabled = false;
    // Supported stays recorded (the physical device did not change); the logical device's enabled state
    // does not outlive it. A later CreateDevice resets the whole array before querying again.
    for (FeatureTierStatus& status : m_featureTiers) status.bEnabled = false;
    // Sample locations follow the same convention: the extension stays recorded as supported, the
    // enablement and the queried capabilities do not outlive the logical device.
    m_bSampleLocationsEnabled = false;
    m_sampleLocationProperties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
    m_sampleLocationMaxGridSizes = {};
    m_meshShaderFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    m_vertexInputDynamicStateFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    m_bCustomBorderColorEnabled = false;
    m_customBorderColorProperties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
    m_accelerationStructureFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    m_rayQueryFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    m_rayTracingPipelineFeatures = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
    m_timestampCapabilities = TimestampCapabilities{};
    m_pfnGetCalibratedTimestamps = nullptr;
    m_calibrationHostDomain = VK_TIME_DOMAIN_MAX_ENUM_KHR;
    m_bCalibrationHostDomainValid = false;
}

void VkRenderDevice::CreateCommandPools()
{
    // I assumes that the queue family supports both graphcs and present
    VkCommandPoolCreateInfo commandPoolInfo = {};
    commandPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    // Static comamand pools
    {
        commandPoolInfo.queueFamilyIndex = m_queueFamilyIndices.nGraphicsQueueFamily;
        commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VK_ASSERT(vkCreateCommandPool(m_device, &commandPoolInfo, nullptr, &m_aCommandPools[MAIN_CMD_POOL]));
    }
    // transient pool
    {
        commandPoolInfo.queueFamilyIndex = m_queueFamilyIndices.nGraphicsQueueFamily;
        commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        VK_ASSERT(vkCreateCommandPool(m_device, &commandPoolInfo, nullptr, &m_aCommandPools[IMMEDIATE_CMD_POOL]));
    }
    // Reusable pool
    {
        commandPoolInfo.queueFamilyIndex = m_queueFamilyIndices.nGraphicsQueueFamily;
        commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VK_ASSERT(vkCreateCommandPool(m_device, &commandPoolInfo, nullptr, &m_aCommandPools[PER_FRAME_CMD_POOL]));
    }

    // Compute pool
    if (m_queueFamilyIndices.nComputeQueueFamily >= 0)
    {
        commandPoolInfo.queueFamilyIndex = m_queueFamilyIndices.nComputeQueueFamily;
        commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VK_ASSERT(vkCreateCommandPool(m_device, &commandPoolInfo, nullptr, &m_aCommandPools[COMPUTE_CMD_POOL]));
    }

    // Transfer pool: on the selected transfer family, which is the graphics family in the fallback case.
    {
        commandPoolInfo.queueFamilyIndex = m_transferQueueFamily;
        commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        VK_ASSERT(vkCreateCommandPool(m_device, &commandPoolInfo, nullptr, &m_aCommandPools[TRANSFER_CMD_POOL]));
    }
}

void VkRenderDevice::DestroyCommandPools()
{
    for (auto& cmdPool : m_aCommandPools)
    {
        vkDestroyCommandPool(m_device, cmdPool, nullptr);
    }
}

void VkRenderDevice::Unintialize()
{
    // A live logical device is a Vulkan child of the instance: destroying the parent first is invalid
    // usage and leaves m_device set for a later DestroyDevice to use after the instance is gone. This is
    // caller input, so it is a runtime check, not an assert.
    if (m_device != VK_NULL_HANDLE)
    {
        FatalError("VkRenderDevice::Unintialize called while a logical device exists; call DestroyDevice first");
    }
    // The messenger belongs to the instance and must die before it. Destroying it here means a host that
    // called InitializeDebugMessenger cannot leave a dangling callback behind by forgetting the pair.
    DestroyDebugMessenger();
    if (m_instance != VK_NULL_HANDLE)
    {
        vkDestroyInstance(m_instance, nullptr);
        m_instance = VK_NULL_HANDLE;
    }
    m_physicalDevice = VK_NULL_HANDLE;
    m_uInstanceVersion = 0;
    m_vInstanceLayers.clear();
    m_vInstanceExtensions.clear();
    m_bIsValidationLayerEnabled = false;
}

VkCommandBuffer VkRenderDevice::AllocateComputeCommandBuffer()
{
    return AllocatePrimaryCommandbuffer(COMPUTE_CMD_POOL);
}

void VkRenderDevice::FreeComputeCommandBuffer(VkCommandBuffer& commandBuffer)
{
    FreePrimaryCommandbuffer(commandBuffer, COMPUTE_CMD_POOL);
}

VkCommandBuffer VkRenderDevice::AllocateTransferCommandBuffer()
{
    return AllocatePrimaryCommandbuffer(TRANSFER_CMD_POOL);
}

void VkRenderDevice::FreeTransferCommandBuffer(VkCommandBuffer& commandBuffer)
{
    FreePrimaryCommandbuffer(commandBuffer, TRANSFER_CMD_POOL);
}

VkCommandBuffer VkRenderDevice::AllocateStaticPrimaryCommandbuffer()
{
    return AllocatePrimaryCommandbuffer(MAIN_CMD_POOL);
}

void VkRenderDevice::FreeStaticPrimaryCommandbuffer(VkCommandBuffer& commandBuffer)
{
    FreePrimaryCommandbuffer(commandBuffer, MAIN_CMD_POOL);
}

VkCommandBuffer VkRenderDevice::AllocateReusablePrimaryCommandbuffer()
{
    return AllocatePrimaryCommandbuffer(PER_FRAME_CMD_POOL);
}

void VkRenderDevice::FreeReusablePrimaryCommandbuffer(VkCommandBuffer& commandBuffer)
{
    FreePrimaryCommandbuffer(commandBuffer, PER_FRAME_CMD_POOL);
}

VkCommandBuffer VkRenderDevice::AllocateImmediateCommandBuffer()
{
    return AllocatePrimaryCommandbuffer(IMMEDIATE_CMD_POOL);
}

void VkRenderDevice::FreeImmediateCommandBuffer(VkCommandBuffer& commandBuffer)
{
    FreePrimaryCommandbuffer(commandBuffer, IMMEDIATE_CMD_POOL);
}

// Helper functions
VkSampler VkRenderDevice::CreateSampler()
{
    VkSamplerCreateInfo samplerInfo = {};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;

    // Wrapping
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;

    // Anistropic filter
    samplerInfo.anisotropyEnable = VK_FALSE;
    samplerInfo.maxAnisotropy = 1;

    samplerInfo.borderColor = VK_BORDER_COLOR_INT_OPAQUE_BLACK;
    // Choose of [0, width] or [0, 1]
    samplerInfo.unnormalizedCoordinates = VK_FALSE;

    // Used for percentage-closer filter for shadow
    samplerInfo.compareEnable = VK_FALSE;
    samplerInfo.compareOp = VK_COMPARE_OP_ALWAYS;

    // mipmaps
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    samplerInfo.mipLodBias = 0.0f;
    samplerInfo.minLod = 0.0f;
    samplerInfo.maxLod = 0.0f;

    VkSampler sampler = VK_NULL_HANDLE;
    VK_ASSERT(vkCreateSampler(m_device, &samplerInfo, nullptr, &sampler));
    return sampler;
}

void VkRenderDevice::AddResourceBarrier(VkCommandBuffer cmdBuf, IResourceBarrier& barrier)
{
    barrier.AddToCommandBuffer(cmdBuf);
}

VkCommandBuffer VkRenderDevice::AllocatePrimaryCommandbuffer(CommandPools pool)
{
    VkCommandBuffer commandBuffer;
    VkCommandBufferAllocateInfo cmdAllocInfo = {};
    cmdAllocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAllocInfo.commandPool = m_aCommandPools[pool];
    cmdAllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAllocInfo.commandBufferCount = 1;
    VK_ASSERT(vkAllocateCommandBuffers(m_device, &cmdAllocInfo, &commandBuffer));
    return commandBuffer;
}

void VkRenderDevice::FreePrimaryCommandbuffer(VkCommandBuffer& commandBuffer, CommandPools pool)
{
    // A null handle is a no-op, and every free leaves the caller's handle null on return (#361).
    if (commandBuffer == VK_NULL_HANDLE) return;
    vkFreeCommandBuffers(m_device, m_aCommandPools[pool], 1, &commandBuffer);
    commandBuffer = VK_NULL_HANDLE;
}

void VkRenderDevice::SubmitCommandBuffers(std::vector<VkCommandBuffer>& vCmdBuffers, VkQueue queue,
                                          std::vector<VkSemaphore>& waitSemaphores,
                                          std::vector<VkSemaphore>& signalSemaphores,
                                          std::vector<VkPipelineStageFlags2> flags, VkFence signalFence)
{
    // sync2: the wait stage is attached to each semaphore instead of to the submit.
    std::vector<VkSemaphoreSubmitInfo> waitSemaphoreInfos(waitSemaphores.size());
    for (size_t i = 0; i < waitSemaphores.size(); ++i)
    {
        waitSemaphoreInfos[i].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        waitSemaphoreInfos[i].semaphore = waitSemaphores[i];
        waitSemaphoreInfos[i].value = 0;  // ignored for binary semaphores
        waitSemaphoreInfos[i].stageMask = i < flags.size() ? flags[i] : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        waitSemaphoreInfos[i].deviceIndex = 0;
    }

    std::vector<VkSemaphoreSubmitInfo> signalSemaphoreInfos(signalSemaphores.size());
    for (size_t i = 0; i < signalSemaphores.size(); ++i)
    {
        signalSemaphoreInfos[i].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        signalSemaphoreInfos[i].semaphore = signalSemaphores[i];
        signalSemaphoreInfos[i].value = 0;  // ignored for binary semaphores
        // A binary signal needs a non-NONE stage; the value carries no meaning for binaries.
        signalSemaphoreInfos[i].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        signalSemaphoreInfos[i].deviceIndex = 0;
    }

    std::vector<VkCommandBufferSubmitInfo> commandBufferInfos(vCmdBuffers.size());
    for (size_t i = 0; i < vCmdBuffers.size(); ++i)
    {
        commandBufferInfos[i].sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        commandBufferInfos[i].commandBuffer = vCmdBuffers[i];
        commandBufferInfos[i].deviceMask = 0;
    }

    VkSubmitInfo2 submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submitInfo.waitSemaphoreInfoCount = static_cast<uint32_t>(waitSemaphoreInfos.size());
    submitInfo.pWaitSemaphoreInfos = waitSemaphoreInfos.empty() ? nullptr : waitSemaphoreInfos.data();
    submitInfo.commandBufferInfoCount = static_cast<uint32_t>(commandBufferInfos.size());
    submitInfo.pCommandBufferInfos = commandBufferInfos.empty() ? nullptr : commandBufferInfos.data();
    submitInfo.signalSemaphoreInfoCount = static_cast<uint32_t>(signalSemaphoreInfos.size());
    submitInfo.pSignalSemaphoreInfos = signalSemaphoreInfos.empty() ? nullptr : signalSemaphoreInfos.data();

    VK_ASSERT(vkQueueSubmit2(queue, 1, &submitInfo, signalFence));
}

void VkRenderDevice::SubmitCommandBuffersAndWait(std::vector<VkCommandBuffer>& vCmdBuffers)
{
    std::vector<VkCommandBufferSubmitInfo> commandBufferInfos(vCmdBuffers.size());
    for (size_t i = 0; i < vCmdBuffers.size(); ++i)
    {
        commandBufferInfos[i].sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
        commandBufferInfos[i].commandBuffer = vCmdBuffers[i];
        commandBufferInfos[i].deviceMask = 0;
    }

    VkSubmitInfo2 submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submitInfo.commandBufferInfoCount = static_cast<uint32_t>(commandBufferInfos.size());
    submitInfo.pCommandBufferInfos = commandBufferInfos.empty() ? nullptr : commandBufferInfos.data();

    VK_ASSERT(vkQueueSubmit2(GetGraphicsQueue(), 1, &submitInfo, nullptr));
    VK_ASSERT(vkQueueWaitIdle(GetGraphicsQueue()));
}

VkDeviceAddress VkRenderDevice::GetBufferDeviceAddress(VkBuffer buffer) const
{
    VkBufferDeviceAddressInfo addInfo = {};
    addInfo.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    addInfo.pNext = nullptr;
    addInfo.buffer = buffer;
    VkDeviceAddress deviceAddress = vkGetBufferDeviceAddress(m_device, &addInfo);
    return deviceAddress;
}

VkDeviceSize VkRenderDevice::GetDescriptorSize(VkDescriptorType type) const
{
    // This is the implementation's host write size for the type; the heap properties' image/buffer/
    // sampler sizes are region maxima (docs/DescriptorHeap-Bindless-Design.md §5). It is deliberately
    // *not* always the shader index stride: Mesa lowers OpConstantSizeOfEXT for every OpTypeImage
    // through imageDescriptorSize, which differs from the per-type size for texel and storage images
    // (AGENTS.md section 8). A missing entry point means the extension is unavailable, which the caller
    // is expected to have checked.
    // The loader can return a trampoline for this command even when the selected ICD does not implement
    // the extension (AMDVLK 1.4.313 here), and calling it then trips a validation error. Support is the
    // gate, not the pointer.
    if (!m_bDescriptorHeapSupported || VkExt::vkGetPhysicalDeviceDescriptorSizeEXT == nullptr) return 0;
    return VkExt::vkGetPhysicalDeviceDescriptorSizeEXT(m_physicalDevice, type);
}
bool VkRenderDevice::SampleCalibratedTimestamps(TimestampCalibration& calibration) const
{
    calibration = TimestampCalibration{};
    if (m_device == VK_NULL_HANDLE || m_pfnGetCalibratedTimestamps == nullptr || !m_bCalibrationHostDomainValid)
    {
        return false;
    }

    VkCalibratedTimestampInfoKHR timestampInfos[2] = {};
    timestampInfos[0].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
    timestampInfos[0].timeDomain = VK_TIME_DOMAIN_DEVICE_KHR;
    timestampInfos[1].sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR;
    timestampInfos[1].timeDomain = m_calibrationHostDomain;

    uint64_t timestamps[2] = {0, 0};
    uint64_t maxDeviation = 0;
    // A diagnostic calibration sample: a failure is reported as "no calibration" rather than aborting the
    // application, because timing is opt-in diagnostics and the device is otherwise healthy.
    if (m_pfnGetCalibratedTimestamps(m_device, 2, timestampInfos, timestamps, &maxDeviation) != VK_SUCCESS)
    {
        return false;
    }

    calibration.deviceTicks = timestamps[0];
    calibration.hostNs = timestamps[1];
    calibration.maxDeviationNs = maxDeviation;
    calibration.hostDomain = m_calibrationHostDomain;
    return true;
}

VkPipelineLayout VkRenderDevice::CreatePipelineLayout(const std::vector<VkDescriptorSetLayout>& descriptorSetLayouts,
                                                      const std::vector<VkPushConstantRange>& pushConstantRanges)
{
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipelineLayoutCreateInfo pipelineLayoutInfo = {};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = static_cast<uint32_t>(descriptorSetLayouts.size());
    pipelineLayoutInfo.pSetLayouts = descriptorSetLayouts.data();

    if (pushConstantRanges.size() > 0)
    {
        pipelineLayoutInfo.pushConstantRangeCount = static_cast<uint32_t>(pushConstantRanges.size());
        pipelineLayoutInfo.pPushConstantRanges = pushConstantRanges.data();
    }

    VK_ASSERT(vkCreatePipelineLayout(m_device, &pipelineLayoutInfo, nullptr, &pipelineLayout));
    return pipelineLayout;
}

}  // namespace Muyo
