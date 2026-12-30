/// @file
/// @brief The Vulkan 1.4 instance, logical device, queues, command pools, submission helpers and
///        capability-tier queries behind `VkRenderDevice`, and the extension and layer lookup helpers
///        (device layer).
#pragma once
#include <vulkan/vulkan.h>

#include <array>
#include <cassert>
#include <cstring>  // strcmp
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "Debug.h"
#include "QueryPool.h"

/// The device layer and the development-support types: the Vulkan 1.4 device, memory, the descriptor
/// heap, shader reflection and diagnostics. The render graph is `Muyo::RenderGraph`.
namespace Muyo
{
class IResourceBarrier;

/// True when one of `vSupportedExtensions` is the instance extension named `sName`.
/// @param vSupportedExtensions Extensions enumerated from the instance.
/// @param sName Extension name to look for.
/// @return True when an entry's name equals `sName`.
///
/// Free rather than a member of the private `HWInfo` so it can be exercised against a synthetic
/// list. The inverted `strcmp` this replaced was invisible precisely because nothing could test the
/// negative case, so the asserts guarding startup could never fire.
bool HasInstanceExtension(const std::vector<VkExtensionProperties>& vSupportedExtensions, const char* sName);

/// True when one of `vSupportedLayers` is the layer named `sName`.
/// @param vSupportedLayers Layers enumerated from the instance.
/// @param sName Layer name to look for.
/// @return True when an entry's name equals `sName`.
bool HasLayer(const std::vector<VkLayerProperties>& vSupportedLayers, const char* sName);

/// Whether a physical device reports a device extension.
/// @param vSupportedExtensions Extensions enumerated from the physical device.
/// @param sName Extension name to look for.
/// @return True when an entry's name equals `sName`.
bool HasDeviceExtension(const std::vector<VkExtensionProperties>& vSupportedExtensions, const char* sName);

/// The first requested device extension the physical device does not report, or nullptr when all are.
///
/// Requested device extensions were previously enabled blindly, so asking for one the device lacks
/// surfaced as `VK_ERROR_EXTENSION_NOT_PRESENT` from `vkCreateDevice` - a bare result naming neither the
/// extension nor the device. Free and pure so both branches are testable on any machine, including one
/// whose device lacks nothing.
/// @param vRequestedExtensions Extensions the caller asked to enable.
/// @param vSupportedExtensions Extensions the device reports.
/// @return The name of the first unsupported request, or nullptr when every request is supported.
const char* FindUnsupportedDeviceExtension(const std::vector<const char*>& vRequestedExtensions,
                                           const std::vector<VkExtensionProperties>& vSupportedExtensions);

/// One optional device feature tier the capability report covers.
///
/// A tier names one optional Vulkan feature (or one promotion of several related bits) independently of
/// the build configuration: `IsRayQueryEnabled()`, `GetFeatureTierStatus()` and the device line answer
/// what the *device* supports and what the *logical device* enabled, never whether the library was
/// compiled with an optional feature macro. Mesh shading, ray query, the ray-tracing pipeline, the
/// 16-bit/8-bit/dot-product arithmetic bits, 64-bit atomics and cooperative matrix each have their own
/// entry, and a feature whose extension or feature the physical device does not report is simply
/// unsupported rather than an error.
enum class FeatureTier : uint8_t
{
    MeshShader,                ///< `VK_EXT_mesh_shader` with `meshShader`.
    TaskShader,                ///< `VK_EXT_mesh_shader` with the optional `taskShader`.
    AccelerationStructure,     ///< `VK_KHR_acceleration_structure` with `accelerationStructure`.
    RayQuery,                  ///< `VK_KHR_ray_query` with `rayQuery` and its acceleration-structure dependencies.
    RayTracingPipeline,        ///< `VK_KHR_ray_tracing_pipeline` with `rayTracingPipeline` and its dependencies.
    StorageBuffer16BitAccess,  ///< Vulkan 1.1 `storageBuffer16BitAccess`.
    UniformAndStorageBuffer16BitAccess,  ///< Vulkan 1.1 `uniformAndStorageBuffer16BitAccess`.
    Float16Arithmetic,                   ///< Vulkan 1.2 `shaderFloat16`.
    Int16,                               ///< Core `shaderInt16`.
    Int8,                                ///< Vulkan 1.2 `shaderInt8`.
    StorageBuffer8BitAccess,             ///< Vulkan 1.2 `storageBuffer8BitAccess`.
    UniformAndStorageBuffer8BitAccess,   ///< Vulkan 1.2 `uniformAndStorageBuffer8BitAccess`.
    IntegerDotProduct,                   ///< Vulkan 1.3 `shaderIntegerDotProduct`.
    BufferInt64Atomics,                  ///< Vulkan 1.2 `shaderBufferInt64Atomics`.
    SharedInt64Atomics,                  ///< Vulkan 1.2 `shaderSharedInt64Atomics`.
    CooperativeMatrix,                   ///< `VK_KHR_cooperative_matrix` with `cooperativeMatrix`.
    VertexInputDynamicState,             ///< `VK_EXT_vertex_input_dynamic_state` with `vertexInputDynamicState`.
    COUNT                                ///< Number of tiers; not a valid value.
};

/// What a device reports for one optional feature tier.
struct FeatureTierStatus
{
    bool bSupported =
        false;  ///< True when the physical device exposes the tier's extension(s) and reports its feature(s).
    bool bEnabled =
        false;  ///< True when the tier's extension(s) and feature(s) were requested and enabled on the logical device.
};

/// Returns the Vulkan feature name a tier reports.
/// @param tier Tier to name.
/// @return The Vulkan feature name (`rayQuery`, `shaderFloat16`...), or `"(unknown feature tier)"` for an
///         out-of-range value.
const char* FeatureTierName(FeatureTier tier);

/// Finds an optional feature tier by the Vulkan feature name it reports.
/// @param sFeatureName Vulkan feature name, as `FeatureTierName` returns it.
/// @return The matching tier, or nothing when the name is not an optional tier this device models.
std::optional<FeatureTier> FindFeatureTier(const std::string& sFeatureName);

/// One queue family the physical device reports, as `CreateDevice` discovered it.
///
/// Recorded whether or not the family is used, so a topology report can state every family instead of
/// only the ones Muyo happens to select. A device's families differ between drivers - RADV REMBRANDT
/// exposes three (graphics, compute+transfer, sparse-only), AMDVLK four including a transfer-only family,
/// llvmpipe one - and a report that named only the selected families could not tell them apart.
struct QueueFamilyTopology
{
    uint32_t index = 0;               ///< Family index as reported by the physical device.
    VkQueueFlags flags = 0;           ///< `VkQueueFamilyProperties::queueFlags`.
    uint32_t queueCount = 0;          ///< `VkQueueFamilyProperties::queueCount`.
    uint32_t timestampValidBits = 0;  ///< `VkQueueFamilyProperties::timestampValidBits`.
};

/// Which transfer-capable queue `CreateDevice` selected for `QueueType::COPY` work.
///
/// The selection is by queue flags, never by family index (RDNA2 and RDNA3/RDNA4 number their
/// families differently): a transfer-only family first, then a second queue on a transfer-capable
/// non-graphics family, then the graphics queue as the fallback. The mode is reported by
/// `GetTransferQueueMode()` and in the topology line.
enum class TransferQueueMode : uint8_t
{
    /// No transfer-capable queue separate from graphics was available; COPY work runs on the graphics
    /// queue, as it did before M11. This is the single-family topology (llvmpipe) and any device whose
    /// non-graphics families expose only one queue.
    GraphicsFallback,
    /// A second queue (index 1) on a transfer-capable family without graphics support - family 1
    /// (compute+transfer, four queues) on all three RADV rows. Compute uses queue 0 of that family and
    /// transfer queue 1, so the two queues share a family but not a queue: ordering between them needs
    /// an execution dependency wait rather than a queue-family ownership transfer.
    NonGraphicsQueue,
    /// A queue on a transfer-only family (no graphics or compute bit; AMDVLK exposes one). The queue can
    /// run transfer work only, so it cannot be the compute queue as well.
    TransferOnlyFamily,
};

/// Names a transfer-queue selection mode.
/// @param mode Mode to name.
/// @return A stable lower-case name for diagnostics: `graphics-fallback`, `non-graphics-queue` or
///         `transfer-only-family`.
const char* TransferQueueModeName(TransferQueueMode mode);

/// Owns the Vulkan instance, the logical device with its queues and command pools, and submits work.
///
/// `Initialize` creates the instance and selects a physical device. `CreateDevice` creates the logical
/// device and its queues and records which optional capabilities the device supports. `CreateCommandPools`
/// creates the pools the `Allocate*CommandBuffer` helpers draw from. `ExecuteImmediateCommand`,
/// `SubmitCommandBuffers` and `SubmitCommandBuffersAndWait` submit recorded work; `TransitImageLayout` and
/// `AddResourceBarrier` record barriers. The accessors hand out the handles and the answers recorded at
/// creation.
///
/// Nothing is appended to what the host asks for: validation is enabled only when `Initialize` is given
/// `VK_LAYER_KHRONOS_validation`, and a debug messenger exists only after the host calls
/// `InitializeDebugMessenger` (#58).
///
/// The caller constructs and owns every device: there is no process-wide instance and no static state, so
/// two devices can coexist in one process.
///
/// Teardown reverses creation: `DestroyCommandPools`, then `DestroyDevice`, then `Unintialize`.
class VkRenderDevice
{
public:
    /// Reports whether the selected physical device supports the ray-tracing pipeline tier.
    /// @return True when the physical device exposes `VK_KHR_ray_tracing_pipeline` with its
    ///         acceleration-structure dependencies and reports `rayTracingPipeline`.
    ///
    /// A runtime device query, not a compile-time answer: `FEATURE_RAY_TRACING` no longer decides whether
    /// this returns true. Whether the logical device enabled the tier is
    /// `IsRayTracingPipelineEnabled()`; `IsRayQuerySupported()` and `IsRayQueryEnabled()` answer the
    /// separate ray-query tier.
    bool IsRayTracingSupported() const;

