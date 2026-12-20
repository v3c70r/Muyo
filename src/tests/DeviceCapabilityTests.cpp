// Device capability query and verification (#321, restored from the moved `DeviceCapabilityTests.cpp`).
//
// These are the device-dependent cases: validation opt-in and the lifecycle guards, the caller-supplied
// mesh-shader stage filter, the cooperative-matrix query, the 16-bit storage feature enablement, the
// VkMemoryAllocator aliasing primitives, the debug-marker device threading and CreateShaderModule's
// explicit device. The device-free half of the original file (extension/layer lookup and Initialize's
// unavailable-request guard) lives in `DeviceCapabilityLookupTests.cpp` in `tests`.
//
// Device scope is stated per case: `ValidatedDevice` prints the `[test device]` line once per process,
// the mesh case prints it after creating its own device, and a device-dependent case that cannot run
// on this machine skips through `SkipCapabilityCase` with the device name and missing capability in the
// reason rather than passing silently.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include "Debug.h"
#include "LibraryTestDevice.h"
#include "PipelineStateBuilder.h"
#include "TestShaderSources.h"
#include "VkExtFuncsLoader.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

/// Prints a loud scope line once per case skip, then lets Catch2 mark the case skipped.
void SkipCapabilityCase(const std::string& reason)
{
    std::cerr << "[capability test] SKIP: " << reason << std::endl;
    SKIP(reason);
}

/// Owns a local device's teardown on both the success and a failed `REQUIRE` path.
struct DeviceLifetime
{
    VkRenderDevice& device;

    ~DeviceLifetime()
    {
        if (device.GetDevice() != VK_NULL_HANDLE) device.DestroyDevice();
        device.Unintialize();
    }
};

/// A device the test owns, created the way a library client creates one, with the teardown a failed
/// assertion must still perform.
///
/// Deliberately a client-owned device: the cases below are about a device the caller owns and the
/// library was not told about (#274, #276). The library has no process-wide device since #384.
struct ClientDevice
{
    Muyo::VkRenderDevice device;

    ClientDevice() : ClientDevice({}, {}) {}
    ClientDevice(std::vector<const char*> instanceExtensions, std::vector<const char*> layers)
    {
        try
        {
            device.Initialize(instanceExtensions, layers);
            device.CreateDevice({}, {});
        }
        catch (...)
        {
            // A constructor that throws never runs the destructor, so clean up the partially built
            // hierarchy here rather than leaving the next case to trip over it (#278).
            if (device.GetDevice() != VK_NULL_HANDLE) device.DestroyDevice();
            device.Unintialize();
            throw;
        }
    }

    ~ClientDevice()
    {
        if (device.GetDevice() != VK_NULL_HANDLE) device.DestroyDevice();
        device.Unintialize();
    }

    ClientDevice(const ClientDevice&) = delete;
    ClientDevice& operator=(const ClientDevice&) = delete;
};

/// Records the command-buffer labels the validation layer reports.
///
/// The library host's messenger aborts on an error, which is the right host policy and the wrong
/// instrument for a test that has to provoke one to observe the label. The layer includes the open
/// command-buffer labels in an error's callback data, so this is how "the label was recorded" is made
/// observable.
struct LabelCapture
{
    std::vector<std::string> cmdBufLabels;

    static VKAPI_ATTR VkBool32 VKAPI_CALL Callback(VkDebugUtilsMessageSeverityFlagBitsEXT,
                                                   VkDebugUtilsMessageTypeFlagsEXT,
                                                   const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
                                                   void* pUserData)
    {
        auto* pCapture = static_cast<LabelCapture*>(pUserData);
        for (uint32_t i = 0; i < pCallbackData->cmdBufLabelCount; ++i)
        {
            if (pCallbackData->pCmdBufLabels[i].pLabelName != nullptr)
            {
                pCapture->cmdBufLabels.emplace_back(pCallbackData->pCmdBufLabels[i].pLabelName);
            }
        }
        return VK_FALSE;
    }
};

