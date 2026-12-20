// Device-free node-shape validation (#132, #375).
//
// A node's queue type decides whether it has a pipeline. The declarations that cannot produce one are
// rejected at AddNode (through ValidateNodeShape) rather than later at Build, and this binary checks the
// rules without creating a Vulkan instance, device or heap.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <limits>
#include <string>

#include "RenderGraph/RenderGraphBuilder.h"

namespace
{
using namespace Muyo::RenderGraph;
using Catch::Matchers::ContainsSubstring;

RenderGraphNodeCreateInfo NodeOfType(const std::string& name, QueueType queueType)
{
    RenderGraphNodeCreateInfo info;
    info.nodeName = name;
    info.queueType = queueType;
    return info;
}

/// A graphics node with one depth/stencil attachment use and an execute callback, so a clear declaration
/// can be exercised without a device. The resource is never resolved: `ValidateNodeShape` is device-free.
RenderGraphNodeCreateInfo DepthNode(const std::string& name)
{
    RenderGraphNodeCreateInfo info = NodeOfType(name, QueueType::GRAPHICS);
    info.execute = [](RenderGraphNodeContext&) {};
    info.resourceUses = {{.handle = ResourceHandle("Depth"),
                          .io = ResourceIOType::WRITE,
                          .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
                          .kind = ResourceKind::IMAGE}};
    return info;
}
}  // namespace

TEST_CASE("RenderGraph node shape: CPU and COPY nodes reject shader names", "[RenderGraph][NodeShape][DeviceFree]")
{
    // Before #375 these declarations were accepted. CompileRenderGraphNode acquired static heap descriptors
    // for the shaders and then created no pipeline, and Execute skipped pipeline == VK_NULL_HANDLE, so the
    // slots were consumed for nothing.
    {
        RenderGraphNodeCreateInfo cpu = NodeOfType("CpuWithShader", QueueType::CPU);
        cpu.shaderNames = {"ignored"};
        CHECK_THROWS_WITH(ValidateNodeShape(cpu), ContainsSubstring("CPU node 'CpuWithShader'") &&
                                                      ContainsSubstring("creates no pipeline") &&
                                                      ContainsSubstring("shaderNames and rtShaderNames"));
    }
    {
        RenderGraphNodeCreateInfo cpu = NodeOfType("CpuWithRtShader", QueueType::CPU);
        cpu.rtShaderNames = {"ignored"};
        CHECK_THROWS_WITH(ValidateNodeShape(cpu),
                          ContainsSubstring("CPU node 'CpuWithRtShader'") && ContainsSubstring("creates no pipeline"));
    }
    {
        RenderGraphNodeCreateInfo copy = NodeOfType("CopyWithShader", QueueType::COPY);
        copy.execute = [](RenderGraphNodeContext&) {};
        copy.shaderNames = {"ignored"};
        CHECK_THROWS_WITH(ValidateNodeShape(copy),
                          ContainsSubstring("COPY node 'CopyWithShader'") && ContainsSubstring("creates no pipeline"));
    }
    {
        RenderGraphNodeCreateInfo copy = NodeOfType("CopyWithRtShader", QueueType::COPY);
        copy.execute = [](RenderGraphNodeContext&) {};
        copy.rtShaderNames = {"ignored"};
        CHECK_THROWS_WITH(ValidateNodeShape(copy), ContainsSubstring("COPY node 'CopyWithRtShader'") &&
                                                       ContainsSubstring("creates no pipeline"));
    }
}

TEST_CASE("RenderGraph node shape: shaderless CPU and COPY nodes stay valid", "[RenderGraph][NodeShape][DeviceFree]")
{
    // A CPU node runs host-side and needs neither a pipeline nor an execute callback.
    CHECK_NOTHROW(ValidateNodeShape(NodeOfType("CpuNode", QueueType::CPU)));

    // A COPY node is a GPU node, so it still needs an execute callback; with one it is a shaderless no-op.
    RenderGraphNodeCreateInfo copy = NodeOfType("CopyNode", QueueType::COPY);
    copy.execute = [](RenderGraphNodeContext&) {};
    CHECK_NOTHROW(ValidateNodeShape(copy));
}