    /// Reports what the device reports for one optional feature tier.
    /// @param tier The tier to query.
    /// @return `{bSupported, bEnabled}` as recorded at `CreateDevice`; both false before `CreateDevice`
    ///         runs, and zeroed for an out-of-range value.
    FeatureTierStatus GetFeatureTierStatus(FeatureTier tier) const;

    /// Reports whether the selected physical device supports ray queries.
    /// @return True when the device exposes `VK_KHR_ray_query` with its acceleration-structure
    ///         dependencies and reports `rayQuery`. Queried at device creation, whether or not the
    ///         extension was requested; false before `CreateDevice` runs.
    bool IsRayQuerySupported() const;

    /// Reports whether ray queries were requested and enabled on the logical device.
    /// @return True when `VK_KHR_ray_query` was requested (with its acceleration-structure dependencies)
    ///         and `rayQuery` was enabled; false otherwise, including before `CreateDevice`.
    bool IsRayQueryEnabled() const;

    /// Reports whether the selected physical device supports the ray-tracing pipeline tier.
    /// @return True when the device exposes `VK_KHR_ray_tracing_pipeline` with its acceleration-structure
    ///         dependencies and reports `rayTracingPipeline`. Queried at device creation; false before
    ///         `CreateDevice` runs.
    bool IsRayTracingPipelineSupported() const;

    /// Reports whether the ray-tracing pipeline was requested and enabled on the logical device.
    /// @return True when `VK_KHR_ray_tracing_pipeline` was requested (with its acceleration-structure
    ///         dependencies) and `rayTracingPipeline` was enabled; false otherwise, including before
    ///         `CreateDevice`.
    bool IsRayTracingPipelineEnabled() const;

    /// Reports whether the selected physical device supports acceleration structures.
    /// @return True when the device exposes `VK_KHR_acceleration_structure` with
    ///         `VK_KHR_deferred_host_operations` and reports `accelerationStructure`. Queried at device
    ///         creation; false before `CreateDevice` runs.
    bool IsAccelerationStructureSupported() const;

    /// Reports whether acceleration structures were requested and enabled on the logical device.
    /// @return True when `VK_KHR_acceleration_structure` was requested (with
    ///         `VK_KHR_deferred_host_operations`) and `accelerationStructure` was enabled; false
    ///         otherwise, including before `CreateDevice`.
    bool IsAccelerationStructureEnabled() const;

    /// Reports whether the selected physical device supports the descriptor heap.
    /// @return True when the selected physical device exposes `VK_EXT_descriptor_heap` *and* reports
    ///         `VkPhysicalDeviceDescriptorHeapFeaturesEXT::descriptorHeap`. Queried at device creation.
    bool IsDescriptorHeapSupported() const { return m_bDescriptorHeapSupported; }

    /// Reports whether the descriptor heap was requested and enabled on the logical device.
    /// @return True when the descriptor heap extension and feature were requested and enabled on the
    ///         device. False before `CreateDevice`, and false on a device that does not support it.
    bool IsDescriptorHeapEnabled() const { return m_bDescriptorHeapEnabled; }

    /// Reports whether the selected physical device supports shader untyped pointers.
    /// @return True when the device exposes `VK_KHR_shader_untyped_pointers` and reports
    ///         `shaderUntypedPointers`. Queried at device creation.
    bool IsShaderUntypedPointersSupported() const { return m_bShaderUntypedPointersSupported; }

    /// Reports whether shader untyped pointers were requested and enabled on the logical device.
    /// @return True when untyped pointers were requested and enabled on the device.
    bool IsShaderUntypedPointersEnabled() const { return m_bShaderUntypedPointersEnabled; }

    /// Reports whether the heap path enabled shader storage-buffer array non-uniform indexing.
    /// @return True when the device was created with the descriptor heap and
    ///         `VkPhysicalDeviceVulkan12Features::shaderStorageBufferArrayNonUniformIndexing` was
    ///         enabled on it. A GLSL shader that dynamically indexes a `layout(descriptor_heap)`
    ///         storage-buffer array needs this feature; when it is false on a heap-enabled device the
    ///         feature is unsupported and such a module cannot be created, so the GLSL client is limited
    ///         to constant indices (`docs/RenderDevice.md`, `docs/Consumers.md`). False before
    ///         `CreateDevice` and on a device created without the heap.
    bool IsShaderStorageBufferArrayNonUniformIndexingEnabled() const
    {
        return m_bShaderStorageBufferArrayNonUniformIndexingEnabled;
    }

    /// Reports whether `VkPhysicalDeviceFeatures::depthClamp` is enabled on the logical device.
    /// @return True when the selected physical device reported `depthClamp` at creation and
    ///         `CreateDevice` enabled it; false before `CreateDevice` runs or on a device without it.
    bool IsDepthClampEnabled() const { return m_bDepthClampEnabled; }

    /// Reports whether `VkPhysicalDeviceFeatures::fillModeNonSolid` is enabled on the logical device.
    /// @return True when the selected physical device reported `fillModeNonSolid` at creation and
    ///         `CreateDevice` enabled it; false before `CreateDevice` runs or on a device without it.
    bool IsFillModeNonSolidEnabled() const { return m_bFillModeNonSolidEnabled; }

    /// Reports whether `VkPhysicalDeviceFeatures::sampleRateShading` is enabled on the logical device.
    /// @return True when the selected physical device reported `sampleRateShading` at creation and
    ///         `CreateDevice` enabled it; false before `CreateDevice` runs or on a device without it.
    bool IsSampleRateShadingEnabled() const { return m_bSampleRateShadingEnabled; }

    /// Reports whether `VkPhysicalDeviceFeatures::independentBlend` is enabled on the logical device.
    /// @return True when the selected physical device reported `independentBlend` at creation and
    ///         `CreateDevice` enabled it; false before `CreateDevice` runs or on a device without it.
    bool IsIndependentBlendEnabled() const { return m_bIndependentBlendEnabled; }

    /// Reports whether `VkPhysicalDeviceFeatures::logicOp` is enabled on the logical device.
    /// @return True when the selected physical device reported `logicOp` at creation and `CreateDevice`
    ///         enabled it; false before `CreateDevice` runs or on a device without it.
    bool IsLogicOpEnabled() const { return m_bLogicOpEnabled; }

    /// Reports whether `VkPhysicalDeviceFeatures::dualSrcBlend` is enabled on the logical device.
    /// @return True when the selected physical device reported `dualSrcBlend` at creation and
    ///         `CreateDevice` enabled it; false before `CreateDevice` runs or on a device without it.
    bool IsDualSrcBlendEnabled() const { return m_bDualSrcBlendEnabled; }

    /// Reports whether `VkPhysicalDeviceFeatures::depthBiasClamp` is enabled on the logical device.
    /// @return True when the selected physical device reported `depthBiasClamp` at creation and
    ///         `CreateDevice` enabled it; false before `CreateDevice` runs or on a device without it.
    bool IsDepthBiasClampEnabled() const { return m_bDepthBiasClampEnabled; }

    /// Reports whether `VkPhysicalDeviceFeatures::depthBounds` is enabled on the logical device.
    /// @return True when the selected physical device reported `depthBounds` at creation and `CreateDevice`
    ///         enabled it; false before `CreateDevice` runs or on a device without it.
    bool IsDepthBoundsEnabled() const { return m_bDepthBoundsEnabled; }