/// A client-owned device for marker tests: validation and `VK_EXT_debug_utils` enabled, a messenger that
/// records instead of aborting, and one command buffer to record into.
struct ClientDeviceForMarkers : ClientDevice
{
    LabelCapture capture;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT pfnDestroyMessenger = nullptr;
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;

    ClientDeviceForMarkers() : ClientDevice({VK_EXT_DEBUG_UTILS_EXTENSION_NAME}, {Muyo::GetValidationLayerName()})
    {
        const auto pfnCreateMessenger = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(device.GetInstance(), "vkCreateDebugUtilsMessengerEXT"));
        pfnDestroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(device.GetInstance(), "vkDestroyDebugUtilsMessengerEXT"));
        REQUIRE(pfnCreateMessenger != nullptr);
        REQUIRE(pfnDestroyMessenger != nullptr);

        VkDebugUtilsMessengerCreateInfoEXT messengerInfo = {};
        messengerInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        messengerInfo.messageSeverity =
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        messengerInfo.messageType =
            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
        messengerInfo.pfnUserCallback = &LabelCapture::Callback;
        messengerInfo.pUserData = &capture;
        Muyo::VK_ASSERT(pfnCreateMessenger(device.GetInstance(), &messengerInfo, nullptr, &messenger));

        VkCommandPoolCreateInfo poolInfo = {};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.queueFamilyIndex = device.GetGraphicsQueueFamily();
        Muyo::VK_ASSERT(vkCreateCommandPool(device.GetDevice(), &poolInfo, nullptr, &commandPool));

        VkCommandBufferAllocateInfo allocateInfo = {};
        allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocateInfo.commandPool = commandPool;
        allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocateInfo.commandBufferCount = 1;
        Muyo::VK_ASSERT(vkAllocateCommandBuffers(device.GetDevice(), &allocateInfo, &commandBuffer));
    }

    ~ClientDeviceForMarkers()
    {
        // Before the base class destroys the instance and the device. The command buffer is not in the
        // recording state on any path that reaches here with a live device; a failure inside the label
        // scope aborts the case rather than unwinding through it.
        if (pfnDestroyMessenger != nullptr && messenger != VK_NULL_HANDLE)
        {
            pfnDestroyMessenger(device.GetInstance(), messenger, nullptr);
        }
        if (device.GetDevice() != VK_NULL_HANDLE && commandPool != VK_NULL_HANDLE)
        {
            vkDestroyCommandPool(device.GetDevice(), commandPool, nullptr);
        }
    }
};
}  // namespace

TEST_CASE("VkRenderDevice: validation is opt-in and a headless device works without it", "[RenderDevice]")
{
    // #58. Every consumer used to pay for validation: the old process-wide device (`GetRenderDevice()`,
    // retired in #384) appended `VK_LAYER_KHRONOS_validation` and `VK_EXT_debug_utils` in `Initialize`,
    // then created a messenger. A library client cannot opt out of that, and an inference service pays
    // for a layer it did not ask for.
    //
    // What this pins: the minimal call - no layer list, no surface - produces a working device with no
    // validation layer and no messenger. The device is real rather than a mock because the policy is
    // about what `vkCreateInstance` was asked for.
    VkRenderDevice device;
    DeviceLifetime lifetime{device};

    device.Initialize({}, {});
    // CHECK(!x), not CHECK_FALSE(x): Catch2's CHECK_FALSE expands through a flag OR that the
    // clang-analyzer EnumCastOutOfRange check reports on the changed line. The assertion is the same.
    CHECK(!device.IsValidationLayerEnabled());
    CHECK(!device.HasDebugMessenger());
    CHECK(device.GetEnabledInstanceLayers().empty());
    CHECK(device.GetEnabledInstanceExtensions().empty());

    // No surface: a headless client must not need one for device creation. The present queue is
    // therefore absent, which is a legitimate configuration rather than a failure (AGENTS.md section 8).
    device.CreateDevice({}, {}, nullptr, {});
    CHECK(device.GetDevice() != VK_NULL_HANDLE);
    CHECK(device.GetPresentQueue() == VK_NULL_HANDLE);
    CHECK(!device.HasDebugMessenger());
}

