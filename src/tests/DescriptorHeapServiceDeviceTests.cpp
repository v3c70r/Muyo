// B1a: DescriptorHeapService lifetime, sampler cache and per-execution rings (#321, restored from
// the moved `DescriptorHeapServiceTests.cpp`).
//
// The descriptor-readback half is the B0 probe converted to the service (moved with the renderer
// suite); these cases cover the state machine that B0 did not need: static free-list reuse with
// generations, sampler deduplication, ring separation and the named YCbCr rejection. They deliberately
// create no descriptor set, set layout, pool or pipeline layout.
//
// Every case needs a device with the descriptor heap enabled. `HeapTestDevice` requests it only when
// the selected physical device exposes both extensions and both features; otherwise each case skips
// loudly through `RequireHeap()` with the device name and the missing capability in the reason.

#include <vulkan/vulkan.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <memory>

#include "DescriptorHeapService.h"
#include "LibraryTestDevice.h"
#include "VkExtFuncsLoader.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

std::unique_ptr<DescriptorHeapService> CreateService(VkRenderDevice* device)
{
    auto service = std::make_unique<DescriptorHeapService>();
    service->Initialize(device);
    return service;
}

VkSamplerCreateInfo MakeSampler(VkFilter filter)
{
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = filter;
    info.minFilter = filter;
    info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    info.maxLod = 0.0F;
    return info;
}

struct AddressBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkDeviceAddress address = 0;
};

AddressBuffer CreateAddressBuffer(HeapTestDevice& fixture)
{
    AddressBuffer result;
    fixture.allocator.AllocateBuffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                     VMA_MEMORY_USAGE_CPU_TO_GPU, result.buffer, result.allocation);
    result.address = fixture.device.GetBufferDeviceAddress(result.buffer);
    return result;
}

void DestroyAddressBuffer(HeapTestDevice& fixture, AddressBuffer& buffer)
{
    fixture.allocator.FreeBuffer(buffer.buffer, buffer.allocation);
}
}  // namespace

