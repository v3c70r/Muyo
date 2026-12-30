// M4 (#398): runtime capability tiers, ray query separate from the ray-tracing pipeline, caller feature
// chain verification, and the allocator's conditional ray-tracing pools (#287).
//
// These are the device-dependent cases. Every device is created through the public host path with
// validation enabled and the aborting debug messenger, so a validation ERROR fails the case. The
// ray-query and RT-pipeline configurations are runtime choices: these cases create both shapes in every
// build configuration rather than relying on `FEATURE_RAY_TRACING`.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "Debug.h"
#include "LibraryTestDevice.h"
#include "RayQueryTestShaders.h"
#include "RenderGraph/RenderGraphResources.h"
#include "TestShaderSources.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

/// Prints a loud scope line once per skip, then lets Catch2 mark the case skipped.
void SkipTierCase(const std::string& reason)
{
    std::cerr << "[feature-tier test] SKIP: " << reason << std::endl;
    SKIP(reason);
}

/// A validated instance with the aborting debug messenger, plus a logical device when one was created.
///
/// A failed `CreateDevice` throws before `vkCreateDevice`, so the instance stays usable for the next
/// rejected request and the destructor only has to destroy a device that really exists.
struct ValidatedInstance
{
    VkRenderDevice device;

    ValidatedInstance()
    {
        device.Initialize({GetValidationExtensionName()}, {GetValidationLayerName()});
        device.InitializeDebugMessenger();
    }
    ~ValidatedInstance()
    {
        if (device.GetDevice() != VK_NULL_HANDLE) device.DestroyDevice();
        device.Unintialize();
    }

    ValidatedInstance(const ValidatedInstance&) = delete;
    ValidatedInstance& operator=(const ValidatedInstance&) = delete;
};

/// The physical-device answers the optional arithmetic/atomic tiers are compared against.
struct PhysicalArithmeticSupport
{
    bool bStorageBuffer16BitAccess = false;
    bool bUniformAndStorageBuffer16BitAccess = false;
    bool bShaderFloat16 = false;
    bool bShaderInt16 = false;
    bool bShaderInt8 = false;
    bool bStorageBuffer8BitAccess = false;
    bool bUniformAndStorageBuffer8BitAccess = false;
    bool bShaderIntegerDotProduct = false;
    bool bShaderBufferInt64Atomics = false;
    bool bShaderSharedInt64Atomics = false;
};

PhysicalArithmeticSupport QueryPhysicalArithmeticSupport(VkPhysicalDevice physicalDevice)
{
    VkPhysicalDeviceVulkan13Features features13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features features12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan11Features features11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features2.pNext = &features11;
    features11.pNext = &features12;
    features12.pNext = &features13;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &features2);

    PhysicalArithmeticSupport support;
    support.bStorageBuffer16BitAccess = features11.storageBuffer16BitAccess == VK_TRUE;
    support.bUniformAndStorageBuffer16BitAccess = features11.uniformAndStorageBuffer16BitAccess == VK_TRUE;
    support.bShaderFloat16 = features12.shaderFloat16 == VK_TRUE;
    support.bShaderInt16 = features2.features.shaderInt16 == VK_TRUE;
    support.bShaderInt8 = features12.shaderInt8 == VK_TRUE;
    support.bStorageBuffer8BitAccess = features12.storageBuffer8BitAccess == VK_TRUE;
    support.bUniformAndStorageBuffer8BitAccess = features12.uniformAndStorageBuffer8BitAccess == VK_TRUE;
    support.bShaderIntegerDotProduct = features13.shaderIntegerDotProduct == VK_TRUE;
    support.bShaderBufferInt64Atomics = features12.shaderBufferInt64Atomics == VK_TRUE;
    support.bShaderSharedInt64Atomics = features12.shaderSharedInt64Atomics == VK_TRUE;
    return support;
}

void CheckTierEnabled(const VkRenderDevice& device, FeatureTier tier, bool bExpectedEnabled)
{
    const FeatureTierStatus status = device.GetFeatureTierStatus(tier);
    INFO("tier: " << FeatureTierName(tier) << ", supported=" << status.bSupported << ", enabled=" << status.bEnabled);
    CHECK(status.bEnabled == bExpectedEnabled);
}
}  // namespace

