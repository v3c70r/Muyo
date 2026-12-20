// Device-free blend, logic-op and depth-bias pipeline-key coverage (#405, M13a).
//
// Every new `PSODesc` field has to be part of the pipeline cache key: a field the key misses silently
// reuses a pipeline built for a different declaration. These cases toggle each field from one baseline
// declaration and require the key to change, including the declared values of a state the declaration
// makes dynamic (the key is declaration-based; a cache key cannot depend on what a callback records later).

#include <vulkan/vulkan.h>

#include <catch2/catch_test_macros.hpp>
#include <functional>
#include <string>
#include <vector>

#include "PSODesc.h"
#include "PipelineKey.h"
#include "RenderGraph/RenderGraphBuilder.h"

namespace
{
using namespace Muyo::RenderGraph;

std::string GraphicsKey(const PSODesc& pso)
{
    const std::vector<uint64_t> hashes{0x1234};
    const std::vector<VkShaderStageFlagBits> stages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const std::vector<VkFormat> formats{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
    return MakePipelineKey(QueueType::GRAPHICS, hashes, stages, pso, formats, VK_FORMAT_UNDEFINED, {});
}

/// A baseline declaration that exercises every blend/depth-bias/multisample field, with two colour
/// attachments whose states are identical so it is a legal non-independent declaration too.
PSODesc Baseline()
{
    PSODesc desc{};
    desc.rasterState.depthBias = true;
    desc.rasterState.depthBiasConstant = 0.5F;
    desc.rasterState.depthBiasClamp = 0.25F;
    desc.rasterState.depthBiasSlope = 0.125F;
    desc.blendState.attachmentCount = 2;
    desc.blendState.independentBlendEnable = true;
    desc.blendState.attachments[0] =
        ColorBlendAttachment{.blendEnable = true,
                             .srcColor = BlendFactor::SRC_ALPHA,
                             .dstColor = BlendFactor::ONE_MINUS_SRC_ALPHA,
                             .colorOp = BlendOp::ADD,
                             .srcAlpha = BlendFactor::ONE,
                             .dstAlpha = BlendFactor::ZERO,
                             .alphaOp = BlendOp::ADD,
                             .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT};
    desc.blendState.attachments[1] = desc.blendState.attachments[0];
    desc.blendState.blendConstants = {0.25F, 0.5F, 0.75F, 1.0F};
    desc.blendState.logicOpEnable = true;
    desc.blendState.logicOp = LogicOp::COPY;
    desc.multisampleState.sampleCount = 2;
    desc.multisampleState.sampleShadingEnable = true;
    desc.multisampleState.minSampleShading = 0.5F;
    desc.multisampleState.alphaToCoverageEnable = true;
    return desc;
}
}  // namespace

TEST_CASE("Blend: the pipeline key covers every new PSODesc field", "[Blend][PSODesc][DeviceFree]")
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

    // Per-attachment blend state: every field of a used entry, and a difference only in the second entry
    // (independent blending).
    expectKeyChanges("attachments[0].blendEnable", [](PSODesc& d) { d.blendState.attachments[0].blendEnable = false; });
    expectKeyChanges("attachments[0].srcColor",
                     [](PSODesc& d) { d.blendState.attachments[0].srcColor = BlendFactor::CONSTANT_COLOR; });
    expectKeyChanges("attachments[0].dstColor",
                     [](PSODesc& d) { d.blendState.attachments[0].dstColor = BlendFactor::DST_ALPHA; });
    expectKeyChanges("attachments[0].colorOp", [](PSODesc& d) { d.blendState.attachments[0].colorOp = BlendOp::MIN; });
    expectKeyChanges("attachments[0].srcAlpha",
                     [](PSODesc& d) { d.blendState.attachments[0].srcAlpha = BlendFactor::SRC1_ALPHA; });
    expectKeyChanges("attachments[0].dstAlpha",
                     [](PSODesc& d) { d.blendState.attachments[0].dstAlpha = BlendFactor::ONE_MINUS_DST_ALPHA; });
    expectKeyChanges("attachments[0].alphaOp", [](PSODesc& d) { d.blendState.attachments[0].alphaOp = BlendOp::MAX; });
    expectKeyChanges("attachments[0].colorWriteMask",
                     [](PSODesc& d) { d.blendState.attachments[0].colorWriteMask = VK_COLOR_COMPONENT_B_BIT; });
    expectKeyChanges("attachments[1] differs",
                     [](PSODesc& d) { d.blendState.attachments[1].srcColor = BlendFactor::ONE; });
    expectKeyChanges("attachmentCount", [](PSODesc& d) { d.blendState.attachmentCount = 1; });
    expectKeyChanges("independentBlendEnable", [](PSODesc& d) { d.blendState.independentBlendEnable = false; });

    // Blend constants: all four components are keyed.
    expectKeyChanges("blendConstants[0]", [](PSODesc& d) { d.blendState.blendConstants[0] = 0.5F; });
    expectKeyChanges("blendConstants[1]", [](PSODesc& d) { d.blendState.blendConstants[1] = 0.125F; });
    expectKeyChanges("blendConstants[2]", [](PSODesc& d) { d.blendState.blendConstants[2] = 0.0F; });
    expectKeyChanges("blendConstants[3]", [](PSODesc& d) { d.blendState.blendConstants[3] = 0.0F; });