TEST_CASE("RenderGraph node shape: the existing shader-count and execute rules are unchanged",
          "[RenderGraph][NodeShape][DeviceFree]")
{
    RenderGraphNodeCreateInfo gpu = NodeOfType("GpuNoExecute", QueueType::GRAPHICS);
    CHECK_THROWS_WITH(ValidateNodeShape(gpu), ContainsSubstring("is a GPU node with no execute callback"));

    RenderGraphNodeCreateInfo graphics = NodeOfType("Graphics", QueueType::GRAPHICS);
    graphics.execute = [](RenderGraphNodeContext&) {};
    graphics.shaderNames = {"only.vert"};
    CHECK_THROWS_WITH(ValidateNodeShape(graphics), ContainsSubstring("Graphics node 'Graphics' declares 1 shader(s)"));
    graphics.shaderNames = {"forward.vert", "forward.frag"};
    CHECK_NOTHROW(ValidateNodeShape(graphics));

    RenderGraphNodeCreateInfo compute = NodeOfType("Compute", QueueType::COMPUTE);
    compute.execute = [](RenderGraphNodeContext&) {};
    compute.shaderNames = {"one.comp", "two.comp"};
    CHECK_THROWS_WITH(ValidateNodeShape(compute), ContainsSubstring("Compute node 'Compute' declares 2 shader(s)"));
    compute.shaderNames = {"one.comp"};
    CHECK_NOTHROW(ValidateNodeShape(compute));
}

TEST_CASE("RenderGraph node shape: depth/stencil clear values are validated and defaulted",
          "[RenderGraph][NodeShape][DeviceFree]")
{
    // Unset keeps the historical depth clear (1.0f); a declared reversed-Z clear (0.0f) is accepted.
    CHECK_NOTHROW(ValidateNodeShape(DepthNode("DefaultDepthClear")));

    RenderGraphNodeCreateInfo reversedZ = DepthNode("ReversedZClear");
    reversedZ.depthStencilClearValue = VkClearDepthStencilValue{.depth = 0.0F, .stencil = 0};
    CHECK_NOTHROW(ValidateNodeShape(reversedZ));

    RenderGraphNodeCreateInfo stencilClear = DepthNode("StencilClear");
    stencilClear.depthStencilClearValue = VkClearDepthStencilValue{.depth = 1.0F, .stencil = 255};
    CHECK_NOTHROW(ValidateNodeShape(stencilClear));

    // A depth clear with no depth attachment is a declaration error, not a value the graph silently ignores.
    RenderGraphNodeCreateInfo noDepth = NodeOfType("NoDepth", QueueType::GRAPHICS);
    noDepth.execute = [](RenderGraphNodeContext&) {};
    noDepth.depthStencilClearValue = VkClearDepthStencilValue{.depth = 0.0F, .stencil = 0};
    CHECK_THROWS_WITH(ValidateNodeShape(noDepth), ContainsSubstring("Node 'NoDepth' declares depthStencilClearValue") &&
                                                      ContainsSubstring("no DEPTH_STENCIL_ATTACHMENT use"));

    // VK_EXT_depth_range_unrestricted is not enabled, so depth stays in [0, 1] and finite.
    RenderGraphNodeCreateInfo negative = DepthNode("NegativeDepthClear");
    negative.depthStencilClearValue = VkClearDepthStencilValue{.depth = -0.25F, .stencil = 0};
    CHECK_THROWS_WITH(ValidateNodeShape(negative),
                      ContainsSubstring("depthStencilClearValue.depth") && ContainsSubstring("finite and in [0, 1]"));

    RenderGraphNodeCreateInfo aboveOne = DepthNode("AboveOneDepthClear");
    aboveOne.depthStencilClearValue = VkClearDepthStencilValue{.depth = 1.5F, .stencil = 0};
    CHECK_THROWS_WITH(ValidateNodeShape(aboveOne), ContainsSubstring("finite and in [0, 1]"));

    RenderGraphNodeCreateInfo nanDepth = DepthNode("NanDepthClear");
    nanDepth.depthStencilClearValue =
        VkClearDepthStencilValue{.depth = std::numeric_limits<float>::quiet_NaN(), .stencil = 0};
    CHECK_THROWS_WITH(ValidateNodeShape(nanDepth), ContainsSubstring("finite and in [0, 1]"));

    // The stencil aspect is at most 8 bits, so 255 is the largest meaningful clear value.
    RenderGraphNodeCreateInfo stencilAboveMax = DepthNode("StencilAboveMax");
    stencilAboveMax.depthStencilClearValue = VkClearDepthStencilValue{.depth = 0.0F, .stencil = 256};
    CHECK_THROWS_WITH(ValidateNodeShape(stencilAboveMax),
                      ContainsSubstring("depthStencilClearValue.stencil = 256") && ContainsSubstring("above 255"));

    // A dynamic-rendering node has one depth/stencil attachment; a second one would be silently dropped
    // by the single depth attachment the graph records.
    RenderGraphNodeCreateInfo twoDepths = DepthNode("TwoDepths");
    twoDepths.resourceUses.push_back({.handle = ResourceHandle("Depth2"),
                                      .io = ResourceIOType::WRITE,
                                      .usage = ResourceUsage::DEPTH_STENCIL_ATTACHMENT,
                                      .kind = ResourceKind::IMAGE});
    CHECK_THROWS_WITH(ValidateNodeShape(twoDepths), ContainsSubstring("declares 2 DEPTH_STENCIL_ATTACHMENT uses") &&
                                                        ContainsSubstring("at most one depth/stencil attachment"));
}
