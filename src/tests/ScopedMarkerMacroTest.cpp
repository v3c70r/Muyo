// `SCOPED_MARKER` names `::Muyo::ScopedMarker`, so a consumer's namespace has to be able to use it
// (#347). Compiling the functions below is the check; this lives in the device-free suite because the
// macro's expansion is a compile-time property.

#include <catch2/catch_test_macros.hpp>

#include "Debug/ScopedMarker.h"

namespace ConsumerNamespace
{
/// Uses `SCOPED_MARKER` on a command buffer from a namespace other than `Muyo`.
/// @param device Device that owns `commandBuffer`.
/// @param commandBuffer Command buffer to label.
void LabelCommandBuffer(VkDevice device, VkCommandBuffer commandBuffer)
{
    SCOPED_MARKER(device, commandBuffer, "consumer command buffer");
}

/// Uses `SCOPED_MARKER` on a queue from a namespace other than `Muyo`.
/// @param device Device that owns `queue`.
/// @param queue Queue to label.
void LabelQueue(VkDevice device, VkQueue queue) { SCOPED_MARKER(device, queue, "consumer queue"); }
}  // namespace ConsumerNamespace

TEST_CASE("ScopedMarker: SCOPED_MARKER is usable outside namespace Muyo", "[ScopedMarker]")
{
    // Before #347 the macro expanded to an unqualified `ScopedMarker`, so neither function compiled
    // here. Constructing a marker needs a live Vulkan device (the constructor resolves a device entry
    // point and the destructor closes the label), so the functions are referenced but not called.
    using CommandBufferUser = void (*)(VkDevice, VkCommandBuffer);
    using QueueUser = void (*)(VkDevice, VkQueue);
    const CommandBufferUser commandBufferUse = &ConsumerNamespace::LabelCommandBuffer;
    const QueueUser queueUse = &ConsumerNamespace::LabelQueue;
    CHECK(commandBufferUse != nullptr);
    CHECK(queueUse != nullptr);
}
