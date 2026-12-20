// M8 (#80): the 8-bit and integer-dot-product feature tiers, exercised with real kernels and at a
// lower tier.
//
// M4 (#398) enabled `shaderInt8`, `storageBuffer8BitAccess`, `uniformAndStorageBuffer8BitAccess` and
// `shaderIntegerDotProduct` when the physical device reports them, reported them through
// `GetFeatureTierStatus()` and the device line, and taught the graph to reject a shader whose
// `OpCapability` needs a tier the device did not enable. M8 closes the remaining acceptance:
//
//  - Embedded `glslc`-compiled kernels create and dispatch on the logical device: an int8 storage and
//    arithmetic kernel (`storageBuffer8BitAccess` + `uniformAndStorageBuffer8BitAccess` + `shaderInt8`)
//    and a DP4a kernel (`OpSDot`/`OpUDot` with packed 4x8-bit operands, `shaderIntegerDotProduct`),
//    with the results checked against a CPU reference. A device that reports a kernel's tiers
//    unsupported skips the case loudly rather than skipping quietly.
//  - A `VK_LAYER_KHRONOS_profiles` profile reports the four features false: the device still creates
//    at that lower tier, the four tiers report unsupported on the device line, and the graph rejects
//    each shader at `AddNode()` naming the node, shader and feature before any module is created. A
//    second profile disables only `shaderIntegerDotProduct`, proving the four bits are independent.
//    Both profiles live in `src/tests/profiles/`; the case skips loudly when the layer is unavailable.
//
// The device-free half of the policy - the SPIR-V capabilities map to the four tiers - is in
// DeviceFeatureTierPolicyTests.cpp.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <bit>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "Debug.h"
#include "DeviceTestShaders.h"
#include "LibraryTestDevice.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/RenderGraphResources.h"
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

constexpr const char* kProfilesLayerName = "VK_LAYER_KHRONOS_profiles";
constexpr const char* kNo8BitDotProfile = "VP_MUYO_no_8bit_dot";
constexpr const char* kNoDotProductProfile = "VP_MUYO_no_dot_product";

/// The four tiers M8 is about, in `FeatureTier` order.
constexpr FeatureTier kM8Tiers[] = {
    FeatureTier::Int8,
    FeatureTier::StorageBuffer8BitAccess,
    FeatureTier::UniformAndStorageBuffer8BitAccess,
    FeatureTier::IntegerDotProduct,
};

/// Prints a loud scope line once per skip, then lets Catch2 mark the case skipped.
void SkipTierCase(const std::string& reason)
{
    std::cerr << "[feature-tier test] SKIP: " << reason << std::endl;
    SKIP(reason);
}

/// @param tier A feature tier.
/// @return True when `tier` is one of the four 8-bit/integer-dot-product tiers.
bool IsM8Tier(FeatureTier tier)
{
    for (const FeatureTier candidate : kM8Tiers)
    {
        if (candidate == tier) return true;
    }
    return false;
}

/// Skips loudly unless the device supports every tier a kernel needs, then requires each enabled.
///
/// The skip is feature-driven and state on stderr before Catch2 records it: a device without a kernel's
/// tiers did not run that kernel, and the run says so rather than counting the case as evidence.
/// @param device Device whose tier report is inspected.
/// @param tiers Tiers the kernel's SPIR-V declares.
void RequireKernelTiers(const VkRenderDevice& device, std::initializer_list<FeatureTier> tiers)
{
    std::string sMissing;
    for (const FeatureTier tier : tiers)
    {
        const FeatureTierStatus status = device.GetFeatureTierStatus(tier);
        INFO("tier " << FeatureTierName(tier) << ": supported=" << status.bSupported
                     << ", enabled=" << status.bEnabled);
        if (!status.bSupported)
        {
            if (!sMissing.empty()) sMissing += ", ";
            sMissing += FeatureTierName(tier);
        }
    }
    if (!sMissing.empty())
    {
        SkipTierCase("this device does not support the tier(s) " + sMissing +
                     " required by this kernel; the kernel was not created or dispatched");
    }
    for (const FeatureTier tier : tiers)
    {
        const FeatureTierStatus status = device.GetFeatureTierStatus(tier);
        INFO("tier " << FeatureTierName(tier) << ": supported=" << status.bSupported
                     << ", enabled=" << status.bEnabled);
        REQUIRE(status.bEnabled);
    }
}

/// Reads an environment variable portably.
/// @param sName Environment variable name.
/// @return The variable's value, or nothing when it is unset.
std::optional<std::string> EnvironmentValue(const char* sName)
{
#if defined(_MSC_VER)
    char* pValue = nullptr;
    if (_dupenv_s(&pValue, nullptr, sName) != 0 || pValue == nullptr) return std::nullopt;
    std::string sResult(pValue);
    std::free(pValue);
    return sResult;
#else
    if (const char* pValue = std::getenv(sName)) return std::string(pValue);
    return std::nullopt;
#endif
}

