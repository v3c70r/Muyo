// Compile-only guard for the VMA-free public graph surface (#293).
//
// The `vma_free_header_probe` target in CMakeLists.txt compiles this translation unit with a shadowing
// `vk_mem_alloc.h` that `#error`s, ahead of the real VMA include directory that `muyo_device` exports.
// It includes every stated public graph header and implements the allocator interface the way a consumer
// without VMA would, so a VMA include or type returning to the graph's public surface fails the build
// instead of being caught only by a manual compile.

#include <cstddef>
#include <memory>
#include <string>

#include "RenderGraph/CompiledRenderGraph.h"
#include "RenderGraph/MuyoVersion.h"
#include "RenderGraph/PSODesc.h"
#include "RenderGraph/PipelineCache.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphExecuteInfo.h"
#include "RenderGraph/RenderGraphExecutionPlan.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/RenderGraphNodeResource.h"
#include "RenderGraph/RenderGraphResourceDesc.h"
#include "RenderGraph/RenderGraphResourceHandle.h"
#include "RenderGraph/RenderGraphResources.h"
#include "RenderGraph/RenderGraphShader.h"
#include "RenderGraph/RenderGraphTrace.h"
#include "RenderGraph/ShaderCache.h"
#include "RenderGraph/ShaderSourceProvider.h"
#include "RenderGraph/TransientMemoryPlan.h"

namespace rg = Muyo::RenderGraph;

namespace
{
/// A graph buffer implemented without any allocator header: the interface a VMA-free consumer sees.
class ProbeBuffer final : public rg::IGraphBuffer
{
public:
    VkBuffer buffer() const override { return VK_NULL_HANDLE; }
    size_t GetSize() const override { return 0; }
    size_t GetCapacity() const override { return 0; }
    VkBufferUsageFlags GetBufferUsage() const override { return 0; }
    rg::GraphMemoryUsage GetMemoryUsage() const override { return m_usage; }
    void* Map() override { return nullptr; }
    void Unmap() override {}
    void SetData(const void*, size_t) override {}
    rg::ResourceKind GetResourceKind() const override { return rg::ResourceKind::BUFFER; }
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_BUFFER; }
    void SetDebugName(const std::string&) const override {}

private:
    rg::GraphMemoryUsage m_usage = rg::GraphMemoryUsage::CpuToGpu;
};

/// The allocator interface as a consumer with its own memory manager implements it.
class ProbeAllocator final : public rg::IGraphResourceAllocator
{
public:
    std::unique_ptr<rg::IGraphBuffer> CreateBuffer(size_t, VkBufferUsageFlags, rg::GraphMemoryUsage, const std::string&,
                                                   rg::GraphBufferPool) override
    {
        return std::make_unique<ProbeBuffer>();
    }
    std::unique_ptr<rg::IGraphImage> CreateImage(const VkImageCreateInfo&, rg::GraphMemoryUsage,
                                                 const std::string&) override
    {
        return nullptr;
    }
    VkBuffer CreateUnboundBuffer(VkDeviceSize, VkBufferUsageFlags) override { return VK_NULL_HANDLE; }
    void DestroyUnboundBuffer(VkBuffer) override {}
    VkMemoryRequirements QueryBufferRequirements(VkBuffer) const override { return {}; }
    VkImage CreateUnboundImage(const VkImageCreateInfo&) override { return VK_NULL_HANDLE; }
    void DestroyUnboundImage(VkImage) override {}
    VkMemoryRequirements QueryImageRequirements(VkImage) const override { return {}; }
    rg::GraphMemoryBlock AllocateAliasingBlock(const VkMemoryRequirements&, rg::GraphMemoryUsage) override
    {
        return {};
    }
    void BindBufferToBlock(VkBuffer, rg::GraphMemoryBlock, VkDeviceSize) override {}
    void BindImageToBlock(VkImage, rg::GraphMemoryBlock, VkDeviceSize) override {}
    void FreeAliasingBlock(rg::GraphMemoryBlock&) override {}
    void AllocateBuffer(size_t, VkBufferUsageFlags, rg::GraphMemoryUsage, VkBuffer&, rg::GraphMemoryBlock&) override {}
    void FreeBuffer(VkBuffer&, rg::GraphMemoryBlock&) override {}
    void* MapMemory(rg::GraphMemoryBlock, VkDeviceSize) override { return nullptr; }
    void UnmapMemory(rg::GraphMemoryBlock) override {}
    VkImageView CreateImageView(const VkImageViewCreateInfo&) override { return VK_NULL_HANDLE; }
    void DestroyImageView(VkImageView) override {}
};
}  // namespace

// External linkage so the object file is not just declarations; the target's verdict is that this
// translation unit compiled.
bool RenderGraphVmaFreeHeaderProbe()
{
    rg::BufferResourceDesc desc{};
    desc.memoryProperties = rg::GraphMemoryUsage::Auto;
    rg::TransientMemoryClass cls{};
    cls.memoryUsage = rg::GraphMemoryUsage::GpuOnly;
    ProbeAllocator allocator;
    auto buffer = allocator.CreateBuffer(0, 0, rg::GraphMemoryUsage::CpuToGpu, "probe", rg::GraphBufferPool::Default);
    return buffer && buffer->GetMemoryUsage() == rg::GraphMemoryUsage::CpuToGpu &&
           cls.memoryUsage != desc.memoryProperties;
}