    /// Reports whether the selected physical device supports dynamic vertex input state.
    /// @return True when the physical device exposes `VK_EXT_vertex_input_dynamic_state` and reports
    ///         `VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT::vertexInputDynamicState`. Queried at
    ///         device creation whether or not the extension was requested; false before `CreateDevice`.
    bool IsVertexInputDynamicStateSupported() const
    {
        return GetFeatureTierStatus(FeatureTier::VertexInputDynamicState).bSupported;
    }

    /// Reports whether `VK_EXT_vertex_input_dynamic_state` was requested and enabled on the logical device.
    /// @return True when the extension was among the extensions `CreateDevice` enabled and
    ///         `vertexInputDynamicState` was enabled on it; false before `CreateDevice`, on a device without
    ///         the extension or feature, and on a device created without requesting the extension.
    bool IsVertexInputDynamicStateEnabled() const
    {
        return GetFeatureTierStatus(FeatureTier::VertexInputDynamicState).bEnabled;
    }

    /// Reports whether the selected physical device exposes `VK_EXT_sample_locations`.
    /// @return True when the physical device exposes the extension; queried at device creation whether or
    ///         not it was requested; false before `CreateDevice` runs. The extension has no feature bit to
    ///         enable: requesting it is what turns sample locations on.
    bool IsSampleLocationsSupported() const { return m_bSampleLocationsSupported; }

    /// Reports whether `VK_EXT_sample_locations` was requested and enabled on the logical device.
    /// @return True when the extension was among the extensions `CreateDevice` enabled; false before
    ///         `CreateDevice`, on a device without the extension, and on a device created without
    ///         requesting it.
    bool IsSampleLocationsEnabled() const { return m_bSampleLocationsEnabled; }

    /// Returns the `VK_EXT_sample_locations` capabilities queried from the physical device at
    /// `CreateDevice`.
    /// @return The queried `VkPhysicalDeviceSampleLocationsPropertiesEXT`, or a zeroed struct before
    ///         `CreateDevice` runs or on a device without the extension. `sampleLocationSampleCounts`
    ///         names the sample counts the device supports sample locations for, `maxSampleLocationGridSize`
    ///         is the device-wide grid maximum, `sampleLocationCoordinateRange` is the inclusive `[min, max]`
    ///         range a sample coordinate may lie in, and `sampleLocationSubPixelBits` is the sub-pixel
    ///         precision of the reported grid.
    const VkPhysicalDeviceSampleLocationsPropertiesEXT& GetSampleLocationProperties() const
    {
        return m_sampleLocationProperties;
    }

    /// Returns the maximum sample-location grid size for one sample count, queried per count with
    /// `vkGetPhysicalDeviceMultisamplePropertiesEXT` at `CreateDevice`.
    /// @param sampleCount A `VkSampleCountFlagBits` value naming the sample count.
    /// @return The queried `VkExtent2D` for that count - the grid must be at most this size with both
    ///         dimensions evenly dividing it (VUIDs 07610/07611) - or a zeroed extent before `CreateDevice`
    ///         runs, on a device without the extension, and for a count the device does not support.
    VkExtent2D GetMaxSampleLocationGridSize(VkSampleCountFlagBits sampleCount) const
    {
        // VkSampleCountFlagBits are single bits; the bit position indexes the per-count query.
        for (uint32_t i = 0; i < static_cast<uint32_t>(m_sampleLocationMaxGridSizes.size()); ++i)
        {
            if ((sampleCount & static_cast<VkSampleCountFlagBits>(1u << i)) != 0)
            {
                return m_sampleLocationMaxGridSizes[i];
            }
        }
        return VkExtent2D{};
    }

    /// Returns the depth/stencil resolve capabilities queried from the physical device at `CreateDevice`.
    /// @return The queried `VkPhysicalDeviceDepthStencilResolveProperties`, or a zeroed struct before
    ///         `CreateDevice` runs. `supportedDepthResolveModes` and `supportedStencilResolveModes` name
    ///         the legal `VkResolveModeFlagBits` for a depth or stencil attachment, and
    ///         `independentResolveNone` and `independentResolve` decide whether a combined depth/stencil
    ///         attachment may use different modes for its two aspects.
    const VkPhysicalDeviceDepthStencilResolveProperties& GetDepthStencilResolveProperties() const
    {
        return m_depthStencilResolveProperties;
    }

    /// Reports whether the selected physical device supports mesh shading.
    /// @return True when the selected physical device exposes `VK_EXT_mesh_shader` and reports
    ///         `VkPhysicalDeviceMeshShaderFeaturesEXT::meshShader`. Queried at device creation, whether
    ///         or not the extension was requested; false before `CreateDevice` runs.
    bool IsMeshShaderSupported() const { return GetFeatureTierStatus(FeatureTier::MeshShader).bSupported; }

    /// Reports whether mesh shading was requested and enabled on the logical device.
    /// @return True when `VK_EXT_mesh_shader` was among the extensions `CreateDevice` enabled and
    ///         `meshShader` was enabled on it; false before `CreateDevice`, on a device without the
    ///         extension or feature, and on a device created without requesting the extension.
    bool IsMeshShaderEnabled() const { return GetFeatureTierStatus(FeatureTier::MeshShader).bEnabled; }

    /// Reports whether the selected physical device reports the task-shader feature.
    /// @return True when the selected physical device exposes `VK_EXT_mesh_shader` and reports
    ///         `VkPhysicalDeviceMeshShaderFeaturesEXT::taskShader`. Queried at device creation.
    bool IsTaskShaderSupported() const { return GetFeatureTierStatus(FeatureTier::TaskShader).bSupported; }

    /// Reports whether a task shader stage was enabled on the logical device.
    /// @return True when mesh shading was requested and a caller-supplied
    ///         `VkPhysicalDeviceMeshShaderFeaturesEXT` asked for `taskShader`, and the physical device
    ///         reported it; false before `CreateDevice`, when the task-shader feature was not requested
    ///         (the default), and on a device that does not report it.
    bool IsTaskShaderEnabled() const { return GetFeatureTierStatus(FeatureTier::TaskShader).bEnabled; }

    /// Returns the mesh-shader limits queried from the physical device at `CreateDevice`.
    /// @return The queried mesh-shader properties, or a zeroed struct before `CreateDevice` or on a
    ///         device that does not expose `VK_EXT_mesh_shader`. Read limits such as
    ///         `maxMeshOutputVertices` and `maxMeshOutputPrimitives` from here rather than assuming a
    ///         profile.
    const VkPhysicalDeviceMeshShaderPropertiesEXT& GetMeshShaderProperties() const { return m_meshShaderProperties; }

    /// Returns the descriptor-heap properties queried from the physical device at `CreateDevice`.
    /// @return The queried descriptor-heap properties, or a zeroed struct before `CreateDevice` or on a
    ///         device without the extension. Read sizes from `GetDescriptorSize` rather than assuming
    ///         the per-region maxima are the per-type strides.
    const VkPhysicalDeviceDescriptorHeapPropertiesEXT& GetDescriptorHeapProperties() const
    {
        return m_descriptorHeapProperties;
    }

    /// Returns the size in bytes of one descriptor of `type` as the implementation writes it.
    /// @param type A descriptor type written to a descriptor heap.
    /// @return The implementation's per-type descriptor size, or 0 when the extension is unavailable.
    VkDeviceSize GetDescriptorSize(VkDescriptorType type) const;

    /// Reports whether `CreateDevice` enabled `VK_EXT_custom_border_color`'s `customBorderColors`
    /// feature.
    /// @return True when the caller requested the extension, the physical device exposes it and the
    ///         caller's feature struct enabled `customBorderColors`; false otherwise, including when the
    ///         extension was never requested.
    ///
    /// The descriptor-heap sampler path guards custom-border registration on this, not on
    /// loader-resolved entry points: the SDK's heap block resolves `vkRegisterCustomBorderColorEXT` once
    /// `VK_EXT_descriptor_heap` is enabled even when this extension stays off (#385).
    bool IsCustomBorderColorEnabled() const { return m_bCustomBorderColorEnabled; }

    /// Returns `VkPhysicalDeviceCustomBorderColorPropertiesEXT::maxCustomBorderColorSamplers`.
    /// @return The physical device's custom-border sampler limit, or 0 when the physical device does not
    ///         expose `VK_EXT_custom_border_color`.
    uint32_t GetMaxCustomBorderColorSamplers() const
    {
        return m_customBorderColorProperties.maxCustomBorderColorSamplers;
    }

    /// Returns the Vulkan instance version the loader reported to `Initialize`.
    /// @return The loader's supported instance version, recorded by `Initialize`.
    uint32_t GetInstanceVersion() const { return m_uInstanceVersion; }