/// @param sName Environment variable name.
/// @param sValue Value to set.
/// @return True when the variable was set.
bool TrySetEnvironmentValue(const char* sName, const char* sValue) noexcept
{
#if defined(_MSC_VER)
    return _putenv_s(sName, sValue) == 0;
#else
    return setenv(sName, sValue, 1) == 0;
#endif
}

/// @param sName Environment variable name.
/// @return True when the variable was unset.
bool TryUnsetEnvironmentValue(const char* sName) noexcept
{
#if defined(_MSC_VER)
    return _putenv_s(sName, "") == 0;
#else
    return unsetenv(sName) == 0;
#endif
}

/// Saves one environment variable and restores it when the scope ends.
///
/// The profiles layer reads `VK_KHRONOS_PROFILES_*` when the instance is created, and the profile
/// instance must be created and destroyed while the variables are set; declaring this before the
/// device fixture gives that lifetime.
class ScopedEnvironmentVariable
{
public:
    /// @param sName Variable name.
    /// @param sValue Value to set for this scope.
    ScopedEnvironmentVariable(const char* sName, const char* sValue)
        : m_sName(sName), m_previous(EnvironmentValue(sName))
    {
        if (!TrySetEnvironmentValue(m_sName.c_str(), sValue))
        {
            throw std::runtime_error("failed to set environment variable " + m_sName);
        }
    }
    ~ScopedEnvironmentVariable()
    {
        if (m_previous.has_value())
        {
            TrySetEnvironmentValue(m_sName.c_str(), m_previous->c_str());
        }
        else
        {
            TryUnsetEnvironmentValue(m_sName.c_str());
        }
    }
    ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
    ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) = delete;

private:
    std::string m_sName;
    std::optional<std::string> m_previous;
};

/// @param sLayerName Instance layer name.
/// @return True when the loader reports that layer.
bool HasInstanceLayer(const char* sLayerName)
{
    uint32_t nLayerCount = 0;
    if (vkEnumerateInstanceLayerProperties(&nLayerCount, nullptr) != VK_SUCCESS) return false;
    std::vector<VkLayerProperties> vLayers(nLayerCount);
    if (vkEnumerateInstanceLayerProperties(&nLayerCount, vLayers.data()) != VK_SUCCESS) return false;
    return HasLayer(vLayers, sLayerName);
}

/// @return The directory holding the checked-in M8 profiles-layer test profiles.
std::filesystem::path ProfileDirectory() { return std::filesystem::path(MUYO_PROFILE_TEST_DIR); }

/// A validated device created under the profiles layer, with the aborting debug messenger installed.
///
/// Environment variables must already be set by the caller's `ScopedEnvironmentVariable` objects; the
/// destructor destroys the command pools and device before those scopes restore the environment.
struct ProfileDevice
{
    VkRenderDevice device;
    bool bCommandPoolsCreated = false;

    ProfileDevice()
    {
        device.Initialize({GetValidationExtensionName()}, {GetValidationLayerName(), kProfilesLayerName});
        device.InitializeDebugMessenger();
        device.CreateDevice({}, {});
        device.CreateCommandPools();
        bCommandPoolsCreated = true;
    }
    ~ProfileDevice()
    {
        if (bCommandPoolsCreated) device.DestroyCommandPools();
        if (device.GetDevice() != VK_NULL_HANDLE) device.DestroyDevice();
        device.Unintialize();
    }
    ProfileDevice(const ProfileDevice&) = delete;
    ProfileDevice& operator=(const ProfileDevice&) = delete;
};

/// A VMA allocator with a lifetime bound to the scope, so a failed assertion cannot leak it.
class ScopedAllocator
{
public:
    /// @param device Device to allocate from.
    explicit ScopedAllocator(VkRenderDevice& device) { m_allocator.Initalize(&device); }
    ~ScopedAllocator() { m_allocator.Unintialize(); }
    ScopedAllocator(const ScopedAllocator&) = delete;
    ScopedAllocator& operator=(const ScopedAllocator&) = delete;

    /// @return The allocator.
    VkMemoryAllocator& Get() { return m_allocator; }

private:
    VkMemoryAllocator m_allocator;
};

