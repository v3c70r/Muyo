// Device-free generic vertex-input and configurable dynamic-state pipeline-key coverage (#405, M13b).
//
// Every vertex-input and dynamic-state field has to be part of the pipeline cache key: a field the key
// misses silently reuses a pipeline built for a different declaration. These cases toggle each field from
// a baseline declaration and require the key to change; the effective dynamic-state list is canonicalised
// so declaration order does not change the key and the M13a flags share the key of the equivalent list.

#include <vulkan/vulkan.h>

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "PSODesc.h"
#include "PipelineKey.h"
#include "RenderGraph/RenderGraphBuilder.h"

namespace
{
using namespace Muyo::RenderGraph;

std::string GraphicsKey(const PSODesc& pso, std::span<const VkShaderStageFlagBits> stages = {})
{
    const std::vector<uint64_t> hashes{0x1234};
    const std::vector<VkShaderStageFlagBits> vertexStages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const std::vector<VkFormat> formats{VK_FORMAT_R8G8B8A8_UNORM};
    const std::span<const VkShaderStageFlagBits> usedStages =
        stages.empty() ? std::span<const VkShaderStageFlagBits>(vertexStages) : stages;
    return MakePipelineKey(QueueType::GRAPHICS, hashes, usedStages, pso, formats, VK_FORMAT_UNDEFINED, {});
}

/// A baseline custom layout with two bindings and three attributes, two colour attachments with identical
/// blend state (legal without independent blending), and non-default input assembly.
PSODesc Baseline()
{
    PSODesc desc{};
    desc.vertexInputMode = VertexInputMode::CUSTOM;
    desc.vertexInput.bindings = {
        VkVertexInputBindingDescription{.binding = 0, .stride = 16, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
        VkVertexInputBindingDescription{.binding = 1, .stride = 4, .inputRate = VK_VERTEX_INPUT_RATE_INSTANCE},
    };
    desc.vertexInput.attributes = {
        VkVertexInputAttributeDescription{.location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 0},
        VkVertexInputAttributeDescription{
            .location = 1, .binding = 0, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .offset = 8},
        VkVertexInputAttributeDescription{.location = 2, .binding = 1, .format = VK_FORMAT_R8G8B8A8_UNORM, .offset = 0},
    };
    desc.inputAssembly.topology = PrimitiveTopology::TRIANGLE_STRIP;
    desc.inputAssembly.primitiveRestart = true;
    desc.rasterState.depthBias = true;
    desc.rasterState.depthBiasConstant = 0.5F;
    desc.rasterState.depthBiasClamp = 0.25F;
    desc.rasterState.depthBiasSlope = 0.125F;
    desc.blendState.attachmentCount = 2;
    desc.blendState.attachments[0].srcColor = BlendFactor::SRC_ALPHA;
    desc.blendState.attachments[1] = desc.blendState.attachments[0];
    desc.blendState.blendConstants = {0.25F, 0.5F, 0.75F, 1.0F};
    return desc;
}
}  // namespace

TEST_CASE("Vertex input: the pipeline key covers every vertex-input and dynamic-state field",
          "[VertexInput][PSODesc][DeviceFree]")
{
    const PSODesc base = Baseline();
    const std::string baseKey = GraphicsKey(base);

    const auto expectKeyChanges = [&](const char* field, const std::function<void(PSODesc&)>& mutate)
    {
        PSODesc changed = base;
        mutate(changed);
        INFO(field);
        CHECK(GraphicsKey(changed) != baseKey);
    };

    // Mode, built-in type and the caller-supplied layout fields.
    expectKeyChanges("vertexInputMode", [](PSODesc& d) { d.vertexInputMode = VertexInputMode::NONE; });
    expectKeyChanges("vertexType", [](PSODesc& d) { d.vertexType = VertexType::UI; });
    expectKeyChanges("bindings[0].binding", [](PSODesc& d) { d.vertexInput.bindings[0].binding = 2; });
    expectKeyChanges("bindings[0].stride", [](PSODesc& d) { d.vertexInput.bindings[0].stride = 20; });
    expectKeyChanges("bindings[0].inputRate",
                     [](PSODesc& d) { d.vertexInput.bindings[0].inputRate = VK_VERTEX_INPUT_RATE_INSTANCE; });
    expectKeyChanges("bindings[1].binding", [](PSODesc& d) { d.vertexInput.bindings[1].binding = 3; });
    expectKeyChanges("bindings[1].stride", [](PSODesc& d) { d.vertexInput.bindings[1].stride = 8; });
    expectKeyChanges("bindings[1].inputRate",
                     [](PSODesc& d) { d.vertexInput.bindings[1].inputRate = VK_VERTEX_INPUT_RATE_VERTEX; });
    expectKeyChanges("binding count", [](PSODesc& d) { d.vertexInput.bindings.pop_back(); });
    expectKeyChanges("attributes[0].location", [](PSODesc& d) { d.vertexInput.attributes[0].location = 5; });
    expectKeyChanges("attributes[0].binding", [](PSODesc& d) { d.vertexInput.attributes[0].binding = 1; });
    expectKeyChanges("attributes[0].format",
                     [](PSODesc& d) { d.vertexInput.attributes[0].format = VK_FORMAT_R32G32B32_SFLOAT; });
    expectKeyChanges("attributes[0].offset", [](PSODesc& d) { d.vertexInput.attributes[0].offset = 4; });
    expectKeyChanges("attributes[1].location", [](PSODesc& d) { d.vertexInput.attributes[1].location = 6; });
    expectKeyChanges("attributes[1].binding", [](PSODesc& d) { d.vertexInput.attributes[1].binding = 1; });
    expectKeyChanges("attributes[1].format",
                     [](PSODesc& d) { d.vertexInput.attributes[1].format = VK_FORMAT_R16G16B16A16_UNORM; });
    expectKeyChanges("attributes[1].offset", [](PSODesc& d) { d.vertexInput.attributes[1].offset = 4; });
    expectKeyChanges("attributes[2].location", [](PSODesc& d) { d.vertexInput.attributes[2].location = 7; });
    expectKeyChanges("attributes[2].binding", [](PSODesc& d) { d.vertexInput.attributes[2].binding = 0; });
    expectKeyChanges("attributes[2].format",
                     [](PSODesc& d) { d.vertexInput.attributes[2].format = VK_FORMAT_R8G8B8A8_SRGB; });
    expectKeyChanges("attributes[2].offset", [](PSODesc& d) { d.vertexInput.attributes[2].offset = 2; });
    expectKeyChanges("attribute count", [](PSODesc& d) { d.vertexInput.attributes.pop_back(); });
    expectKeyChanges("inputAssembly.topology", [](PSODesc& d) { d.inputAssembly.topology = PrimitiveTopology::LINES; });
    expectKeyChanges("inputAssembly.primitiveRestart", [](PSODesc& d) { d.inputAssembly.primitiveRestart = false; });

    // Dynamic-state list entries, both callback-owned and graph-owned.
    expectKeyChanges("dynamicStates + CULL_MODE",
                     [](PSODesc& d) { d.dynamicStates.push_back(DynamicState::CULL_MODE); });
    expectKeyChanges("dynamicStates + LINE_WIDTH",
                     [](PSODesc& d) { d.dynamicStates.push_back(DynamicState::LINE_WIDTH); });
    expectKeyChanges("dynamicStates + VERTEX_INPUT",
                     [](PSODesc& d) { d.dynamicStates.push_back(DynamicState::VERTEX_INPUT); });
    expectKeyChanges("dynamicDepthBias + DEPTH_BIAS", [](PSODesc& d) { d.rasterState.dynamicDepthBias = true; });
    expectKeyChanges("dynamicBlendConstants + BLEND_CONSTANTS",
                     [](PSODesc& d) { d.blendState.dynamicBlendConstants = true; });

    // A mesh pipeline does not apply or key vertex input/input assembly, but its dynamic-state list is
    // still part of its pipeline and therefore still keyed.
    const std::array<VkShaderStageFlagBits, 2> meshStages{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const PSODesc meshBase = Baseline();
    const std::string meshKey = GraphicsKey(meshBase, meshStages);
    PSODesc meshOtherInput = meshBase;
    meshOtherInput.vertexInputMode = VertexInputMode::NONE;
    meshOtherInput.vertexType = VertexType::UI;
    meshOtherInput.vertexInput = {};
    meshOtherInput.inputAssembly.topology = PrimitiveTopology::TRIANGLES;
    meshOtherInput.inputAssembly.primitiveRestart = false;
    CHECK(GraphicsKey(meshOtherInput, meshStages) == meshKey);
    PSODesc meshDynamic = meshBase;
    meshDynamic.dynamicStates.push_back(DynamicState::CULL_MODE);
    CHECK(GraphicsKey(meshDynamic, meshStages) != meshKey);
}

TEST_CASE("Vertex input: the effective dynamic-state list is canonical and shares the M13a flags' key",
          "[VertexInput][PSODesc][DeviceFree]")
{
    // Listing the same states in a different order creates the same pipeline and therefore the same key.
    PSODesc declared = Baseline();
    declared.dynamicStates = {DynamicState::SCISSOR, DynamicState::VIEWPORT, DynamicState::LINE_WIDTH,
                              DynamicState::CULL_MODE};
    PSODesc reordered = declared;
    reordered.dynamicStates = {DynamicState::CULL_MODE, DynamicState::VIEWPORT, DynamicState::LINE_WIDTH,
                               DynamicState::SCISSOR};
    CHECK(GraphicsKey(declared) == GraphicsKey(reordered));

    // M13a's flags and the equivalent explicit list entries describe the same pipeline, so they share a key.
    PSODesc flagged = Baseline();
    flagged.rasterState.dynamicDepthBias = true;
    flagged.blendState.dynamicBlendConstants = true;
    PSODesc listed = Baseline();
    listed.dynamicStates.push_back(DynamicState::DEPTH_BIAS);
    listed.dynamicStates.push_back(DynamicState::BLEND_CONSTANTS);
    CHECK(GraphicsKey(flagged) == GraphicsKey(listed));

    // The declared values remain keyed when the state is dynamic (the graph sets them at BeginRendering).
    PSODesc dynamicVertexInput = Baseline();
    dynamicVertexInput.dynamicStates.push_back(DynamicState::VERTEX_INPUT);
    PSODesc dynamicVertexInputOther = dynamicVertexInput;
    dynamicVertexInputOther.vertexInput.attributes[0].offset = 4;
    CHECK(GraphicsKey(dynamicVertexInput) != GraphicsKey(dynamicVertexInputOther));
    PSODesc dynamicBias = flagged;
    dynamicBias.rasterState.depthBiasClamp = 0.75F;
    CHECK(GraphicsKey(flagged) != GraphicsKey(dynamicBias));
    PSODesc dynamicConstants = flagged;
    dynamicConstants.blendState.blendConstants[0] = 0.75F;
    CHECK(GraphicsKey(flagged) != GraphicsKey(dynamicConstants));

    // The built-in GENERIC and UI layouts remain distinct, and the explicit no-vertex-input mode differs from
    // both.
    PSODesc generic{};
    PSODesc ui{};
    ui.vertexType = VertexType::UI;
    PSODesc none{};
    none.vertexInputMode = VertexInputMode::NONE;
    CHECK(GraphicsKey(generic) != GraphicsKey(ui));
    CHECK(GraphicsKey(generic) != GraphicsKey(none));
    CHECK(GraphicsKey(ui) != GraphicsKey(none));
}
