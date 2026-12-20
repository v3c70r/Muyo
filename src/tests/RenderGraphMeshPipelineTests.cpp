// Mesh-shader graphics pipelines through the graph (#397 M1).
//
// The main case is the first-slice acceptance path: a compute node writes a
// VkDrawMeshTasksIndirectCommandEXT and its count through the descriptor heap, and a mesh + fragment
// graphics node consumes both buffers as INDIRECT_BUFFER READ and draws through
// vkCmdDrawMeshTasksIndirectCountEXT - with no vertex buffer, no vertex input and no input assembly.
// The node also binds a heap storage buffer from the mesh stage, so the pipeline really uses the heap.
// The pipeline must be reused by a second Build(), and every run is validation-clean (the fixture's
// debug callback aborts on an ERROR VUID).
//
// The negative cases create the same mesh node on a device without the mesh or task feature enabled and
// require a named declaration error before vkCreateShaderModule could produce a validation VUID.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "DescriptorHeapService.h"
#include "LibraryTestDevice.h"
#include "MeshTestShaders.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/ShaderSourceProvider.h"
#include "TestShaderSources.h"
#include "VkExtFuncsLoader.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

constexpr uint32_t kExtent = 8;
constexpr uint32_t kPixelCount = kExtent * kExtent;
constexpr size_t kReadbackBytes = static_cast<size_t>(kPixelCount) * 4;
constexpr uint32_t kMeshSentinel = 42;

constexpr std::array<uint8_t, 4> kBlue{0, 0, 255, 255};
constexpr std::array<uint8_t, 4> kGreen{0, 255, 0, 255};

class MeshTestShaderSource final : public IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "meshIndirect.comp") return WordsOf(Muyo::TestShaders::MeshIndirectWords);
        if (shaderName == "meshPass.mesh") return WordsOf(Muyo::TestShaders::MeshPassWords);
        if (shaderName == "meshPass.frag") return WordsOf(Muyo::TestShaders::MeshPassFragmentWords);
        if (shaderName == "meshTask.task") return WordsOf(Muyo::TestShaders::MeshTaskWords);
        return std::nullopt;
    }
};

/// The compiled pipeline a node was last built with, or VK_NULL_HANDLE when the node is absent.
VkPipeline FindPipeline(RenderGraphBuilder& builder, const std::string& name)
{
    for (const CompiledRenderGraphNode& node : builder.GetCompiledGraph().GetNodes())
    {
        if (node.name == name) return node.pipeline;
    }
    return VK_NULL_HANDLE;
}

/// The compiled node named `name`, or nullptr when it is absent.
const CompiledRenderGraphNode* FindNode(RenderGraphBuilder& builder, const std::string& name)
{
    for (const CompiledRenderGraphNode& node : builder.GetCompiledGraph().GetNodes())
    {
        if (node.name == name) return &node;
    }
    return nullptr;
}

IGraphBuffer* ResolveMutableBuffer(RenderGraphBuilder& builder, const ResourceHandle& handle)
{
    IGraphResource* pResource = builder.ResolveResource(handle);
    REQUIRE(pResource != nullptr);
    REQUIRE(pResource->GetResourceKind() == ResourceKind::BUFFER);
    return static_cast<IGraphBuffer*>(pResource);
}