TEST_CASE("VkRenderDevice: feature-tier queries report supported and enabled state before any request",
          "[RenderDevice][FeatureTiers]")
{
    // The tier report is a device query, not a build answer: before the caller requests anything, the
    // supported bits match the physical device and every enabled bit is false. The arithmetic tiers are
    // enabled where supported (the floor's 16-bit/F16 bits are required; the rest are optional), so their
    // enabled state follows the physical-device answer.
    ValidatedInstance probe;
    const DeviceHeapCapabilities caps = QueryDeviceHeapCapabilities(probe.device.GetPhysicalDevice());
    const PhysicalArithmeticSupport arithmetic = QueryPhysicalArithmeticSupport(probe.device.GetPhysicalDevice());

    probe.device.CreateDevice({}, {});
    LogTestDevice(probe.device);
    const VkRenderDevice& device = probe.device;

    CHECK(device.IsMeshShaderSupported() == caps.bMeshShaderSupported);
    CHECK(device.IsTaskShaderSupported() == caps.bTaskShaderSupported);
    CHECK(device.IsVertexInputDynamicStateSupported() == caps.bVertexInputDynamicStateSupported);
    CHECK(device.IsAccelerationStructureSupported() == caps.bAccelerationStructureSupported);
    CHECK(device.IsRayQuerySupported() == caps.bRayQuerySupported);
    CHECK(device.IsRayTracingPipelineSupported() == caps.bRayTracingPipelineSupported);
    CHECK(device.IsRayTracingSupported() == caps.bRayTracingPipelineSupported);

    // Nothing was requested: every extension-gated tier is supported-but-not-enabled.
    CheckTierEnabled(device, FeatureTier::MeshShader, false);
    CheckTierEnabled(device, FeatureTier::TaskShader, false);
    CheckTierEnabled(device, FeatureTier::VertexInputDynamicState, false);
    CheckTierEnabled(device, FeatureTier::AccelerationStructure, false);
    CheckTierEnabled(device, FeatureTier::RayQuery, false);
    CheckTierEnabled(device, FeatureTier::RayTracingPipeline, false);
    CheckTierEnabled(device, FeatureTier::CooperativeMatrix, false);

    CHECK(device.GetFeatureTierStatus(FeatureTier::MeshShader).bSupported == caps.bMeshShaderSupported);
    CHECK(device.GetFeatureTierStatus(FeatureTier::RayQuery).bSupported == caps.bRayQuerySupported);
    CHECK(device.GetFeatureTierStatus(FeatureTier::RayTracingPipeline).bSupported == caps.bRayTracingPipelineSupported);

    // The arithmetic and atomic tiers are queried and enabled where supported, independently of an
    // extension request. 16-bit storage and F16 arithmetic are required by the floor, so they are always
    // enabled here; the others mirror what the physical device reports.
    CHECK(device.GetFeatureTierStatus(FeatureTier::StorageBuffer16BitAccess).bSupported);
    CHECK(device.GetFeatureTierStatus(FeatureTier::UniformAndStorageBuffer16BitAccess).bSupported);
    CHECK(device.GetFeatureTierStatus(FeatureTier::Float16Arithmetic).bSupported);
    CheckTierEnabled(device, FeatureTier::StorageBuffer16BitAccess, true);
    CheckTierEnabled(device, FeatureTier::UniformAndStorageBuffer16BitAccess, true);
    CheckTierEnabled(device, FeatureTier::Float16Arithmetic, true);
    struct TierExpectation
    {
        FeatureTier tier;
        bool bSupported;
    };
    const TierExpectation arithmeticTiers[] = {
        {FeatureTier::Int16, arithmetic.bShaderInt16},
        {FeatureTier::Int8, arithmetic.bShaderInt8},
        {FeatureTier::StorageBuffer8BitAccess, arithmetic.bStorageBuffer8BitAccess},
        {FeatureTier::UniformAndStorageBuffer8BitAccess, arithmetic.bUniformAndStorageBuffer8BitAccess},
        {FeatureTier::IntegerDotProduct, arithmetic.bShaderIntegerDotProduct},
        {FeatureTier::BufferInt64Atomics, arithmetic.bShaderBufferInt64Atomics},
        {FeatureTier::SharedInt64Atomics, arithmetic.bShaderSharedInt64Atomics},
    };
    for (const TierExpectation& expectation : arithmeticTiers)
    {
        const FeatureTierStatus status = device.GetFeatureTierStatus(expectation.tier);
        CHECK(status.bSupported == expectation.bSupported);
        CHECK(status.bEnabled == expectation.bSupported);
    }

    // M8 (#80): the device line reports the four 8-bit/integer-dot-product bits with the supported and
    // enabled state. `FormatFeatureTiers` is the formatter behind the `[test device] feature tiers:`
    // line, so a tier the query answers must also be readable from the run's device line.
    const std::string sTierReport = FormatFeatureTiers(device);
    struct TierReportExpectation
    {
        const char* sFeature;
        bool bSupported;
    };
    const TierReportExpectation tierReport[] = {
        {"shaderInt8", arithmetic.bShaderInt8},
        {"storageBuffer8BitAccess", arithmetic.bStorageBuffer8BitAccess},
        {"uniformAndStorageBuffer8BitAccess", arithmetic.bUniformAndStorageBuffer8BitAccess},
        {"shaderIntegerDotProduct", arithmetic.bShaderIntegerDotProduct},
    };
    for (const TierReportExpectation& expectation : tierReport)
    {
        const std::string sExpected =
            std::string(expectation.sFeature) + (expectation.bSupported ? "=supported+enabled" : "=unsupported");
        INFO("device tier line: " << sTierReport);
        CHECK(sTierReport.find(sExpected) != std::string::npos);
    }
    const std::string sExpectedVertexInputDynamicState =
        std::string("vertexInputDynamicState=") +
        (caps.bVertexInputDynamicStateSupported ? "supported/not-enabled" : "unsupported");
    INFO("device tier line: " << sTierReport);
    CHECK(sTierReport.find(sExpectedVertexInputDynamicState) != std::string::npos);

    // M8 (#80): cooperative matrix stays an independent optional tier. On a device without it (RADV
    // RDNA2) the four 8-bit/dot-product bits are still enabled, so the report must not fold them together.
    if (!device.IsCooperativeMatrixSupported() && arithmetic.bShaderInt8)
    {
        CheckTierEnabled(device, FeatureTier::Int8, true);
        CheckTierEnabled(device, FeatureTier::StorageBuffer8BitAccess, true);
        CheckTierEnabled(device, FeatureTier::UniformAndStorageBuffer8BitAccess, true);
        CheckTierEnabled(device, FeatureTier::IntegerDotProduct, true);
    }

    // With no extension requested, the optional stages are absent from the enabled-stage filter. Compute
    // and fragment are always legal.
    const VkPipelineStageFlags2 stages = device.EnabledPipelineStages();
    CHECK((stages & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) != 0);
    CHECK((stages & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0);
    CHECK((stages & VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR) == 0);
    CHECK((stages & VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR) == 0);
    CHECK((stages & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT) == 0);

    // An out-of-range enum value has no tier rather than indexing out of bounds.
    CHECK_FALSE(device.GetFeatureTierStatus(FeatureTier::COUNT).bSupported);
    CHECK_FALSE(device.GetFeatureTierStatus(FeatureTier::COUNT).bEnabled);
}

TEST_CASE("VkRenderDevice: ray query is a runtime tier independent of the ray-tracing pipeline",
          "[RenderDevice][FeatureTiers]")
{
    // M4 acceptance: create a device with ray query enabled and the RT pipeline absent, then with both
    // present, from a runtime choice in the same build. Ray query must not depend on the RT pipeline, and
    // the stage filter must enable the compute and acceleration-structure-build stages without the RT
    // shader stage in the ray-query-only configuration.
    ValidatedInstance queryOnly;
    const DeviceHeapCapabilities caps = QueryDeviceHeapCapabilities(queryOnly.device.GetPhysicalDevice());
    if (!caps.bRayQuerySupported)
    {
        SkipTierCase(
            std::string("this device does not support VK_KHR_ray_query with rayQuery; the runtime "
                        "ray-query tier cannot be exercised"));
    }

    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    asFeatures.accelerationStructure = VK_TRUE;
    VkPhysicalDeviceRayQueryFeaturesKHR rayQueryFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    rayQueryFeatures.rayQuery = VK_TRUE;
    queryOnly.device.CreateDevice({VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
                                   VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME},
                                  {}, nullptr, {&asFeatures, &rayQueryFeatures});
    LogTestDevice(queryOnly.device);

    CHECK(queryOnly.device.IsRayQueryEnabled());
    CHECK(queryOnly.device.IsAccelerationStructureEnabled());
    CHECK_FALSE(queryOnly.device.IsRayTracingPipelineEnabled());
    CHECK(queryOnly.device.IsRayTracingPipelineSupported() == caps.bRayTracingPipelineSupported);
    CheckTierEnabled(queryOnly.device, FeatureTier::RayQuery, true);
    CheckTierEnabled(queryOnly.device, FeatureTier::AccelerationStructure, true);
    CheckTierEnabled(queryOnly.device, FeatureTier::RayTracingPipeline, false);

    const VkPipelineStageFlags2 queryOnlyStages = queryOnly.device.EnabledPipelineStages();
    CHECK((queryOnlyStages & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) != 0);
    CHECK((queryOnlyStages & VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR) != 0);
    CHECK((queryOnlyStages & VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR) == 0);

    // A ray-query SPIR-V module is accepted on the ray-query-only device. The plain variant carries no
    // descriptor-heap capability, so this is about rayQuery and its acceleration-structure dependency
    // rather than about the heap.
    {
        const std::vector<uint32_t> words = WordsOf(Muyo::TestShaders::RayQueryPlainWords);
        VkShaderModuleCreateInfo createInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        createInfo.codeSize = words.size() * sizeof(uint32_t);
        createInfo.pCode = words.data();
        VkShaderModule module = VK_NULL_HANDLE;
        REQUIRE(vkCreateShaderModule(queryOnly.device.GetDevice(), &createInfo, nullptr, &module) == VK_SUCCESS);
        REQUIRE(module != VK_NULL_HANDLE);
        vkDestroyShaderModule(queryOnly.device.GetDevice(), module, nullptr);
    }

    if (!caps.bRayTracingPipelineSupported)
    {
        WARN(
            "this device does not expose VK_KHR_ray_tracing_pipeline, so the RT-pipeline-present "
            "configuration is not exercised by this run");
        return;
    }

    // The same ray-query tier with the RT pipeline requested as well: both tiers enabled, both stage sets
    // legal. The module and ray query are unchanged; the RT pipeline presence is the only difference.
    ValidatedInstance withPipeline;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR withAs{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    withAs.accelerationStructure = VK_TRUE;
    VkPhysicalDeviceRayQueryFeaturesKHR withRayQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    withRayQuery.rayQuery = VK_TRUE;
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtPipeline{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
    rtPipeline.rayTracingPipeline = VK_TRUE;
    withPipeline.device.CreateDevice(
        {VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
         VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME},
        {}, nullptr, {&withAs, &withRayQuery, &rtPipeline});
    LogTestDevice(withPipeline.device);

    CHECK(withPipeline.device.IsRayQueryEnabled());
    CHECK(withPipeline.device.IsAccelerationStructureEnabled());
    CHECK(withPipeline.device.IsRayTracingPipelineEnabled());
    CheckTierEnabled(withPipeline.device, FeatureTier::RayQuery, true);
    CheckTierEnabled(withPipeline.device, FeatureTier::AccelerationStructure, true);
    CheckTierEnabled(withPipeline.device, FeatureTier::RayTracingPipeline, true);
    const VkPipelineStageFlags2 withPipelineStages = withPipeline.device.EnabledPipelineStages();
    CHECK((withPipelineStages & VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR) != 0);
    CHECK((withPipelineStages & VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR) != 0);
}

TEST_CASE("VkRenderDevice: caller feature chains verify dependencies, duplicates and unsupported fields",
          "[RenderDevice][FeatureTiers]")
{
    // Every caller-passed extension feature is verified rather than trusted, and a chain the device
    // cannot stage is rejected by name before vkCreateDevice.
    ValidatedInstance probe;
    const DeviceHeapCapabilities caps = QueryDeviceHeapCapabilities(probe.device.GetPhysicalDevice());
    const VkPhysicalDevice physicalDevice = probe.device.GetPhysicalDevice();

    if (caps.bRayQuerySupported)
    {
        // Ray query requires acceleration structures, which require deferred host operations. Each missing
        // dependency is named together with the extension that needs it.
        CHECK_THROWS_WITH(probe.device.CreateDevice({VK_KHR_RAY_QUERY_EXTENSION_NAME}, {}),
                          ContainsSubstring("VK_KHR_ray_query") && ContainsSubstring("VK_KHR_acceleration_structure"));
        CHECK_THROWS_WITH(probe.device.CreateDevice(
                              {VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME}, {}),
                          ContainsSubstring("VK_KHR_acceleration_structure"));
        CHECK_THROWS_WITH(
            probe.device.CreateDevice({VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME}, {}),
            ContainsSubstring("VK_KHR_acceleration_structure") && ContainsSubstring("VK_KHR_deferred_host_operations"));
    }
    else
    {
        WARN("this device does not expose VK_KHR_ray_query; the ray-query dependency rejections were not run");
    }

    if (caps.bRayTracingPipelineSupported)
    {
        CHECK_THROWS_WITH(
            probe.device.CreateDevice({VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME}, {}),
            ContainsSubstring("VK_KHR_ray_tracing_pipeline") && ContainsSubstring("VK_KHR_acceleration_structure"));
        CHECK_THROWS_WITH(
            probe.device.CreateDevice(
                {VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME}, {}),
            ContainsSubstring("VK_KHR_deferred_host_operations"));
    }
    else
    {
        WARN(
            "this device does not expose VK_KHR_ray_tracing_pipeline; the pipeline dependency rejections were not "
            "run");
    }

    // A feature struct whose extension was not requested cannot enable anything.
    VkPhysicalDeviceRayQueryFeaturesKHR rayQueryWithoutExtension{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    rayQueryWithoutExtension.rayQuery = VK_TRUE;
    CHECK_THROWS_WITH(
        probe.device.CreateDevice({}, {}, nullptr, {&rayQueryWithoutExtension}),
        ContainsSubstring("VkPhysicalDeviceRayQueryFeaturesKHR") && ContainsSubstring("was not requested"));

    VkPhysicalDeviceAccelerationStructureFeaturesKHR asWithoutExtension{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    asWithoutExtension.accelerationStructure = VK_TRUE;
    CHECK_THROWS_WITH(probe.device.CreateDevice({}, {}, nullptr, {&asWithoutExtension}),
                      ContainsSubstring("VkPhysicalDeviceAccelerationStructureFeaturesKHR") &&
                          ContainsSubstring("was not requested"));

    // A duplicate caller feature struct is invalid usage; it is refused by name rather than reaching
    // vkCreateDevice with two structs of one sType.
    if (caps.bRayQuerySupported)
    {
        VkPhysicalDeviceRayQueryFeaturesKHR first{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
        VkPhysicalDeviceRayQueryFeaturesKHR second{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
        first.rayQuery = VK_TRUE;
        second.rayQuery = VK_TRUE;
        CHECK_THROWS_WITH(
            probe.device.CreateDevice({VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
                                       VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME},
                                      {}, nullptr, {&first, &second}),
            ContainsSubstring("more than one VkPhysicalDeviceRayQueryFeaturesKHR"));
    }

    // The device owns the promoted 1.1/1.2/1.3 structs; passing one duplicates the chain it assembles.
    VkPhysicalDeviceVulkan12Features duplicateVulkan12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    CHECK_THROWS_WITH(probe.device.CreateDevice({}, {}, nullptr, {&duplicateVulkan12}),
                      ContainsSubstring("owns VkPhysicalDeviceVulkan12Features"));
    VkPhysicalDeviceFeatures2 duplicateFeatures2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    CHECK_THROWS_WITH(probe.device.CreateDevice({}, {}, nullptr, {&duplicateFeatures2}),
                      ContainsSubstring("owns VkPhysicalDeviceFeatures2"));
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR duplicateCoop{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    CHECK_THROWS_WITH(probe.device.CreateDevice({}, {}, nullptr, {&duplicateCoop}),
                      ContainsSubstring("owns VkPhysicalDeviceCooperativeMatrixFeaturesKHR"));

    // A caller-owned feature struct the device verifies (custom border colour) still needs its extension
    // requested; the generic verified-struct path reports that too.
    VkPhysicalDeviceCustomBorderColorFeaturesEXT customBorderWithoutExtension{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    customBorderWithoutExtension.customBorderColors = VK_TRUE;
    CHECK_THROWS_WITH(
        probe.device.CreateDevice({}, {}, nullptr, {&customBorderWithoutExtension}),
        ContainsSubstring("VkPhysicalDeviceCustomBorderColorFeaturesEXT") && ContainsSubstring("was not requested"));

    // A requested field the physical device reports false is named, with the struct and field. On RADV
    // accelerationStructureIndirectBuild is false; a device that reports every field true skips this
    // sub-case loudly instead of pretending the rejection was exercised.
    if (caps.bAccelerationStructureSupported)
    {
        VkPhysicalDeviceAccelerationStructureFeaturesKHR supportedAs{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceFeatures2 supportedQuery{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        supportedQuery.pNext = &supportedAs;
        vkGetPhysicalDeviceFeatures2(physicalDevice, &supportedQuery);

        struct OptionalField
        {
            const char* sName;
            VkBool32 VkPhysicalDeviceAccelerationStructureFeaturesKHR::*pField;
            VkBool32 bSupported;
        };
        const OptionalField fields[] = {
            {"accelerationStructureCaptureReplay",
             &VkPhysicalDeviceAccelerationStructureFeaturesKHR::accelerationStructureCaptureReplay,
             supportedAs.accelerationStructureCaptureReplay},
            {"accelerationStructureIndirectBuild",
             &VkPhysicalDeviceAccelerationStructureFeaturesKHR::accelerationStructureIndirectBuild,
             supportedAs.accelerationStructureIndirectBuild},
            {"accelerationStructureHostCommands",
             &VkPhysicalDeviceAccelerationStructureFeaturesKHR::accelerationStructureHostCommands,
             supportedAs.accelerationStructureHostCommands},
            {"descriptorBindingAccelerationStructureUpdateAfterBind",
             &VkPhysicalDeviceAccelerationStructureFeaturesKHR::descriptorBindingAccelerationStructureUpdateAfterBind,
             supportedAs.descriptorBindingAccelerationStructureUpdateAfterBind},
        };
        const OptionalField* pUnsupported = nullptr;
        for (const OptionalField& field : fields)
        {
            if (field.bSupported != VK_TRUE)
            {
                pUnsupported = &field;
                break;
            }
        }
        if (pUnsupported == nullptr)
        {
            WARN(
                "every optional VkPhysicalDeviceAccelerationStructureFeaturesKHR field is reported true on this "
                "device, so the unsupported-field rejection is not exercised here");
        }
        else
        {
            VkPhysicalDeviceAccelerationStructureFeaturesKHR requestedAs{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
            requestedAs.accelerationStructure = VK_TRUE;
            requestedAs.*(pUnsupported->pField) = VK_TRUE;
            CHECK_THROWS_WITH(probe.device.CreateDevice({VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
                                                         VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME},
                                                        {}, nullptr, {&requestedAs}),
                              ContainsSubstring("VkPhysicalDeviceAccelerationStructureFeaturesKHR::") &&
                                  ContainsSubstring(pUnsupported->sName));
        }
    }

    // The failed requests left the instance healthy: a valid device still creates and reports its tiers.
    probe.device.CreateDevice({}, {});
    LogTestDevice(probe.device);
    CHECK(probe.device.GetDevice() != VK_NULL_HANDLE);
    CheckTierEnabled(probe.device, FeatureTier::RayQuery, false);
}

TEST_CASE("VkRenderDevice: a caller-owned custom border colour feature struct is verified field by field",
          "[RenderDevice][FeatureTiers]")
{
    // Custom border colour is the caller-owned struct the generic verifier handles: the device does not
    // own it (a caller may enable either of its two fields), so it is verified against a fresh physical-
    // device query and then appended unchanged. This exercises that path beyond the RT request structs,
    // which the device replaces with its own copies.
    ValidatedInstance probe;
    const VkPhysicalDevice physicalDevice = probe.device.GetPhysicalDevice();
    uint32_t extensionCount = 0;
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, nullptr));
    std::vector<VkExtensionProperties> extensions(extensionCount);
    VK_ASSERT(vkEnumerateDeviceExtensionProperties(physicalDevice, nullptr, &extensionCount, extensions.data()));
    if (!HasDeviceExtension(extensions, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME))
    {
        SkipTierCase(
            "this device does not expose VK_EXT_custom_border_color; the caller-owned feature struct "
            "cannot be exercised");
    }

    VkPhysicalDeviceCustomBorderColorFeaturesEXT supported{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    query.pNext = &supported;
    vkGetPhysicalDeviceFeatures2(physicalDevice, &query);
    if (supported.customBorderColors != VK_TRUE)
    {
        SkipTierCase("this device exposes VK_EXT_custom_border_color but reports customBorderColors = VK_FALSE");
    }

    // A field the device reports false is rejected with the struct and field named.
    if (supported.customBorderColorWithoutFormat != VK_TRUE)
    {
        VkPhysicalDeviceCustomBorderColorFeaturesEXT withUnsupportedField{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
        withUnsupportedField.customBorderColors = VK_TRUE;
        withUnsupportedField.customBorderColorWithoutFormat = VK_TRUE;
        CHECK_THROWS_WITH(
            probe.device.CreateDevice({VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME}, {}, nullptr,
                                      {&withUnsupportedField}),
            ContainsSubstring("VkPhysicalDeviceCustomBorderColorFeaturesEXT::customBorderColorWithoutFormat"));
    }
    else
    {
        WARN(
            "this device reports customBorderColorWithoutFormat = VK_TRUE; the unsupported-field rejection was "
            "not exercised");
    }

    // The supported field succeeds and the resulting device enables the extension's entry points.
    VkPhysicalDeviceCustomBorderColorFeaturesEXT requested{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    requested.customBorderColors = VK_TRUE;
    requested.customBorderColorWithoutFormat = supported.customBorderColorWithoutFormat == VK_TRUE ? VK_TRUE : VK_FALSE;
    probe.device.CreateDevice({VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME}, {}, nullptr, {&requested});
    LogTestDevice(probe.device);
    CHECK(probe.device.GetDevice() != VK_NULL_HANDLE);
}

TEST_CASE("VkMemoryAllocator: ray-tracing pools are conditional on the enabled device tiers (#287)",
          "[RenderDevice][FeatureTiers]")
{
    // #287. In an RT build the allocator used to create its SBT and BVH pools unconditionally, and those
    // buffers' usage bits required ray-tracing extensions the device had not enabled - a validation error
    // that aborted the run. The pools are now created only for the capabilities the logical device
    // actually enabled, so a non-RT device (in either build configuration) and a ray-query-only device
    // initialize validation-clean, and a pool request without its capability is a named error.
    {
        ValidatedInstance nonRt;
        nonRt.device.CreateDevice({}, {});
        LogTestDevice(nonRt.device);
        VkMemoryAllocator allocator;
        allocator.Initalize(&nonRt.device);

        // The always-legal path still works.
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        allocator.AllocateBuffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU, buffer,
                                 allocation, "NonRtAllocatorProbe");
        REQUIRE(buffer != VK_NULL_HANDLE);
        REQUIRE(allocation != VK_NULL_HANDLE);
        allocator.FreeBuffer(buffer, allocation);
        CHECK(buffer == VK_NULL_HANDLE);
        CHECK(allocation == nullptr);

        // The rays pools were not created, so asking for one reports the missing capability instead of
        // silently allocating from VMA's default path or tripping a validation error.
        VkBuffer sbtBuffer = VK_NULL_HANDLE;
        VmaAllocation sbtAllocation = VK_NULL_HANDLE;
        CHECK_THROWS_WITH(
            allocator.AllocateBuffer(
                64, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VMA_MEMORY_USAGE_CPU_TO_GPU, sbtBuffer, sbtAllocation, "NoSbtPool", PoolType::SBT),
            ContainsSubstring("PoolType::SBT") && ContainsSubstring("rayTracingPipeline"));
        VkBuffer bvhBuffer = VK_NULL_HANDLE;
        VmaAllocation bvhAllocation = VK_NULL_HANDLE;
        CHECK_THROWS_WITH(
            allocator.AllocateBuffer(
                64, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VMA_MEMORY_USAGE_CPU_TO_GPU, bvhBuffer, bvhAllocation, "NoBvhPool", PoolType::BVH),
            ContainsSubstring("PoolType::BVH") && ContainsSubstring("accelerationStructure"));
        allocator.Unintialize();
    }

    ValidatedInstance probe;
    const DeviceHeapCapabilities caps = QueryDeviceHeapCapabilities(probe.device.GetPhysicalDevice());

    if (caps.bRayQuerySupported)
    {
        // The ray-query-only shape: the acceleration-structure pool exists for AS backing buffers, while
        // the shader-binding-table pool does not because the RT pipeline is absent. No caller feature
        // structs are passed here, so this also proves requesting the extensions alone enables the
        // device's own primary features (the request-struct path is covered by the device tier cases).
        ValidatedInstance rayQueryOnly;
        rayQueryOnly.device.CreateDevice(
            {VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
             VK_KHR_RAY_QUERY_EXTENSION_NAME},
            {});
        LogTestDevice(rayQueryOnly.device);
        REQUIRE(rayQueryOnly.device.IsRayQueryEnabled());
        REQUIRE(rayQueryOnly.device.IsAccelerationStructureEnabled());
        REQUIRE_FALSE(rayQueryOnly.device.IsRayTracingPipelineEnabled());
        VkMemoryAllocator allocator;
        allocator.Initalize(&rayQueryOnly.device);
        VkBuffer bvhBuffer = VK_NULL_HANDLE;
        VmaAllocation bvhAllocation = VK_NULL_HANDLE;
        allocator.AllocateBuffer(
            1024, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU, bvhBuffer, bvhAllocation, "RayQueryOnlyBvh", PoolType::BVH);
        REQUIRE(bvhBuffer != VK_NULL_HANDLE);
        // M5 (#399): the root-data address and a heap AS descriptor both need a 256-byte-aligned structure
        // address; the BVH pool's allocation must satisfy that bound.
        REQUIRE((rayQueryOnly.device.GetBufferDeviceAddress(bvhBuffer) %
                 Muyo::RenderGraph::kAccelerationStructureAlignment) == 0);
        allocator.FreeBuffer(bvhBuffer, bvhAllocation);
        VkBuffer sbtBuffer = VK_NULL_HANDLE;
        VmaAllocation sbtAllocation = VK_NULL_HANDLE;
        CHECK_THROWS_WITH(
            allocator.AllocateBuffer(
                64, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VMA_MEMORY_USAGE_CPU_TO_GPU, sbtBuffer, sbtAllocation, "NoSbt", PoolType::SBT),
            ContainsSubstring("PoolType::SBT"));
        allocator.Unintialize();
    }

    if (caps.bRayTracingPipelineSupported)
    {
        // With the RT pipeline enabled both pools exist and each accepts a buffer whose usage requires the
        // corresponding extension - the validation proof that the conditional creation is complete.
        ValidatedInstance rt;
        VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        asFeatures.accelerationStructure = VK_TRUE;
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtFeatures{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
        rtFeatures.rayTracingPipeline = VK_TRUE;
        rt.device.CreateDevice(
            {VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
             VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME},
            {}, nullptr, {&asFeatures, &rtFeatures});
        LogTestDevice(rt.device);
        VkMemoryAllocator allocator;
        allocator.Initalize(&rt.device);
        VkBuffer sbtBuffer = VK_NULL_HANDLE;
        VmaAllocation sbtAllocation = VK_NULL_HANDLE;
        allocator.AllocateBuffer(
            256, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VMA_MEMORY_USAGE_CPU_TO_GPU, sbtBuffer, sbtAllocation, "RtSbt", PoolType::SBT);
        REQUIRE(sbtBuffer != VK_NULL_HANDLE);
        allocator.FreeBuffer(sbtBuffer, sbtAllocation);
        VkBuffer bvhBuffer = VK_NULL_HANDLE;
        VmaAllocation bvhAllocation = VK_NULL_HANDLE;
        allocator.AllocateBuffer(1024,
                                 VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                 VMA_MEMORY_USAGE_GPU_ONLY, bvhBuffer, bvhAllocation, "RtBvh", PoolType::BVH);
        REQUIRE(bvhBuffer != VK_NULL_HANDLE);
        REQUIRE((rt.device.GetBufferDeviceAddress(bvhBuffer) % Muyo::RenderGraph::kAccelerationStructureAlignment) ==
                0);
        allocator.FreeBuffer(bvhBuffer, bvhAllocation);
        allocator.Unintialize();
    }
    else
    {
        WARN("this device does not expose VK_KHR_ray_tracing_pipeline; the RT-pool allocation case was not run");
    }
}

TEST_CASE("VkRenderDevice: depth bounds and sample-location queries mirror the physical device",
          "[RenderDevice][FeatureTiers]")
{
    ValidatedInstance probe;
    VkPhysicalDeviceFeatures2 features2{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(probe.device.GetPhysicalDevice(), &features2);

    probe.device.CreateDevice({}, {});
    LogTestDevice(probe.device);
    const VkRenderDevice& device = probe.device;

    // depthBounds reports the physical-device feature bit the device creation verified.
    CHECK(device.IsDepthBoundsEnabled() == (features2.features.depthBounds == VK_TRUE));

    // Nothing was requested, so the extension-gated state is off; the capability queries still answer.
    CHECK(device.IsSampleLocationsEnabled() == false);
    if (!device.IsSampleLocationsSupported())
    {
        WARN("this device does not expose VK_EXT_sample_locations; the property queries were not compared");
        return;
    }

    VkPhysicalDeviceSampleLocationsPropertiesEXT directProperties{
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 properties2{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                            .pNext = &directProperties};
    vkGetPhysicalDeviceProperties2(probe.device.GetPhysicalDevice(), &properties2);
    const VkPhysicalDeviceSampleLocationsPropertiesEXT& properties = device.GetSampleLocationProperties();
    CHECK(properties.sampleLocationSampleCounts == directProperties.sampleLocationSampleCounts);
    CHECK(properties.sampleLocationSubPixelBits == directProperties.sampleLocationSubPixelBits);
    CHECK(properties.sampleLocationCoordinateRange[0] == directProperties.sampleLocationCoordinateRange[0]);
    CHECK(properties.sampleLocationCoordinateRange[1] == directProperties.sampleLocationCoordinateRange[1]);

    const auto pfnMultisampleProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMultisamplePropertiesEXT>(
        vkGetInstanceProcAddr(probe.device.GetInstance(), "vkGetPhysicalDeviceMultisamplePropertiesEXT"));
    REQUIRE(pfnMultisampleProperties != nullptr);
    for (uint32_t i = 0; i < 7; ++i)
    {
        const auto sampleCount = static_cast<VkSampleCountFlagBits>(1u << i);
        VkMultisamplePropertiesEXT direct{VK_STRUCTURE_TYPE_MULTISAMPLE_PROPERTIES_EXT};
        pfnMultisampleProperties(probe.device.GetPhysicalDevice(), sampleCount, &direct);
        const VkExtent2D grid = device.GetMaxSampleLocationGridSize(sampleCount);
        INFO("sample count bit: " << i);
        CHECK(grid.width == direct.maxSampleLocationGridSize.width);
        CHECK(grid.height == direct.maxSampleLocationGridSize.height);
    }
}
