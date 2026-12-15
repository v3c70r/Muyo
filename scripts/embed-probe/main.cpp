// Out-of-tree consumer of `muyo_rg` through `add_subdirectory` (#338).
//
// The `package` job configures and builds this with only `MUYO_SOURCE_DIR` and the Vulkan SDK on
// `CMAKE_PREFIX_PATH`; this translation unit adds no Vulkan include path. It includes public device and
// graph headers - the device header includes `<vulkan/vulkan.h>` and names descriptor-heap types - and
// constructs device-free values. Without the Vulkan headers as a PUBLIC usage requirement of the
// library, this fails on `PFN_vkCmdPushDataEXT` / `VkPhysicalDeviceDescriptorHeapPropertiesEXT` from an
// older system header (#338).
#include <RenderDevice/VkRenderDevice.h>
#include <RenderGraph/RenderGraphBuilder.h>

#include <cstdio>

int main()
{
    Muyo::VkRenderDevice device;
    const VkPhysicalDeviceDescriptorHeapPropertiesEXT& heapProperties = device.GetDescriptorHeapProperties();

    std::printf(
        "muyo_rg embed probe: heap supported before CreateDevice=%d, maxResourceHeapSize=%llu, "
        "sType=OK\n",
        device.IsDescriptorHeapSupported() ? 1 : 0,
        static_cast<unsigned long long>(heapProperties.maxResourceHeapSize));

    // The values are the device's defaults before CreateDevice: no query has run, and the descriptor-heap
    // types above only compile against headers that define VK_EXT_descriptor_heap.
    if (device.IsDescriptorHeapSupported() || heapProperties.maxResourceHeapSize != 0 ||
        heapProperties.sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_HEAP_PROPERTIES_EXT)
    {
        std::fprintf(stderr, "embed-probe: a device-free descriptor-heap value did not round-trip\n");
        return 1;
    }

    // A public graph value from the other installed header, so the probe covers both libraries in the
    // link line `muyo_rg` pulls in (`muyo_device`).
    Muyo::RenderGraph::RenderGraphNodeCreateInfo node{};
    node.nodeName = "embed-probe";
    node.queueType = Muyo::RenderGraph::QueueType::COMPUTE;
    if (node.nodeName != "embed-probe" || node.queueType != Muyo::RenderGraph::QueueType::COMPUTE)
    {
        std::fprintf(stderr, "embed-probe: a public graph value did not round-trip\n");
        return 1;
    }
    std::printf("muyo_rg embed probe: node=%s\n", node.nodeName.c_str());
    return 0;
}
