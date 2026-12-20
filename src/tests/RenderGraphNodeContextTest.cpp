// Device-free `RenderGraphNodeContext` contracts (#321, M5 #399).
//
// `PushData` is the graph's descriptor-heap push-data entry point, and both of its reachable errors
// happen before any Vulkan call: a context that is not a heap node, and a push range that would exceed
// the device's `maxPushDataSize`. The case runs in the device-free `tests` binary; the heap execution
// cases that use the same entry point live in `RenderGraphHeapBindingTests.cpp` in `rg_tests`. The M5
// root-data helpers are here too: `GetAccelerationStructureAddress` validates the resource and its
// 256-byte-aligned device address, `WriteRootAddress` bounds-checks its slice, and `GetHeapIndex` rejects
// an acceleration-structure use by name because the graph has no AS heap slot.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>

#include "DescriptorHeapService.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/RenderGraphNodeResource.h"
#include "RenderGraph/RenderGraphResources.h"

namespace
{
using Catch::Matchers::ContainsSubstring;

/// A minimal resource of a chosen kind that satisfies `IGraphResource`.
class FakeResource final : public Muyo::RenderGraph::IGraphResource
{
public:
    /// @param kind Kind the resource reports.
    explicit FakeResource(Muyo::RenderGraph::ResourceKind kind) : m_kind(kind) {}
    /// @return The chosen kind.
    Muyo::RenderGraph::ResourceKind GetResourceKind() const override { return m_kind; }
    /// @return `VK_OBJECT_TYPE_UNKNOWN`.
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_UNKNOWN; }
    /// @param name Ignored.
    void SetDebugName(const std::string& name) const override { (void)name; }

private:
    Muyo::RenderGraph::ResourceKind m_kind;
};

/// A fake acceleration structure whose handle, address and backing buffer a case can set.
class FakeAccelerationStructure final : public Muyo::RenderGraph::IGraphAccelerationStructure
{
public:
    VkAccelerationStructureKHR handle = VK_NULL_HANDLE;  ///< Reported structure handle.
    VkDeviceAddress address = 0;                         ///< Reported device address.
    VkBuffer backing = VK_NULL_HANDLE;                   ///< Reported backing buffer.
    VkBufferUsageFlags backingUsage = 0;                 ///< Reported backing-buffer usage flags.

    /// @return The structure handle.
    const VkAccelerationStructureKHR& GetAccelerationStructure() const override { return handle; }
    /// @return The device address.
    VkDeviceAddress GetDeviceAddress() const override { return address; }
    /// @return The backing buffer.
    VkBuffer GetBackingBuffer() const override { return backing; }
    /// @return The backing-buffer usage flags.
    VkBufferUsageFlags GetBackingBufferUsage() const override { return backingUsage; }
    /// @return `ResourceKind::ACCELERATION_STRUCTURE`.
    Muyo::RenderGraph::ResourceKind GetResourceKind() const override
    {
        return Muyo::RenderGraph::ResourceKind::ACCELERATION_STRUCTURE;
    }
    /// @return `VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR`.
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR; }
    /// @param name Ignored.
    void SetDebugName(const std::string& name) const override { (void)name; }
};

Muyo::RenderGraph::RenderGraphNodeContext MakeContext(FakeAccelerationStructure* pAs)
{
    Muyo::RenderGraph::RenderGraphNodeContext context{};
    context.nodeName = "AsNode";
    context.resolveResource = [pAs](const Muyo::RenderGraph::ResourceHandle&) -> Muyo::RenderGraph::IGraphResource*
    { return pAs; };
    return context;
}
}  // namespace

TEST_CASE("RenderGraphNodeContext::PushData names its throws", "[RenderGraphBuilder][DescriptorHeap]")
{
    Muyo::RenderGraph::RenderGraphNodeContext context{
        .queueType = Muyo::RenderGraph::QueueType::COMPUTE,
    };
    const uint32_t words[2]{0, 0};
    CHECK_THROWS_WITH(context.PushData(0, std::as_bytes(std::span{words})),
                      "RenderGraphNodeContext::PushData: the node is not a descriptor-heap node");

    Muyo::DescriptorHeapService heap;
    context.descriptorHeap = &heap;
    context.maxPushDataSize = 8;
    CHECK_THROWS_WITH(context.PushData(8, std::as_bytes(std::span{words})),
                      "RenderGraphNodeContext::PushData: offset + size exceeds maxPushDataSize");
}

TEST_CASE("RenderGraphNodeContext::GetHeapIndex rejects an acceleration-structure use by name", "[RenderGraphBuilder]")
{
    Muyo::RenderGraph::RenderGraphNodeContext context{};
    context.nodeName = "AsHeapQuery";
    CHECK_THROWS_WITH(context.GetHeapIndex("TLAS", Muyo::RenderGraph::ResourceUsage::ACCEL_STRUCTURE),
                      ContainsSubstring("Node 'AsHeapQuery': GetHeapIndex('TLAS', ACCEL_STRUCTURE)") &&
                          ContainsSubstring("root data") && ContainsSubstring("GetAccelerationStructureAddress"));
    // A buffer use still answers through the ordinary heap-index lookup.
    CHECK_FALSE(context.GetHeapIndex("Output", Muyo::RenderGraph::ResourceUsage::STORAGE_BUFFER).has_value());
}