TEST_CASE("VkRenderDevice: Initialize and Unintialize refuse to destroy a live instance hierarchy", "[RenderDevice]")
{
    // A fixture constructor that throws after `Initialize` never runs its destructor, so the next
    // fixture calls `Initialize` again on a device that still owns an instance - and, in the test host,
    // a surface. Replacing the instance silently would leak it, and destroying it would be invalid usage
    // because the surface is a child this class cannot see. The contract is therefore explicit teardown,
    // and both halves are checked here: Initialize refuses a live instance without touching it, and
    // Unintialize refuses a live logical device.
    VkRenderDevice device;
    DeviceLifetime lifetime{device};

    device.Initialize({GetValidationExtensionName()}, {GetValidationLayerName()});
    device.InitializeDebugMessenger();
    REQUIRE(device.GetInstance() != VK_NULL_HANDLE);
    REQUIRE(device.HasDebugMessenger());
    REQUIRE(device.IsValidationLayerEnabled());
    const auto& extensions = device.GetEnabledInstanceExtensions();
    CHECK(std::find(extensions.begin(), extensions.end(), VK_EXT_DEBUG_UTILS_EXTENSION_NAME) != extensions.end());

    CHECK_THROWS_WITH(device.Initialize({}, {}), ContainsSubstring("called on an initialized device"));
    // The failed call left the live instance and its messenger alone.
    CHECK(device.GetInstance() != VK_NULL_HANDLE);
    CHECK(device.HasDebugMessenger());
    CHECK(device.IsValidationLayerEnabled());

    // An explicit teardown allows a fresh, unvalidated instance; the old instance is gone and the new
    // one has no messenger or validation layer.
    device.Unintialize();
    device.Initialize({}, {});
    CHECK(!device.HasDebugMessenger());
    CHECK(!device.IsValidationLayerEnabled());
    CHECK(device.GetEnabledInstanceLayers().empty());
    CHECK(device.GetEnabledInstanceExtensions().empty());

    device.CreateDevice({}, {}, nullptr, {});
    CHECK(device.GetDevice() != VK_NULL_HANDLE);
    CHECK_THROWS_WITH(device.Unintialize(), ContainsSubstring("logical device exists"));
}

