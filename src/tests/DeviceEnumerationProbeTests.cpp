// A standalone probe for #157: the development machine's console-reporter run lost the pinned NVIDIA
// device from `VkRenderDevice::PickPhysicalDevice`'s enumeration mid-suite, and every fixture after that
// point ran on llvmpipe while the one-shot `[test device]` line still claimed the GPU. The reported data
// could not tell whether the drop is stateful per instance (a loader/driver defect) or a side effect of
// stdout/stderr ordering, so this probe re-creates the instance N times in one process and prints the
// full enumerated device list each round.
//
// It is a `[Tooling]` case in `rg_tests`, not part of the device-free `tests` suite, because it creates a
// Vulkan instance. Run it on a machine that has a second physical device to settle the loader/ICD drop:
//
//   ./build/rg_tests "[Tooling]"
//   MUYO_ENUMERATION_PROBE_ROUNDS=200 ./build/rg_tests "[Tooling]"
//
// The instance shape follows the validated test host that exhibited the fallback (validation layer, debug
// utils, and the headless-surface pair when the loader offers it), each round reusing one `VkRenderDevice`
// so the #141 pin-and-warn path is exercised too. On a stable host every round prints the same device set
// and the case passes; a round whose set differs is printed and reported as a failure, naming the missing
// and added devices.

#include <catch2/catch_test_macros.hpp>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "Debug.h"
#include "DeviceEvidence.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;

constexpr uint32_t kDefaultProbeRounds = 32;

/// Reads an environment variable portably.
///
/// MSVC flags `std::getenv` with C4996 ("This function or variable may be unsafe") and this target treats
/// C4996 as an error, so an MSVC build uses the CRT's `_dupenv_s` instead. Keeping the lookup in one
/// helper leaves `ProbeRounds` with the same behaviour on every platform.
/// @param name Environment variable name.
/// @return The variable's value, or an empty optional when it is unset.
std::optional<std::string> EnvironmentValue(const char* name)
{
#if defined(_MSC_VER)
    char* value = nullptr;
    if (_dupenv_s(&value, nullptr, name) != 0 || value == nullptr)
    {
        return std::nullopt;
    }
    std::string result(value);
    std::free(value);
    return result;
#else
    if (const char* value = std::getenv(name))
    {
        return std::string(value);
    }
    return std::nullopt;
#endif
}

/// Reads the round count from `MUYO_ENUMERATION_PROBE_ROUNDS`, or the default when unset or malformed.
/// @return The number of instance re-creations to run; always at least 2.
uint32_t ProbeRounds()
{
    const std::optional<std::string> sValue = EnvironmentValue("MUYO_ENUMERATION_PROBE_ROUNDS");
    if (!sValue || sValue->empty())
    {
        return kDefaultProbeRounds;
    }

    uint32_t rounds = 0;
    const auto parsed = std::from_chars(sValue->data(), sValue->data() + sValue->size(), rounds);
    if (parsed.ec != std::errc{} || parsed.ptr != sValue->data() + sValue->size() || rounds < 2)
    {
        std::cerr << "[enumeration probe] ignoring MUYO_ENUMERATION_PROBE_ROUNDS='" << *sValue
                  << "' (needs an integer >= 2); using " << kDefaultProbeRounds << std::endl;
        return kDefaultProbeRounds;
    }
    return rounds;
}

/// @param names Device names to render.
/// @return The names as a comma-separated list of single-quoted entries (empty for no names).
std::string FormatNames(const std::vector<std::string>& names)
{
    std::string text;
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        if (i != 0)
        {
            text += ", ";
        }
        text += "'" + names[i] + "'";
    }
    return text;
}

/// @param values Strings to render.
/// @return The strings as a comma-separated list (empty for no values).
std::string FormatStrings(const std::vector<const char*>& values)
{
    std::string text;
    for (std::size_t i = 0; i < values.size(); ++i)
    {
        if (i != 0)
        {
            text += ", ";
        }
        text += values[i];
    }
    return text;
}