TEST_CASE("RenderGraphNodeContext::WriteRootAddress writes a 64-bit address and bounds-checks its slice",
          "[RenderGraphBuilder]")
{
    Muyo::RenderGraph::RenderGraphNodeContext context{};
    std::byte bytes[16]{};
    Muyo::RenderGraph::RenderGraphRootSlice slice{.host = bytes, .deviceAddress = 0x1000, .size = 16};
    context.WriteRootAddress(slice, 8, 0x12345678ULL);
    VkDeviceAddress stored = 0;
    std::memcpy(&stored, bytes + 8, sizeof(stored));
    CHECK(stored == 0x12345678ULL);
    CHECK_THROWS_WITH(context.WriteRootAddress(slice, 12, 0x1ULL),
                      "RenderGraphNodeContext::WriteRootAddress: write leaves the root slice");
}

TEST_CASE("RenderGraphNodeContext::GetAccelerationStructureAddress validates the resource and address",
          "[RenderGraphBuilder]")
{
    FakeAccelerationStructure valid;
    valid.handle = reinterpret_cast<VkAccelerationStructureKHR>(0x10);
    valid.address = 0x1000;
    valid.backing = reinterpret_cast<VkBuffer>(0x20);
    valid.backingUsage = Muyo::RenderGraph::kAccelerationStructureBackingBufferUsage;

    Muyo::RenderGraph::RenderGraphNodeContext context = MakeContext(&valid);
    CHECK(context.GetAccelerationStructureAddress("TLAS") == 0x1000);

    // A builder-created context requires the node to declare the ACCEL_STRUCTURE READ use.
    context.hasResourceUse = [](const Muyo::RenderGraph::ResourceHandle&, Muyo::RenderGraph::ResourceUsage,
                                Muyo::RenderGraph::ResourceIOType) { return false; };
    CHECK_THROWS_WITH(context.GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("Node 'AsNode' GetAccelerationStructureAddress('TLAS')") &&
                          ContainsSubstring("declares no ACCEL_STRUCTURE READ use"));
    context.hasResourceUse = [](const Muyo::RenderGraph::ResourceHandle&, Muyo::RenderGraph::ResourceUsage usage,
                                Muyo::RenderGraph::ResourceIOType io) {
        return usage == Muyo::RenderGraph::ResourceUsage::ACCEL_STRUCTURE &&
               io == Muyo::RenderGraph::ResourceIOType::READ;
    };
    CHECK(context.GetAccelerationStructureAddress("TLAS") == 0x1000);

    Muyo::RenderGraph::RenderGraphNodeContext empty{};
    CHECK_THROWS_WITH(empty.GetAccelerationStructureAddress("TLAS"), ContainsSubstring("no resource resolver"));

    FakeAccelerationStructure missing;
    Muyo::RenderGraph::RenderGraphNodeContext unresolved = MakeContext(&missing);
    unresolved.resolveResource = [](const Muyo::RenderGraph::ResourceHandle&) -> Muyo::RenderGraph::IGraphResource*
    { return nullptr; };
    CHECK_THROWS_WITH(unresolved.GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("Node 'AsNode' GetAccelerationStructureAddress('TLAS')") &&
                          ContainsSubstring("does not resolve"));

    FakeResource buffer(Muyo::RenderGraph::ResourceKind::BUFFER);
    Muyo::RenderGraph::RenderGraphNodeContext wrongKind = MakeContext(nullptr);
    wrongKind.resolveResource = [&buffer](const Muyo::RenderGraph::ResourceHandle&)
    { return static_cast<Muyo::RenderGraph::IGraphResource*>(&buffer); };
    CHECK_THROWS_WITH(wrongKind.GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("not an acceleration structure"));

    FakeAccelerationStructure nullHandle = valid;
    nullHandle.handle = VK_NULL_HANDLE;
    CHECK_THROWS_WITH(MakeContext(&nullHandle).GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("null VkAccelerationStructureKHR handle"));

    FakeAccelerationStructure noBacking = valid;
    noBacking.backing = VK_NULL_HANDLE;
    CHECK_THROWS_WITH(MakeContext(&noBacking).GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("no backing buffer"));

    FakeAccelerationStructure zeroAddress = valid;
    zeroAddress.address = 0;
    CHECK_THROWS_WITH(MakeContext(&zeroAddress).GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("device address is zero"));

    FakeAccelerationStructure misaligned = valid;
    misaligned.address = 0x1004;
    CHECK_THROWS_WITH(MakeContext(&misaligned).GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("not a multiple of 256"));

    // M6 (#400): the graph checks the backing buffer's usage bits; the host reports them through the interface.
    FakeAccelerationStructure noStorage = valid;
    noStorage.backingUsage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    CHECK_THROWS_WITH(MakeContext(&noStorage).GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("backing buffer was created without") &&
                          ContainsSubstring("VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR"));

    FakeAccelerationStructure noAddress = valid;
    noAddress.backingUsage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR;
    CHECK_THROWS_WITH(MakeContext(&noAddress).GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("backing buffer was created without") &&
                          ContainsSubstring("VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT"));

    FakeAccelerationStructure noUsage = valid;
    noUsage.backingUsage = 0;
    CHECK_THROWS_WITH(MakeContext(&noUsage).GetAccelerationStructureAddress("TLAS"),
                      ContainsSubstring("backing buffer was created without") &&
                          ContainsSubstring("VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR and "
                                            "VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT"));
}