TEST_CASE("VkRenderDevice: requesting VK_EXT_mesh_shader enables meshShader and the stage filter sees it",
          "[RenderDevice]")
{
    // #265, #397. Requesting VK_EXT_mesh_shader makes the device enable meshShader (the extension request
    // is the baseline) and `RecordEnabledStages` records the mesh stage from the feature struct the device
    // owns. A caller-supplied VkPhysicalDeviceMeshShaderFeaturesEXT asks for taskShader only; here it is
    // left zeroed, so taskShader remains off and the task stage bit must not appear. A device without the
    // extension skips with its reason; the claim is about the filter, not about this machine.
    VkRenderDevice device;
    DeviceLifetime lifetime{device};
    device.Initialize({GetValidationExtensionName()}, {GetValidationLayerName()});
    device.InitializeDebugMessenger();

    const VkPhysicalDevice physicalDevice = device.GetPhysicalDevice();
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physicalDevice, &properties);
    uint32_t nExtensionCount = 0;
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, nullptr));
    std::vector<VkExtensionProperties> extensions(nExtensionCount);
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, extensions.data()));
    if (!HasDeviceExtension(extensions, VK_EXT_MESH_SHADER_EXTENSION_NAME))
    {
        SkipCapabilityCase(std::string("this device (") + properties.deviceName + ") does not expose " +
                           VK_EXT_MESH_SHADER_EXTENSION_NAME + "; the caller-supplied chain cannot be exercised");
    }

    VkPhysicalDeviceMeshShaderFeaturesEXT supportedMesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    supported.pNext = &supportedMesh;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &supported);
    if (supportedMesh.meshShader != VK_TRUE)
    {
        SkipCapabilityCase(std::string("this device (") + properties.deviceName + ") exposes " +
                           VK_EXT_MESH_SHADER_EXTENSION_NAME + " but reports meshShader = VK_FALSE");
    }

    VkPhysicalDeviceMeshShaderFeaturesEXT requestedMesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    device.CreateDevice({VK_EXT_MESH_SHADER_EXTENSION_NAME}, {}, nullptr, {&requestedMesh});
    LogTestDevice(device);

    CHECK(device.IsMeshShaderSupported());
    CHECK(device.IsMeshShaderEnabled());
    CHECK_FALSE(device.IsTaskShaderEnabled());
    CHECK(device.GetMeshShaderProperties().maxMeshOutputVertices > 0);
    CHECK(device.GetMeshShaderProperties().maxMeshOutputPrimitives > 0);
    // The mesh-task draw commands are device-level extension entry points: loading them is part of
    // enabling the extension, and callers record them themselves.
    CHECK(VkExt::vkCmdDrawMeshTasksEXT != nullptr);
    CHECK(VkExt::vkCmdDrawMeshTasksIndirectEXT != nullptr);
    CHECK(VkExt::vkCmdDrawMeshTasksIndirectCountEXT != nullptr);
    const VkPipelineStageFlags2 enabled = device.EnabledPipelineStages();
    CHECK((enabled & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT) != 0);
    // Only meshShader is enabled: taskShader stays off, so the task bit must not appear.
    CHECK((enabled & VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT) == 0);
    // The engine's own always-on bits are unaffected by the mesh feature struct.
    CHECK((enabled & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0);

    // Only meshShader and taskShader are supported from the struct; another field is rejected by name
    // rather than silently left off the chain.
    VkRenderDevice unsupportedFieldDevice;
    DeviceLifetime unsupportedLifetime{unsupportedFieldDevice};
    unsupportedFieldDevice.Initialize({GetValidationExtensionName()}, {GetValidationLayerName()});
    unsupportedFieldDevice.InitializeDebugMessenger();
    VkPhysicalDeviceMeshShaderFeaturesEXT withMultiview{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    withMultiview.meshShader = VK_TRUE;
    withMultiview.multiviewMeshShader = VK_TRUE;
    CHECK_THROWS_WITH(
        unsupportedFieldDevice.CreateDevice({VK_EXT_MESH_SHADER_EXTENSION_NAME}, {}, nullptr, {&withMultiview}),
        ContainsSubstring("only meshShader and taskShader are supported"));
}

TEST_CASE("VkRenderDevice: a caller-supplied mesh feature struct requests taskShader and is verified", "[RenderDevice]")
{
    // #397. taskShader is off by default and optional. A caller asks for it by passing a
    // VkPhysicalDeviceMeshShaderFeaturesEXT with taskShader = VK_TRUE; the device verifies the feature
    // and owns the struct it chains. A device without taskShader skips, and a device without the
    // extension skips before reaching this path.
    VkRenderDevice device;
    DeviceLifetime lifetime{device};
    device.Initialize({GetValidationExtensionName()}, {GetValidationLayerName()});
    device.InitializeDebugMessenger();

    const VkPhysicalDevice physicalDevice = device.GetPhysicalDevice();
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physicalDevice, &properties);
    uint32_t nExtensionCount = 0;
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, nullptr));
    std::vector<VkExtensionProperties> extensions(nExtensionCount);
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, extensions.data()));
    if (!HasDeviceExtension(extensions, VK_EXT_MESH_SHADER_EXTENSION_NAME))
    {
        SkipCapabilityCase(std::string("this device (") + properties.deviceName + ") does not expose " +
                           VK_EXT_MESH_SHADER_EXTENSION_NAME + "; taskShader cannot be requested");
    }

    VkPhysicalDeviceMeshShaderFeaturesEXT supportedMesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    supported.pNext = &supportedMesh;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &supported);
    if (supportedMesh.taskShader != VK_TRUE || supportedMesh.meshShader != VK_TRUE)
    {
        SkipCapabilityCase(std::string("this device (") + properties.deviceName +
                           ") does not report both meshShader and taskShader");
    }

    VkPhysicalDeviceMeshShaderFeaturesEXT requestedMesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    requestedMesh.taskShader = VK_TRUE;
    device.CreateDevice({VK_EXT_MESH_SHADER_EXTENSION_NAME}, {}, nullptr, {&requestedMesh});
    LogTestDevice(device);

    CHECK(device.IsMeshShaderEnabled());
    CHECK(device.IsTaskShaderEnabled());
    const VkPipelineStageFlags2 enabled = device.EnabledPipelineStages();
    CHECK((enabled & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT) != 0);
    CHECK((enabled & VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT) != 0);
}

