#pragma once
/// @file
/// @brief `InitializeDeviceWithValidation`: the validation-layer opt-in for hosts that link `muyo_debug`
///        (debug support).

#include <vector>

namespace Muyo
{
class VkRenderDevice;

/// Initializes a device with the validation layer and debug messenger - the opt-in for a `muyo_debug` host.
///
/// Validation enablement is host policy, not device behaviour (#58): `VkRenderDevice::Initialize`
/// appends neither `VK_LAYER_KHRONOS_validation` nor `VK_EXT_debug_utils`, and creates no messenger.
/// The in-tree device test host calls the underlying `VkRenderDevice` methods directly - `Initialize` with
/// `GetValidationExtensionName()`/`GetValidationLayerName()`, then `InitializeDebugMessenger()` - and the
/// installed-package route in `docs/RenderDevice.md` uses the same calls.
///
/// The messenger is destroyed by `VkRenderDevice::Unintialize`, so no matching teardown call is needed.
///
/// @param pDevice Device to initialize. Must be non-null and not already initialized.
/// @param vInstanceExtensions Extensions the host needs; `VK_EXT_DEBUG_UTILS_EXTENSION_NAME` is appended
///        unless it is already present.
/// @throws std::invalid_argument if `pDevice` is null; std::runtime_error if the validation layer or an
///         instance extension is unavailable, the loader is older than Vulkan 1.4, or no physical device
///         is found.
void InitializeDeviceWithValidation(VkRenderDevice* pDevice, const std::vector<const char*>& vInstanceExtensions);
}  // namespace Muyo
