// Device-free node-shape validation (#132, #375).
//
// A node's queue type decides whether it has a pipeline. The declarations that cannot produce one are
// rejected at AddNode (through ValidateNodeShape) rather than later at Build, and this binary checks the
// rules without creating a Vulkan instance, device or heap.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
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