/// One host-mapped buffer a dispatch case writes before and reads after the kernel runs.
class MappedBuffer
{
public:
    /// @param allocator Allocator that owns the buffer.
    /// @param nSize Buffer size in bytes.
    /// @param usage Vulkan buffer usage flags.
    MappedBuffer(VkMemoryAllocator& allocator, size_t nSize, VkBufferUsageFlags usage) : m_pAllocator(&allocator)
    {
        allocator.AllocateBuffer(nSize, usage, VMA_MEMORY_USAGE_CPU_TO_GPU, m_buffer, m_allocation);
    }
    ~MappedBuffer()
    {
        if (m_pAllocator != nullptr) m_pAllocator->FreeBuffer(m_buffer, m_allocation);
    }
    MappedBuffer(const MappedBuffer&) = delete;
    MappedBuffer& operator=(const MappedBuffer&) = delete;

    /// @return The buffer handle.
    VkBuffer GetBuffer() const { return m_buffer; }

    /// @param pData Bytes to copy to the start of the buffer.
    /// @param nSize Byte count; must fit the buffer.
    void Write(const void* pData, size_t nSize)
    {
        void* pMapped = nullptr;
        m_pAllocator->MapBuffer(m_allocation, &pMapped);
        REQUIRE(pMapped != nullptr);
        std::memcpy(pMapped, pData, nSize);
        m_pAllocator->UnmapBuffer(m_allocation);
    }

    /// @param[out] pData Receives the buffer's bytes from offset 0.
    /// @param nSize Byte count; must fit the buffer.
    void Read(void* pData, size_t nSize)
    {
        void* pMapped = nullptr;
        m_pAllocator->MapBuffer(m_allocation, &pMapped);
        REQUIRE(pMapped != nullptr);
        std::memcpy(pData, pMapped, nSize);
        m_pAllocator->UnmapBuffer(m_allocation);
    }

private:
    VkMemoryAllocator* m_pAllocator = nullptr;
    VkBuffer m_buffer = VK_NULL_HANDLE;
    VmaAllocation m_allocation = VK_NULL_HANDLE;
};

/// One descriptor binding of a test compute kernel: the binding number and the buffer behind it.
struct KernelBinding
{
    uint32_t binding = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize range = VK_WHOLE_SIZE;
};

/// The Vulkan objects one dispatched compute kernel creates, destroyed in dependency order.
struct KernelObjects
{
    VkDevice device = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkShaderModule shaderModule = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;

