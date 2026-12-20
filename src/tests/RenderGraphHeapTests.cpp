// Descriptor-heap hardening: device scope, Build-time validation and capacity diagnostics (#336, #337,
// #339, #340, #351, #352).
//
// These cases need a real device because the failures are about device features and device limits. The
// fixture requests the descriptor-heap extensions only when the physical device exposes both extensions
// and both features; otherwise the device is still created and every heap case skips with a loud reason,
// while the [heap test device] line records which capability was missing.
//
// No shader compiler is required: the GLSL descriptor-heap compute modules live in HeapTestShaders.h as
// SPIR-V words, with their source and compile command recorded there.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "Debug.h"
#include "DescriptorHeapService.h"
#include "HeapStructuredProbeShaders.h"
#include "LibraryTestDevice.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeResource.h"
#include "RenderGraph/ShaderSourceProvider.h"
#include "TestShaderSources.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

/// The node's push layout must match the GLSL `Push` block: two 32-bit heap indices.
struct HeapCopyPush
{
    uint32_t inputIndex;
    uint32_t outputIndex;
};

/// Resolve a handle to its mutable buffer view: `ResolveResource` returns the resource mutable, so no
/// `const_cast` is needed (#341).
IGraphBuffer* ResolveMutableBuffer(RenderGraphBuilder& builder, const ResourceHandle& handle)
{
    IGraphResource* pResource = builder.ResolveResource(handle);
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
    return static_cast<IGraphBuffer*>(pResource);
}

/// A node callback that records the two heap indices as the shader's push block and dispatches one workgroup.
RenderGraphNodeCallback MakeHeapCopyExecute(const ResourceHandle& inputHandle, const ResourceHandle& outputHandle)
{
    return [inputHandle, outputHandle](RenderGraphNodeContext& context)
    {
        const std::optional<uint32_t> inputIndex = context.GetHeapIndex(inputHandle, ResourceUsage::STORAGE_BUFFER);
        const std::optional<uint32_t> outputIndex = context.GetHeapIndex(outputHandle, ResourceUsage::STORAGE_BUFFER);
        REQUIRE(inputIndex.has_value());
        REQUIRE(outputIndex.has_value());
        const HeapCopyPush push{*inputIndex, *outputIndex};
        context.PushData(0, std::as_bytes(std::span{&push, 1}));
        vkCmdDispatch(context.commandBuffer, 1, 1, 1);
    };
}

/// A fake imported buffer for checks that must run before any Vulkan call touches it (an oversize range
/// would otherwise require allocating a buffer larger than the device's own descriptor limit).
class FakeImportedBuffer final : public IGraphBuffer
{
public:
    FakeImportedBuffer(size_t size, VkBufferUsageFlags usage) : m_size(size), m_usage(usage) {}

    VkBuffer buffer() const override { return VK_NULL_HANDLE; }
    size_t GetSize() const override { return m_size; }
    size_t GetCapacity() const override { return m_size; }
    VkBufferUsageFlags GetBufferUsage() const override { return m_usage; }
    GraphMemoryUsage GetMemoryUsage() const override { return GraphMemoryUsage::GpuOnly; }
    ResourceKind GetResourceKind() const override { return ResourceKind::BUFFER; }
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_BUFFER; }
    void SetDebugName(const std::string&) const override {}
    void* Map() override { return nullptr; }
    void Unmap() override {}
    void SetData(const void*, size_t) override {}

private:
    size_t m_size;
    VkBufferUsageFlags m_usage;
};

/// A small persistent graph-owned buffer declaration for the capacity and usage cases.
BufferResourceDesc PersistentStorageBuffer(uint64_t count = 1, uint64_t stride = sizeof(uint32_t))
{
    return BufferResourceDesc{.count = count,
                              .stride = stride,
                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              .memoryProperties = GraphMemoryUsage::CpuToGpu,
                              .lifetime = ResourceLifetime::Persistent};
}

// The M3 (#407) byte-exact structured-buffer probe. The layout mirrors the Slang `ProbeRecord` in
// docs/DescriptorHeap-Probes/heap_structured.slang and the offsets the renderer's heap structs use:
// scalar/vector/matrix members at 0 and 16/20/64, array-typed struct members at 24/48/320/416/432,
// and element stride 448. The shader reads three elements and writes every read word; the test
// compares those words with the uploaded bytes at the same offsets.
constexpr uint32_t kStructuredProbeRecordCount = 3;
constexpr uint32_t kStructuredProbeRecordStride = 448;
constexpr uint32_t kStructuredProbeWordsPerRecord = 61;