    /// Reports whether the validation layer is among the instance layers this device enabled.
    /// @return True when `Initialize` was asked for `VK_LAYER_KHRONOS_validation`.
    ///
    /// This reflects the caller's request, not the layer's behaviour: the device appends neither the
    /// layer nor its extension. A host that wants validation asks for it explicitly: pass
    /// `GetValidationLayerName()` and `GetValidationExtensionName()` to `Initialize`, then call
    /// `InitializeDebugMessenger()`; `docs/RenderDevice.md` has the copyable lines. The development-only
    /// `muyo_debug` target wraps those calls as `Muyo::InitializeDeviceWithValidation`.
    bool IsValidationLayerEnabled() const { return m_bIsValidationLayerEnabled; }

    /// Reports whether a debug-utils messenger is currently installed on the instance.
    /// @return True when a debug-utils messenger is currently installed by `InitializeDebugMessenger`.
    ///
    /// A device can be fully initialized and usable with this false; tests and the engine hosts select
    /// validation at the call site (#58).
    bool HasDebugMessenger() const { return m_debugMessenger.IsCreated(); }

    /// Returns the instance layers `Initialize` enabled, in request order.
    /// @return The instance layers this device was initialized with, in request order.
    ///
    /// Recorded rather than inferred so a host can report what it actually enabled, and so the
    /// validation-policy test can assert that the minimal initialization enables none.
    const std::vector<std::string>& GetEnabledInstanceLayers() const { return m_vInstanceLayers; }

    /// Returns the instance extensions `Initialize` enabled, in request order.
    /// @return The instance extensions this device was initialized with, in request order.
    const std::vector<std::string>& GetEnabledInstanceExtensions() const { return m_vInstanceExtensions; }

    /// Returns the name of the physical device this object selected.
    /// @return The selected device's name. Stable across instance re-creations because `PickPhysicalDevice`
    ///         pins the device by name (#141).
    const std::string& GetPhysicalDeviceName() const { return m_pinnedPhysicalDeviceName; }

    /// Pipeline stages this device's enabled features make legal in a barrier mask.
    ///
    /// A stage bit whose feature is not enabled may not appear in a mask at all: the ray tracing stage is
    /// `VUID-VkImageMemoryBarrier2-dstStageMask-07946`, and the geometry, tessellation and mesh shader bits
    /// are the same rule with a different feature. The render graph derives its barrier masks from a table of
    /// "every stage that could touch this resource" and filters the result through this.
    ///
    /// The value comes from the create-info chain `CreateDevice` assembles, **not** from a compile-time guess
    /// about what this engine uses: the ray-tracing host and the RT fixture pass the ray-tracing feature
    /// structs while a raster-only host passes none, and requesting `VK_EXT_mesh_shader` enables the mesh
    /// stages the device reports (with the task stage only when the caller asked for it). A constant would be
    /// wrong for one of them - and wrong in the dangerous direction, reporting a stage unusable on a device
    /// that enabled it.
    ///
    /// @return The stage bits a barrier mask may name on this device.
    VkPipelineStageFlags2 EnabledPipelineStages() const { return m_enabledStages; }

    /// Creates the Vulkan instance and selects a physical device.
    ///
    /// Nothing is appended to either list. Validation is enabled only when `vLayers` names
    /// `VK_LAYER_KHRONOS_validation`, and no debug messenger is created - call
    /// `InitializeDebugMessenger` for that. This is deliberate: a library client must be able to link
    /// `muyo_device` without paying for a validation layer it did not ask for (#58). The development-only
    /// `muyo_debug` target wraps the same calls as `Muyo::InitializeDeviceWithValidation` for submodule
    /// hosts (`muyo-llm`); an installed-package consumer makes the calls itself - see
    /// `GetValidationLayerName`, `GetValidationExtensionName` and `InitializeDebugMessenger`.
    ///
    /// @param vExtensions Instance extensions to enable. Each must be reported by the loader.
    /// @param vLayers Instance layers to enable. Each must be reported by the loader.
    /// @throws std::runtime_error if this device already holds an instance, a requested layer or
    ///         extension is unavailable, the loader is older than Vulkan 1.4, or no physical device is
    ///         enumerated. Thrown by `FatalError`, so it is reachable in every build configuration.
    /// @note Aborts via `VK_ASSERT` if `vkEnumerateInstanceVersion` or `vkCreateInstance` returns an error.
    /// @note Must be called before `CreateDevice`. Calling it on an initialized device throws rather than
    ///       replacing the instance: the caller may own instance children this class cannot see (a
    ///       surface, for example), so destroying the parent would be invalid usage. Call `Unintialize`
    ///       first.
    virtual void Initialize(const std::vector<const char*>& vExtensions, const std::vector<const char*>& vLayers);

    /// Destroys the debug messenger, if one was created, and then the instance. Idempotent.
    ///
    /// @pre `DestroyDevice` has run: a live logical device is a child of the instance and destroying the
    ///      parent first is invalid usage.
    /// @throws std::runtime_error if called while `GetDevice()` is non-null.
    /// @note A host that called `InitializeDebugMessenger` does not have to call
    ///       `DestroyDebugMessenger` separately: this does it before destroying the instance.
    virtual void Unintialize();

    /// Creates the debug-utils messenger on this device's instance.
    ///
    /// The device never creates one by itself. This is the hook a host calls after opting in to
    /// `VK_EXT_debug_utils` at `Initialize`, so diagnostics - including the callback that aborts on a
    /// validation error - are the caller's choice rather than a cost imposed by linking the library.
    ///
    /// Preconditions: `Initialize` succeeded, and `VK_EXT_debug_utils` was in the extension list.
    /// Idempotent: a second call returns without creating a second messenger.
    /// @throws std::runtime_error if called before `Initialize`, or if the extension was not enabled.
    /// @note Aborts via `VK_ASSERT` if the loader does not provide `vkCreateDebugUtilsMessengerEXT` or
    ///       the call fails; a missing messenger would silently discard validation messages.
    void InitializeDebugMessenger();

    /// Destroys the messenger installed by `InitializeDebugMessenger`. Idempotent.
    void DestroyDebugMessenger();

    /// Creates the logical device, its queues, and records which pipeline stages the feature chain enables.
    ///
    /// Every requested device extension and every required core feature is verified before
    /// `vkCreateDevice`, so a missing one fails here naming it instead of surfacing as a bare
    /// `VkResult` later. The device-level extension entry points are then resolved against the new
    /// device. The optional core rasterization and blend features `depthClamp`, `fillModeNonSolid`,
    /// `sampleRateShading`, `independentBlend`, `logicOp`, `dualSrcBlend`, `depthBiasClamp` and the Vulkan
    /// 1.0 core feature `depthBounds` are enabled when the physical device reports them; `IsDepthClampEnabled()`,
    /// `IsFillModeNonSolidEnabled()`, `IsSampleRateShadingEnabled()`, `IsIndependentBlendEnabled()`,
    /// `IsLogicOpEnabled()`, `IsDualSrcBlendEnabled()`, `IsDepthBiasClampEnabled()` and
    /// `IsDepthBoundsEnabled()` report the result, which the graph uses to
    /// reject a `PSODesc` declaration that needs a feature the device lacks (M13a, #405). The core 1.2
    /// depth/stencil resolve properties are queried whether or not any resolve is declared, and exposed
    /// through `GetDepthStencilResolveProperties()`; depth/stencil resolve has no feature bit to enable.
    ///
    /// Requesting `VK_EXT_mesh_shader` enables `meshShader` on the device (the extension is verified to be
    /// reported with the feature, and its limits are queried into `GetMeshShaderProperties()`). The
    /// optional `taskShader` feature is off by default: pass a `VkPhysicalDeviceMeshShaderFeaturesEXT` in
    /// `vpFeatures` with `taskShader = VK_TRUE` to request it; the device verifies the feature, owns the
    /// struct it chains, and `IsMeshShaderEnabled()` / `IsTaskShaderEnabled()` report the result.
    /// Requesting the extension without a mesh feature struct still enables `meshShader`; a caller struct
    /// with `meshShader = VK_FALSE` does not disable it. Other mesh fields are not supported and are
    /// rejected by name.
    ///
    /// Requesting `VK_EXT_vertex_input_dynamic_state` verifies its `vertexInputDynamicState` feature,
    /// enables it and loads `vkCmdSetVertexInputEXT`; `IsVertexInputDynamicStateSupported()` and
    /// `IsVertexInputDynamicStateEnabled()` report the tier, and the graph rejects a `PSODesc` that lists
    /// `DynamicState::VERTEX_INPUT` on a device that did not enable it (M13b, #405). A caller-supplied
    /// `VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT` is a capability request, like the mesh one: it
    /// needs the extension requested, is replaced by the device's struct, and leaving its field false does
    /// not disable the feature the extension request enables.