    KernelObjects() = default;
    ~KernelObjects()
    {
        if (device == VK_NULL_HANDLE) return;
        if (descriptorPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, descriptorPool, nullptr);
        if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, pipeline, nullptr);
        if (pipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        if (shaderModule != VK_NULL_HANDLE) vkDestroyShaderModule(device, shaderModule, nullptr);
        if (setLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
    }
    KernelObjects(const KernelObjects&) = delete;
    KernelObjects& operator=(const KernelObjects&) = delete;
};

/// Creates a compute pipeline from embedded SPIR-V, binds `bindings` as set 0, dispatches and waits.
///
/// The kernel's descriptor set is one set layout with one binding per entry of `bindings`, in binding
/// order. No descriptor set or pipeline outlives the call: the function submits and waits for the queue
/// to idle, then destroys every object it created before returning, so the caller only has to keep the
/// buffers alive.
/// @param device Device to create the pipeline and submit on.
/// @param pWords SPIR-V words of the compute module.
/// @param nWords Number of SPIR-V words.
/// @param bindings Buffers and their descriptor bindings.
/// @param nGroupCountX Workgroups to dispatch on X (Y and Z are 1).
void DispatchCompute(VkRenderDevice& device, const uint32_t* pWords, size_t nWords,
                     const std::vector<KernelBinding>& bindings, uint32_t nGroupCountX)
{
    const VkDevice vkDevice = device.GetDevice();
    KernelObjects objects;
    objects.device = vkDevice;

    std::vector<VkDescriptorSetLayoutBinding> vLayoutBindings;
    vLayoutBindings.reserve(bindings.size());
    std::vector<VkDescriptorPoolSize> vPoolSizes;
    for (const KernelBinding& binding : bindings)
    {
        VkDescriptorSetLayoutBinding layoutBinding{};
        layoutBinding.binding = binding.binding;
        layoutBinding.descriptorType = binding.type;
        layoutBinding.descriptorCount = 1;
        layoutBinding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        vLayoutBindings.push_back(layoutBinding);

        const auto pPoolSize =
            std::find_if(vPoolSizes.begin(), vPoolSizes.end(),
                         [&binding](const VkDescriptorPoolSize& poolSize) { return poolSize.type == binding.type; });
        if (pPoolSize != vPoolSizes.end())
        {
            ++pPoolSize->descriptorCount;
        }
        else
        {
            VkDescriptorPoolSize poolSize{};
            poolSize.type = binding.type;
            poolSize.descriptorCount = 1;
            vPoolSizes.push_back(poolSize);
        }
    }

    VkDescriptorSetLayoutCreateInfo setLayoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    setLayoutInfo.bindingCount = static_cast<uint32_t>(vLayoutBindings.size());
    setLayoutInfo.pBindings = vLayoutBindings.data();
    REQUIRE(vkCreateDescriptorSetLayout(vkDevice, &setLayoutInfo, nullptr, &objects.setLayout) == VK_SUCCESS);

    // A compute pipeline layout with the one set layout and no push-constant range.
    objects.pipelineLayout = device.CreatePipelineLayout({objects.setLayout}, {});

    VkShaderModuleCreateInfo shaderInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    shaderInfo.codeSize = nWords * sizeof(uint32_t);
    shaderInfo.pCode = pWords;
    REQUIRE(vkCreateShaderModule(vkDevice, &shaderInfo, nullptr, &objects.shaderModule) == VK_SUCCESS);

    VkPipelineShaderStageCreateInfo stageInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stageInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stageInfo.module = objects.shaderModule;
    stageInfo.pName = "main";
    VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipelineInfo.stage = stageInfo;
    pipelineInfo.layout = objects.pipelineLayout;
    REQUIRE(vkCreateComputePipelines(vkDevice, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &objects.pipeline) ==
            VK_SUCCESS);
    REQUIRE(objects.pipeline != VK_NULL_HANDLE);

    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = 1;
    poolInfo.poolSizeCount = static_cast<uint32_t>(vPoolSizes.size());
    poolInfo.pPoolSizes = vPoolSizes.data();
    REQUIRE(vkCreateDescriptorPool(vkDevice, &poolInfo, nullptr, &objects.descriptorPool) == VK_SUCCESS);

    VkDescriptorSetAllocateInfo allocateInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocateInfo.descriptorPool = objects.descriptorPool;
    allocateInfo.descriptorSetCount = 1;
    allocateInfo.pSetLayouts = &objects.setLayout;
    VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    REQUIRE(vkAllocateDescriptorSets(vkDevice, &allocateInfo, &descriptorSet) == VK_SUCCESS);

    std::vector<VkDescriptorBufferInfo> vBufferInfos(bindings.size());
    std::vector<VkWriteDescriptorSet> vWrites(bindings.size());
    for (size_t i = 0; i < bindings.size(); ++i)
    {
        vBufferInfos[i].buffer = bindings[i].buffer;
        vBufferInfos[i].offset = 0;
        vBufferInfos[i].range = bindings[i].range;
        vWrites[i] = {};
        vWrites[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        vWrites[i].dstSet = descriptorSet;
        vWrites[i].dstBinding = bindings[i].binding;
        vWrites[i].descriptorCount = 1;
        vWrites[i].descriptorType = bindings[i].type;
        vWrites[i].pBufferInfo = &vBufferInfos[i];
    }
    vkUpdateDescriptorSets(vkDevice, static_cast<uint32_t>(vWrites.size()), vWrites.data(), 0, nullptr);

    device.ExecuteImmediateCommand(
        [&](VkCommandBuffer commandBuffer)
        {
            vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, objects.pipeline);
            vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, objects.pipelineLayout, 0, 1,
                                    &descriptorSet, 0, nullptr);
            vkCmdDispatch(commandBuffer, nGroupCountX, 1, 1);
        });
}

/// @param sNodeName Node name for the error assertion.
/// @param sShaderName Shader name the node declares.
/// @return A compute node writing a graph-owned output buffer, carrying only that shader.
RenderGraphNodeCreateInfo RejectedShaderNode(const char* sNodeName, const char* sShaderName)
{
    RenderGraphNodeCreateInfo node;
    node.nodeName = sNodeName;
    node.queueType = QueueType::COMPUTE;
    node.resourceUses = {{.handle = ResourceHandle("Output"),
                          .io = ResourceIOType::WRITE,
                          .usage = ResourceUsage::STORAGE_BUFFER,
                          .kind = ResourceKind::BUFFER}};
    node.shaderNames = {sShaderName};
    node.execute = [](RenderGraphNodeContext& context) { vkCmdDispatch(context.commandBuffer, 1, 1, 1); };
    return node;
}

/// @param builder Builder to declare the graph-owned output buffer on.
void AddOutputBuffer(RenderGraphBuilder& builder)
{
    builder.AddResource("Output", BufferResourceDesc{.count = 4,
                                                     .stride = sizeof(uint32_t),
                                                     .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                     .memoryProperties = GraphMemoryUsage::CpuToGpu});
}