TEST_CASE(
    "VkRenderDevice: mesh support is reported before the extension is requested and a feature struct "
    "without the extension is rejected",
    "[RenderDevice]")
{
    // Capability answers are queries, not promises: an unrequested device reports mesh support from the
    // physical device but has not enabled it. Passing the mesh feature struct without requesting the
    // extension is a caller error named before vkCreateDevice, rather than a half-enabled path.
    VkRenderDevice device;
    DeviceLifetime lifetime{device};
    device.Initialize({GetValidationExtensionName()}, {GetValidationLayerName()});
    device.InitializeDebugMessenger();

    const VkPhysicalDevice physicalDevice = device.GetPhysicalDevice();
    uint32_t nExtensionCount = 0;
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, nullptr));
    std::vector<VkExtensionProperties> extensions(nExtensionCount);
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, extensions.data()));
    const bool bMeshExtension = HasDeviceExtension(extensions, VK_EXT_MESH_SHADER_EXTENSION_NAME);
    VkPhysicalDeviceMeshShaderFeaturesEXT supportedMesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    supported.pNext = &supportedMesh;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &supported);
    const bool bMeshFeature = bMeshExtension && supportedMesh.meshShader == VK_TRUE;

    VkPhysicalDeviceMeshShaderFeaturesEXT requestedMesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    requestedMesh.meshShader = VK_TRUE;
    CHECK_THROWS_WITH(device.CreateDevice({}, {}, nullptr, {&requestedMesh}),
                      ContainsSubstring("VK_EXT_mesh_shader") && ContainsSubstring("was not requested"));

    // The failed CreateDevice left the device uncreated and the query still answers from the physical device.
    CHECK(device.IsMeshShaderSupported() == bMeshFeature);
    CHECK_FALSE(device.IsMeshShaderEnabled());
    CHECK_FALSE(device.IsTaskShaderEnabled());
    if (!bMeshFeature) CHECK(device.GetMeshShaderProperties().maxMeshOutputVertices == 0);
    INFO("extension exposed: " << bMeshExtension << ", meshShader supported: " << bMeshFeature);
}

TEST_CASE("VkRenderDevice: the cooperative-matrix query agrees with the device", "[RenderDevice]")
{
    // #63. The query reads two things and either can be wrong in a way that still compiles: reading the
    // wrong feature struct, or treating the extension as sufficient when the feature is what gates it. So
    // the answer is compared against the device's own extension list rather than trusted.
    ValidatedDevice fixture;
    VkRenderDevice& device = fixture.device;
    const VkPhysicalDevice physicalDevice = device.GetPhysicalDevice();

    uint32_t nExtensionCount = 0;
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, nullptr));
    std::vector<VkExtensionProperties> extensions(nExtensionCount);
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &nExtensionCount, extensions.data()));

    const bool bExposesExtension = HasDeviceExtension(extensions, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);

    // A device without the extension can never be reported as supporting it. The converse - extension
    // present but the feature false - is possible in principle, so it is checked rather than assumed, and
    // a device that does it is worth knowing about because the extension would then be enabled for nothing.
    // CHECK(!x), not CHECK_FALSE(x): Catch2's CHECK_FALSE expands through a flag OR that the clang-analyzer
    // EnumCastOutOfRange check reports on a changed line. The assertion is the same.
    if (!bExposesExtension) CHECK(!device.IsCooperativeMatrixSupported());
    INFO("extension exposed: " << bExposesExtension);
    INFO("unavailable - this device may not expose VK_KHR_cooperative_matrix; see AGENTS.md section 8");
    CHECK(device.IsCooperativeMatrixSupported() == bExposesExtension);

    // Nothing here enumerates property sets, deliberately. The fetch runs only for a caller that requests
    // the extension - this fixture does not - and enumerating them dereferences a driver dispatch entry
    // that some driver + layer combinations leave NULL (#72), where the crash *is* the probe. So the shape
    // assertions belong to a consumer that asks; what this asserts is the contract either side of that
    // request.
    INFO("this machine's device " << (bExposesExtension ? "exposes" : "does not expose")
                                  << " VK_KHR_cooperative_matrix");
    CHECK(device.GetCooperativeMatrixProperties().empty());
    if (!bExposesExtension)
    {
        WARN(
            "no cooperative matrix on this device, so the supported branch is not covered by this run - "
            "AMDVLK exposes it here, RADV does not");
    }
}