    /// Requesting `VK_EXT_sample_locations` enables sample locations (M13c, #405): the extension has no
    /// feature bit, so the request itself is the enablement and there is no feature struct to append. Its
    /// capabilities are queried whether or not it was requested: `GetSampleLocationProperties()` returns
    /// the `VkPhysicalDeviceSampleLocationsPropertiesEXT` and `GetMaxSampleLocationGridSize()` the
    /// per-count maximum grid from `vkGetPhysicalDeviceMultisamplePropertiesEXT`.
    /// `IsSampleLocationsSupported()` and `IsSampleLocationsEnabled()` report the extension state, and the
    /// graph rejects a `PSODesc` that declares sample locations on a device that did not enable it.
    ///
    /// Ray query, the ray-tracing pipeline and acceleration structures are three runtime tiers with their
    /// own extensions and features: `VK_KHR_ray_query` (`rayQuery`), `VK_KHR_ray_tracing_pipeline`
    /// (`rayTracingPipeline`) and `VK_KHR_acceleration_structure` (`accelerationStructure`). Requesting one
    /// enables its primary feature and needs the dependency extensions requested as well:
    /// `VK_KHR_acceleration_structure` needs `VK_KHR_deferred_host_operations`, and ray query or the RT
    /// pipeline need both acceleration structures and deferred host operations. A caller-supplied
    /// `VkPhysicalDeviceRayQueryFeaturesKHR`, `VkPhysicalDeviceRayTracingPipelineFeaturesKHR` or
    /// `VkPhysicalDeviceAccelerationStructureFeaturesKHR` is a capability request: the device verifies every
    /// field it sets against the physical device, copies it into its own struct and chains that instead.
    /// `IsRayQuerySupported()`/`IsRayQueryEnabled()`, `IsRayTracingPipelineSupported()`/
    /// `IsRayTracingPipelineEnabled()` and `IsAccelerationStructureSupported()`/`IsAccelerationStructureEnabled()`
    /// report the tiers, and `GetFeatureTierStatus()` covers them with the arithmetic, atomic and
    /// cooperative-matrix tiers as well.
    ///
    /// The optional arithmetic and atomic features `shaderInt16`, `shaderInt8`, `storageBuffer8BitAccess`,
    /// `uniformAndStorageBuffer8BitAccess`, `shaderIntegerDotProduct`, `shaderBufferInt64Atomics` and
    /// `shaderSharedInt64Atomics` are enabled when the physical device reports them; `GetFeatureTierStatus()`
    /// reports both the supported and the enabled state. The 16-bit storage and F16 arithmetic features are
    /// required by the floor.
    ///
    /// Every caller-passed feature struct is checked before `vkCreateDevice`: a null entry, a repeated
    /// `sType`, or a struct the device owns (the promoted 1.1/1.2/1.3 structs and their standalone aliases,
    /// the heap, untyped-pointer and cooperative-matrix structs) is rejected by name. A struct the device
    /// verifies but does not own - custom border colour today - has every field set to `VK_TRUE` checked
    /// against a fresh physical-device query; structs the table does not name are appended unchanged as
    /// before. The device links caller-owned structs through their `pNext` fields, so the caller's
    /// `pNext` values are overwritten for those structs; request structs the device replaces are never
    /// linked.
    ///
    /// @param extensions Device extensions to enable; each is checked against the physical device.
    /// @param layers Ignored, and a warning is printed when non-empty: device layers were removed in
    ///        Vulkan 1.0. Validation is an instance layer, handled by `Initialize`.
    /// @param pSurface Optional. When null, no present-capable queue family is selected and
    ///        `GetPresentQueue()` stays `VK_NULL_HANDLE`; a headless client does not need a surface.
    /// @param vpFeatures Optional feature structs appended to the chain the device assembles. The chain
    ///        is owned by the caller and must outlive the call; the device owns the core 1.1/1.2/1.3, heap,
    ///        cooperative-matrix, untyped-pointer, mesh-shader, vertex-input-dynamic-state, ray-query,
    ///        ray-tracing-pipeline and acceleration-structure structs it appends. Those request structs are
    ///        read, verified and replaced by the device's own structs.
    ///
    /// A calibrated-timestamps extension is resolved and its calibrateable time domains are queried only
    /// when `extensions` names `VK_KHR_calibrated_timestamps` or `VK_EXT_calibrated_timestamps`; nothing is
    /// enabled on the caller's behalf. The resulting state is reported by `GetTimestampCapabilities()`.
    /// @throws std::runtime_error if an extension is unsupported, a required feature is absent, the
    ///         descriptor-heap extensions are requested without each other, an extension dependency is
    ///         missing (`VK_KHR_acceleration_structure` needs `VK_KHR_deferred_host_operations`; ray query
    ///         and the RT pipeline need both), a request feature struct is supplied without its extension,
    ///         a requested mesh, task, vertex-input-dynamic-state, ray-query, RT-pipeline or
    ///         acceleration-structure feature is not reported by the device, a requested caller field is
    ///         reported `VK_FALSE`, a mesh field this device does not enable is set, or the caller's feature
    ///         chain contains a null entry, a repeated `sType` or a struct the device owns.
    /// @note Aborts via `VK_ASSERT` if `vkCreateDevice` itself returns an error.
    virtual void CreateDevice(const std::vector<const char*>& extensions, const std::vector<const char*>& layers,
                              const VkSurfaceKHR* pSurface = nullptr, const std::vector<void*>& vpFeatures = {});

    /// Waits for the device to drain and destroys it. Idempotent.
    ///
    /// @note The wait is best-effort: a lost device returns an error, which is not asserted, and the
    ///       device is destroyed anyway.
    void DestroyDevice();

    /// Records an image layout transition into `commandBuffer`, or executes it immediately when null.
    ///
    /// @param commandBuffer Destination command buffer, or `VK_NULL_HANDLE` to submit on the immediate
    ///        queue and wait.
    /// @param image Image to transition. Must not be `VK_NULL_HANDLE`.
    /// @param oldLayout Current layout; `VK_IMAGE_LAYOUT_UNDEFINED` discards the contents.
    /// @param newLayout Target layout.
    /// @param nMipCount Mip levels covered by the barrier.
    /// @param nLayerCount Array layers covered by the barrier.
    /// @throws std::invalid_argument for a layout pair this helper does not implement; use
    ///         `ImageResourceBarrier` for anything not in its table.
    void TransitImageLayout(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout oldLayout,
                            VkImageLayout newLayout, uint32_t nMipCount = 1, uint32_t nLayerCount = 1);

    /// Creates the command pools `Allocate*CommandBuffer` use. Call after `CreateDevice`.
    /// @note Also creates the compute pool when a compute family exists. Aborts via `VK_ASSERT` on
    ///       pool-creation failure.
    void CreateCommandPools();

    /// Destroys every command pool. Call before `DestroyDevice`; command buffers must be freed first.
    void DestroyCommandPools();

    /// Returns a reference to the stored logical device handle.
    /// @return The logical device, or `VK_NULL_HANDLE` before `CreateDevice`.
    VkDevice& GetDevice() { return m_device; }
    /// Returns a reference to the stored physical device handle.
    /// @return The selected physical device, or `VK_NULL_HANDLE` before `Initialize` or after
    ///         `Unintialize` (the instance's child handles are invalid once it is destroyed).
    VkPhysicalDevice& GetPhysicalDevice() { return m_physicalDevice; }
    /// Returns a reference to the stored graphics queue handle.
    /// @return The graphics queue, or `VK_NULL_HANDLE` before `CreateDevice`.
    VkQueue& GetGraphicsQueue() { return m_graphicsQueue; }
    /// Returns a reference to the queue immediate commands are submitted on.
    /// @return The queue immediate commands are submitted on; currently the graphics queue.
    VkQueue& GetImmediateQueue() { return m_graphicsQueue; }
    /// Returns a reference to the stored present queue handle.
    /// @return The present queue, or `VK_NULL_HANDLE` when no surface was supplied to `CreateDevice` or the
    ///         device has no present-capable family.
    VkQueue& GetPresentQueue() { return m_presentQueue; }
    /// Returns a reference to the stored compute queue handle.
    /// @return The compute queue, or `VK_NULL_HANDLE` when no compute family exists.
    VkQueue& GetComputeQueue() { return m_computeQueue; }
    /// Returns a reference to the transfer-capable queue selected for COPY work.
    /// @return The transfer queue. In `TransferQueueMode::GraphicsFallback` this is the graphics queue
    ///         handle, so it is never null after `CreateDevice`.
    VkQueue& GetTransferQueue() { return m_transferQueue; }

