// Device-free DescriptorHeapService contracts (#351, #352).
//
// These run in the `tests` binary: neither case creates a Vulkan instance, a device or a heap. A
// default-constructed service must reject every entry point by name instead of touching a zero region
// stride, and a configuration the service cannot honour must be rejected rather than silently clamped.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <stdexcept>
#include <string>

#include "DescriptorHeapService.h"
#include "VkRenderDevice.h"

namespace
{
using Catch::Matchers::ContainsSubstring;
}  // namespace

TEST_CASE("DescriptorHeapService: a default-constructed service rejects slot lookups by name",
          "[DescriptorHeapService][DeviceFree]")
{
    // Before Initialize every region stride is zero. IndexOf used to divide the region offset by that
    // stride, which is integer division by zero (SIGFPE on x86) rather than the named error the rest
    // of the service reports (#351).
    Muyo::DescriptorHeapService service;
    CHECK_FALSE(service.IsInitialized());
    CHECK(service.GetInFlightCount() == 0);

    Muyo::DescriptorSlot slot;
    slot.index = 3;
    slot.region = 1;
    CHECK_THROWS_WITH(service.IndexOf(slot), ContainsSubstring("DescriptorHeapService: not initialized"));

    // `Release` is the other entry point that reaches the same offset / stride division through
    // `ReleaseStaticSlot`; a static slot must fail the same way instead of dividing by zero.
    slot.bRing = false;
    CHECK_THROWS_WITH(service.Release(slot), ContainsSubstring("DescriptorHeapService: not initialized"));
}

TEST_CASE("DescriptorHeapService: Initialize rejects inFlightCount 0 naming the field",
          "[DescriptorHeapService][DeviceFree]")
{
    // A real (uninitialized) VkRenderDevice is enough: the configuration check runs before any device or
    // Vulkan call, so this stays a device-free case. Before #352 the service clamped 0 to 1 while its
    // parameter promised "must be at least 1".
    Muyo::VkRenderDevice device;
    Muyo::DescriptorHeapService service;
    Muyo::DescriptorHeapService::Config config;
    config.inFlightCount = 0;

    CHECK_THROWS_WITH(service.Initialize(&device, config),
                      ContainsSubstring("inFlightCount") && ContainsSubstring("at least 1"));
    CHECK_FALSE(service.IsInitialized());
    CHECK(service.GetInFlightCount() == 0);

    // A null device stays the distinct invalid_argument it always was, not a configuration error.
    CHECK_THROWS_AS(service.Initialize(nullptr, config), std::invalid_argument);
}