struct StructuredProbeRecord
{
    float vBaseColor[4];       // offset 0
    float fRoughness;          // offset 16
    float fMetalness;          // offset 20
    uint32_t uvIndices[6];     // offset 24
    float vEmissive[3];        // offset 48
    uint32_t pad0;             // offset 60
    float mTransform[16];      // offset 64, column-major like glm; element (row, column) at 64 + column*16 + row*4
    uint8_t padToPlanes[192];  // offset 128..320, sentinel bytes never read
    float vPlanes[6][4];       // offset 320
    float vAABBMin[3];         // offset 416
    uint32_t padAABB0;         // offset 428
    float vAABBMax[3];         // offset 432
    uint32_t padAABB1;         // offset 444
};

static_assert(sizeof(StructuredProbeRecord) == kStructuredProbeRecordStride);
static_assert(offsetof(StructuredProbeRecord, vBaseColor) == 0);
static_assert(offsetof(StructuredProbeRecord, fRoughness) == 16);
static_assert(offsetof(StructuredProbeRecord, fMetalness) == 20);
static_assert(offsetof(StructuredProbeRecord, uvIndices) == 24);
static_assert(offsetof(StructuredProbeRecord, vEmissive) == 48);
static_assert(offsetof(StructuredProbeRecord, pad0) == 60);
static_assert(offsetof(StructuredProbeRecord, mTransform) == 64);
static_assert(offsetof(StructuredProbeRecord, padToPlanes) == 128);
static_assert(offsetof(StructuredProbeRecord, vPlanes) == 320);
static_assert(offsetof(StructuredProbeRecord, vAABBMin) == 416);
static_assert(offsetof(StructuredProbeRecord, padAABB0) == 428);
static_assert(offsetof(StructuredProbeRecord, vAABBMax) == 432);
static_assert(offsetof(StructuredProbeRecord, padAABB1) == 444);

/// The node's push layout must match the Slang `Push` block: two 32-bit heap indices.
struct StructuredProbePush
{
    uint32_t inputIndex;
    uint32_t outputIndex;
};

/// One output word: the byte offset of the field in the uploaded record and a readable name.
struct StructuredProbeWord
{
    uint32_t offset;
    std::string name;
};

std::vector<StructuredProbeWord> MakeStructuredProbeWordTable()
{
    std::vector<StructuredProbeWord> words;
    words.reserve(kStructuredProbeWordsPerRecord);
    const auto add = [&words](uint32_t offset, std::string name)
    { words.push_back(StructuredProbeWord{.offset = offset, .name = std::move(name)}); };
    for (uint32_t i = 0; i < 4; ++i) add(i * 4, "vBaseColor[" + std::to_string(i) + "]");
    add(16, "fRoughness");
    add(20, "fMetalness");
    for (uint32_t i = 0; i < 6; ++i) add(24 + i * 4, "uvIndices[" + std::to_string(i) + "]");
    for (uint32_t i = 0; i < 3; ++i) add(48 + i * 4, "vEmissive[" + std::to_string(i) + "]");
    for (uint32_t row = 0; row < 4; ++row)
    {
        for (uint32_t column = 0; column < 4; ++column)
        {
            // The uploaded matrix is column-major (glm-style), so (row, column) lives at
            // 64 + column*16 + row*4. Slang's RowMajor/MatrixStride 16 load makes mTransform[row] return
            // that row, which is what the shader writes in this order.
            add(64 + column * 16 + row * 4, "mTransform[" + std::to_string(row) + "][" + std::to_string(column) + "]");
        }
    }
    for (uint32_t plane = 0; plane < 6; ++plane)
    {
        for (uint32_t component = 0; component < 4; ++component)
        {
            add(320 + plane * 16 + component * 4,
                "vPlanes[" + std::to_string(plane) + "][" + std::to_string(component) + "]");
        }
    }
    for (uint32_t i = 0; i < 3; ++i) add(416 + i * 4, "vAABBMin[" + std::to_string(i) + "]");
    for (uint32_t i = 0; i < 3; ++i) add(432 + i * 4, "vAABBMax[" + std::to_string(i) + "]");
    return words;
}

