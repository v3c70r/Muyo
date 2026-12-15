// Device-free `RenderGraphNodeContext::PushData` contracts (#321, restored from the moved
// `RenderGraphHeapTests.cpp`).
//
// `PushData` is the graph's descriptor-heap push-data entry point, and both of its reachable errors
// happen before any Vulkan call: a context that is not a heap node, and a push range that would exceed
// the device's `maxPushDataSize`. The case runs in the device-free `tests` binary; the heap execution
// cases that use the same entry point live in `RenderGraphHeapBindingTests.cpp` in `rg_tests`.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <cstddef>
#include <cstdint>
#include <span>

#include "DescriptorHeapService.h"
#include "RenderGraph/RenderGraphNodeContext.h"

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