/// @return The instance extensions the loader reports.
std::vector<VkExtensionProperties> SupportedInstanceExtensions()
{
    uint32_t count = 0;
    VK_ASSERT(vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr));
    std::vector<VkExtensionProperties> extensions(count);
    if (count > 0)
    {
        VK_ASSERT(vkEnumerateInstanceExtensionProperties(nullptr, &count, extensions.data()));
        extensions.resize(count);
    }
    return extensions;
}

/// The instance shape each round uses, mirroring the validated test host that exhibited #157.
struct ProbeShape
{
    std::vector<const char*> extensions;
    std::vector<const char*> layers;
    bool bHeadlessSurface = false;
};

/// @return The instance shape for the probe: validation plus the test host's instance extensions where
///         the loader reports them.
ProbeShape BuildProbeShape()
{
    ProbeShape shape;
    const std::vector<VkExtensionProperties> supported = SupportedInstanceExtensions();

    shape.layers.push_back(GetValidationLayerName());
    shape.extensions.push_back(GetValidationExtensionName());
    if (HasInstanceExtension(supported, VK_KHR_SURFACE_EXTENSION_NAME) &&
        HasInstanceExtension(supported, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
    {
        shape.extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        shape.extensions.push_back(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME);
        shape.bHeadlessSurface = true;
    }
    return shape;
}

/// Creates a headless surface the way the full test host did per fixture. The probe never creates a
/// logical device, so the surface is not used for present or device selection; it exists so the round's
/// driver/loader churn matches the host that exhibited the drop as closely as an instance-level probe can.
/// @param instance Instance with `VK_KHR_surface` and `VK_EXT_headless_surface` enabled.
/// @return The created surface.
VkSurfaceKHR CreateHeadlessSurface(VkInstance instance)
{
    const auto pfnCreateHeadlessSurface =
        reinterpret_cast<PFN_vkCreateHeadlessSurfaceEXT>(vkGetInstanceProcAddr(instance, "vkCreateHeadlessSurfaceEXT"));
    if (pfnCreateHeadlessSurface == nullptr)
    {
        FatalError("VK_EXT_headless_surface is enabled but vkCreateHeadlessSurfaceEXT is not available");
    }
    VkHeadlessSurfaceCreateInfoEXT createInfo{VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VK_ASSERT(pfnCreateHeadlessSurface(instance, &createInfo, nullptr, &surface));
    return surface;
}

/// @param instance Instance to enumerate on.
/// @return The enumerated physical-device names, in enumeration order.
std::vector<std::string> EnumerateDeviceNames(VkInstance instance)
{
    std::vector<VkPhysicalDevice> devices;
    // A preceding count/query pair can see the count change between calls; retry on VK_INCOMPLETE instead
    // of treating a transient count mismatch as a device-set change.
    for (uint32_t attempt = 0; attempt < 8; ++attempt)
    {
        uint32_t count = 0;
        VK_ASSERT(vkEnumeratePhysicalDevices(instance, &count, nullptr));
        devices.resize(count);
        if (count == 0)
        {
            return {};
        }
        const VkResult result = vkEnumeratePhysicalDevices(instance, &count, devices.data());
        devices.resize(count);
        if (result == VK_SUCCESS)
        {
            break;
        }
        if (result != VK_INCOMPLETE)
        {
            VK_ASSERT(result);
        }
    }

    std::vector<std::string> names;
    names.reserve(devices.size());
    for (VkPhysicalDevice device : devices)
    {
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(device, &properties);
        names.emplace_back(properties.deviceName);
    }
    return names;
}

/// @param change A non-empty round change.
/// @return The change rendered for the `SET CHANGED` diagnostic line.
std::string DescribeChange(const TestSupport::DeviceSetChange& change)
{
    std::string text = "missing=[" + FormatNames(change.missing) + "], added=[" + FormatNames(change.added) +
                       "], selected='" + change.selectedDeviceName + "' (baseline selected='" +
                       change.baselineSelectedDeviceName + "')";
    return text;
}
}  // namespace

TEST_CASE("Tooling: re-creating the instance keeps the enumerated physical-device set stable (#157)",
          "[Tooling][DeviceEnumeration]")
{
    const uint32_t rounds = ProbeRounds();
    REQUIRE(rounds >= 2);

    const ProbeShape shape = BuildProbeShape();
    std::cerr << "[enumeration probe] shape: layers=[" << FormatStrings(shape.layers) << "], extensions=["
              << FormatStrings(shape.extensions) << "], headless-surface=" << (shape.bHeadlessSurface ? "yes" : "no")
              << ", rounds=" << rounds << std::endl;

    VkRenderDevice probeDevice;
    TestSupport::DeviceEnumerationSnapshot baseline;
    std::string failure;
    uint32_t changedRoundCount = 0;
    uint32_t completedRounds = 0;
    std::string previousChange;
    uint32_t firstChangeRound = 0;

    for (uint32_t round = 1; round <= rounds; ++round)
    {
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        TestSupport::DeviceEnumerationSnapshot snapshot;
        try
        {
            probeDevice.Initialize(shape.extensions, shape.layers);
            probeDevice.InitializeDebugMessenger();
            if (shape.bHeadlessSurface)
            {
                surface = CreateHeadlessSurface(probeDevice.GetInstance());
            }
            snapshot.deviceNames = EnumerateDeviceNames(probeDevice.GetInstance());
            snapshot.selectedDeviceName = probeDevice.GetPhysicalDeviceName();
            if (surface != VK_NULL_HANDLE)
            {
                vkDestroySurfaceKHR(probeDevice.GetInstance(), surface, nullptr);
                surface = VK_NULL_HANDLE;
            }
            probeDevice.Unintialize();
        }
        catch (const std::exception& error)
        {
            if (surface != VK_NULL_HANDLE)
            {
                vkDestroySurfaceKHR(probeDevice.GetInstance(), surface, nullptr);
            }
            if (probeDevice.GetInstance() != VK_NULL_HANDLE)
            {
                probeDevice.Unintialize();
            }
            std::cerr << "[enumeration probe] round " << round << "/" << rounds << " FAILED: " << error.what()
                      << std::endl;
            failure = "round " + std::to_string(round) + ": " + error.what();
            break;
        }

        ++completedRounds;
        std::cerr << "[enumeration probe] round " << round << "/" << rounds << ": " << snapshot.deviceNames.size()
                  << " device(s) [" << FormatNames(snapshot.deviceNames) << "], selected='"
                  << snapshot.selectedDeviceName << "'" << std::endl;

        if (round == 1)
        {
            baseline = snapshot;
            continue;
        }

        const TestSupport::DeviceSetChange change = TestSupport::CompareDeviceEnumeration(baseline, snapshot);
        if (change.IsEmpty())
        {
            previousChange.clear();
            continue;
        }

        ++changedRoundCount;
        if (firstChangeRound == 0)
        {
            firstChangeRound = round;
        }
        const std::string changeText = DescribeChange(change);
        // A persistent drop would otherwise repeat the same diagnostic on every remaining round; the
        // per-round list already records each round's state, so print the SET CHANGED line when the
        // departure from round 1 is new or has changed.
        if (previousChange.empty() || changeText != previousChange)
        {
            std::cerr << "[enumeration probe] round " << round << "/" << rounds
                      << " SET CHANGED vs round 1: " << changeText << std::endl;
            previousChange = changeText;
        }
    }

    if (!failure.empty())
    {
        std::cerr << "[enumeration probe] could not complete: " << failure << std::endl;
        FAIL("the enumeration probe failed before completing its rounds: " << failure);
    }

    REQUIRE(!baseline.deviceNames.empty());
    std::cerr << "[enumeration probe] ";
    if (changedRoundCount == 0)
    {
        std::cerr << "stable across " << completedRounds << " round(s): devices=[" << FormatNames(baseline.deviceNames)
                  << "], selected='" << baseline.selectedDeviceName << "'" << std::endl;
    }
    else
    {
        std::cerr << "SET CHANGED in " << changedRoundCount << " of " << (completedRounds - 1)
                  << " comparison round(s); first at round " << firstChangeRound << ", see the SET CHANGED lines above"
                  << std::endl;
    }

    INFO("device set changed in " << changedRoundCount << " round(s); see the [enumeration probe] lines above");
    CHECK(changedRoundCount == 0);
}