void FillStructuredProbeRecord(StructuredProbeRecord& record, uint32_t recordIndex)
{
    // Every unread padding byte gets a sentinel that is distinct from the fields, so a read at the
    // wrong offset cannot accidentally match the expected value.
    std::memset(&record, 0xA0 + static_cast<int>(recordIndex), sizeof(record));
    const float fRecord = static_cast<float>(recordIndex + 1);
    for (uint32_t i = 0; i < 4; ++i) record.vBaseColor[i] = 100.0F * fRecord + static_cast<float>(i) + 0.125F;
    record.fRoughness = 10.0F * fRecord + 0.25F;
    record.fMetalness = 20.0F * fRecord + 0.5F;
    for (uint32_t i = 0; i < 6; ++i)
    {
        record.uvIndices[i] = 0x1000U * (recordIndex + 1) + 0x100U * i + 0x11U;
    }
    for (uint32_t i = 0; i < 3; ++i) record.vEmissive[i] = 30.0F * fRecord + static_cast<float>(i) + 0.75F;
    record.pad0 = 0xDEAD0000U + recordIndex;
    for (uint32_t row = 0; row < 4; ++row)
    {
        for (uint32_t column = 0; column < 4; ++column)
        {
            record.mTransform[column * 4 + row] =
                1000.0F * fRecord + 100.0F * static_cast<float>(row) + 10.0F * static_cast<float>(column) + 0.5F;
        }
    }
    for (uint32_t plane = 0; plane < 6; ++plane)
    {
        for (uint32_t component = 0; component < 4; ++component)
        {
            record.vPlanes[plane][component] =
                2000.0F * fRecord + 100.0F * static_cast<float>(plane) + 10.0F * static_cast<float>(component) + 0.25F;
        }
    }
    for (uint32_t i = 0; i < 3; ++i)
    {
        record.vAABBMin[i] = -100.0F * fRecord - static_cast<float>(i) - 0.5F;
        record.vAABBMax[i] = 100.0F * fRecord + static_cast<float>(i) + 0.5F;
    }
    record.padAABB0 = 0xBEEF0000U + recordIndex;
    record.padAABB1 = 0xBEEF1000U + recordIndex;
}

std::vector<uint32_t> ExpectedStructuredProbeWords(const std::vector<uint8_t>& bytes,
                                                   const std::vector<StructuredProbeWord>& words)
{
    std::vector<uint32_t> expected;
    expected.reserve(words.size() * kStructuredProbeRecordCount);
    for (uint32_t record = 0; record < kStructuredProbeRecordCount; ++record)
    {
        const size_t nRecordBase = static_cast<size_t>(record) * kStructuredProbeRecordStride;
        for (const StructuredProbeWord& word : words)
        {
            uint32_t value = 0;
            std::memcpy(&value, bytes.data() + nRecordBase + word.offset, sizeof(value));
            expected.push_back(value);
        }
    }
    return expected;
}
}  // namespace

TEST_CASE("Descriptor heap: a dynamically indexed GLSL heap buffer array creates its module and runs",
          "[DescriptorHeap][GLSL]")
{
    // #336. On the old device chain, creating this module under validation aborted with
    // "SPIR-V Capability StorageBufferArrayNonUniformIndexing was declared, but ... requires
    // VkPhysicalDeviceVulkan12Features::shaderStorageBufferArrayNonUniformIndexing".
    HeapTestDevice fixture;
    fixture.RequireHeap();
    if (!fixture.capabilities.bStorageBufferArrayNonUniformIndexing)
    {
        SkipHeapCase("device " + std::string(fixture.properties.deviceName) +
                     " lacks VkPhysicalDeviceVulkan12Features::shaderStorageBufferArrayNonUniformIndexing; a GLSL "
                     "heap client is limited to constant indices on it");
    }
    REQUIRE(fixture.device.IsShaderStorageBufferArrayNonUniformIndexingEnabled());

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    // The imported input carries the address bit itself; the graph-owned output deliberately does not
    // declare it, so the same run proves the graph adds it (#337) and the GLSL dynamic index works (#336).
    std::unique_ptr<IGraphBuffer> pInput = graphAllocator.CreateBuffer(
        sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        GraphMemoryUsage::CpuToGpu, "HeapDynInput", GraphBufferPool::Default);
    const uint32_t inputValue = 41;
    pInput->SetData(&inputValue, sizeof(inputValue));
    builder.ImportResource("HeapDynInput", pInput.get());
    builder.AddResource("HeapDynOutput", PersistentStorageBuffer());
    builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "HeapDynCopy",
                                              .queueType = QueueType::COMPUTE,
                                              .resourceUses = {{.handle = ResourceHandle("HeapDynInput"),
                                                                .io = ResourceIOType::READ,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER},
                                                               {.handle = ResourceHandle("HeapDynOutput"),
                                                                .io = ResourceIOType::WRITE,
                                                                .usage = ResourceUsage::STORAGE_BUFFER,
                                                                .kind = ResourceKind::BUFFER}},
                                              .shaderNames = {"heapDynIndex"},
                                              .execute = MakeHeapCopyExecute("HeapDynInput", "HeapDynOutput")});

    builder.Build();
    IGraphBuffer* pOutput = ResolveMutableBuffer(builder, "HeapDynOutput");
    CHECK((pOutput->GetBufferUsage() & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0);
    builder.Execute();
    builder.WaitIdle();

    const auto* pMapped = static_cast<const uint32_t*>(pOutput->Map());
    REQUIRE(pMapped != nullptr);
    CHECK(*pMapped == inputValue + 1);
    pOutput->Unmap();
}