/// Checks that `AddNode` rejects `sShaderName` by node, shader and missing tier name.
/// @param device Device to build the graph on (no heap is needed: validation happens before a module is created).
/// @param allocator Allocator for the graph-owned output buffer.
/// @param sNodeName Node name the error must carry.
/// @param sShaderName Shader name the error must carry.
/// @param sFeatureName Vulkan feature name the error must carry.
void CheckShaderRejectedByTier(VkRenderDevice& device, VkMemoryAllocator& allocator, const char* sNodeName,
                               const char* sShaderName, const char* sFeatureName)
{
    VkGraphResourceAllocator graphAllocator(device, allocator);
    const TestShaderSource shaderSource;
    RenderGraphBuilder builder(
        RenderGraphServices{.device = &device, .resourceAllocator = &graphAllocator, .shaderSource = &shaderSource});
    AddOutputBuffer(builder);
    const std::string sExpectedNode = std::string("Node '") + sNodeName + "'";
    const std::string sExpectedShader = std::string("shader '") + sShaderName + "'";
    CHECK_THROWS_WITH(
        builder.AddNode(RejectedShaderNode(sNodeName, sShaderName)),
        ContainsSubstring(sExpectedNode) && ContainsSubstring(sExpectedShader) && ContainsSubstring(sFeatureName));
}

/// @param bytes Four packed unsigned bytes, least significant first.
/// @return The 32-bit packed word.
uint32_t PackUnsignedBytes(const std::array<uint8_t, 4>& bytes)
{
    uint32_t packed = 0;
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        packed |= static_cast<uint32_t>(bytes[i]) << (8U * i);
    }
    return packed;
}

/// @param bytes Four packed signed bytes, least significant first.
/// @return The 32-bit packed word with the same bit pattern.
int32_t PackSignedBytes(const std::array<int8_t, 4>& bytes)
{
    std::array<uint8_t, 4> unsignedBytes{};
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        unsignedBytes[i] = static_cast<uint8_t>(bytes[i]);
    }
    return std::bit_cast<int32_t>(PackUnsignedBytes(unsignedBytes));
}
}  // namespace