/// The mesh node's resource declarations: two indirect buffers, one heap output and one colour target,
/// and no vertex or index buffer.
std::vector<ResourceUse> MeshNodeUses()
{
    return {
        {.handle = ResourceHandle("MeshDrawCommands"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::INDIRECT_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MeshDrawCount"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::INDIRECT_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MeshOutput"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::STORAGE_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MeshColor"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::COLOR_ATTACHMENT,
         .kind = ResourceKind::IMAGE},
    };
}

/// Declare the resources and nodes of the mesh-pipeline graph. `bWithTask` adds the task shader stage.
void DeclareMeshGraph(RenderGraphBuilder& builder, bool bWithTask)
{
    builder.AddResource("MeshDrawCommands", BufferResourceDesc{.count = 1,
                                                               .stride = sizeof(VkDrawMeshTasksIndirectCommandEXT),
                                                               .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                               .memoryProperties = GraphMemoryUsage::GpuOnly,
                                                               .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("MeshDrawCount", BufferResourceDesc{.count = 1,
                                                            .stride = sizeof(uint32_t),
                                                            .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                                                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                            .memoryProperties = GraphMemoryUsage::GpuOnly,
                                                            .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("MeshOutput", BufferResourceDesc{.count = 4,
                                                         .stride = sizeof(uint32_t),
                                                         .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                         .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                         .lifetime = ResourceLifetime::Persistent});
    builder.AddResource(
        "MeshColor", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                       .extent = {kExtent, kExtent},
                                       .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                       .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("MeshReadback", BufferResourceDesc{.count = kReadbackBytes,
                                                           .stride = 1,
                                                           .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                           .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                                           .lifetime = ResourceLifetime::Persistent});

    // The culling stand-in: writes the indirect command (1, 1, 1) and count 1 through the heap.
    RenderGraphNodeCreateInfo cull;
    cull.nodeName = "MeshCull";
    cull.queueType = QueueType::COMPUTE;
    cull.resourceUses = {
        {.handle = ResourceHandle("MeshDrawCommands"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::DRAW_COMMAND_BUFFER,
         .kind = ResourceKind::BUFFER},
        {.handle = ResourceHandle("MeshDrawCount"),
         .io = ResourceIOType::WRITE,
         .usage = ResourceUsage::DRAW_COMMAND_BUFFER,
         .kind = ResourceKind::BUFFER},
    };
    cull.shaderNames = {"meshIndirect.comp"};
    cull.execute = [](RenderGraphNodeContext& context)
    {
        const std::optional<uint32_t> commandIndex =
            context.GetHeapIndex(ResourceHandle("MeshDrawCommands"), ResourceUsage::DRAW_COMMAND_BUFFER);
        const std::optional<uint32_t> countIndex =
            context.GetHeapIndex(ResourceHandle("MeshDrawCount"), ResourceUsage::DRAW_COMMAND_BUFFER);
        REQUIRE(commandIndex.has_value());
        REQUIRE(countIndex.has_value());
        struct Push
        {
            uint32_t commandIndex;
            uint32_t countIndex;
        };
        const Push push{*commandIndex, *countIndex};
        context.PushData(0, std::as_bytes(std::span{&push, 1}));
        vkCmdDispatch(context.commandBuffer, 1, 1, 1);
    };
    builder.AddNode(cull);

    // The mesh + fragment draw. No vertex or index buffer is declared, and both indirect buffers are
    // consumed by the fixed-function draw command rather than read through a heap descriptor.
    RenderGraphNodeCreateInfo mesh;
    mesh.nodeName = "MeshPass";
    mesh.queueType = QueueType::GRAPHICS;
    mesh.resourceUses = MeshNodeUses();
    mesh.shaderNames = bWithTask ? std::vector<std::string>{"meshTask.task", "meshPass.mesh", "meshPass.frag"}
                                 : std::vector<std::string>{"meshPass.mesh", "meshPass.frag"};
    mesh.psoDesc.rasterState.cullMode = CullMode::NONE;
    mesh.psoDesc.depthStencilState = {.depthTestEnable = false,
                                      .depthWriteEnable = false,
                                      .depthCompare = CompareOp::LESS_EQUAL,
                                      .stencilEnable = false};
    mesh.psoDesc.blendState.attachmentCount = 1;
    mesh.psoDesc.blendState.attachments[0].blendEnable = false;
    VkClearValue clearColor{};
    clearColor.color.float32[0] = 0.0F;
    clearColor.color.float32[1] = 0.0F;
    clearColor.color.float32[2] = 1.0F;
    clearColor.color.float32[3] = 1.0F;
    mesh.attachmentClearValues = {clearColor};
    mesh.execute = [](RenderGraphNodeContext& context)
    {
        REQUIRE(VkExt::vkCmdDrawMeshTasksIndirectCountEXT != nullptr);
        const std::optional<uint32_t> outputIndex =
            context.GetHeapIndex(ResourceHandle("MeshOutput"), ResourceUsage::STORAGE_BUFFER);
        REQUIRE(outputIndex.has_value());
        struct Push
        {
            uint32_t outputIndex;
            uint32_t padding;
        };
        const Push push{*outputIndex, 0};
        context.PushData(0, std::as_bytes(std::span{&push, 1}));

        auto* pCommands = context.GetResource<IGraphBuffer>("MeshDrawCommands");
        auto* pCount = context.GetResource<IGraphBuffer>("MeshDrawCount");
        REQUIRE(pCommands != nullptr);
        REQUIRE(pCount != nullptr);
        VkExt::vkCmdDrawMeshTasksIndirectCountEXT(context.commandBuffer, pCommands->buffer(), 0, pCount->buffer(), 0, 1,
                                                  static_cast<uint32_t>(sizeof(VkDrawMeshTasksIndirectCommandEXT)));
    };
    builder.AddNode(mesh);

    RenderGraphNodeCreateInfo readback;
    readback.nodeName = "MeshReadback";
    readback.queueType = QueueType::COPY;
    readback.resourceUses = {
        {.handle = ResourceHandle("MeshColor"),
         .io = ResourceIOType::READ,
         .usage = ResourceUsage::TRANSFER_SOURCE,
         .kind = ResourceKind::IMAGE},
        {.handle = ResourceHandle("MeshReadback"),
         .io = ResourceIOType::TRANSFER_WRITE,
         .usage = ResourceUsage::TRANSFER_DEST,
         .kind = ResourceKind::BUFFER},
    };
    readback.execute = [](RenderGraphNodeContext& context)
    {
        auto* pColor = context.GetResource<IGraphImage>("MeshColor");
        auto* pReadback = context.GetResource<IGraphBuffer>("MeshReadback");
        REQUIRE(pColor != nullptr);
        REQUIRE(pReadback != nullptr);
        VkBufferImageCopy region{};
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = 0;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = {kExtent, kExtent, 1};
        vkCmdCopyImageToBuffer(context.commandBuffer, pColor->getImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               pReadback->buffer(), 1, &region);
    };
    builder.AddNode(readback);
}

/// Zero the graph-owned mesh output buffer so a skipped mesh draw cannot leave the sentinel behind.
void ClearMeshOutput(RenderGraphBuilder& builder)
{
    IGraphBuffer* pOutput = ResolveMutableBuffer(builder, "MeshOutput");
    auto* pValues = static_cast<uint32_t*>(pOutput->Map());
    REQUIRE(pValues != nullptr);
    pValues[0] = 0;
    pOutput->Unmap();
}

/// Read the colour target and the mesh output after an execution and check both.
void CheckMeshOutput(RenderGraphBuilder& builder)
{
    IGraphBuffer* pReadback = ResolveMutableBuffer(builder, "MeshReadback");
    const auto* pPixels = static_cast<const uint8_t*>(pReadback->Map());
    REQUIRE(pPixels != nullptr);
    for (uint32_t i = 0; i < kPixelCount; ++i)
    {
        std::array<uint8_t, 4> pixel{};
        std::memcpy(pixel.data(), pPixels + static_cast<size_t>(i) * 4, pixel.size());
        CHECK(pixel == kGreen);
    }
    pReadback->Unmap();

    IGraphBuffer* pOutput = ResolveMutableBuffer(builder, "MeshOutput");
    const auto* pValues = static_cast<const uint32_t*>(pOutput->Map());
    REQUIRE(pValues != nullptr);
    CHECK(pValues[0] == kMeshSentinel);
    pOutput->Unmap();
}
}  // namespace

TEST_CASE("RenderGraph mesh pipeline: mesh + fragment consumes a GPU-written indirect count and reuses the pipeline",
          "[RenderGraphBuilder][MeshPipeline][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireMesh();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const MeshTestShaderSource shaderSource;

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    DeclareMeshGraph(builder, false);
    builder.Build();

    // The mesh node declares the command and count buffers as INDIRECT_BUFFER READ and has no vertex or
    // index buffer use. The compute node writes both as DRAW_COMMAND_BUFFER, which is the heap-bound
    // role whose barrier source is COMPUTE_SHADER / SHADER_WRITE.
    const CompiledRenderGraphNode* pMeshNode = FindNode(builder, "MeshPass");
    REQUIRE(pMeshNode != nullptr);
    size_t indirectReadCount = 0;
    for (const ResolvedResourceUse& use : pMeshNode->resourceUses)
    {
        CHECK(use.usage != ResourceUsage::VERTEX_BUFFER);
        CHECK(use.usage != ResourceUsage::INDEX_BUFFER);
        if (use.usage == ResourceUsage::INDIRECT_BUFFER && use.io == ResourceIOType::READ) ++indirectReadCount;
    }
    CHECK(indirectReadCount == 2);
    // The indirect buffers are consumed by the draw command, not through heap descriptors: the mesh node's
    // only static heap descriptor is its storage-buffer output.
    const std::string commandKey =
        std::string("MeshDrawCommands#") + std::to_string(static_cast<uint32_t>(ResourceUsage::INDIRECT_BUFFER));
    const std::string countKey =
        std::string("MeshDrawCount#") + std::to_string(static_cast<uint32_t>(ResourceUsage::INDIRECT_BUFFER));
    CHECK(pMeshNode->heapIndices.find(commandKey) == pMeshNode->heapIndices.end());
    CHECK(pMeshNode->heapIndices.find(countKey) == pMeshNode->heapIndices.end());

    // The culling node writes both buffers through the heap as DRAW_COMMAND_BUFFER: the barrier source is
    // the compute stage and a shader store, which the mesh node's INDIRECT_BUFFER read waits on.
    const CompiledRenderGraphNode* pCullNode = FindNode(builder, "MeshCull");
    REQUIRE(pCullNode != nullptr);
    size_t commandWriteCount = 0;
    size_t countWriteCount = 0;
    for (const ResolvedResourceUse& use : pCullNode->resourceUses)
    {
        if (use.usage != ResourceUsage::DRAW_COMMAND_BUFFER || use.io != ResourceIOType::WRITE) continue;
        if (use.handle == "MeshDrawCommands") ++commandWriteCount;
        if (use.handle == "MeshDrawCount") ++countWriteCount;
    }
    CHECK(commandWriteCount == 1);
    CHECK(countWriteCount == 1);

    const VkPipeline firstMeshPipeline = FindPipeline(builder, "MeshPass");
    REQUIRE(firstMeshPipeline != VK_NULL_HANDLE);

    ClearMeshOutput(builder);
    builder.Execute();
    builder.WaitIdle();
    CheckMeshOutput(builder);

    // A second Build() over the same declaration must borrow the cached pipeline, not create another one,
    // and the borrowed pipeline must still draw correctly.
    builder.Build();
    const VkPipeline secondMeshPipeline = FindPipeline(builder, "MeshPass");
    REQUIRE(secondMeshPipeline != VK_NULL_HANDLE);
    CHECK(secondMeshPipeline == firstMeshPipeline);
    ClearMeshOutput(builder);
    builder.Execute();
    builder.WaitIdle();
    CheckMeshOutput(builder);
}

TEST_CASE("RenderGraph mesh pipeline: task + mesh + fragment runs when taskShader is enabled",
          "[RenderGraphBuilder][MeshPipeline][DescriptorHeap]")
{
    // Task shaders are optional in M1; when the device exposes taskShader and the caller requests it,
    // the same mesh node compiles as task + mesh + fragment with no vertex input or input assembly.
    HeapTestDevice fixture(/*requestMeshShader=*/true, /*requestTaskShader=*/true);
    fixture.RequireMesh(/*bRequireTaskShader=*/true);
    REQUIRE(fixture.device.IsTaskShaderEnabled());
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const MeshTestShaderSource shaderSource;

    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    DeclareMeshGraph(builder, /*bWithTask=*/true);
    builder.Build();

    const CompiledRenderGraphNode* pMeshNode = FindNode(builder, "MeshPass");
    REQUIRE(pMeshNode != nullptr);
    for (const ResolvedResourceUse& use : pMeshNode->resourceUses)
    {
        CHECK(use.usage != ResourceUsage::VERTEX_BUFFER);
        CHECK(use.usage != ResourceUsage::INDEX_BUFFER);
    }
    REQUIRE(FindPipeline(builder, "MeshPass") != VK_NULL_HANDLE);

    ClearMeshOutput(builder);
    builder.Execute();
    builder.WaitIdle();
    CheckMeshOutput(builder);
}

TEST_CASE("RenderGraph mesh pipeline: a mesh node without the mesh feature fails by name before module creation",
          "[RenderGraphBuilder][MeshPipeline][DescriptorHeap]")
{
    // The device has the descriptor heap but was created without VK_EXT_mesh_shader, so the mesh shader
    // module cannot be created. The graph must reject the declaration naming the feature rather than let
    // vkCreateShaderModule raise a validation error (the fixture's debug callback aborts on one).
    HeapTestDevice fixture(/*requestMeshShader=*/false);
    fixture.RequireHeap();
    REQUIRE_FALSE(fixture.device.IsMeshShaderEnabled());
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const MeshTestShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.AddResource("MeshPassColor", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                           .extent = {kExtent, kExtent},
                                                           .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});

    RenderGraphNodeCreateInfo mesh;
    mesh.nodeName = "MeshWithoutFeature";
    mesh.queueType = QueueType::GRAPHICS;
    mesh.resourceUses = {{.handle = ResourceHandle("MeshPassColor"),
                          .io = ResourceIOType::WRITE,
                          .usage = ResourceUsage::COLOR_ATTACHMENT,
                          .kind = ResourceKind::IMAGE}};
    mesh.shaderNames = {"meshPass.mesh", "meshPass.frag"};
    mesh.psoDesc.blendState.attachmentCount = 1;
    mesh.execute = [](RenderGraphNodeContext&) {};

    CHECK_THROWS_WITH(builder.AddNode(mesh), ContainsSubstring("Node 'MeshWithoutFeature'") &&
                                                 ContainsSubstring("meshShader") &&
                                                 ContainsSubstring("VK_EXT_mesh_shader"));
}

TEST_CASE("RenderGraph mesh pipeline: a task stage without the task feature fails by name before module creation",
          "[RenderGraphBuilder][MeshPipeline][DescriptorHeap]")
{
    // HeapTestDevice enables meshShader but leaves taskShader off by default. A task + mesh + fragment
    // declaration must be rejected naming taskShader rather than reaching vkCreateShaderModule.
    HeapTestDevice fixture;
    fixture.RequireMesh(/*bRequireTaskShader=*/false);
    REQUIRE_FALSE(fixture.device.IsTaskShaderEnabled());
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const MeshTestShaderSource shaderSource;
    RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                   .resourceAllocator = &graphAllocator,
                                                   .descriptorHeap = &heap,
                                                   .shaderSource = &shaderSource});
    builder.AddResource("MeshPassColor", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                           .extent = {kExtent, kExtent},
                                                           .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});

    RenderGraphNodeCreateInfo mesh;
    mesh.nodeName = "TaskWithoutFeature";
    mesh.queueType = QueueType::GRAPHICS;
    mesh.resourceUses = {{.handle = ResourceHandle("MeshPassColor"),
                          .io = ResourceIOType::WRITE,
                          .usage = ResourceUsage::COLOR_ATTACHMENT,
                          .kind = ResourceKind::IMAGE}};
    mesh.shaderNames = {"meshTask.task", "meshPass.mesh", "meshPass.frag"};
    mesh.psoDesc.blendState.attachmentCount = 1;
    mesh.execute = [](RenderGraphNodeContext&) {};

    CHECK_THROWS_WITH(builder.AddNode(mesh), ContainsSubstring("Node 'TaskWithoutFeature'") &&
                                                 ContainsSubstring("taskShader") &&
                                                 ContainsSubstring("VK_EXT_mesh_shader"));
}

TEST_CASE("RenderGraph mesh pipeline: a mesh node rejects vertex and index buffer roles by name",
          "[RenderGraphBuilder][MeshPipeline][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireMesh();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const MeshTestShaderSource shaderSource;

    const auto addMeshNodeWithUse = [&](const std::string& name, const ResourceUse& extraUse)
    {
        RenderGraphBuilder builder(RenderGraphServices{.device = &fixture.device,
                                                       .resourceAllocator = &graphAllocator,
                                                       .descriptorHeap = &heap,
                                                       .shaderSource = &shaderSource});
        builder.AddResource("MeshPassColor", ImageResourceDesc{.format = VK_FORMAT_R8G8B8A8_UNORM,
                                                               .extent = {kExtent, kExtent},
                                                               .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT});
        builder.AddResource("MeshGeometry", BufferResourceDesc{.count = 32,
                                                               .stride = 1,
                                                               .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                                                        VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                                                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                               .memoryProperties = GraphMemoryUsage::CpuToGpu});
        RenderGraphNodeCreateInfo mesh;
        mesh.nodeName = name;
        mesh.queueType = QueueType::GRAPHICS;
        mesh.resourceUses = {
            {.handle = ResourceHandle("MeshPassColor"),
             .io = ResourceIOType::WRITE,
             .usage = ResourceUsage::COLOR_ATTACHMENT,
             .kind = ResourceKind::IMAGE},
            extraUse,
        };
        mesh.shaderNames = {"meshPass.mesh", "meshPass.frag"};
        mesh.psoDesc.blendState.attachmentCount = 1;
        mesh.execute = [](RenderGraphNodeContext&) {};
        return builder.AddNode(mesh);
    };

    const ResourceUse vertexUse{.handle = ResourceHandle("MeshGeometry"),
                                .io = ResourceIOType::READ,
                                .usage = ResourceUsage::VERTEX_BUFFER,
                                .kind = ResourceKind::BUFFER};
    CHECK_THROWS_WITH(addMeshNodeWithUse("MeshWithVertexBuffer", vertexUse),
                      ContainsSubstring("Node 'MeshWithVertexBuffer'") && ContainsSubstring("VERTEX_BUFFER") &&
                          ContainsSubstring("mesh pipeline has no vertex input stage"));

    const ResourceUse indexUse{.handle = ResourceHandle("MeshGeometry"),
                               .io = ResourceIOType::READ,
                               .usage = ResourceUsage::INDEX_BUFFER,
                               .kind = ResourceKind::BUFFER};
    CHECK_THROWS_WITH(addMeshNodeWithUse("MeshWithIndexBuffer", indexUse),
                      ContainsSubstring("Node 'MeshWithIndexBuffer'") && ContainsSubstring("INDEX_BUFFER") &&
                          ContainsSubstring("mesh pipeline has no vertex input stage"));
}