TEST_CASE("Descriptor heap: graph-owned heap buffers gain the device-address bit and imports must carry it",
          "[DescriptorHeap][Usage]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;
    const RenderGraphServices services{.device = &fixture.device,
                                       .resourceAllocator = &graphAllocator,
                                       .descriptorHeap = &heap,
                                       .shaderSource = &shaderSource};

    SECTION("a graph-owned buffer declared without the bit is allocated with it")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("OwnedHeapBuffer", PersistentStorageBuffer());
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "OwnedHeapNode",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("OwnedHeapBuffer"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});
        CHECK_NOTHROW(builder.Build());

        IGraphBuffer* pBuffer = ResolveMutableBuffer(builder, "OwnedHeapBuffer");
        CHECK((pBuffer->GetBufferUsage() & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0);
        CHECK((pBuffer->GetBufferUsage() & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) != 0);
    }

    SECTION("an imported buffer without the bit is rejected at Build naming resource and usage")
    {
        std::unique_ptr<IGraphBuffer> pNoAddress =
            graphAllocator.CreateBuffer(sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                        GraphMemoryUsage::CpuToGpu, "ImportedNoAddress", GraphBufferPool::Default);
        RenderGraphBuilder builder(services);
        builder.ImportResource("ImportedNoAddress", pNoAddress.get());
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "ImportedNoAddressNode",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("ImportedNoAddress"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("ImportedNoAddress") &&
                                               ContainsSubstring("VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT"));
    }

    SECTION("an imported buffer that already carries the bit builds")
    {
        std::unique_ptr<IGraphBuffer> pWithAddress = graphAllocator.CreateBuffer(
            sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            GraphMemoryUsage::CpuToGpu, "ImportedWithAddress", GraphBufferPool::Default);
        RenderGraphBuilder builder(services);
        builder.ImportResource("ImportedWithAddress", pWithAddress.get());
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "ImportedWithAddressNode",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("ImportedWithAddress"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_NOTHROW(builder.Build());
    }

    SECTION("a graph-owned transient heap buffer is allocated with the bit")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("TransientHeapBuffer", BufferResourceDesc{.count = 1,
                                                                      .stride = sizeof(uint32_t),
                                                                      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                      .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                      .lifetime = ResourceLifetime::Transient});
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "TransientHeapNode",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("TransientHeapBuffer"),
                                                                    .io = ResourceIOType::WRITE,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});
        CHECK_NOTHROW(builder.Build());

        IGraphBuffer* pBuffer = ResolveMutableBuffer(builder, "TransientHeapBuffer");
        CHECK((pBuffer->GetBufferUsage() & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0);
    }
}

TEST_CASE("Descriptor heap: a buffer range above the device limit fails at Build naming resource, size and limit",
          "[DescriptorHeap][Range]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;
    const RenderGraphServices services{.device = &fixture.device,
                                       .resourceAllocator = &graphAllocator,
                                       .descriptorHeap = &heap,
                                       .shaderSource = &shaderSource};

    SECTION("graph-owned storage buffer declared larger than maxStorageBufferRange")
    {
        const uint64_t nLimit = fixture.properties.limits.maxStorageBufferRange;
        const uint64_t nOversize = nLimit + 1;
        RenderGraphBuilder builder(services);
        builder.AddResource("HugeStorageBuffer", PersistentStorageBuffer(nOversize, 1));
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindHugeStorageBuffer",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("HugeStorageBuffer"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(),
                          ContainsSubstring("HugeStorageBuffer") && ContainsSubstring(std::to_string(nOversize)) &&
                              ContainsSubstring("maxStorageBufferRange") && ContainsSubstring(std::to_string(nLimit)));
    }

    SECTION("imported storage buffer whose size is above maxStorageBufferRange")
    {
        const uint64_t nLimit = fixture.properties.limits.maxStorageBufferRange;
        const uint64_t nOversize = nLimit + 1;
        FakeImportedBuffer oversizeBuffer(
            static_cast<size_t>(nOversize),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        RenderGraphBuilder builder(services);
        builder.ImportResource("OversizeImportedBuffer", &oversizeBuffer);
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindOversizeImportedBuffer",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("OversizeImportedBuffer"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("OversizeImportedBuffer") &&
                                               ContainsSubstring(std::to_string(nOversize)) &&
                                               ContainsSubstring("maxStorageBufferRange"));
    }

    SECTION("graph-owned uniform buffer declared larger than maxUniformBufferRange")
    {
        const uint64_t nLimit = fixture.properties.limits.maxUniformBufferRange;
        const uint64_t nOversize = nLimit + 1;
        BufferResourceDesc desc = PersistentStorageBuffer(nOversize, 1);
        desc.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        RenderGraphBuilder builder(services);
        builder.AddResource("HugeUniformBuffer", desc);
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindHugeUniformBuffer",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("HugeUniformBuffer"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::UNIFORM_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(),
                          ContainsSubstring("HugeUniformBuffer") && ContainsSubstring(std::to_string(nOversize)) &&
                              ContainsSubstring("maxUniformBufferRange") && ContainsSubstring(std::to_string(nLimit)));
    }

    SECTION("a bufferRange outside the declared buffer is rejected at Build")
    {
        RenderGraphBuilder builder(services);
        builder.AddResource("SmallBuffer", PersistentStorageBuffer(4, sizeof(uint32_t)));
        builder.AddNode(
            RenderGraphNodeCreateInfo{.nodeName = "OutOfBoundsRange",
                                      .queueType = QueueType::COMPUTE,
                                      .resourceUses = {{.handle = ResourceHandle("SmallBuffer"),
                                                        .io = ResourceIOType::READ,
                                                        .usage = ResourceUsage::STORAGE_BUFFER,
                                                        .kind = ResourceKind::BUFFER,
                                                        .bufferRange = BufferRange{.offset = 0, .size = 32}}},
                                      .shaderNames = {"heapCopy"},
                                      .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(),
                          ContainsSubstring("SmallBuffer") && ContainsSubstring("outside the buffer's 16 bytes"));
    }
}