TEST_CASE("VkRenderDevice: 16-bit storage is enabled, so an F16 kernel's module is accepted", "[RenderDevice]")
{
    // #78: an enablement gap, not a support gap. The feature was promoted to core in Vulkan 1.1, and a
    // core optional feature is still off unless the device chain sets it - so a consumer running F16
    // kernels got "SPIR-V contains a 16-bit OpVariable with StorageBuffer StorageClass, but
    // storageBuffer16BitAccess was not enabled" from vkCreateShaderModule, with no way to fix it from
    // outside. See the comment on the features11 block for why the consumer cannot append it.
    //
    // The observable is the consumer's own failure rather than our bookkeeping: create the module and
    // require it to be accepted. Two modules, because a device feature is only proven by SPIR-V that
    // demands it - the first carries OpCapability StorageBuffer16BitAccess (a runtime array of half,
    // which is the llama.cpp shape) and the second carries UniformAndStorageBuffer16BitAccess (16-bit
    // inside a block), covering both flags this enables. Both are embedded in DeviceTestShaders.h because
    // the shader corpus moved to `muyo-renderer` in #318.
    ValidatedDevice fixture;
    VkDevice vkDevice = fixture.device.GetDevice();
    struct EmbeddedShader
    {
        const char* sName;
        const uint32_t* pWords;
        size_t nWords;
    };
    const EmbeddedShader shaders[] = {
        {"storage16", Muyo::TestShaders::Storage16Words, std::size(Muyo::TestShaders::Storage16Words)},
        {"uniform_storage16", Muyo::TestShaders::UniformStorage16Words,
         std::size(Muyo::TestShaders::UniformStorage16Words)},
    };
    for (const EmbeddedShader& shader : shaders)
    {
        INFO("shader: " << shader.sName);
        VkShaderModuleCreateInfo createInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        createInfo.codeSize = shader.nWords * sizeof(uint32_t);
        createInfo.pCode = shader.pWords;

        VkShaderModule shaderModule = VK_NULL_HANDLE;
        REQUIRE(vkCreateShaderModule(vkDevice, &createInfo, nullptr, &shaderModule) == VK_SUCCESS);
        vkDestroyShaderModule(vkDevice, shaderModule, nullptr);
    }
}