TEST_CASE("VkRenderDevice: 8-bit storage and arithmetic kernel dispatches with checked results",
          "[RenderDevice][FeatureTiers][8BitDot]")
{
    // M8 acceptance: the int8 storage/arithmetic kernel's module is created and dispatched, and its
    // bytes match a CPU reference. The kernel declares OpCapability Int8, StorageBuffer8BitAccess and
    // UniformAndStorageBuffer8BitAccess, so this one dispatch requires and exercises three of the four
    // M8 tiers: the storage buffer carries signed bytes, the uniform block supplies a signed bias, and
    // the multiply/add are 8-bit operations. A device missing any of the three skips loudly.
    ValidatedGraphDevice fixture;
    RequireKernelTiers(fixture.device, {FeatureTier::Int8, FeatureTier::StorageBuffer8BitAccess,
                                        FeatureTier::UniformAndStorageBuffer8BitAccess});

    // out[i] = in[i] * 2 + bias, computed in int8_t: {5, -7, 40, -40} with bias -5 gives
    // {5, -19, 75, -85}. Negative inputs and a negative bias make a misread byte or unsigned load
    // produce different output rather than the same value.
    const int8_t kInput[] = {5, -7, 40, -40};
    const int8_t kExpected[] = {5, -19, 75, -85};
    const int8_t kBias = -5;
    // std140 places the block's single int8_t member at offset 0; 16 bytes is a full std140 block.
    alignas(16) std::array<uint8_t, 16> biasBytes{};
    std::memcpy(biasBytes.data(), &kBias, sizeof(kBias));

    MappedBuffer input(fixture.allocator, sizeof(kInput), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    MappedBuffer output(fixture.allocator, sizeof(kExpected), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    MappedBuffer bias(fixture.allocator, biasBytes.size(), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    input.Write(kInput, sizeof(kInput));
    const std::array<int8_t, 4> zeroOutput{};
    output.Write(zeroOutput.data(), sizeof(zeroOutput));
    bias.Write(biasBytes.data(), biasBytes.size());

    DispatchCompute(fixture.device, Muyo::TestShaders::Storage8Words, std::size(Muyo::TestShaders::Storage8Words),
                    {{.binding = 0,
                      .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                      .buffer = input.GetBuffer(),
                      .range = sizeof(kInput)},
                     {.binding = 1,
                      .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                      .buffer = output.GetBuffer(),
                      .range = sizeof(kExpected)},
                     {.binding = 2,
                      .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                      .buffer = bias.GetBuffer(),
                      .range = biasBytes.size()}},
                    /*nGroupCountX=*/1);

    std::array<int8_t, 4> actual{};
    output.Read(actual.data(), sizeof(actual));
    for (size_t i = 0; i < actual.size(); ++i)
    {
        INFO("output[" << i << "] = " << static_cast<int>(actual[i]) << ", expected "
                       << static_cast<int>(kExpected[i]));
        CHECK(actual[i] == kExpected[i]);
    }
}

TEST_CASE("VkRenderDevice: DP4a integer dot-product kernel dispatches with checked results",
          "[RenderDevice][FeatureTiers][8BitDot]")
{
    // M8 acceptance: the DP4a kernel's module is created and dispatched, and its sums match a CPU
    // reference. `dotPacked4x8EXT` lowers to OpSDot/OpUDot with PackedVectorFormat4x8Bit, which declares
    // DotProductInput4x8BitPacked and DotProduct and so requires shaderIntegerDotProduct. Each record is
    // {signed a, signed b, unsigned a, unsigned b}; signed inputs include negative bytes so a wrong
    // signedness shows up in the sum.
    ValidatedGraphDevice fixture;
    RequireKernelTiers(fixture.device, {FeatureTier::IntegerDotProduct});

    struct PackedDotRecord
    {
        std::array<int8_t, 4> signedA;
        std::array<int8_t, 4> signedB;
        std::array<uint8_t, 4> unsignedA;
        std::array<uint8_t, 4> unsignedB;
        int32_t expectedSigned;
        int32_t expectedUnsigned;
    };
    const PackedDotRecord kRecords[] = {
        {{1, 2, 3, 4}, {5, 6, 7, 8}, {200, 100, 50, 25}, {2, 3, 4, 5}, 70, 1025},
        {{-1, -2, -3, -4}, {1, 1, 1, 1}, {255, 255, 255, 255}, {1, 1, 1, 1}, -10, 1020},
        {{-128, 127, -1, 1}, {1, 2, 3, 4}, {255, 1, 128, 2}, {1, 2, 3, 4}, 127, 649},
    };

    const auto SignedDot = [](const std::array<int8_t, 4>& a, const std::array<int8_t, 4>& b)
    {
        int32_t sum = 0;
        for (size_t i = 0; i < a.size(); ++i) sum += static_cast<int32_t>(a[i]) * static_cast<int32_t>(b[i]);
        return sum;
    };
    const auto UnsignedDot = [](const std::array<uint8_t, 4>& a, const std::array<uint8_t, 4>& b)
    {
        uint32_t sum = 0;
        for (size_t i = 0; i < a.size(); ++i) sum += static_cast<uint32_t>(a[i]) * static_cast<uint32_t>(b[i]);
        return sum;
    };

    std::array<uint32_t, 12> packedInput{};
    std::array<int32_t, 6> expected{};
    for (size_t i = 0; i < std::size(kRecords); ++i)
    {
        const PackedDotRecord& record = kRecords[i];
        // The hand-computed expectations and the CPU reference must agree before the GPU is asked.
        CHECK(SignedDot(record.signedA, record.signedB) == record.expectedSigned);
        CHECK(UnsignedDot(record.unsignedA, record.unsignedB) == static_cast<uint32_t>(record.expectedUnsigned));
        packedInput[i * 4 + 0] = static_cast<uint32_t>(PackSignedBytes(record.signedA));
        packedInput[i * 4 + 1] = static_cast<uint32_t>(PackSignedBytes(record.signedB));
        packedInput[i * 4 + 2] = PackUnsignedBytes(record.unsignedA);
        packedInput[i * 4 + 3] = PackUnsignedBytes(record.unsignedB);
        expected[i * 2 + 0] = record.expectedSigned;
        expected[i * 2 + 1] = record.expectedUnsigned;
    }

    MappedBuffer input(fixture.allocator, sizeof(packedInput), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    MappedBuffer output(fixture.allocator, sizeof(expected), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    input.Write(packedInput.data(), sizeof(packedInput));
    const std::array<int32_t, 6> zeroOutput{};
    output.Write(zeroOutput.data(), sizeof(zeroOutput));

    DispatchCompute(fixture.device, Muyo::TestShaders::DotProductWords, std::size(Muyo::TestShaders::DotProductWords),
                    {{.binding = 0,
                      .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                      .buffer = input.GetBuffer(),
                      .range = sizeof(packedInput)},
                     {.binding = 1,
                      .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                      .buffer = output.GetBuffer(),
                      .range = sizeof(expected)}},
                    /*nGroupCountX=*/static_cast<uint32_t>(std::size(kRecords)));

    std::array<int32_t, 6> actual{};
    output.Read(actual.data(), sizeof(actual));
    for (size_t i = 0; i < actual.size(); ++i)
    {
        INFO("output[" << i << "] = " << actual[i] << ", expected " << expected[i]);
        CHECK(actual[i] == expected[i]);
    }
}

TEST_CASE("VkRenderDevice: a profiles-layer lower-tier device creates and rejects 8-bit/dot shaders by name",
          "[RenderDevice][FeatureTiers][8BitDot][Profiles]")
{
    // M8 acceptance: a device without the four features still creates at a lower tier and rejects the
    // shaders by name. `VK_LAYER_KHRONOS_profiles` supplies the lower-tier physical device here, since
    // RADV RDNA2 reports all four features true; the checked-in profile reports them false and leaves
    // every other feature at the device's value. A second profile disables only shaderIntegerDotProduct
    // to show the four tiers are independent. No heap extension is requested: AddNode validates the
    // shader's required tiers before a module is created or a heap is needed.
    if (!HasInstanceLayer(kProfilesLayerName))
    {
        SkipTierCase(std::string(kProfilesLayerName) +
                     " is not available from this loader/SDK; the profiles-layer lower-tier case did not run");
    }
    const std::filesystem::path profileDir = ProfileDirectory();
    std::error_code error;
    if (!std::filesystem::is_regular_file(profileDir / "VP_MUYO_no_8bit_dot.json", error))
    {
        SkipTierCase("the M8 test profile file is missing from " + profileDir.string() +
                     "; the profiles-layer lower-tier case did not run");
    }

    // What the native device reports, for the "only the four bits changed" comparison and so a device
    // that already lacks them is not mistaken for evidence that the profile lowered the tier.
    std::array<FeatureTierStatus, static_cast<size_t>(FeatureTier::COUNT)> native{};
    {
        ValidatedDevice baseline;
        for (uint8_t i = 0; i < static_cast<uint8_t>(FeatureTier::COUNT); ++i)
        {
            native[i] = baseline.device.GetFeatureTierStatus(static_cast<FeatureTier>(i));
        }
    }
    const auto NativeStatus = [&native](FeatureTier tier) { return native[static_cast<size_t>(tier)]; };
    bool bNativeAllM8Supported = true;
    for (const FeatureTier tier : kM8Tiers)
    {
        if (!NativeStatus(tier).bSupported) bNativeAllM8Supported = false;
    }

    const std::string sProfileDir = profileDir.string();
    {
        ScopedEnvironmentVariable profileDirs("VK_KHRONOS_PROFILES_PROFILE_DIRS", sProfileDir.c_str());
        ScopedEnvironmentVariable profileName("VK_KHRONOS_PROFILES_PROFILE_NAME", kNo8BitDotProfile);
        ScopedEnvironmentVariable simulate("VK_KHRONOS_PROFILES_SIMULATE_CAPABILITIES", "SIMULATE_FEATURES_BIT");
        // The layer emulates VK_KHR_portability_subset by default, which would make every vkCreateDevice
        // that did not request it invalid (VUID-VkDeviceCreateInfo-pProperties-04451); this test is about
        // simulated features, not portability, so turn the unrelated emulation off.
        ScopedEnvironmentVariable portability("VK_KHRONOS_PROFILES_EMULATE_PORTABILITY", "false");
        ProfileDevice lowerTier;

        REQUIRE(lowerTier.device.GetDevice() != VK_NULL_HANDLE);
        const std::string sTierLine = FormatFeatureTiers(lowerTier.device);
        std::cerr << "[profiles test] " << kNo8BitDotProfile << " lower-tier device (validation: layer="
                  << (lowerTier.device.IsValidationLayerEnabled() ? "enabled" : "NOT enabled")
                  << ", messenger=" << (lowerTier.device.HasDebugMessenger() ? "installed" : "NOT installed")
                  << "): " << sTierLine << std::endl;
        if (!bNativeAllM8Supported)
        {
            WARN(
                "the native device already reports at least one M8 tier unsupported, so the profile's effect "
                "cannot be distinguished from native support on this machine");
        }

        // All four tiers are unsupported and disabled, and the device line names each one.
        for (const FeatureTier tier : kM8Tiers)
        {
            const FeatureTierStatus status = lowerTier.device.GetFeatureTierStatus(tier);
            INFO("tier " << FeatureTierName(tier) << ": supported=" << status.bSupported
                         << ", enabled=" << status.bEnabled);
            CHECK_FALSE(status.bSupported);
            CHECK_FALSE(status.bEnabled);
            const std::string sExpected = std::string(FeatureTierName(tier)) + "=unsupported";
            INFO("profile tier line: " << sTierLine);
            CHECK(sTierLine.find(sExpected) != std::string::npos);
        }

        // Lower tier, not a broken device: every other tier still reports what the native device did.
        for (uint8_t i = 0; i < static_cast<uint8_t>(FeatureTier::COUNT); ++i)
        {
            const FeatureTier tier = static_cast<FeatureTier>(i);
            if (IsM8Tier(tier)) continue;
            const FeatureTierStatus status = lowerTier.device.GetFeatureTierStatus(tier);
            INFO("non-M8 tier " << FeatureTierName(tier) << ": supported=" << status.bSupported
                                << ", enabled=" << status.bEnabled);
            CHECK(status.bSupported == NativeStatus(tier).bSupported);
            CHECK(status.bEnabled == NativeStatus(tier).bEnabled);
        }

        // The device is still usable at the lower tier.
        lowerTier.device.ExecuteImmediateCommand([](VkCommandBuffer) {});

        // The graph rejects each kernel at AddNode, naming the node, shader and missing feature.
        ScopedAllocator allocator(lowerTier.device);
        CheckShaderRejectedByTier(lowerTier.device, allocator.Get(), "Storage8Denied", "storage8", "shaderInt8");
        CheckShaderRejectedByTier(lowerTier.device, allocator.Get(), "Dp4aDenied", "dp4a", "shaderIntegerDotProduct");
    }

    // Second profile: only shaderIntegerDotProduct is false, so the three 8-bit tiers keep their native
    // values and the 8-bit shader passes AddNode; the four bits are independent optional tiers.
    {
        ScopedEnvironmentVariable profileDirs("VK_KHRONOS_PROFILES_PROFILE_DIRS", sProfileDir.c_str());
        ScopedEnvironmentVariable profileName("VK_KHRONOS_PROFILES_PROFILE_NAME", kNoDotProductProfile);
        ScopedEnvironmentVariable simulate("VK_KHRONOS_PROFILES_SIMULATE_CAPABILITIES", "SIMULATE_FEATURES_BIT");
        ScopedEnvironmentVariable portability("VK_KHRONOS_PROFILES_EMULATE_PORTABILITY", "false");
        ProfileDevice noDotDevice;

        REQUIRE(noDotDevice.device.GetDevice() != VK_NULL_HANDLE);
        const std::string sTierLine = FormatFeatureTiers(noDotDevice.device);
        std::cerr << "[profiles test] " << kNoDotProductProfile << " lower-tier device (validation: layer="
                  << (noDotDevice.device.IsValidationLayerEnabled() ? "enabled" : "NOT enabled")
                  << ", messenger=" << (noDotDevice.device.HasDebugMessenger() ? "installed" : "NOT installed")
                  << "): " << sTierLine << std::endl;
        const FeatureTierStatus dotProduct = noDotDevice.device.GetFeatureTierStatus(FeatureTier::IntegerDotProduct);
        INFO("tier shaderIntegerDotProduct: supported=" << dotProduct.bSupported
                                                        << ", enabled=" << dotProduct.bEnabled);
        CHECK_FALSE(dotProduct.bSupported);
        CHECK_FALSE(dotProduct.bEnabled);
        const std::string sExpectedDot = "shaderIntegerDotProduct=unsupported";
        CHECK(sTierLine.find(sExpectedDot) != std::string::npos);

        bool bNativeThree8BitEnabled = true;
        for (const FeatureTier tier :
             {FeatureTier::Int8, FeatureTier::StorageBuffer8BitAccess, FeatureTier::UniformAndStorageBuffer8BitAccess})
        {
            const FeatureTierStatus status = noDotDevice.device.GetFeatureTierStatus(tier);
            INFO("tier " << FeatureTierName(tier) << ": supported=" << status.bSupported
                         << ", enabled=" << status.bEnabled);
            CHECK(status.bSupported == NativeStatus(tier).bSupported);
            CHECK(status.bEnabled == NativeStatus(tier).bEnabled);
            if (!status.bEnabled) bNativeThree8BitEnabled = false;
        }

        ScopedAllocator allocator(noDotDevice.device);
        CheckShaderRejectedByTier(noDotDevice.device, allocator.Get(), "Dp4aDeniedNoDot", "dp4a",
                                  "shaderIntegerDotProduct");

        // The 8-bit shader's tiers are still enabled, so AddNode accepts it. The node is never built
        // (this device has no heap), which is also why only AddNode - the tier check - is exercised.
        if (bNativeThree8BitEnabled)
        {
            VkGraphResourceAllocator graphAllocator(noDotDevice.device, allocator.Get());
            const TestShaderSource shaderSource;
            RenderGraphBuilder builder(RenderGraphServices{
                .device = &noDotDevice.device, .resourceAllocator = &graphAllocator, .shaderSource = &shaderSource});
            AddOutputBuffer(builder);
            CHECK_NOTHROW(builder.AddNode(RejectedShaderNode("Storage8Allowed", "storage8")));
        }
        else
        {
            WARN(
                "the native 8-bit tiers are not enabled, so the 8-bit shader's positive AddNode under the "
                "no-dot-product profile was not exercised");
        }
    }
}