TEST_CASE("Descriptor heap: an over-capacity graph reports needed and configured static and ring counts",
          "[DescriptorHeap][Capacity]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const TestShaderSource shaderSource;

    SECTION("static region: two distinct buffers against Config::bufferSlots = 1")
    {
        DescriptorHeapService heap;
        DescriptorHeapService::Config config;
        config.bufferSlots = 1;
        heap.Initialize(&fixture.device, config);
        CHECK(heap.GetConfig().bufferSlots == 1);

        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        builder.AddResource("StaticA", PersistentStorageBuffer());
        builder.AddResource("StaticB", PersistentStorageBuffer());
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindTwoStaticBuffers",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("StaticA"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER},
                                                                   {.handle = ResourceHandle("StaticB"),
                                                                    .io = ResourceIOType::WRITE,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("needs 2 static buffer descriptor") &&
                                               ContainsSubstring("Config::bufferSlots is 1"));
    }

    SECTION("ring: two per-execution uses against Config::ringSlots = 1")
    {
        DescriptorHeapService heap;
        DescriptorHeapService::Config config;
        config.ringSlots = 1;
        heap.Initialize(&fixture.device, config);

        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        builder.AddResource("Scratch", BufferResourceDesc{.count = 1,
                                                          .stride = sizeof(uint32_t),
                                                          .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                          .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                          .lifetime = ResourceLifetime::Transient});
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "WriteScratch",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("Scratch"),
                                                                    .io = ResourceIOType::WRITE,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "ReadScratch",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = {{.handle = ResourceHandle("Scratch"),
                                                                    .io = ResourceIOType::READ,
                                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                                    .kind = ResourceKind::BUFFER}},
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});
        builder.AddDependency("WriteScratch", "ReadScratch");

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("needs 2 ring descriptor") &&
                                               ContainsSubstring("buffer region") &&
                                               ContainsSubstring("Config::ringSlots is 1"));
    }
}

TEST_CASE("DescriptorHeapService: static and ring exhaustion report needed and configured counts",
          "[DescriptorHeap][Capacity]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    std::unique_ptr<IGraphBuffer> pBuffer =
        graphAllocator.CreateBuffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                    GraphMemoryUsage::CpuToGpu, "HeapCapacityBuffer", GraphBufferPool::Default);
    const VkDeviceAddress address = fixture.device.GetBufferDeviceAddress(pBuffer->buffer());

    DescriptorHeapService::Config config;
    config.bufferSlots = 1;
    config.ringSlots = 1;
    config.inFlightCount = 1;

    SECTION("static region")
    {
        DescriptorHeapService heap;
        heap.Initialize(&fixture.device, config);
        CHECK(heap.GetConfig().bufferSlots == 1);
        CHECK(heap.GetConfig().ringSlots == 1);
        CHECK(heap.GetConfig().inFlightCount == 1);
        CHECK(heap.GetInFlightCount() == 1);

        CHECK_NOTHROW(heap.AcquireBuffer(address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER));
        CHECK_THROWS_WITH(heap.AcquireBuffer(address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER),
                          ContainsSubstring("static buffer descriptor region exhausted") &&
                              ContainsSubstring("needs 2") && ContainsSubstring("capacity is 1") &&
                              ContainsSubstring("Config::bufferSlots"));
    }

    SECTION("execution ring")
    {
        DescriptorHeapService heap;
        heap.Initialize(&fixture.device, config);
        heap.BeginExecution(0);
        CHECK_NOTHROW(heap.AcquireBuffer(address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, true));
        CHECK_THROWS_WITH(heap.AcquireBuffer(address, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, true),
                          ContainsSubstring("descriptor ring for the buffer region exhausted") &&
                              ContainsSubstring("needs at least 2") && ContainsSubstring("capacity is 1") &&
                              ContainsSubstring("Config::ringSlots"));
    }
}