TEST_CASE("VkMemoryAllocator: several resources alias one block at chosen offsets", "[RenderDevice]")
{
    // #16. The mechanism transient memory reuse will be built on: one block, resources bound into it at
    // offsets the caller chooses. Both cases are here because they differ only in the offsets picked -
    // disjoint offsets let both resources be live at once, while the *same* offset is the aliasing case
    // that requires their uses not to overlap in time.
    //
    // On the teardown order: the VMA documentation's aliasing example frees the block before destroying
    // the resources bound to it, which reads as risky. This test destroys first, and the order was checked
    // by trying the other one - the validation layer accepted both on this driver and layer version, so
    // this run does *not* settle which is required, and the claim here is only that the conservative order
    // is the one the memory's own contract implies.
    HeapTestDevice fixture;
    fixture.RequireAllocator();
    VkMemoryAllocator* pAllocator = &fixture.allocator;
    VkDevice device = fixture.device.GetDevice();
    REQUIRE(pAllocator != nullptr);

    const auto alignUp = [](VkDeviceSize nValue, VkDeviceSize nAlignment)
    { return nAlignment == 0 ? nValue : ((nValue + nAlignment - 1) / nAlignment) * nAlignment; };

    const auto createUnboundBuffer = [device](VkDeviceSize nSize)
    {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = nSize;
        // Storage and both transfer usages, so nothing about a host-visible batch of memory is what the
        // test is accidentally measuring.
        info.usage =
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkBuffer buffer = VK_NULL_HANDLE;
        REQUIRE(vkCreateBuffer(device, &info, nullptr, &buffer) == VK_SUCCESS);
        return buffer;
    };

    constexpr VkDeviceSize kBytesA = 4096;
    constexpr VkDeviceSize kBytesB = 1024;
    VkBuffer bufferA = createUnboundBuffer(kBytesA);
    VkBuffer bufferB = createUnboundBuffer(kBytesB);
    VkBuffer aliasOfA = createUnboundBuffer(kBytesA);

    // VMA's own recipe for the block: maxima for size and alignment, bitwise AND for the memory types.
    // The AND is the part that matters - a block is only valid for a resource whose type bits it satisfies.
    VkMemoryRequirements reqA{};
    VkMemoryRequirements reqB{};
    VkMemoryRequirements reqAlias{};
    vkGetBufferMemoryRequirements(device, bufferA, &reqA);
    vkGetBufferMemoryRequirements(device, bufferB, &reqB);
    vkGetBufferMemoryRequirements(device, aliasOfA, &reqAlias);

    const VkDeviceSize nOffsetB = alignUp(reqA.size, reqB.alignment);
    VkMemoryRequirements blockRequirements{};
    blockRequirements.size = nOffsetB + reqB.size;
    blockRequirements.alignment = std::max(reqA.alignment, reqB.alignment);
    blockRequirements.memoryTypeBits = reqA.memoryTypeBits & reqB.memoryTypeBits;
    REQUIRE(blockRequirements.memoryTypeBits != 0);

    VmaAllocation block = pAllocator->AllocateAliasingBlock(blockRequirements, VMA_MEMORY_USAGE_CPU_TO_GPU);
    REQUIRE(block != nullptr);

    pAllocator->BindBufferToBlock(bufferA, block, 0);
    pAllocator->BindBufferToBlock(bufferB, block, nOffsetB);
    // The same offset as A on purpose: two resources over one range is the case that needs their uses to
    // be separated in time, and binding it is what proves the block really is shareable.
    pAllocator->BindBufferToBlock(aliasOfA, block, 0);

    void* pMapped = nullptr;
    pAllocator->MapBuffer(block, &pMapped);
    REQUIRE(pMapped != nullptr);
    auto* pWords = static_cast<uint32_t*>(pMapped);

    // Disjoint: the caller's layout is real - each pattern is where the offsets say.
    pWords[0] = 0xA1A1A1A1;
    pWords[nOffsetB / sizeof(uint32_t)] = 0x11111111;

    // And the *bindings* are where the offsets say, which the mapped pointers above cannot show: a write
    // through a buffer is the only way to observe what a VkBuffer is bound to. B's fill must land at B's
    // offset and leave A's word alone - bind B at zero instead and this is the check that fails.
    fixture.device.ExecuteImmediateCommand(
        [&](VkCommandBuffer cmdBuf)
        {
            vkCmdFillBuffer(cmdBuf, bufferB, 0, sizeof(uint32_t), 0xB2B2B2B2);

            VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.buffer = bufferB;
            barrier.offset = 0;
            barrier.size = VK_WHOLE_SIZE;
            VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dependency.bufferMemoryBarrierCount = 1;
            dependency.pBufferMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(cmdBuf, &dependency);
        });

    INFO("A at 0: " << std::hex << pWords[0] << ", B at " << nOffsetB << ": " << std::hex
                    << pWords[nOffsetB / sizeof(uint32_t)]);
    CHECK(pWords[0] == 0xA1A1A1A1);
    CHECK(pWords[nOffsetB / sizeof(uint32_t)] == 0xB2B2B2B2);

    // Overlapping: a write through the alias lands on A's bytes, which is what makes this aliasing rather
    // than suballocation - and why the live ranges, not the offsets, are what keeps it legal.
    fixture.device.ExecuteImmediateCommand(
        [&](VkCommandBuffer cmdBuf)
        {
            vkCmdFillBuffer(cmdBuf, aliasOfA, 0, sizeof(uint32_t), 0xC3C3C3C3);

            // The same transfer-to-host edge as above: without it the read below is a host read of memory
            // a transfer may still be writing.
            VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.buffer = aliasOfA;
            barrier.offset = 0;
            barrier.size = VK_WHOLE_SIZE;
            VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dependency.bufferMemoryBarrierCount = 1;
            dependency.pBufferMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(cmdBuf, &dependency);
        });
    CHECK(pWords[0] == 0xC3C3C3C3);

    pAllocator->UnmapBuffer(block);

    // Destroy, then free. The opposite order is what the VMA example shows; if it were legal the run would
    // continue, and if it is not the callback aborts on the validation error rather than this line.
    vkDestroyBuffer(device, aliasOfA, nullptr);
    vkDestroyBuffer(device, bufferB, nullptr);
    vkDestroyBuffer(device, bufferA, nullptr);
    pAllocator->FreeAliasingBlock(block);
    CHECK(block == nullptr);
}