    /// Returns the queue family that runs transfer work.
    /// @return The selected transfer family index. In `TransferQueueMode::GraphicsFallback` this is
    ///         `GetGraphicsQueueFamily()`: transfer work runs on the graphics queue. Unlike
    ///         `GetComputeQueueFamily()` this never returns `UINT32_MAX`, because the graphics fallback
    ///         is always available once a graphics family exists.
    uint32_t GetTransferQueueFamily() const { return m_transferQueueFamily; }
    /// Returns the index of the transfer queue within `GetTransferQueueFamily()`.
    /// @return Queue index; 1 for `TransferQueueMode::NonGraphicsQueue` (queue 0 is the compute queue),
    ///         0 for a transfer-only family and 0 for the graphics fallback.
    uint32_t GetTransferQueueIndex() const { return m_transferQueueIndex; }
    /// Reports which transfer-capable queue `CreateDevice` selected.
    /// @return The selected mode. Before `CreateDevice` this is `GraphicsFallback`.
    TransferQueueMode GetTransferQueueMode() const { return m_transferQueueMode; }
    /// Reports whether COPY work runs on a queue other than the graphics queue.
    /// @return True for `NonGraphicsQueue` and `TransferOnlyFamily`; false for `GraphicsFallback`.
    ///
    /// This is the query a caller uses to choose `QueueType::COPY` uploads/readbacks that overlap
    /// graphics work: on a fallback device they still run correctly, but serialised on the graphics
    /// queue. Derived from the queue handles, so a future topology that selects a second queue in the
    /// graphics family also reports true.
    bool HasAsyncTransferQueue() const
    {
        return m_transferQueue != VK_NULL_HANDLE && m_transferQueue != m_graphicsQueue;
    }
    /// Reports whether the selected transfer queue belongs to a transfer-only family.
    /// @return True only for `TransferQueueMode::TransferOnlyFamily` - a family with no graphics or
    ///         compute capability. On RADV family 1 is compute+transfer, so this is false there even
    ///         though `HasAsyncTransferQueue()` is true: the transfer queue is asynchronous to graphics
    ///         but shares a family with compute.
    bool IsTransferQueueDedicated() const { return m_transferQueueMode == TransferQueueMode::TransferOnlyFamily; }
    /// Returns every queue family the physical device reported, in family-index order.
    /// @return The recorded families, or empty before `CreateDevice`.
    const std::vector<QueueFamilyTopology>& GetQueueFamilyTopology() const { return m_queueFamilyTopology; }
    /// Reports whether `VK_KHR_maintenance10`'s `maintenance10` feature was enabled.
    /// @return True when the device enabled `maintenance10` at `CreateDevice`.
    ///
    /// A transfer queue on a family without graphics capability may not copy depth or stencil image
    /// aspects unless `maintenance10` is enabled (`VUID-vkCmdCopyImageToBuffer-commandBuffer-10216` and
    /// its siblings). When the selected transfer queue is on such a family and the physical device
    /// exposes the extension and feature, `CreateDevice` enables it on the device's own behalf rather
    /// than requiring every host to request it. A device without it keeps its transfer queue for buffer,
    /// colour and compute work; the graph schedules a COPY node that copies a depth/stencil aspect on
    /// the graphics queue instead (see `RenderGraphQueueFamilies`).
    bool IsMaintenance10Enabled() const { return m_bMaintenance10Enabled; }

    /// Returns the index of the queue family selected for graphics.
    /// @return The graphics family index selected by `CreateDevice`.
    uint32_t GetGraphicsQueueFamily() const { return static_cast<uint32_t>(m_queueFamilyIndices.nGraphicsQueueFamily); }
    /// Returns the index of the queue family selected for compute.
    /// @return The compute family index, or `UINT32_MAX` when none was found: the member is `-1` and is
    ///         cast here. Call `IsComputeQueueDedicated` before treating it as an independent family.
    uint32_t GetComputeQueueFamily() const { return static_cast<uint32_t>(m_queueFamilyIndices.nComputeQueueFamily); }
    /// @return True when a compute-capable family exists and differs from the graphics family.
    ///
    /// False covers both "no compute-capable family" (`GetComputeQueueFamily()` is `UINT32_MAX`) and
    /// "compute shares the graphics family". In either case the async-compute path is not exercised; a
    /// run must state that rather than treat it as a failure (AGENTS.md section 8).
    bool IsComputeQueueDedicated() const
    {
        return m_queueFamilyIndices.nComputeQueueFamily >= 0 &&
               m_queueFamilyIndices.nComputeQueueFamily != m_queueFamilyIndices.nGraphicsQueueFamily;
    }
    /// Reports whether the selected physical device supports cooperative matrix.
    /// @return True when the selected physical device exposes `VK_KHR_cooperative_matrix` *and* the
    ///         feature that gates it. Queried at device creation; false before `CreateDevice` runs.
    bool IsCooperativeMatrixSupported() const
    {
        return GetFeatureTierStatus(FeatureTier::CooperativeMatrix).bSupported;
    }

    /// @return The cooperative-matrix property sets - which shapes and component types the device can
    ///         actually compute - or empty when the extension is unsupported **or was not requested**.
    ///
    /// Fetched only for a caller that asked for the extension. Enumerating the sets dereferences a driver
    /// dispatch entry that some driver + validation-layer combinations leave NULL (#72), and that cannot be
    /// probed for safely because the crash *is* the probe. So a renderer that never asks pays nothing, and a
    /// consumer that asks gets the shapes it needs to pick a kernel.
    ///
    /// Read them rather than assuming a shape: the sets differ by device. On this machine AMDVLK advertises
    /// `F16/F16->F32` at 16x16x16 among eleven sets while llvmpipe advertises 8x8x8, so a constant in the
    /// code would be testing the driver rather than the kernel (AGENTS.md section 8).
    const std::vector<VkCooperativeMatrixPropertiesKHR>& GetCooperativeMatrixProperties() const
    {
        return m_vCooperativeMatrixProperties;
    }

    /// Returns the timestamp capabilities recorded at `CreateDevice`.
    ///
    /// The capabilities describe what can be timed on this device's graphics and compute queues, whether
    /// calibrated timestamps were enabled, and whether the two queues share one clock domain. A trace
    /// copies these facts into its scope so a reader can tell which intervals are comparable.
    /// @return The recorded capabilities, or a zeroed struct before `CreateDevice` and after
    ///         `DestroyDevice`.
    const TimestampCapabilities& GetTimestampCapabilities() const { return m_timestampCapabilities; }

    /// Samples calibrated GPU and host timestamps at the same instant.
    ///
    /// Available only when the caller requested `VK_KHR_calibrated_timestamps` or
    /// `VK_EXT_calibrated_timestamps` at `CreateDevice` and the device reports both
    /// `VK_TIME_DOMAIN_DEVICE_KHR` and a host time domain as calibrateable. The device timestamp is in
    /// the same domain and units as `vkCmdWriteTimestamp2`, so a sample can align one execution's GPU
    /// intervals with the host clock.
    /// @param calibration Receives the sample when true is returned; zeroed otherwise.
    /// @return True when a calibrated sample was taken; false when calibrated timestamps are not enabled
    ///         or the driver call failed.
    bool SampleCalibratedTimestamps(TimestampCalibration& calibration) const;

    /// Returns a reference to the stored instance handle.
    /// @return The Vulkan instance, or `VK_NULL_HANDLE` before `Initialize`.
    VkInstance& GetInstance() { return m_instance; }

    /// Overrides the logical-device handle. For test injection; `CreateDevice` is the normal path.
    /// @param device The logical device handle to store, as given; nothing is created or destroyed here.
    void SetDevice(VkDevice device) { m_device = device; }
    /// Overrides the physical-device handle. For test injection; `Initialize` is the normal path.
    /// @param physicalDevice The physical device handle to store, as given; nothing is created or destroyed
    ///        here.
    void SetPhysicalDevice(VkPhysicalDevice physicalDevice) { m_physicalDevice = physicalDevice; }
    /// Overrides the instance handle. For test injection; `Initialize` is the normal path.
    /// @param instance The instance handle to store, as given; nothing is created or destroyed here.
    void SetInstance(VkInstance instance) { m_instance = instance; }

    /// @name Command buffer allocations
    /// Each returns a primary command buffer from the named pool. `CreateCommandPools` must have run.
    /// @note Aborts via `VK_ASSERT` if Vulkan fails to allocate. The matching `Free*` must be called
    ///       before `DestroyCommandPools`; it leaves the handle null on return and ignores a null
    ///       handle.
    ///@{
    /// @return A command buffer from the compute pool.
    VkCommandBuffer AllocateComputeCommandBuffer();
    /// @param[in,out] commandBuffer Buffer to free; left null on return. A null handle is ignored.
    void FreeComputeCommandBuffer(VkCommandBuffer& commandBuffer);
    /// @return A command buffer from the transfer pool (on the selected transfer family).
    VkCommandBuffer AllocateTransferCommandBuffer();
    /// @param[in,out] commandBuffer Buffer to free; left null on return. A null handle is ignored.
    void FreeTransferCommandBuffer(VkCommandBuffer& commandBuffer);

    /// @return A command buffer for resources that live for the process, from the main pool.
    VkCommandBuffer AllocateStaticPrimaryCommandbuffer();