TEST_CASE("Descriptor heap: a graph above the default Config reports both counts",
          "[DescriptorHeap][Capacity][Defaults]")
{
    // Issue #340: the defaults are frame-sized (256 static buffer slots, 32 ring slots per execution). A
    // graph larger than the defaults must fail with what it needs and what is configured, not with a bare
    // "exhausted".
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    const TestShaderSource shaderSource;

    SECTION("static: 257 distinct persistent buffers against the default 256")
    {
        DescriptorHeapService heap;
        heap.Initialize(&fixture.device);
        CHECK(heap.GetConfig().bufferSlots == 256);

        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        constexpr uint32_t kStaticBufferCount = 257;
        std::vector<ResourceUse> uses;
        uses.reserve(kStaticBufferCount);
        for (uint32_t i = 0; i < kStaticBufferCount; ++i)
        {
            const std::string name = "DefaultStaticBuffer" + std::to_string(i);
            builder.AddResource(name, PersistentStorageBuffer());
            uses.push_back({.handle = ResourceHandle(name),
                            .io = ResourceIOType::READ,
                            .usage = ResourceUsage::STORAGE_BUFFER,
                            .kind = ResourceKind::BUFFER});
        }
        builder.AddNode(RenderGraphNodeCreateInfo{.nodeName = "BindDefaultStaticBuffers",
                                                  .queueType = QueueType::COMPUTE,
                                                  .resourceUses = std::move(uses),
                                                  .shaderNames = {"heapCopy"},
                                                  .execute = [](RenderGraphNodeContext&) {}});

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("needs 257 static buffer descriptor") &&
                                               ContainsSubstring("Config::bufferSlots is 256"));
    }

    SECTION("ring: 33 per-execution uses against the default 32")
    {
        DescriptorHeapService heap;
        heap.Initialize(&fixture.device);
        CHECK(heap.GetConfig().ringSlots == 32);

        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        builder.AddResource("DefaultRingScratch", BufferResourceDesc{.count = 1,
                                                                     .stride = sizeof(uint32_t),
                                                                     .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                                     .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                                     .lifetime = ResourceLifetime::Transient});
        constexpr uint32_t kRingUseCount = 33;
        for (uint32_t i = 0; i < kRingUseCount; ++i)
        {
            builder.AddNode(
                RenderGraphNodeCreateInfo{.nodeName = "DefaultRingUser" + std::to_string(i),
                                          .queueType = QueueType::COMPUTE,
                                          .resourceUses = {{.handle = ResourceHandle("DefaultRingScratch"),
                                                            .io = i == 0 ? ResourceIOType::WRITE : ResourceIOType::READ,
                                                            .usage = ResourceUsage::STORAGE_BUFFER,
                                                            .kind = ResourceKind::BUFFER}},
                                          .shaderNames = {"heapCopy"},
                                          .execute = [](RenderGraphNodeContext&) {}});
        }

        CHECK_THROWS_WITH(builder.Build(), ContainsSubstring("needs 33 ring descriptor") &&
                                               ContainsSubstring("Config::ringSlots is 32"));
    }
}