TEST_CASE("VkRenderDevice: debug markers label the device passed in, not the singleton", "[RenderDevice]")
{
    // #274. `beginMarker`/`endMarker` used to resolve the process-wide device (`GetRenderDevice()`,
    // retired in #384). With no device that is VK_NULL_HANDLE, so `vkGetDeviceProcAddr` returns null and
    // the label is silently never recorded; with a different live device it labels the wrong one. The
    // helpers now take the owning `VkDevice` explicitly, and this test makes the label observable through
    // the validation layer, which reports the open command-buffer labels with an error raised inside the
    // scope. A marker that resolved nothing would leave the capture empty and fail the CHECK below.
    ClientDeviceForMarkers client;

    VkCommandBufferBeginInfo beginInfo = {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    Muyo::VK_ASSERT(vkBeginCommandBuffer(client.commandBuffer, &beginInfo));
    Muyo::beginMarker(client.device.GetDevice(), client.commandBuffer, std::string("client-device-marker"), 0);

    // VUID-VkViewport-width-01770: the layer reports this while the label is open, and a zero-width
    // viewport is safe to hand the driver - unlike a null pViewports, which the driver dereferences
    // after the layer has already reported it.
    VkViewport viewport = {};
    vkCmdSetViewport(client.commandBuffer, 0, 1, &viewport);

    Muyo::endMarker(client.device.GetDevice(), client.commandBuffer);
    Muyo::VK_ASSERT(vkEndCommandBuffer(client.commandBuffer));

    CHECK(std::find(client.capture.cmdBufLabels.begin(), client.capture.cmdBufLabels.end(), "client-device-marker") !=
          client.capture.cmdBufLabels.end());
}

TEST_CASE("VkRenderDevice: CreateShaderModule creates the module on the device passed in", "[RenderDevice]")
{
    // #276. The old helper called `vkCreateShaderModule(GetRenderDevice()->GetDevice(), ...)`. With no
    // process-wide device that is VK_NULL_HANDLE, which the loader rejects before the driver is reached
    // (and VK_ASSERT would abort on any error result), so a client-constructed device could not create a
    // module at all; #384 retired the singleton and the helper now takes the owning device explicitly.
    // Passing this test requires the module to have been created on the device given to the helper; the
    // destroy below uses that same device. The embedded module is a plain compute shader, so this runs on
    // a device without `shaderUntypedPointers` too.
    ClientDevice client;
    const std::vector<uint32_t> words = WordsOf(Muyo::TestShaders::PlainComputeWords);
    REQUIRE(!words.empty());
    std::vector<char> code(words.size() * sizeof(uint32_t));
    std::memcpy(code.data(), words.data(), code.size());
    REQUIRE(code.size() % sizeof(uint32_t) == 0);

    const VkShaderModule module = Muyo::CreateShaderModule(client.device.GetDevice(), code);
    CHECK(module != VK_NULL_HANDLE);
    vkDestroyShaderModule(client.device.GetDevice(), module, nullptr);
}