    // Logic op: the enable and the operation are both keyed.
    expectKeyChanges("logicOpEnable", [](PSODesc& d) { d.blendState.logicOpEnable = false; });
    expectKeyChanges("logicOp", [](PSODesc& d) { d.blendState.logicOp = LogicOp::XOR; });

    // Depth bias: the enable, the float constant, the clamp and the slope are all keyed.
    expectKeyChanges("depthBias", [](PSODesc& d) { d.rasterState.depthBias = false; });
    expectKeyChanges("depthBiasConstant", [](PSODesc& d) { d.rasterState.depthBiasConstant = 0.25F; });
    expectKeyChanges("depthBiasClamp", [](PSODesc& d) { d.rasterState.depthBiasClamp = 0.5F; });
    expectKeyChanges("depthBiasSlope", [](PSODesc& d) { d.rasterState.depthBiasSlope = 0.25F; });

    // Dynamic ownership flags change the pipeline's dynamic-state list, so they are keyed as well.
    expectKeyChanges("dynamicDepthBias", [](PSODesc& d) { d.rasterState.dynamicDepthBias = true; });
    expectKeyChanges("dynamicBlendConstants", [](PSODesc& d) { d.blendState.dynamicBlendConstants = true; });

    // The multisample fields M7 added are keyed (sample count, sample shading, alpha-to-coverage).
    expectKeyChanges("sampleCount", [](PSODesc& d) { d.multisampleState.sampleCount = 4; });
    expectKeyChanges("sampleShadingEnable", [](PSODesc& d) { d.multisampleState.sampleShadingEnable = false; });
    expectKeyChanges("minSampleShading", [](PSODesc& d) { d.multisampleState.minSampleShading = 0.25F; });
    expectKeyChanges("alphaToCoverageEnable", [](PSODesc& d) { d.multisampleState.alphaToCoverageEnable = false; });
}

TEST_CASE("Blend: a dynamic state's declared values stay in the pipeline key", "[Blend][PSODesc][DeviceFree]")
{
    // The graph sets dynamic depth bias and blend constants at BeginRendering from the declaration, and a
    // node callback may override them. The key is still declaration-based: changing a declared value
    // creates a different pipeline rather than silently reusing the old one (M13b's configurable dynamic
    // list is where per-state keying can stop recording a value the pipeline ignores).
    const PSODesc dynamicBias = []()
    {
        PSODesc d = Baseline();
        d.rasterState.dynamicDepthBias = true;
        return d;
    }();
    PSODesc dynamicBiasOther = dynamicBias;
    dynamicBiasOther.rasterState.depthBiasClamp = 0.75F;
    CHECK(GraphicsKey(dynamicBias) != GraphicsKey(dynamicBiasOther));

    PSODesc dynamicConstants = Baseline();
    dynamicConstants.blendState.dynamicBlendConstants = true;
    PSODesc dynamicConstantsOther = dynamicConstants;
    dynamicConstantsOther.blendState.blendConstants[0] = 0.75F;
    CHECK(GraphicsKey(dynamicConstants) != GraphicsKey(dynamicConstantsOther));

    // The static/dynamic declaration is part of the pipeline: the same values with the flag off and on
    // must not share a cache entry.
    PSODesc staticBias = Baseline();
    CHECK(GraphicsKey(dynamicBias) != GraphicsKey(staticBias));
    CHECK(GraphicsKey(dynamicConstants) != GraphicsKey(staticBias));
}

TEST_CASE("Blend: ignored attachment entries and disabled logic-op values are keyed by declaration",
          "[Blend][PSODesc][DeviceFree]")
{
    const PSODesc base = Baseline();

    // Entries at or beyond attachmentCount are not applied and must not disturb the key: two declarations
    // that create the same pipeline share a cache entry.
    PSODesc countOne = base;
    countOne.blendState.attachmentCount = 1;
    PSODesc countOneIgnored = countOne;
    countOneIgnored.blendState.attachments[1] = ColorBlendAttachment{.blendEnable = false,
                                                                     .srcColor = BlendFactor::SRC1_ALPHA,
                                                                     .dstColor = BlendFactor::DST_COLOR,
                                                                     .colorOp = BlendOp::MAX,
                                                                     .srcAlpha = BlendFactor::ZERO,
                                                                     .dstAlpha = BlendFactor::ONE,
                                                                     .alphaOp = BlendOp::MIN,
                                                                     .colorWriteMask = VK_COLOR_COMPONENT_A_BIT};
    CHECK(GraphicsKey(countOneIgnored) == GraphicsKey(countOne));

    // `logicOp` is ignored by Vulkan unless `logicOpEnable` is true, but the declaration still records it
    // and the graph keys the declared field, so changing it changes the key.
    PSODesc logicDisabled = base;
    logicDisabled.blendState.logicOpEnable = false;
    logicDisabled.blendState.logicOp = LogicOp::COPY;
    PSODesc logicDisabledOther = logicDisabled;
    logicDisabledOther.blendState.logicOp = LogicOp::OR;
    CHECK(GraphicsKey(logicDisabled) != GraphicsKey(logicDisabledOther));
}