TEST_CASE("DescriptorHeapService: sampler cache and YCbCr rejection", "[DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkRenderDevice* device = &fixture.device;
    auto service = CreateService(device);

    VkSamplerCreateInfo linear = MakeSampler(VK_FILTER_LINEAR);
    const Muyo::DescriptorSlot first = service->AcquireSampler(linear);
    const Muyo::DescriptorSlot second = service->AcquireSampler(linear);
    CHECK(first.index == second.index);
    CHECK(service->IndexOf(first) == first.index);

    VkSamplerCreateInfo nearest = MakeSampler(VK_FILTER_NEAREST);
    const Muyo::DescriptorSlot different = service->AcquireSampler(nearest);
    CHECK(different.index != first.index);

    VkSamplerYcbcrConversionInfo ycbcr{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO};
    VkSamplerCreateInfo ycbcrSampler = MakeSampler(VK_FILTER_LINEAR);
    ycbcrSampler.pNext = &ycbcr;
    CHECK_THROWS_WITH(service->AcquireSampler(ycbcrSampler),
                      Catch::Matchers::ContainsSubstring("YCbCr/subsampled samplers require the mapping path"));

    // Custom-border samplers need VK_EXT_custom_border_color enabled on the device before the service can
    // register an index. This fixture does not request it, so the named rejection is what should be
    // observable here. The guard checks feature enablement, not entry-point resolution (#385): the loader
    // resolves vkRegisterCustomBorderColorEXT once VK_EXT_descriptor_heap is enabled (measured on
    // llvmpipe/Mesa 26.3.1, SDK 1.4.363) while the extension stays off, and the register call then aborts
    // under validation because maxCustomBorderColorSamplers is 0.
    VkSamplerCreateInfo custom = MakeSampler(VK_FILTER_LINEAR);
    custom.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    VkSamplerCustomBorderColorCreateInfoEXT customInfo{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    customInfo.customBorderColor.float32[0] = 1.0F;
    customInfo.format = VK_FORMAT_UNDEFINED;
    custom.pNext = &customInfo;
    CHECK_THROWS_WITH(service->AcquireSampler(custom, true),
                      Catch::Matchers::ContainsSubstring("deferred to the B1b sampler cache"));
    CHECK_FALSE(device->IsCustomBorderColorEnabled());
    CHECK_THROWS_WITH(service->AcquireSampler(custom),
                      Catch::Matchers::ContainsSubstring("require VK_EXT_custom_border_color"));
}

TEST_CASE("DescriptorHeapService: custom-border sampler registers when the device enables the extension",
          "[DescriptorHeap]")
{
    // #385 follow-up: the positive half of the guard. The fixture requests VK_EXT_custom_border_color with
    // customBorderColors when the device exposes it, so the registration path runs here instead of being
    // rejected by name; the no-extension rejection stays in the case above.
    HeapTestDevice fixture(HeapDeviceFeatureRequest{.bCustomBorderColor = true});
    fixture.RequireHeap();
    if (!fixture.device.IsCustomBorderColorEnabled())
    {
        SkipHeapCase(
            "this device does not expose VK_EXT_custom_border_color with customBorderColors; the "
            "custom-border registration path did not run");
    }
    CHECK(fixture.device.GetMaxCustomBorderColorSamplers() > 0);
    auto service = CreateService(&fixture.device);

    VkSamplerCreateInfo sampler = MakeSampler(VK_FILTER_LINEAR);
    sampler.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
    VkSamplerCustomBorderColorCreateInfoEXT customInfo{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    customInfo.customBorderColor.float32[0] = 1.0F;
    // A concrete format is required unless customBorderColorWithoutFormat is enabled, which the fixture
    // does not request (VUID-VkSamplerCustomBorderColorCreateInfoEXT-format-04014).
    customInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    sampler.pNext = &customInfo;
    const Muyo::DescriptorSlot slot = service->AcquireSampler(sampler);
    CHECK(service->IndexOf(slot) == slot.index);
    // A second custom-border acquire is deliberately not asserted here: RADV (Mesa 26.3.3) returns
    // VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS for a second vkRegisterCustomBorderColorEXT call with
    // requestIndex=VK_TRUE (reproduced with a minimal probe for both the same colour and a different one,
    // while requestIndex=VK_FALSE succeeds); llvmpipe accepts the repeat. The driver behaviour is tracked
    // separately (#437). The no-extension rejection and the one-shot registration/write chain above are the
    // #385 acceptance path.
}

TEST_CASE("DescriptorHeapService: static slots retire and generations reject stale handles", "[DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    auto service = CreateService(&fixture.device);
    AddressBuffer buffer = CreateAddressBuffer(fixture);

    const Muyo::DescriptorSlot slot = service->AcquireBuffer(buffer.address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    const uint32_t index = service->IndexOf(slot);
    service->Retire(slot, 1);
    service->ResetExecution(0, 1);

    const Muyo::DescriptorSlot reused = service->AcquireBuffer(buffer.address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    CHECK(reused.index == index);
    CHECK_THROWS_WITH(service->IndexOf(slot), Catch::Matchers::ContainsSubstring("stale descriptor slot generation"));
    DestroyAddressBuffer(fixture, buffer);
}

TEST_CASE("DescriptorHeapService: per-execution rings are separate and reset by slot", "[DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    auto service = CreateService(&fixture.device);
    AddressBuffer buffer = CreateAddressBuffer(fixture);

    service->BeginExecution(0);
    const Muyo::DescriptorSlot zero =
        service->AcquireBuffer(buffer.address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, true);
    service->BeginExecution(1);
    const Muyo::DescriptorSlot one =
        service->AcquireBuffer(buffer.address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, true);
    CHECK(zero.index != one.index);
    CHECK(service->IndexOf(zero) == zero.index);
    CHECK(service->IndexOf(one) == one.index);

    service->ResetExecution(0, 1);
    service->BeginExecution(0);
    const Muyo::DescriptorSlot reset =
        service->AcquireBuffer(buffer.address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, true);
    CHECK(reset.index == zero.index);
    DestroyAddressBuffer(fixture, buffer);
}

TEST_CASE("DescriptorHeapService: AS direct decision follows the queried descriptor size", "[DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    if (!fixture.device.IsAccelerationStructureSupported())
    {
        SkipHeapCase(
            "this device does not expose VK_KHR_acceleration_structure; the AS descriptor-size query "
            "did not run");
    }
    auto service = CreateService(&fixture.device);
    const VkDeviceSize size = fixture.device.GetDescriptorSize(VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR);
    CHECK(service->CanUseDirectAccelerationStructure() == (size == 8));
}

TEST_CASE("DescriptorHeapService: re-initialize clears stale free-list and ring state", "[DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    auto service = CreateService(&fixture.device);
    AddressBuffer buffer = CreateAddressBuffer(fixture);

    Muyo::DescriptorHeapService::Config large;
    large.bufferSlots = 4;
    service->Initialize(&fixture.device, large);
    service->BeginExecution(1);
    Muyo::DescriptorSlot retired{};
    for (uint32_t i = 0; i < 4; ++i)
    {
        retired = service->AcquireBuffer(buffer.address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    }
    service->Retire(retired, 1);
    service->ResetExecution(0, 1);

    Muyo::DescriptorHeapService::Config small;
    small.bufferSlots = 1;
    service->Initialize(&fixture.device, small);
    CHECK_THROWS_WITH(service->AcquireBuffer(buffer.address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, true),
                      Catch::Matchers::ContainsSubstring("ring acquisition without BeginExecution"));
    service->BeginExecution(0);
    const Muyo::DescriptorSlot slot = service->AcquireBuffer(buffer.address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    CHECK_NOTHROW(service->IndexOf(slot));
    DestroyAddressBuffer(fixture, buffer);
}