TEST_CASE("Descriptor heap: a failed Initialize leaves the service shut down", "[DescriptorHeap][State]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    const VkPhysicalDeviceDescriptorHeapPropertiesEXT& properties = fixture.device.GetDescriptorHeapProperties();
    if (properties.maxResourceHeapSize == 0)
    {
        SkipHeapCase("device reports no finite maxResourceHeapSize; cannot force the late Initialize failure");
    }

    // A ringSlots value that pushes the resource-region requirement past maxResourceHeapSize without
    // allocating a per-slot vector: ringSlots only sizes the heap bytes, not generations. With zero static
    // slots and one in-flight execution, the heap is at least ringSlots * (three region strides).
    const VkDeviceSize nImageStride = std::max(properties.imageDescriptorSize, properties.imageDescriptorAlignment);
    const VkDeviceSize nBufferStride = std::max(properties.bufferDescriptorSize, properties.bufferDescriptorAlignment);
    const VkDeviceSize nAccelerationStride =
        std::max(fixture.device.GetDescriptorSize(VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR),
                 properties.bufferDescriptorAlignment);
    const VkDeviceSize nTotalStride = nImageStride + nBufferStride + nAccelerationStride;
    constexpr uint64_t kMaxRingSlots = std::numeric_limits<uint32_t>::max();
    if (nTotalStride == 0 || properties.maxResourceHeapSize / nTotalStride >= kMaxRingSlots)
    {
        SkipHeapCase("device's maxResourceHeapSize is too large to exceed with a uint32 ringSlots on " +
                     std::string(fixture.properties.deviceName));
    }

    DescriptorHeapService::Config oversized;
    oversized.imageSlots = 0;
    oversized.bufferSlots = 0;
    oversized.accelerationSlots = 0;
    oversized.samplerSlots = 0;
    oversized.inFlightCount = 1;
    oversized.ringSlots = static_cast<uint32_t>(properties.maxResourceHeapSize / nTotalStride + 1);

    DescriptorHeapService service;
    // Start from an initialized service, so the failure must also tear down the old heaps and clear the
    // cached properties rather than merely leave a fresh object untouched.
    service.Initialize(&fixture.device);
    REQUIRE(service.IsInitialized());
    CHECK_THROWS_WITH(service.Initialize(&fixture.device, oversized), ContainsSubstring("maxResourceHeapSize"));

    const DescriptorHeapService::Config defaultConfig;
    CHECK_FALSE(service.IsInitialized());
    CHECK(service.GetInFlightCount() == 0);
    CHECK(service.GetConfig().imageSlots == defaultConfig.imageSlots);
    CHECK(service.GetConfig().bufferSlots == defaultConfig.bufferSlots);
    CHECK(service.GetConfig().accelerationSlots == defaultConfig.accelerationSlots);
    CHECK(service.GetConfig().samplerSlots == defaultConfig.samplerSlots);
    CHECK(service.GetConfig().ringSlots == defaultConfig.ringSlots);
    CHECK(service.GetConfig().inFlightCount == defaultConfig.inFlightCount);
    CHECK(service.GetResourceHeapSize() == 0);
    CHECK(service.GetSamplerHeapSize() == 0);
    CHECK(service.GetProperties().maxResourceHeapSize == 0);
    CHECK_FALSE(service.CanUseDirectAccelerationStructure());

    // The shutdown state is retryable.
    CHECK_NOTHROW(service.Initialize(&fixture.device));
    CHECK(service.IsInitialized());
    CHECK(service.GetConfig().bufferSlots == defaultConfig.bufferSlots);
}

