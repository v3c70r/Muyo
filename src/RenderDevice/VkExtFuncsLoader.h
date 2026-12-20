/// @file
/// @brief The `VkExt` entry points for acceleration structures, ray tracing, mesh shaders,
///        `VK_EXT_vertex_input_dynamic_state`, `VK_EXT_descriptor_heap` and
///        `VK_EXT_custom_border_color`, and the functions that resolve them (device layer).
#pragma once

#include <vulkan/vulkan.h>

namespace Muyo
{
/// Extension entry points used by the engine.
///
/// Instance-level commands are resolved with `vkGetInstanceProcAddr` and device-level commands with
/// `vkGetDeviceProcAddr`; the split matters because a loader may return a non-null instance trampoline
/// for a device command that is not available on the selected device, and because the heap extension's
/// device commands are what B0 has to prove. `LoadDeviceFunctions` is called from
/// `VkRenderDevice::CreateDevice` after `vkCreateDevice`. Every pointer is null until one of the two load
/// functions resolves it.
class VkExt
{
public:
    static PFN_vkCreateAccelerationStructureKHR vkCreateAccelerationStructureKHR;
    ///< Resolves `vkCreateAccelerationStructureKHR` (`VK_KHR_acceleration_structure`).
    static PFN_vkDestroyAccelerationStructureKHR vkDestroyAccelerationStructureKHR;
    ///< Resolves `vkDestroyAccelerationStructureKHR` (`VK_KHR_acceleration_structure`).
    static PFN_vkCmdBuildAccelerationStructuresKHR vkCmdBuildAccelerationStructuresKHR;
    ///< Resolves `vkCmdBuildAccelerationStructuresKHR` (`VK_KHR_acceleration_structure`).
    static PFN_vkCmdWriteAccelerationStructuresPropertiesKHR vkCmdWriteAccelerationStructuresPropertiesKHR;
    ///< Resolves `vkCmdWriteAccelerationStructuresPropertiesKHR` (`VK_KHR_acceleration_structure`).
    static PFN_vkGetAccelerationStructureBuildSizesKHR vkGetAccelerationStructureBuildSizesKHR;
    ///< Resolves `vkGetAccelerationStructureBuildSizesKHR` (`VK_KHR_acceleration_structure`).
    static PFN_vkCmdCopyAccelerationStructureKHR vkCmdCopyAccelerationStructureKHR;
    ///< Resolves `vkCmdCopyAccelerationStructureKHR` (`VK_KHR_acceleration_structure`).
    static PFN_vkGetAccelerationStructureDeviceAddressKHR vkGetAccelerationStructureDeviceAddressKHR;
    ///< Resolves `vkGetAccelerationStructureDeviceAddressKHR` (`VK_KHR_acceleration_structure`).
    static PFN_vkCreateRayTracingPipelinesKHR vkCreateRayTracingPipelinesKHR;
    ///< Resolves `vkCreateRayTracingPipelinesKHR` (`VK_KHR_ray_tracing_pipeline`).
    static PFN_vkGetRayTracingShaderGroupHandlesKHR vkGetRayTracingShaderGroupHandlesKHR;
    ///< Resolves `vkGetRayTracingShaderGroupHandlesKHR` (`VK_KHR_ray_tracing_pipeline`).
    static PFN_vkCmdTraceRaysKHR vkCmdTraceRaysKHR;
    ///< Resolves `vkCmdTraceRaysKHR` (`VK_KHR_ray_tracing_pipeline`).
    static PFN_vkCmdPipelineBarrier2KHR vkCmdPipelineBarrier2KHR;
    ///< Resolves `vkCmdPipelineBarrier2KHR` (`VK_KHR_synchronization2`, core in Vulkan 1.3).
    static PFN_vkCmdDrawMeshTasksEXT vkCmdDrawMeshTasksEXT;
    ///< Resolves `vkCmdDrawMeshTasksEXT` (`VK_EXT_mesh_shader`).
    static PFN_vkCmdDrawMeshTasksIndirectEXT vkCmdDrawMeshTasksIndirectEXT;
    ///< Resolves `vkCmdDrawMeshTasksIndirectEXT` (`VK_EXT_mesh_shader`).
    static PFN_vkCmdDrawMeshTasksIndirectCountEXT vkCmdDrawMeshTasksIndirectCountEXT;
    ///< Resolves `vkCmdDrawMeshTasksIndirectCountEXT` (`VK_EXT_mesh_shader`).
    static PFN_vkCmdSetVertexInputEXT vkCmdSetVertexInputEXT;
    ///< Resolves `vkCmdSetVertexInputEXT` (`VK_EXT_vertex_input_dynamic_state`).

    // VK_EXT_descriptor_heap. The physical-device query is instance-level; the rest are device-level.
    static PFN_vkGetPhysicalDeviceDescriptorSizeEXT vkGetPhysicalDeviceDescriptorSizeEXT;
    ///< Resolves `vkGetPhysicalDeviceDescriptorSizeEXT` (`VK_EXT_descriptor_heap`, an instance-level command).
    static PFN_vkWriteResourceDescriptorsEXT vkWriteResourceDescriptorsEXT;
    ///< Resolves `vkWriteResourceDescriptorsEXT` (`VK_EXT_descriptor_heap`).
    static PFN_vkWriteSamplerDescriptorsEXT vkWriteSamplerDescriptorsEXT;
    ///< Resolves `vkWriteSamplerDescriptorsEXT` (`VK_EXT_descriptor_heap`).
    static PFN_vkCmdBindResourceHeapEXT vkCmdBindResourceHeapEXT;
    ///< Resolves `vkCmdBindResourceHeapEXT` (`VK_EXT_descriptor_heap`).
    static PFN_vkCmdBindSamplerHeapEXT vkCmdBindSamplerHeapEXT;
    ///< Resolves `vkCmdBindSamplerHeapEXT` (`VK_EXT_descriptor_heap`).
    static PFN_vkCmdPushDataEXT vkCmdPushDataEXT;
    ///< Resolves `vkCmdPushDataEXT` (`VK_EXT_descriptor_heap`).
    // VK_EXT_custom_border_color (B1a sampler lifecycle).
    static PFN_vkRegisterCustomBorderColorEXT vkRegisterCustomBorderColorEXT;
    ///< Resolves `vkRegisterCustomBorderColorEXT` (`VK_EXT_custom_border_color`).
    static PFN_vkUnregisterCustomBorderColorEXT vkUnregisterCustomBorderColorEXT;
    ///< Resolves `vkUnregisterCustomBorderColorEXT` (`VK_EXT_custom_border_color`).

    static bool bExtensionLoaded;
    ///< True once `LoadInstanceFunctions` has run at least once; it does not mean every entry point resolved.

    /// Resolve the instance-level extension entry points.
    ///
    /// May be called more than once (a test host re-creates the instance per fixture); the most recent
    /// instance wins. `bExtensionLoaded` records that the call succeeded at least once.
    /// @param instance Instance passed to `vkGetInstanceProcAddr`. Borrowed for the call.
    static void LoadInstanceFunctions(VkInstance instance);

    /// Resolve the device-level extension entry points for `device`.
    ///
    /// Called by `VkRenderDevice::CreateDevice` so callers do not have to know which commands are device
    /// commands. Pointers stay null when the extension is not supported; callers check the feature bit
    /// before using them.
    /// @param device Logical device passed to `vkGetDeviceProcAddr`. Borrowed for the call.
    static void LoadDeviceFunctions(VkDevice device);
};

}  // namespace Muyo