    /// @param[in,out] commandBuffer Buffer to free; left null on return. A null handle is ignored.
    void FreeStaticPrimaryCommandbuffer(VkCommandBuffer& commandBuffer);

    /// @return A per-frame command buffer from the reusable pool.
    VkCommandBuffer AllocateReusablePrimaryCommandbuffer();
    /// @param[in,out] commandBuffer Buffer to free; left null on return. A null handle is ignored.
    void FreeReusablePrimaryCommandbuffer(VkCommandBuffer& commandBuffer);

    /// @return A one-shot command buffer from the transient pool.
    VkCommandBuffer AllocateImmediateCommandBuffer();
    /// @param[in,out] commandBuffer Buffer to free; left null on return. A null handle is ignored.
    void FreeImmediateCommandBuffer(VkCommandBuffer& commandBuffer);
    ///@}

    /// Records `fImmediateGPUTask` into a one-shot command buffer, submits it and waits for completion.
    ///
    /// @param fImmediateGPUTask Callable taking a `VkCommandBuffer`; it records into the buffer the
    ///        helper begins and ends, and must not begin or end that buffer itself.
    /// @note This is synchronous by design: it calls `vkQueueWaitIdle`, so it is for setup/teardown work,
    ///       not per-frame submission. Submission results are not checked here; use `SubmitCommandBuffers`
    ///       when a failure must be reported.
    template <typename Func>
    void ExecuteImmediateCommand(Func fImmediateGPUTask)
    {
        VkCommandBuffer immediateCmdBuf = AllocateImmediateCommandBuffer();

        VkCommandBufferBeginInfo beginInfo = {};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(immediateCmdBuf, &beginInfo);
        fImmediateGPUTask(immediateCmdBuf);
        vkEndCommandBuffer(immediateCmdBuf);

        VkCommandBufferSubmitInfo commandBufferInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        commandBufferInfo.commandBuffer = immediateCmdBuf;
        commandBufferInfo.deviceMask = 0;
        VkSubmitInfo2 submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        submitInfo.commandBufferInfoCount = 1;
        submitInfo.pCommandBufferInfos = &commandBufferInfo;
        vkQueueSubmit2(GetImmediateQueue(), 1, &submitInfo, VK_NULL_HANDLE);
        vkQueueWaitIdle(GetImmediateQueue());  // wait for it to finish

        FreeImmediateCommandBuffer(immediateCmdBuf);
    }

    /// Creates a repeat-addressed, linearly filtered sampler with the engine's defaults.
    /// @return The sampler handle.
    /// @note Aborts via `VK_ASSERT` if `vkCreateSampler` fails.
    VkSampler CreateSampler();

    /// Adds a barrier recorded by `IResourceBarrier::AddToCommandBuffer` to `cmdBuf`.
    /// @param cmdBuf Command buffer being recorded; must be in the recording state.
    /// @param resourceBarrier Barrier implementation to record.
    void AddResourceBarrier(VkCommandBuffer cmdBuf, IResourceBarrier& resourceBarrier);

    /// Submits command buffers with binary semaphores and an optional fence, through sync2.
    ///
    /// @param vCmdBuffers Buffers to submit; may be empty when the submission only chains semaphores.
    /// @param queue Queue to submit on. Must belong to this device.
    /// @param waitSemaphores Binary semaphores to wait on.
    /// @param signalSemaphores Binary semaphores to signal.
    /// @param stageFlags Wait stage per wait semaphore; a missing entry falls back to
    ///        `VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT`.
    /// @param signalFence Optional fence signalled by the submission.
    /// @note Aborts via `VK_ASSERT` if `vkQueueSubmit2` fails. The caller owns every handle.
    void SubmitCommandBuffers(std::vector<VkCommandBuffer>& vCmdBuffers, VkQueue queue,
                              std::vector<VkSemaphore>& waitSemaphores, std::vector<VkSemaphore>& signalSemaphores,
                              std::vector<VkPipelineStageFlags2> stageFlags, VkFence signalFence = VK_NULL_HANDLE);

    /// Submits `vCmdBuffers` on the graphics queue, then waits for that queue to go idle.
    /// @param vCmdBuffers Buffers to submit.
    /// @note Synchronous; aborts via `VK_ASSERT` on submission or wait failure.
    void SubmitCommandBuffersAndWait(std::vector<VkCommandBuffer>& vCmdBuffers);

    /// Returns the device address of `buffer`.
    /// @param buffer Buffer created with `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`.
    /// @return The buffer's device address. A buffer without the usage bit is invalid usage; this
    ///         helper does not verify it.
    VkDeviceAddress GetBufferDeviceAddress(VkBuffer buffer) const;

    /// Queries chained physical-device properties into `property`.
    ///
    /// @param property A property struct with `sType` set; it is chained into a
    ///        `VkPhysicalDeviceProperties2` and overwritten with the device's values.
    /// @note The `sType != 0` check is an `assert`: it catches a programmer error only reachable by
    ///       editing the call site, and a release build's `vkGetPhysicalDeviceProperties2` would reject
    ///       the chain anyway.
    template <typename VkPropertyType>
    void GetPhysicalDeviceProperties(VkPropertyType& property)
    {
        assert(property.sType != 0);
        VkPhysicalDeviceProperties2 property2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, (void*)&property, {}};
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &property2);
    }

    /// Creates a pipeline layout from explicit set layouts and push-constant ranges.
    /// @param descriptorSetLayouts Set layouts the layout is compatible with; may be empty.
    /// @param pushConstantRanges Push-constant ranges exposed to the pipeline; may be empty.
    /// @return The layout. Destroy it with `vkDestroyPipelineLayout` once no pipeline uses it.
    /// @note Aborts via `VK_ASSERT` if `vkCreatePipelineLayout` fails.
    VkPipelineLayout CreatePipelineLayout(const std::vector<VkDescriptorSetLayout>& descriptorSetLayouts,
                                          const std::vector<VkPushConstantRange>& pushConstantRanges);

private:  // Private structures
    enum CommandPools
    {
        MAIN_CMD_POOL,
        IMMEDIATE_CMD_POOL,
        PER_FRAME_CMD_POOL,
        COMPUTE_CMD_POOL,
        TRANSFER_CMD_POOL,
        NUM_CMD_POOLS
    };

    struct HWInfo
    {
        uint32_t m_uVersion = 0;

        std::vector<VkLayerProperties> m_vSupportedLayers;
        std::vector<VkLayerProperties> m_vEnabledLayers;

        std::vector<VkExtensionProperties> m_vSupportedInstanceExtensions;
        // std::vector<VkExtensionProperties> m_vEnabledInstanceExtensions;

        std::vector<VkExtensionProperties> m_vSupportedDeviceExtensions;
        // std::vector<VkExtensionProperties> m_vEnabledDeviceExtensions;

        HWInfo()
        {
            vkEnumerateInstanceVersion(&m_uVersion);
            uint32_t uLayerCount = 0;

            vkEnumerateInstanceLayerProperties(&uLayerCount, nullptr);
            m_vSupportedLayers.resize(uLayerCount);
            vkEnumerateInstanceLayerProperties(&uLayerCount, m_vSupportedLayers.data());

            uint32_t uExtensionCount = 0;
            vkEnumerateInstanceExtensionProperties(nullptr, &uExtensionCount, nullptr);
            m_vSupportedInstanceExtensions.resize(uExtensionCount);
            vkEnumerateInstanceExtensionProperties(nullptr, &uExtensionCount, m_vSupportedInstanceExtensions.data());
        }

        bool IsInstanceExtensionSupported(const char* sInstanceExtensionName)
        {
            return HasInstanceExtension(m_vSupportedInstanceExtensions, sInstanceExtensionName);
        }

        bool IsLayerSupported(const char* sLayerName) { return HasLayer(m_vSupportedLayers, sLayerName); }
    };

private:  // helper functions to create render device
    /// Walk the create-info feature chain and record which pipeline stages it enables.
    ///
    /// @param pFeatureChain The `VkPhysicalDeviceFeatures2` chain `CreateDevice` assembled, or null.
    void RecordEnabledStages(const void* pFeatureChain);
    /// @param sName Instance extension name.
    /// @return True when `Initialize` was asked to enable it.
    bool IsInstanceExtensionEnabled(const char* sName) const;
    void PickPhysicalDevice();
    VkCommandBuffer AllocatePrimaryCommandbuffer(CommandPools pool);
    void FreePrimaryCommandbuffer(VkCommandBuffer& commandBuffer, CommandPools pool);