TEST_CASE("Descriptor heap: the ring ledger resolves an imported use's current kind",
          "[DescriptorHeap][Capacity][Imports]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    DescriptorHeapService::Config config;
    config.ringSlots = 1;
    heap.Initialize(&fixture.device, config);
    const TestShaderSource shaderSource;

    std::unique_ptr<IGraphBuffer> pBuffer = graphAllocator.CreateBuffer(
        sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        GraphMemoryUsage::CpuToGpu, "RingLedgerBuffer", GraphBufferPool::Default);
    VkImageCreateInfo imageInfo{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {4, 4, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::unique_ptr<IGraphImage> pImage =
        graphAllocator.CreateImage(imageInfo, GraphMemoryUsage::GpuOnly, "RingLedgerImage");

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("Repointed", pBuffer.get());
    builder.ImportResource("StillABuffer", pBuffer.get());
    const auto makeBufferNode = [](const std::string& nodeName, const std::string& handle)
    {
        return RenderGraphNodeCreateInfo{.nodeName = nodeName,
                                         .queueType = QueueType::COMPUTE,
                                         .resourceUses = {{.handle = ResourceHandle(handle),
                                                           .io = ResourceIOType::READ,
                                                           .usage = ResourceUsage::STORAGE_BUFFER,
                                                           .kind = ResourceKind::BUFFER}},
                                         .shaderNames = {"heapCopy"},
                                         .execute = [](RenderGraphNodeContext&) {}};
    };
    builder.AddNode(makeBufferNode("UseRepointed", "Repointed"));
    builder.AddNode(makeBufferNode("UseStillABuffer", "StillABuffer"));

    // AddNode validated both uses as buffers. Re-point "Repointed" to an image before Build: the node's
    // declared kind stays BUFFER, while Execute would resolve an IMAGE and skip its ring descriptor. The
    // old declared-kind ledger counted two uses against ringSlots=1 and failed here.
    builder.ImportResource("Repointed", pImage.get());
    CHECK_NOTHROW(builder.Build());
}

TEST_CASE("Descriptor heap: a structured-buffer heap read is byte-exact for nested arrays and non-zero offsets",
          "[DescriptorHeap][StructuredProbe]")
{
    // #407 (M3 reduced): the existing RADV heap evidence was indirect (visible counts, pixels). This case
    // reads a struct with scalar/vector/matrix members and array-typed members at several non-zero
    // offsets through real descriptor-heap descriptors, across three elements (index > 0), and compares
    // every read word with the uploaded bytes. It is the shape #262/#233 reported on NVIDIA and the
    // shapes the renderer's PBRMaterial/PerViewData/PerObjData reads use.
    HeapTestDevice fixture;
    fixture.RequireHeap();
    LogTestDevice(fixture.device);

    std::array<StructuredProbeRecord, kStructuredProbeRecordCount> records{};
    for (uint32_t i = 0; i < kStructuredProbeRecordCount; ++i) FillStructuredProbeRecord(records[i], i);
    const auto* pRecordBytes = reinterpret_cast<const uint8_t*>(records.data());
    const std::vector<uint8_t> uploaded(pRecordBytes, pRecordBytes + sizeof(records));
    const std::vector<StructuredProbeWord> wordTable = MakeStructuredProbeWordTable();
    REQUIRE(wordTable.size() == kStructuredProbeWordsPerRecord);
    const std::vector<uint32_t> expected = ExpectedStructuredProbeWords(uploaded, wordTable);
    REQUIRE(expected.size() == static_cast<size_t>(kStructuredProbeRecordCount) * kStructuredProbeWordsPerRecord);
    const size_t nOutputBytes = expected.size() * sizeof(uint32_t);

    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    MemoryShaderSource shaderSource("heapStructuredProbe", WordsOf(Muyo::TestShaders::HeapStructuredProbeWords));

    std::unique_ptr<IGraphBuffer> pInput = graphAllocator.CreateBuffer(
        uploaded.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        GraphMemoryUsage::CpuToGpu, "StructuredProbeInput", GraphBufferPool::Default);
    std::unique_ptr<IGraphBuffer> pOutput = graphAllocator.CreateBuffer(
        nOutputBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        GraphMemoryUsage::CpuToGpu, "StructuredProbeOutput", GraphBufferPool::Default);
    REQUIRE(pInput != nullptr);
    REQUIRE(pOutput != nullptr);
    pInput->SetData(uploaded.data(), uploaded.size());
    const std::vector<uint32_t> untouched(expected.size(), 0xFFFFFFFFU);
    pOutput->SetData(untouched.data(), nOutputBytes);

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.ImportResource("StructuredProbeInput", pInput.get());
    builder.ImportResource("StructuredProbeOutput", pOutput.get());
    builder.AddNode(
        RenderGraphNodeCreateInfo{.nodeName = "StructuredProbeRead",
                                  .queueType = QueueType::COMPUTE,
                                  .resourceUses = {{.handle = ResourceHandle("StructuredProbeInput"),
                                                    .io = ResourceIOType::READ,
                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                    .kind = ResourceKind::BUFFER},
                                                   {.handle = ResourceHandle("StructuredProbeOutput"),
                                                    .io = ResourceIOType::WRITE,
                                                    .usage = ResourceUsage::STORAGE_BUFFER,
                                                    .kind = ResourceKind::BUFFER}},
                                  .shaderNames = {"heapStructuredProbe"},
                                  .execute = [](RenderGraphNodeContext& context)
                                  {
                                      const std::optional<uint32_t> inputIndex =
                                          context.GetHeapIndex("StructuredProbeInput", ResourceUsage::STORAGE_BUFFER);
                                      const std::optional<uint32_t> outputIndex =
                                          context.GetHeapIndex("StructuredProbeOutput", ResourceUsage::STORAGE_BUFFER);
                                      REQUIRE(inputIndex.has_value());
                                      REQUIRE(outputIndex.has_value());
                                      const StructuredProbePush push{*inputIndex, *outputIndex};
                                      context.PushData(0, std::as_bytes(std::span{&push, 1}));
                                      vkCmdDispatch(context.commandBuffer, kStructuredProbeRecordCount, 1, 1);
                                  }});
    builder.Build();
    builder.Execute();
    builder.WaitIdle();

    const auto* pMapped = static_cast<const uint8_t*>(pOutput->Map());
    REQUIRE(pMapped != nullptr);
    std::vector<uint32_t> actual(expected.size());
    std::memcpy(actual.data(), pMapped, nOutputBytes);
    pOutput->Unmap();

    size_t nMismatches = 0;
    std::string diagnostics;
    for (size_t i = 0; i < expected.size(); ++i)
    {
        if (actual[i] == expected[i]) continue;
        ++nMismatches;
        if (nMismatches > 8) continue;
        const size_t nRecord = i / kStructuredProbeWordsPerRecord;
        const size_t nWord = i % kStructuredProbeWordsPerRecord;
        std::ostringstream line;
        line << "\n  word " << i << " (record " << nRecord << " " << wordTable[nWord].name << ", byte offset "
             << (nRecord * kStructuredProbeRecordStride + wordTable[nWord].offset) << "): expected 0x" << std::hex
             << expected[i] << ", actual 0x" << actual[i] << std::dec;
        diagnostics += line.str();
    }
    INFO(diagnostics);
    CHECK(nMismatches == 0);
    if (nMismatches == 0)
    {
        std::cerr << "[heap structured probe] 3 records x 61 words matched the uploaded bytes exactly "
                     "(record stride 448; offsets 0/16/20/24/48/60/64/320/416/432)"
                  << std::endl;
    }
}
