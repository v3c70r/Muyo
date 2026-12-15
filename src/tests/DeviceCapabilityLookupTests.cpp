// Device capability lookups without a Vulkan device (#321, restored from the moved
// `DeviceCapabilityTests.cpp`).
//
// These cases run in the device-free `tests` binary: the extension and layer lookups are pure functions
// over synthetic lists, and the Initialize guard tests throw before an instance exists. They are the
// device-independent half of the claim; the device cases live in `DeviceCapabilityTests.cpp` in
// `rg_tests`.

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstring>
#include <string>
#include <vector>

#include "VkRenderDevice.h"

namespace
{
/// Copy a name into a fixed Vulkan name array, truncating at `N - 1` and always terminating.
///
/// `strncpy` is deprecated by MSVC's secure-CRT rules, and this project turns C4996 into an error
/// (`muyo_enable_deprecation_errors`), so the bounded copy is explicit here instead. The destination
/// array is value-initialised by every caller, so the bytes past the terminator stay zero.
template <size_t N>
void CopyName(char (&destination)[N], const char* sName)
{
    const size_t nLength = std::min(std::strlen(sName), N - 1);
    std::memcpy(destination, sName, nLength);
    destination[nLength] = '\0';
}

VkExtensionProperties MakeExtension(const char* sName)
{
    VkExtensionProperties properties{};
    CopyName(properties.extensionName, sName);
    return properties;
}

VkLayerProperties MakeLayer(const char* sName)
{
    VkLayerProperties properties{};
    // layerName is sized by the extension-name constant.
    CopyName(properties.layerName, sName);
    return properties;
}
}  // namespace

TEST_CASE("VkRenderDevice: an unavailable layer or instance extension fails at Initialize", "[RenderDevice]")
{
    // #35 and #30. These guards were plain asserts, so a release build skipped them, carried on to
    // vkCreateInstance with the request still in the list, and failed there with nothing naming what
    // caused it. The message naming the offending string is the whole point of the check: "Vulkan
    // initialization failed" is a worse diagnostic than "you asked for VK_LAYER_does_not_exist".
    //
    // Device-independent: the names below exist on no machine, and the guards consult the same
    // instance-level lists on every one, so this does not depend on the GPU or the loader present.
    Muyo::VkRenderDevice device;
    CHECK_THROWS_WITH(device.Initialize({}, {"VK_LAYER_does_not_exist"}),
                      Catch::Matchers::ContainsSubstring("VK_LAYER_does_not_exist"));
    // Throwing before touching Vulkan is what makes it safe to retry on the same object.
    CHECK_THROWS_WITH(device.Initialize({"VK_EXT_instance_does_not_exist"}, {}),
                      Catch::Matchers::ContainsSubstring("VK_EXT_instance_does_not_exist"));
}

TEST_CASE("VkRenderDevice: capability lookups match names exactly", "[RenderDevice]")
{
    // Both lookups tested `strcmp(...)` directly, which is true when the strings *differ*, so they
    // returned true for essentially any name once the list was non-empty. The asserts guarding
    // VkRenderDevice::Initialize could therefore never fire, and a wrong answer looked identical to
    // a right one. Only the negative case below catches that, which is why these run against a
    // synthetic list rather than through a device: the device cannot express "this name is absent".
    const std::vector<VkExtensionProperties> extensions = {MakeExtension("VK_KHR_swapchain"),
                                                           MakeExtension("VK_EXT_headless_surface")};
    CHECK(Muyo::HasInstanceExtension(extensions, "VK_KHR_swapchain"));
    CHECK(Muyo::HasInstanceExtension(extensions, "VK_EXT_headless_surface"));
    CHECK_FALSE(Muyo::HasInstanceExtension(extensions, "VK_KHR_does_not_exist"));
    CHECK_FALSE(Muyo::HasInstanceExtension({}, "VK_KHR_swapchain"));

    const std::vector<VkLayerProperties> layers = {MakeLayer("VK_LAYER_KHRONOS_validation")};
    CHECK(Muyo::HasLayer(layers, "VK_LAYER_KHRONOS_validation"));
    CHECK_FALSE(Muyo::HasLayer(layers, "VK_LAYER_does_not_exist"));
    CHECK_FALSE(Muyo::HasLayer({}, "VK_LAYER_KHRONOS_validation"));
}

TEST_CASE("VkRenderDevice: requested device extensions are resolved against what the device reports", "[RenderDevice]")
{
    // Device extensions were enabled without being looked up at all: a name the device does not report
    // reached vkCreateDevice and came back as VK_ERROR_EXTENSION_NOT_PRESENT, naming neither the extension
    // nor the device. Both branches are exercised here rather than on hardware, because the machine that
    // lacks a given extension is not the machine that has it.
    const std::vector<VkExtensionProperties> extensions = {MakeExtension("VK_KHR_swapchain"),
                                                           MakeExtension("VK_KHR_cooperative_matrix")};

    CHECK(Muyo::HasDeviceExtension(extensions, "VK_KHR_swapchain"));
    CHECK(Muyo::HasDeviceExtension(extensions, "VK_KHR_cooperative_matrix"));
    CHECK_FALSE(Muyo::HasDeviceExtension(extensions, "VK_KHR_does_not_exist"));
    CHECK_FALSE(Muyo::HasDeviceExtension({}, "VK_KHR_swapchain"));
    CHECK_FALSE(Muyo::HasDeviceExtension(extensions, nullptr));

    CHECK(Muyo::FindUnsupportedDeviceExtension({"VK_KHR_swapchain"}, extensions) == nullptr);
    CHECK(Muyo::FindUnsupportedDeviceExtension({}, extensions) == nullptr);
    // The first missing one is named, which is what the throw in CreateDevice reports.
    CHECK(std::string(Muyo::FindUnsupportedDeviceExtension({"VK_KHR_swapchain", "VK_EXT_missing"}, extensions)) ==
          "VK_EXT_missing");
    CHECK(std::string(Muyo::FindUnsupportedDeviceExtension({"VK_EXT_missing", "VK_KHR_swapchain"}, extensions)) ==
          "VK_EXT_missing");
}