private:  // Members
    struct QueueFamilyIndice
    {
        int nGraphicsQueueFamily = -1;
        int nPresentQueneFamily = -1;
        int nComputeQueueFamily = -1;
        int nTransferQueueFamily = -1;
        bool isComplete() { return nGraphicsQueueFamily >= 0 && nPresentQueneFamily >= 0 && nComputeQueueFamily >= 0; }
    } m_queueFamilyIndices;

    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_graphicsQueue = VK_NULL_HANDLE;
    VkQueue m_presentQueue = VK_NULL_HANDLE;
    VkQueue m_computeQueue = VK_NULL_HANDLE;
    VkQueue m_transferQueue = VK_NULL_HANDLE;
    /// Selected transfer family and queue index; see `GetTransferQueueMode()`. Always valid after
    /// `CreateDevice` because the graphics fallback is always available.
    uint32_t m_transferQueueFamily = UINT32_MAX;
    uint32_t m_transferQueueIndex = 0;
    TransferQueueMode m_transferQueueMode = TransferQueueMode::GraphicsFallback;
    /// Every queue family reported by the physical device at the last successful `CreateDevice`.
    std::vector<QueueFamilyTopology> m_queueFamilyTopology;
    VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
    /// Name of the device this process first picked. A re-created instance re-finds it by name, so a
    /// re-initialisation cannot silently move to a different device mid-process (#141).
    std::string m_pinnedPhysicalDeviceName;
    /// The name picked on this object's first `PickPhysicalDevice`, kept for the fallback warning:
    /// `m_pinnedPhysicalDeviceName` is re-pinned to the fallback device, and the warning must name the
    /// device the process actually started on (#386).
    std::string m_initialPhysicalDeviceName;

    std::array<VkCommandPool, NUM_CMD_POOLS> m_aCommandPools;

    /// The instance layers and extensions this device was asked for, kept as owned strings so a host's
    /// temporary list cannot dangle. `m_bIsValidationLayerEnabled` is derived once, at `Initialize`.
    std::vector<std::string> m_vInstanceLayers;
    std::vector<std::string> m_vInstanceExtensions;
    bool m_bIsValidationLayerEnabled = false;

    /// Installed only when the host calls `InitializeDebugMessenger`; the device never creates one itself.
    DebugUtilsMessenger m_debugMessenger;

    std::vector<VkCooperativeMatrixPropertiesKHR> m_vCooperativeMatrixProperties;
    /// Owned by the device rather than by a caller, because it must outlive `vkCreateDevice`, and chained
    /// only when the caller requests the extension - the renderer does not use cooperative matrix and must
    /// not start requiring it (AGENTS.md section 3: verify, never enable blindly).
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR m_cooperativeMatrixFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    /// Stage bits the assembled feature chain enables; see `EnabledPipelineStages()`.
    VkPipelineStageFlags2 m_enabledStages = ~static_cast<VkPipelineStageFlags2>(0);

    /// Descriptor-heap support, queried at device creation whether or not the caller requests it, so the
    /// `[test device]` line can record an unsupported row instead of leaving it implied. The feature
    /// structs are owned by the device because they must outlive `vkCreateDevice`, and they are appended
    /// to the chain only when the caller requested both extensions.
    bool m_bDescriptorHeapSupported = false;
    bool m_bDescriptorHeapEnabled = false;
    bool m_bShaderUntypedPointersSupported = false;
    bool m_bShaderUntypedPointersEnabled = false;
    /// Set when the heap path enabled `shaderStorageBufferArrayNonUniformIndexing`; queried by
    /// `IsShaderStorageBufferArrayNonUniformIndexingEnabled` and recorded in the capacity line.
    bool m_bShaderStorageBufferArrayNonUniformIndexingEnabled = false;
    /// #385: whether `CreateDevice` enabled `VK_EXT_custom_border_color`'s `customBorderColors`
    /// feature; see `IsCustomBorderColorEnabled()` and `GetMaxCustomBorderColorSamplers()`.
    bool m_bCustomBorderColorEnabled = false;
    /// Custom-border limits queried at device creation when the extension is exposed.
    VkPhysicalDeviceCustomBorderColorPropertiesEXT m_customBorderColorProperties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
    /// True when the non-graphics transfer queue required `VK_KHR_maintenance10` and the device enabled
    /// its `maintenance10` feature; see `IsMaintenance10Enabled()`.
    bool m_bMaintenance10Enabled = false;
    /// Device-owned maintenance10 feature struct, chained when the device enables it for a non-graphics
    /// transfer queue.
    VkPhysicalDeviceMaintenance10FeaturesKHR m_maintenance10Features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_10_FEATURES_KHR};

    /// Optional core rasterization features enabled when the physical device reports them. The graph
    /// validates `PSODesc` declarations against these at Build, so a declaration that needs a feature the
    /// device did not enable is a named error rather than a pipeline-creation VUID.
    bool m_bDepthClampEnabled = false;
    bool m_bFillModeNonSolidEnabled = false;
    bool m_bSampleRateShadingEnabled = false;
    bool m_bIndependentBlendEnabled = false;
    bool m_bLogicOpEnabled = false;
    bool m_bDualSrcBlendEnabled = false;
    bool m_bDepthBiasClampEnabled = false;
    bool m_bDepthBoundsEnabled = false;
    /// Core 1.2 depth/stencil resolve capabilities queried at device creation; there is no feature bit to
    /// enable, only the resolve modes the selected device supports (VUIDs 06102-06105).
    VkPhysicalDeviceDepthStencilResolveProperties m_depthStencilResolveProperties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES};
    /// VK_EXT_sample_locations state (M13c, #405): the extension is properties-only, so the request is the
    /// enablement and there is no feature struct to append. Supported and enabled are separate because a
    /// device can expose the extension without the caller requesting it.
    bool m_bSampleLocationsSupported = false;
    bool m_bSampleLocationsEnabled = false;
    /// The capabilities of the extension, queried at device creation when the extension is exposed.
    VkPhysicalDeviceSampleLocationsPropertiesEXT m_sampleLocationProperties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
    /// Per-count maximum sample-location grids from vkGetPhysicalDeviceMultisamplePropertiesEXT, queried
    /// for every sample count (1..64) at device creation; the index is the bit position of the count.
    std::array<VkExtent2D, 7> m_sampleLocationMaxGridSizes{};
    /// Optional feature tiers: supported bits are queried at device creation whether or not the caller
    /// requests the extension; enabled bits are set when the requested extension/feature is enabled. The
    /// array is the single source for every tier query and tier-based stage/validation decision.
    std::array<FeatureTierStatus, static_cast<size_t>(FeatureTier::COUNT)> m_featureTiers{};
    /// Mesh-shader limits queried at device creation when the extension is exposed.
    VkPhysicalDeviceMeshShaderPropertiesEXT m_meshShaderProperties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT};
    /// Device-owned mesh feature struct, appended when `VK_EXT_mesh_shader` is requested.
    VkPhysicalDeviceMeshShaderFeaturesEXT m_meshShaderFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
    /// Device-owned vertex-input dynamic-state feature struct, appended when
    /// `VK_EXT_vertex_input_dynamic_state` is requested.
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT m_vertexInputDynamicStateFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    /// Device-owned acceleration-structure feature struct, appended when
    /// `VK_KHR_acceleration_structure` is requested.
    VkPhysicalDeviceAccelerationStructureFeaturesKHR m_accelerationStructureFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    /// Device-owned ray-query feature struct, appended when `VK_KHR_ray_query` is requested.
    VkPhysicalDeviceRayQueryFeaturesKHR m_rayQueryFeatures{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    /// Device-owned ray-tracing pipeline feature struct, appended when
    /// `VK_KHR_ray_tracing_pipeline` is requested.
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR m_rayTracingPipelineFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
    VkPhysicalDeviceDescriptorHeapPropertiesEXT m_descriptorHeapProperties{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT};
    VkPhysicalDeviceDescriptorHeapFeaturesEXT m_descriptorHeapFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_FEATURES_EXT};
    VkPhysicalDeviceShaderUntypedPointersFeaturesKHR m_shaderUntypedPointersFeatures{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_UNTYPED_POINTERS_FEATURES_KHR};

    /// Timestamp capabilities recorded by `CreateDevice`; see `GetTimestampCapabilities`.
    TimestampCapabilities m_timestampCapabilities;
    /// Resolved calibrated-timestamp entry point; null unless the caller requested one of the extensions.
    PFN_vkGetCalibratedTimestampsKHR m_pfnGetCalibratedTimestamps = nullptr;
    /// Host time domain sampled alongside `VK_TIME_DOMAIN_DEVICE_KHR`, when one is calibrateable.
    VkTimeDomainKHR m_calibrationHostDomain = VK_TIME_DOMAIN_MAX_ENUM_KHR;
    /// True when `m_calibrationHostDomain` names a usable host time domain.
    bool m_bCalibrationHostDomainValid = false;

    /// The loader's supported instance version, recorded by `Initialize`.
    uint32_t m_uInstanceVersion = 0;

protected:
    VkInstance m_instance = VK_NULL_HANDLE;
};
}  // namespace Muyo
