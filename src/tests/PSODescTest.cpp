#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>

#include "RenderGraph/PSODesc.h"

using namespace Muyo::RenderGraph;

namespace
{
/// Build an enum value outside its enumerator range without an out-of-range enum cast, which clang-analyzer
/// flags even in a test that deliberately rejects such a value. The MSAA declaration tests use the same
/// helper for the same reason (#144).
template <typename Enum>
Enum OutOfRangeEnum(uint32_t raw)
{
    Enum value{};
    if constexpr (sizeof(Enum) == sizeof(uint32_t))
    {
        std::memcpy(&value, &raw, sizeof(value));
    }
    else
    {
        const auto byte = static_cast<uint8_t>(raw);
        std::memcpy(&value, &byte, sizeof(value));
    }
    return value;
}
}  // namespace

// The `VertexType` table states its stride and offsets as numbers, and the cases below pin them. The
// structs they used to be compared against - `Muyo::Vertex` and Dear ImGui's `ImDrawVert` - described the
// renderer's vertex formats and left with it (#318), so the shapes are mirrored here instead. That the
// real structs still have this layout is `static_assert`ed in the renderer's
// `src/RenderResources/MeshVertex.h` against the same declared numbers; between the two, a change on
// either side is a compile error rather than a pipeline whose input layout does not match its vertices.
namespace
{
struct GenericVertex
{
    float pos[3];
    float normal[3];
    float textureCoord[4];
};

struct UiVertex
{
    float pos[2];
    float uv[2];
    uint32_t col;
};
}  // namespace

// #174. Every conversion in PSODesc.h used to be an exhaustive-looking `switch` with no `return` after it, so a value
// outside the enum fell off the end of a non-void function - undefined behaviour - and `-Wreturn-type` had been
// reporting all seven unnoticed. They are tables indexed by the enum now, with a `COUNT` that makes a table which does
// not cover its enum a compile error.
//
// Both directions are checked here, because either alone proves little: a mapping table can be wrong for every
// in-range value while still throwing correctly, and a bounds check can be absent while every in-range value happens
// to be right.

TEST_CASE("PSODesc: every enumerator maps to the documented Vulkan value", "[PSODesc]")
{
    CHECK(ToVkInputAssembly(PrimitiveTopology::TRIANGLES) == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    CHECK(ToVkInputAssembly(PrimitiveTopology::TRIANGLE_STRIP) == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
    CHECK(ToVkInputAssembly(PrimitiveTopology::LINES) == VK_PRIMITIVE_TOPOLOGY_LINE_LIST);
    CHECK(ToVkInputAssembly(PrimitiveTopology::LINE_STRIP) == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP);
    CHECK(ToVkInputAssembly(PrimitiveTopology::POINTS) == VK_PRIMITIVE_TOPOLOGY_POINT_LIST);

    CHECK(ToVkPolygonMode(FillMode::SOLID) == VK_POLYGON_MODE_FILL);
    CHECK(ToVkPolygonMode(FillMode::WIREFRAME) == VK_POLYGON_MODE_LINE);

    CHECK(ToVkCullMode(CullMode::NONE) == VK_CULL_MODE_NONE);
    CHECK(ToVkCullMode(CullMode::FRONT) == VK_CULL_MODE_FRONT_BIT);
    CHECK(ToVkCullMode(CullMode::BACK) == VK_CULL_MODE_BACK_BIT);

    CHECK(ToVkFrontFace(FrontFace::CW) == VK_FRONT_FACE_CLOCKWISE);
    CHECK(ToVkFrontFace(FrontFace::CCW) == VK_FRONT_FACE_COUNTER_CLOCKWISE);

    CHECK(ToVkCompareOp(CompareOp::NEVER) == VK_COMPARE_OP_NEVER);
    CHECK(ToVkCompareOp(CompareOp::LESS) == VK_COMPARE_OP_LESS);
    CHECK(ToVkCompareOp(CompareOp::EQUAL) == VK_COMPARE_OP_EQUAL);
    CHECK(ToVkCompareOp(CompareOp::LESS_EQUAL) == VK_COMPARE_OP_LESS_OR_EQUAL);
    CHECK(ToVkCompareOp(CompareOp::GREATER) == VK_COMPARE_OP_GREATER);
    CHECK(ToVkCompareOp(CompareOp::NOT_EQUAL) == VK_COMPARE_OP_NOT_EQUAL);
    CHECK(ToVkCompareOp(CompareOp::GREATER_EQUAL) == VK_COMPARE_OP_GREATER_OR_EQUAL);
    CHECK(ToVkCompareOp(CompareOp::ALWAYS) == VK_COMPARE_OP_ALWAYS);

    // Every core VkBlendFactor and VkBlendOp, not only the four factors and two operations the first
    // version of the enum exposed (M13a, #405); the dual-source factors are core enumerators too.
    CHECK(ToVkBlendFactor(BlendFactor::ONE) == VK_BLEND_FACTOR_ONE);
    CHECK(ToVkBlendFactor(BlendFactor::ZERO) == VK_BLEND_FACTOR_ZERO);
    CHECK(ToVkBlendFactor(BlendFactor::SRC_ALPHA) == VK_BLEND_FACTOR_SRC_ALPHA);
    CHECK(ToVkBlendFactor(BlendFactor::ONE_MINUS_SRC_ALPHA) == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
    CHECK(ToVkBlendFactor(BlendFactor::SRC_COLOR) == VK_BLEND_FACTOR_SRC_COLOR);
    CHECK(ToVkBlendFactor(BlendFactor::ONE_MINUS_SRC_COLOR) == VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR);
    CHECK(ToVkBlendFactor(BlendFactor::DST_COLOR) == VK_BLEND_FACTOR_DST_COLOR);
    CHECK(ToVkBlendFactor(BlendFactor::ONE_MINUS_DST_COLOR) == VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR);
    CHECK(ToVkBlendFactor(BlendFactor::DST_ALPHA) == VK_BLEND_FACTOR_DST_ALPHA);
    CHECK(ToVkBlendFactor(BlendFactor::ONE_MINUS_DST_ALPHA) == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA);
    CHECK(ToVkBlendFactor(BlendFactor::CONSTANT_COLOR) == VK_BLEND_FACTOR_CONSTANT_COLOR);
    CHECK(ToVkBlendFactor(BlendFactor::ONE_MINUS_CONSTANT_COLOR) == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR);
    CHECK(ToVkBlendFactor(BlendFactor::CONSTANT_ALPHA) == VK_BLEND_FACTOR_CONSTANT_ALPHA);
    CHECK(ToVkBlendFactor(BlendFactor::ONE_MINUS_CONSTANT_ALPHA) == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA);
    CHECK(ToVkBlendFactor(BlendFactor::SRC_ALPHA_SATURATE) == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE);
    CHECK(ToVkBlendFactor(BlendFactor::SRC1_COLOR) == VK_BLEND_FACTOR_SRC1_COLOR);
    CHECK(ToVkBlendFactor(BlendFactor::ONE_MINUS_SRC1_COLOR) == VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR);
    CHECK(ToVkBlendFactor(BlendFactor::SRC1_ALPHA) == VK_BLEND_FACTOR_SRC1_ALPHA);
    CHECK(ToVkBlendFactor(BlendFactor::ONE_MINUS_SRC1_ALPHA) == VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA);

    CHECK(ToVkBlendOp(BlendOp::ADD) == VK_BLEND_OP_ADD);
    CHECK(ToVkBlendOp(BlendOp::SUBTRACT) == VK_BLEND_OP_SUBTRACT);
    CHECK(ToVkBlendOp(BlendOp::REVERSE_SUBTRACT) == VK_BLEND_OP_REVERSE_SUBTRACT);
    CHECK(ToVkBlendOp(BlendOp::MIN) == VK_BLEND_OP_MIN);
    CHECK(ToVkBlendOp(BlendOp::MAX) == VK_BLEND_OP_MAX);

    CHECK(ToVkLogicOp(LogicOp::CLEAR) == VK_LOGIC_OP_CLEAR);
    CHECK(ToVkLogicOp(LogicOp::AND) == VK_LOGIC_OP_AND);
    CHECK(ToVkLogicOp(LogicOp::AND_REVERSE) == VK_LOGIC_OP_AND_REVERSE);
    CHECK(ToVkLogicOp(LogicOp::COPY) == VK_LOGIC_OP_COPY);
    CHECK(ToVkLogicOp(LogicOp::AND_INVERTED) == VK_LOGIC_OP_AND_INVERTED);
    CHECK(ToVkLogicOp(LogicOp::NO_OP) == VK_LOGIC_OP_NO_OP);
    CHECK(ToVkLogicOp(LogicOp::XOR) == VK_LOGIC_OP_XOR);
    CHECK(ToVkLogicOp(LogicOp::OR) == VK_LOGIC_OP_OR);
    CHECK(ToVkLogicOp(LogicOp::NOR) == VK_LOGIC_OP_NOR);
    CHECK(ToVkLogicOp(LogicOp::EQUIVALENT) == VK_LOGIC_OP_EQUIVALENT);
    CHECK(ToVkLogicOp(LogicOp::INVERT) == VK_LOGIC_OP_INVERT);
    CHECK(ToVkLogicOp(LogicOp::OR_REVERSE) == VK_LOGIC_OP_OR_REVERSE);
    CHECK(ToVkLogicOp(LogicOp::COPY_INVERTED) == VK_LOGIC_OP_COPY_INVERTED);
    CHECK(ToVkLogicOp(LogicOp::OR_INVERTED) == VK_LOGIC_OP_OR_INVERTED);
    CHECK(ToVkLogicOp(LogicOp::NAND) == VK_LOGIC_OP_NAND);
    CHECK(ToVkLogicOp(LogicOp::SET) == VK_LOGIC_OP_SET);
}

TEST_CASE("PSODesc: a value outside an enum throws instead of being undefined behaviour", "[PSODesc]")
{
    // `COUNT` first, because it is the boundary every table has to reject and the easiest one to get wrong by
    // indexing without a bounds check.
    CHECK_THROWS_AS(ToVkInputAssembly(PrimitiveTopology::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVkPolygonMode(FillMode::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVkCullMode(CullMode::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVkFrontFace(FrontFace::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVkCompareOp(CompareOp::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVkBlendFactor(BlendFactor::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVkBlendOp(BlendOp::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVkLogicOp(LogicOp::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVkLogicOp(OutOfRangeEnum<LogicOp>(200)), std::invalid_argument);
    CHECK_THROWS_WITH(ToVkLogicOp(OutOfRangeEnum<LogicOp>(200)),
                      Catch::Matchers::ContainsSubstring("LogicOp") && Catch::Matchers::ContainsSubstring("200"));

    // And a value far outside, which is what a cast from configuration or reflection data looks like. This is the
    // input that used to be undefined behaviour: with the table indexed and no bounds check it reads past the end.
    CHECK_THROWS_AS(ToVkInputAssembly(OutOfRangeEnum<PrimitiveTopology>(200)), std::invalid_argument);
    CHECK_THROWS_AS(ToVkCompareOp(OutOfRangeEnum<CompareOp>(255)), std::invalid_argument);

    // The message names the type and the value: an exception that says only "invalid argument" leaves the reader to
    // work out which of seven conversions produced it.
    CHECK_THROWS_WITH(
        ToVkInputAssembly(OutOfRangeEnum<PrimitiveTopology>(200)),
        Catch::Matchers::ContainsSubstring("PrimitiveTopology") && Catch::Matchers::ContainsSubstring("200"));
}

// #178. The eighth conversion-shaped site in this header was different in kind: a void-context `switch` on
// `VertexType`. A value outside the enum matched no case, both vectors stayed empty, and the pipeline was built with
// no vertex input - creation succeeded and the mistake surfaced at draw time as a validation error far from the value
// that caused it. It is a table now, and both directions are checked for the same reason as above: a total mapping
// that throws can still map every in-range value wrongly, and a correct mapping can be indexed without a bound.

TEST_CASE("PSODesc: every vertex type maps to its documented input layout", "[PSODesc]")
{
    const VertexInputLayout generic = ToVertexLayout(VertexType::GENERIC);
    REQUIRE(generic.bindings.size() == 1);
    CHECK(generic.bindings[0].binding == 0);
    CHECK(generic.bindings[0].stride == sizeof(GenericVertex));
    CHECK(generic.bindings[0].inputRate == VK_VERTEX_INPUT_RATE_VERTEX);
    REQUIRE(generic.attributes.size() == 3);
    CHECK(generic.attributes[0].location == 0);
    CHECK(generic.attributes[0].binding == 0);
    CHECK(generic.attributes[0].format == VK_FORMAT_R32G32B32_SFLOAT);
    CHECK(generic.attributes[0].offset == offsetof(GenericVertex, pos));
    CHECK(generic.attributes[1].location == 1);
    CHECK(generic.attributes[1].format == VK_FORMAT_R32G32B32_SFLOAT);
    CHECK(generic.attributes[1].offset == offsetof(GenericVertex, normal));
    CHECK(generic.attributes[2].location == 2);
    CHECK(generic.attributes[2].format == VK_FORMAT_R32G32B32A32_SFLOAT);
    CHECK(generic.attributes[2].offset == offsetof(GenericVertex, textureCoord));

    const VertexInputLayout ui = ToVertexLayout(VertexType::UI);
    REQUIRE(ui.bindings.size() == 1);
    CHECK(ui.bindings[0].binding == 0);
    CHECK(ui.bindings[0].stride == sizeof(UiVertex));
    CHECK(ui.bindings[0].inputRate == VK_VERTEX_INPUT_RATE_VERTEX);
    REQUIRE(ui.attributes.size() == 3);
    CHECK(ui.attributes[0].location == 0);
    CHECK(ui.attributes[0].format == VK_FORMAT_R32G32_SFLOAT);
    CHECK(ui.attributes[0].offset == offsetof(UiVertex, pos));
    CHECK(ui.attributes[1].location == 1);
    CHECK(ui.attributes[1].format == VK_FORMAT_R32G32_SFLOAT);
    CHECK(ui.attributes[1].offset == offsetof(UiVertex, uv));
    CHECK(ui.attributes[2].location == 2);
    CHECK(ui.attributes[2].format == VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(ui.attributes[2].offset == offsetof(UiVertex, col));

    // The two layouts must be different, or the table could be returning one of them for both enumerators and every
    // check above would still pass for whichever it returned first.
    CHECK(generic.bindings[0].stride != ui.bindings[0].stride);
}

TEST_CASE("PSODesc: a vertex type outside the enum throws rather than building an empty layout", "[PSODesc]")
{
    // `COUNT` first: it is the boundary every table has to reject and the easiest one to get wrong by indexing
    // without a bounds check. 200 is what a cast from configuration or reflection data looks like.
    CHECK_THROWS_AS(ToVertexLayout(VertexType::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVertexLayout(OutOfRangeEnum<VertexType>(200)), std::invalid_argument);
    CHECK_THROWS_WITH(ToVertexLayout(OutOfRangeEnum<VertexType>(200)),
                      Catch::Matchers::ContainsSubstring("VertexType") && Catch::Matchers::ContainsSubstring("200"));

    // And through the real entry point, with a null device: the throw has to happen before any Vulkan call, which is
    // what makes the failure land at the bad value rather than at pipeline creation. The old `switch` fell through
    // to a pipeline with zero vertex bindings instead.
    PSODesc desc{};
    desc.vertexType = OutOfRangeEnum<VertexType>(200);
    VkPipelineRenderingCreateInfo renderingInfo{};
    renderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    CHECK_THROWS_AS(CreatePipelineFromPSODesc(desc, VK_NULL_HANDLE, {}, renderingInfo), std::invalid_argument);
}

// #350, #356. `PSODesc` fields were part of the pipeline cache key but were never applied to the created
// pipeline: multisampling stayed at one sample, depth bias stayed off and stencil stayed disabled. The
// conversion below is where the keyed fields and the Vulkan state now meet, so it is tested without a
// device: every case below fails if a field is dropped from the conversion again.

TEST_CASE("PSODesc: sample counts map to Vulkan sample-count bits and invalid counts throw", "[PSODesc]")
{
    CHECK(ToVkSampleCount(1) == VK_SAMPLE_COUNT_1_BIT);
    CHECK(ToVkSampleCount(2) == VK_SAMPLE_COUNT_2_BIT);
    CHECK(ToVkSampleCount(4) == VK_SAMPLE_COUNT_4_BIT);
    CHECK(ToVkSampleCount(8) == VK_SAMPLE_COUNT_8_BIT);
    CHECK(ToVkSampleCount(16) == VK_SAMPLE_COUNT_16_BIT);
    CHECK(ToVkSampleCount(32) == VK_SAMPLE_COUNT_32_BIT);
    CHECK(ToVkSampleCount(64) == VK_SAMPLE_COUNT_64_BIT);

    CHECK_THROWS_AS(ToVkSampleCount(0), std::invalid_argument);
    CHECK_THROWS_AS(ToVkSampleCount(3), std::invalid_argument);
    CHECK_THROWS_AS(ToVkSampleCount(128), std::invalid_argument);
    CHECK_THROWS_WITH(ToVkSampleCount(3),
                      Catch::Matchers::ContainsSubstring("sampleCount") && Catch::Matchers::ContainsSubstring("3"));
}

TEST_CASE("PSODesc: stencil operations map to Vulkan stencil ops and invalid ones throw", "[PSODesc]")
{
    CHECK(ToVkStencilOp(static_cast<uint8_t>(VK_STENCIL_OP_KEEP)) == VK_STENCIL_OP_KEEP);
    CHECK(ToVkStencilOp(static_cast<uint8_t>(VK_STENCIL_OP_ZERO)) == VK_STENCIL_OP_ZERO);
    CHECK(ToVkStencilOp(static_cast<uint8_t>(VK_STENCIL_OP_REPLACE)) == VK_STENCIL_OP_REPLACE);
    CHECK(ToVkStencilOp(static_cast<uint8_t>(VK_STENCIL_OP_INCREMENT_AND_CLAMP)) == VK_STENCIL_OP_INCREMENT_AND_CLAMP);
    CHECK(ToVkStencilOp(static_cast<uint8_t>(VK_STENCIL_OP_DECREMENT_AND_CLAMP)) == VK_STENCIL_OP_DECREMENT_AND_CLAMP);
    CHECK(ToVkStencilOp(static_cast<uint8_t>(VK_STENCIL_OP_INVERT)) == VK_STENCIL_OP_INVERT);
    CHECK(ToVkStencilOp(static_cast<uint8_t>(VK_STENCIL_OP_INCREMENT_AND_WRAP)) == VK_STENCIL_OP_INCREMENT_AND_WRAP);
    CHECK(ToVkStencilOp(static_cast<uint8_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP)) == VK_STENCIL_OP_DECREMENT_AND_WRAP);

    CHECK_THROWS_AS(ToVkStencilOp(static_cast<uint8_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP) + 1), std::invalid_argument);
    CHECK_THROWS_AS(ToVkStencilOp(200), std::invalid_argument);
    CHECK_THROWS_WITH(ToVkStencilOp(8),
                      Catch::Matchers::ContainsSubstring("VkStencilOp") && Catch::Matchers::ContainsSubstring("8"));
}

TEST_CASE("PSODesc: the default descriptor converts to the documented Vulkan defaults", "[PSODesc]")
{
    PSODesc desc{};
    PSODescVulkanState state{};
    BuildPSODescVulkanState(desc, {}, state);

    CHECK(state.vertexInput.vertexBindingDescriptionCount == 1);
    CHECK(state.vertexInput.pVertexBindingDescriptions == state.vertexInputLayout.bindings.data());
    CHECK(state.vertexInput.vertexAttributeDescriptionCount == 3);
    CHECK(state.vertexInput.pVertexAttributeDescriptions == state.vertexInputLayout.attributes.data());
    CHECK(state.dynamicStates == std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR});
    CHECK(state.inputAssembly.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    CHECK(state.inputAssembly.primitiveRestartEnable == VK_FALSE);
    CHECK(state.rasterization.cullMode == VK_CULL_MODE_BACK_BIT);
    CHECK(state.rasterization.depthBiasEnable == VK_FALSE);
    CHECK(state.rasterization.depthBiasConstantFactor == 0.0F);
    CHECK(state.rasterization.depthBiasClamp == 0.0F);
    CHECK(state.rasterization.depthBiasSlopeFactor == 0.0F);
    CHECK(state.multisample.rasterizationSamples == VK_SAMPLE_COUNT_1_BIT);
    CHECK(state.multisample.sampleShadingEnable == VK_FALSE);
    CHECK(state.colorBlending.attachmentCount == 0);
    CHECK(state.colorBlending.logicOpEnable == VK_FALSE);
    CHECK(state.colorBlending.logicOp == VK_LOGIC_OP_COPY);
    CHECK(state.colorBlending.blendConstants[0] == 0.0F);
    CHECK(state.colorBlending.blendConstants[1] == 0.0F);
    CHECK(state.colorBlending.blendConstants[2] == 0.0F);
    CHECK(state.colorBlending.blendConstants[3] == 0.0F);
    CHECK(state.depthStencil.depthTestEnable == VK_TRUE);
    CHECK(state.depthStencil.depthWriteEnable == VK_TRUE);
    CHECK(state.depthStencil.depthCompareOp == VK_COMPARE_OP_LESS_OR_EQUAL);
    CHECK(state.depthStencil.stencilTestEnable == VK_FALSE);
}

TEST_CASE("PSODesc: Vulkan state applies every PSODesc field", "[PSODesc]")
{
    PSODesc desc{};
    desc.multisampleState = {.sampleCount = 4, .sampleShadingEnable = true, .minSampleShading = 0.25F};
    desc.rasterState.depthBias = true;
    desc.rasterState.depthBiasConstant = -17.5F;
    desc.rasterState.depthBiasClamp = 0.75F;
    desc.rasterState.depthBiasSlope = 2.5F;
    desc.depthStencilState.stencilEnable = true;
    desc.depthStencilState.front = StencilOpState{.failOp = static_cast<uint8_t>(VK_STENCIL_OP_REPLACE),
                                                  .passOp = static_cast<uint8_t>(VK_STENCIL_OP_KEEP),
                                                  .depthFailOp = static_cast<uint8_t>(VK_STENCIL_OP_INVERT),
                                                  .compareOp = CompareOp::EQUAL,
                                                  .compareMask = 0x0F,
                                                  .writeMask = 0xF0,
                                                  .reference = 0x5A};
    desc.depthStencilState.back = StencilOpState{.failOp = static_cast<uint8_t>(VK_STENCIL_OP_ZERO),
                                                 .passOp = static_cast<uint8_t>(VK_STENCIL_OP_INCREMENT_AND_WRAP),
                                                 .depthFailOp = static_cast<uint8_t>(VK_STENCIL_OP_DECREMENT_AND_CLAMP),
                                                 .compareOp = CompareOp::ALWAYS,
                                                 .compareMask = 0xFF,
                                                 .writeMask = 0x01,
                                                 .reference = 0x03};
    desc.blendState.attachmentCount = 2;
    desc.blendState.independentBlendEnable = true;
    desc.blendState.blendConstants = {0.25F, 0.5F, 0.75F, 1.0F};
    desc.blendState.logicOpEnable = true;
    desc.blendState.logicOp = LogicOp::NAND;
    desc.blendState.attachments[0] = ColorBlendAttachment{.blendEnable = true,
                                                          .srcColor = BlendFactor::SRC1_ALPHA,
                                                          .dstColor = BlendFactor::CONSTANT_COLOR,
                                                          .colorOp = BlendOp::MAX,
                                                          .srcAlpha = BlendFactor::DST_ALPHA,
                                                          .dstAlpha = BlendFactor::ONE_MINUS_CONSTANT_ALPHA,
                                                          .alphaOp = BlendOp::REVERSE_SUBTRACT,
                                                          .colorWriteMask = VK_COLOR_COMPONENT_R_BIT};
    desc.blendState.attachments[1] =
        ColorBlendAttachment{.blendEnable = false, .colorWriteMask = VK_COLOR_COMPONENT_G_BIT};

    PSODescVulkanState state{};
    const PSODescFeatureSupport features{.sampleRateShading = true,
                                         .independentBlend = true,
                                         .logicOp = true,
                                         .dualSrcBlend = true,
                                         .depthBiasClamp = true};
    BuildPSODescVulkanState(desc, "StateNode", state, features);

    CHECK(state.multisample.rasterizationSamples == VK_SAMPLE_COUNT_4_BIT);
    CHECK(state.multisample.sampleShadingEnable == VK_TRUE);
    CHECK(state.multisample.minSampleShading == 0.25F);
    CHECK(state.rasterization.depthBiasEnable == VK_TRUE);
    CHECK(state.rasterization.depthBiasConstantFactor == -17.5F);
    CHECK(state.rasterization.depthBiasClamp == 0.75F);
    CHECK(state.rasterization.depthBiasSlopeFactor == 2.5F);
    CHECK(state.depthStencil.stencilTestEnable == VK_TRUE);
    CHECK(state.depthStencil.front.failOp == VK_STENCIL_OP_REPLACE);
    CHECK(state.depthStencil.front.passOp == VK_STENCIL_OP_KEEP);
    CHECK(state.depthStencil.front.depthFailOp == VK_STENCIL_OP_INVERT);
    CHECK(state.depthStencil.front.compareOp == VK_COMPARE_OP_EQUAL);
    CHECK(state.depthStencil.front.compareMask == 0x0F);
    CHECK(state.depthStencil.front.writeMask == 0xF0);
    CHECK(state.depthStencil.front.reference == 0x5A);
    CHECK(state.depthStencil.back.failOp == VK_STENCIL_OP_ZERO);
    CHECK(state.depthStencil.back.passOp == VK_STENCIL_OP_INCREMENT_AND_WRAP);
    CHECK(state.depthStencil.back.depthFailOp == VK_STENCIL_OP_DECREMENT_AND_CLAMP);
    CHECK(state.depthStencil.back.compareOp == VK_COMPARE_OP_ALWAYS);
    CHECK(state.depthStencil.back.compareMask == 0xFF);
    CHECK(state.depthStencil.back.writeMask == 0x01);
    CHECK(state.depthStencil.back.reference == 0x03);
    CHECK(state.colorBlending.attachmentCount == 2);
    CHECK(state.colorBlending.pAttachments == state.colorBlendAttachments.data());
    CHECK(state.colorBlending.logicOpEnable == VK_TRUE);
    CHECK(state.colorBlending.logicOp == VK_LOGIC_OP_NAND);
    CHECK(state.colorBlending.blendConstants[0] == 0.25F);
    CHECK(state.colorBlending.blendConstants[1] == 0.5F);
    CHECK(state.colorBlending.blendConstants[2] == 0.75F);
    CHECK(state.colorBlending.blendConstants[3] == 1.0F);
    CHECK(state.colorBlendAttachments[0].blendEnable == VK_TRUE);
    CHECK(state.colorBlendAttachments[0].srcColorBlendFactor == VK_BLEND_FACTOR_SRC1_ALPHA);
    CHECK(state.colorBlendAttachments[0].dstColorBlendFactor == VK_BLEND_FACTOR_CONSTANT_COLOR);
    CHECK(state.colorBlendAttachments[0].colorBlendOp == VK_BLEND_OP_MAX);
    CHECK(state.colorBlendAttachments[0].srcAlphaBlendFactor == VK_BLEND_FACTOR_DST_ALPHA);
    CHECK(state.colorBlendAttachments[0].dstAlphaBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA);
    CHECK(state.colorBlendAttachments[0].alphaBlendOp == VK_BLEND_OP_REVERSE_SUBTRACT);
    CHECK(state.colorBlendAttachments[0].colorWriteMask == VK_COLOR_COMPONENT_R_BIT);
    CHECK(state.colorBlendAttachments[1].blendEnable == VK_FALSE);
    CHECK(state.colorBlendAttachments[1].colorWriteMask == VK_COLOR_COMPONENT_G_BIT);
}

TEST_CASE("PSODesc: minSampleShading must be finite and inside the unit interval", "[PSODesc]")
{
    PSODescVulkanState state{};

    PSODesc tooLarge{};
    tooLarge.multisampleState.minSampleShading = 2.0F;
    CHECK_THROWS_AS(BuildPSODescVulkanState(tooLarge, "BadMinSample", state), std::invalid_argument);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(tooLarge, "BadMinSample", state),
                      Catch::Matchers::ContainsSubstring("BadMinSample") &&
                          Catch::Matchers::ContainsSubstring("minSampleShading") &&
                          Catch::Matchers::ContainsSubstring("2.000000"));

    PSODesc negative{};
    negative.multisampleState.minSampleShading = -0.5F;
    CHECK_THROWS_AS(BuildPSODescVulkanState(negative, {}, state), std::invalid_argument);

    PSODesc notFinite{};
    notFinite.multisampleState.minSampleShading = std::numeric_limits<float>::quiet_NaN();
    CHECK_THROWS_AS(BuildPSODescVulkanState(notFinite, "NaNMinSample", state), std::invalid_argument);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(notFinite, "NaNMinSample", state),
                      Catch::Matchers::ContainsSubstring("NaNMinSample") &&
                          Catch::Matchers::ContainsSubstring("minSampleShading") &&
                          Catch::Matchers::ContainsSubstring("finite"));

    PSODesc atLow{};
    atLow.multisampleState.minSampleShading = 0.0F;
    CHECK_NOTHROW(BuildPSODescVulkanState(atLow, {}, state));
    PSODesc atHigh{};
    atHigh.multisampleState.minSampleShading = 1.0F;
    CHECK_NOTHROW(BuildPSODescVulkanState(atHigh, {}, state));
}

TEST_CASE("PSODesc: declarations needing an optional device feature are rejected when it is disabled", "[PSODesc]")
{
    PSODescVulkanState state{};
    const PSODescFeatureSupport noFeatures{};

    PSODesc clamp{};
    clamp.rasterState.depthClamp = true;
    CHECK_THROWS_AS(BuildPSODescVulkanState(clamp, "ClampNode", state, noFeatures), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(clamp, "ClampNode", state, noFeatures),
                      Catch::Matchers::ContainsSubstring("ClampNode") &&
                          Catch::Matchers::ContainsSubstring("depthClamp") &&
                          Catch::Matchers::ContainsSubstring("feature"));

    PSODesc wireframe{};
    wireframe.rasterState.fillMode = FillMode::WIREFRAME;
    CHECK_THROWS_AS(BuildPSODescVulkanState(wireframe, "WireNode", state, noFeatures), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(wireframe, "WireNode", state, noFeatures),
                      Catch::Matchers::ContainsSubstring("WireNode") &&
                          Catch::Matchers::ContainsSubstring("WIREFRAME") &&
                          Catch::Matchers::ContainsSubstring("fillModeNonSolid"));

    PSODesc sampleShading{};
    sampleShading.multisampleState.sampleShadingEnable = true;
    CHECK_THROWS_AS(BuildPSODescVulkanState(sampleShading, "ShadeNode", state, noFeatures), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(sampleShading, "ShadeNode", state, noFeatures),
                      Catch::Matchers::ContainsSubstring("ShadeNode") &&
                          Catch::Matchers::ContainsSubstring("sampleShadingEnable") &&
                          Catch::Matchers::ContainsSubstring("sampleRateShading"));

    // M13a (#405): the blend-state and depth-bias declarations each name the feature they need rather than
    // reaching a pipeline-creation VUID.
    PSODesc clampBias{};
    clampBias.rasterState.depthBias = true;
    clampBias.rasterState.depthBiasClamp = 0.5F;
    CHECK_THROWS_AS(BuildPSODescVulkanState(clampBias, "ClampBiasNode", state, noFeatures), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(clampBias, "ClampBiasNode", state, noFeatures),
                      Catch::Matchers::ContainsSubstring("ClampBiasNode") &&
                          Catch::Matchers::ContainsSubstring("depthBiasClamp") &&
                          Catch::Matchers::ContainsSubstring("feature"));

    PSODesc independentBlend{};
    independentBlend.blendState.attachmentCount = 2;
    independentBlend.blendState.independentBlendEnable = true;
    independentBlend.blendState.attachments[1] = independentBlend.blendState.attachments[0];
    CHECK_THROWS_AS(BuildPSODescVulkanState(independentBlend, "IndependentNode", state, noFeatures),
                    std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(independentBlend, "IndependentNode", state, noFeatures),
                      Catch::Matchers::ContainsSubstring("IndependentNode") &&
                          Catch::Matchers::ContainsSubstring("independentBlendEnable") &&
                          Catch::Matchers::ContainsSubstring("independentBlend"));

    PSODesc logicOp{};
    logicOp.blendState.logicOpEnable = true;
    logicOp.blendState.logicOp = LogicOp::XOR;
    CHECK_THROWS_AS(BuildPSODescVulkanState(logicOp, "LogicNode", state, noFeatures), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(logicOp, "LogicNode", state, noFeatures),
                      Catch::Matchers::ContainsSubstring("LogicNode") &&
                          Catch::Matchers::ContainsSubstring("logicOpEnable") &&
                          Catch::Matchers::ContainsSubstring("logicOp"));

    PSODesc dualSource{};
    dualSource.blendState.attachmentCount = 1;
    dualSource.blendState.attachments[0].srcColor = BlendFactor::SRC1_ALPHA;
    CHECK_THROWS_AS(BuildPSODescVulkanState(dualSource, "DualSourceNode", state, noFeatures), std::runtime_error);
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(dualSource, "DualSourceNode", state, noFeatures),
        Catch::Matchers::ContainsSubstring("DualSourceNode") && Catch::Matchers::ContainsSubstring("attachments[0]") &&
            Catch::Matchers::ContainsSubstring("SRC1_") && Catch::Matchers::ContainsSubstring("dualSrcBlend"));

    // Entries at or beyond attachmentCount are ignored: a dual-source factor there needs no feature.
    PSODesc ignoredEntry{};
    ignoredEntry.blendState.attachmentCount = 1;
    ignoredEntry.blendState.attachments[1].srcColor = BlendFactor::SRC1_ALPHA;
    CHECK_NOTHROW(BuildPSODescVulkanState(ignoredEntry, {}, state, noFeatures));

    const PSODescFeatureSupport allFeatures{.depthClamp = true,
                                            .fillModeNonSolid = true,
                                            .sampleRateShading = true,
                                            .independentBlend = true,
                                            .logicOp = true,
                                            .dualSrcBlend = true,
                                            .depthBiasClamp = true};
    PSODesc enabled{};
    enabled.rasterState.depthClamp = true;
    enabled.rasterState.fillMode = FillMode::WIREFRAME;
    enabled.rasterState.depthBias = true;
    enabled.rasterState.depthBiasClamp = 0.125F;
    enabled.multisampleState.sampleShadingEnable = true;
    enabled.multisampleState.minSampleShading = 0.5F;
    enabled.blendState.attachmentCount = 1;
    enabled.blendState.independentBlendEnable = true;
    enabled.blendState.attachments[0].srcColor = BlendFactor::SRC1_COLOR;
    enabled.blendState.logicOpEnable = true;
    enabled.blendState.logicOp = LogicOp::SET;
    CHECK_NOTHROW(BuildPSODescVulkanState(enabled, "EnabledNode", state, allFeatures));
    CHECK(state.rasterization.depthClampEnable == VK_TRUE);
    CHECK(state.rasterization.polygonMode == VK_POLYGON_MODE_LINE);
    CHECK(state.rasterization.depthBiasClamp == 0.125F);
    CHECK(state.multisample.sampleShadingEnable == VK_TRUE);
    CHECK(state.multisample.minSampleShading == 0.5F);
    CHECK(state.colorBlendAttachments[0].srcColorBlendFactor == VK_BLEND_FACTOR_SRC1_COLOR);
    CHECK(state.colorBlending.logicOpEnable == VK_TRUE);
    CHECK(state.colorBlending.logicOp == VK_LOGIC_OP_SET);
}

TEST_CASE("PSODesc: differing blend attachments need independentBlendEnable", "[PSODesc]")
{
    PSODesc desc{};
    desc.blendState.attachmentCount = 2;
    desc.blendState.attachments[0] = ColorBlendAttachment{.blendEnable = true,
                                                          .srcColor = BlendFactor::SRC_ALPHA,
                                                          .dstColor = BlendFactor::ONE_MINUS_SRC_ALPHA,
                                                          .colorOp = BlendOp::ADD,
                                                          .srcAlpha = BlendFactor::ONE,
                                                          .dstAlpha = BlendFactor::ZERO,
                                                          .alphaOp = BlendOp::ADD,
                                                          .colorWriteMask = VK_COLOR_COMPONENT_R_BIT};
    desc.blendState.attachments[1] = desc.blendState.attachments[0];
    const PSODescFeatureSupport independentOnly{.independentBlend = true};
    PSODescVulkanState state{};

    // Identical entries need no independent-blend declaration and produce identical converted entries.
    CHECK_NOTHROW(BuildPSODescVulkanState(desc, "SameBlend", state, PSODescFeatureSupport{}));
    CHECK(state.colorBlendAttachments[0].srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA);
    CHECK(state.colorBlendAttachments[1].srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA);

    // A single differing field is enough to break VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605
    // when independent blending is not declared. The error names the node, the entry and the field/VUID.
    desc.blendState.attachments[1].srcColor = BlendFactor::ONE;
    CHECK_THROWS_AS(BuildPSODescVulkanState(desc, "DifferingBlend", state, independentOnly), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(desc, "DifferingBlend", state, independentOnly),
                      Catch::Matchers::ContainsSubstring("DifferingBlend") &&
                          Catch::Matchers::ContainsSubstring("attachments[1]") &&
                          Catch::Matchers::ContainsSubstring("attachments[0]") &&
                          Catch::Matchers::ContainsSubstring("independentBlendEnable") &&
                          Catch::Matchers::ContainsSubstring("00605"));

    // Declaring independent blending accepts the differing entries once the feature is reported.
    desc.blendState.independentBlendEnable = true;
    CHECK_NOTHROW(BuildPSODescVulkanState(desc, "IndependentBlend", state, independentOnly));
    CHECK(state.colorBlendAttachments[0].srcColorBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA);
    CHECK(state.colorBlendAttachments[1].srcColorBlendFactor == VK_BLEND_FACTOR_ONE);

    // Without the feature the declaration is rejected by name, even though the entries are now allowed to
    // differ; the graph and direct callers get the same error.
    CHECK_THROWS_AS(BuildPSODescVulkanState(desc, "IndependentNoFeature", state, PSODescFeatureSupport{}),
                    std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(desc, "IndependentNoFeature", state, PSODescFeatureSupport{}),
                      Catch::Matchers::ContainsSubstring("IndependentNoFeature") &&
                          Catch::Matchers::ContainsSubstring("independentBlend"));

    // An entry at or beyond attachmentCount is ignored, so it cannot make the used entries differ.
    desc.blendState.attachmentCount = 1;
    desc.blendState.independentBlendEnable = false;
    desc.blendState.attachments[1].srcColor = BlendFactor::SRC1_ALPHA;
    CHECK_NOTHROW(BuildPSODescVulkanState(desc, "IgnoredEntry", state, PSODescFeatureSupport{}));
}

TEST_CASE("PSODesc: invalid blend and logic-op enumerators throw from the conversion", "[PSODesc]")
{
    PSODescVulkanState state{};

    PSODesc badLogic{};
    badLogic.blendState.logicOpEnable = true;
    badLogic.blendState.logicOp = OutOfRangeEnum<LogicOp>(200);
    CHECK_THROWS_AS(BuildPSODescVulkanState(badLogic, "BadLogic", state, PSODescFeatureSupport{.logicOp = true}),
                    std::invalid_argument);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(badLogic, "BadLogic", state, PSODescFeatureSupport{.logicOp = true}),
                      Catch::Matchers::ContainsSubstring("BadLogic") && Catch::Matchers::ContainsSubstring("LogicOp") &&
                          Catch::Matchers::ContainsSubstring("200"));

    // Even with logic operations disabled, the declared value is converted and validated, so malformed state
    // does not slip through because Vulkan ignores the field.
    PSODesc badDisabledLogic{};
    badDisabledLogic.blendState.logicOp = OutOfRangeEnum<LogicOp>(200);
    CHECK_THROWS_AS(BuildPSODescVulkanState(badDisabledLogic, "BadDisabledLogic", state), std::invalid_argument);
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(badDisabledLogic, "BadDisabledLogic", state),
        Catch::Matchers::ContainsSubstring("BadDisabledLogic") && Catch::Matchers::ContainsSubstring("LogicOp"));

    PSODesc badFactor{};
    badFactor.blendState.attachmentCount = 1;
    badFactor.blendState.attachments[0].srcColor = OutOfRangeEnum<BlendFactor>(200);
    CHECK_THROWS_AS(BuildPSODescVulkanState(badFactor, "BadFactor", state), std::invalid_argument);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(badFactor, "BadFactor", state),
                      Catch::Matchers::ContainsSubstring("BadFactor") &&
                          Catch::Matchers::ContainsSubstring("BlendFactor") &&
                          Catch::Matchers::ContainsSubstring("200"));

    PSODesc badOp{};
    badOp.blendState.attachmentCount = 1;
    badOp.blendState.attachments[0].alphaOp = OutOfRangeEnum<BlendOp>(200);
    CHECK_THROWS_AS(BuildPSODescVulkanState(badOp, "BadOp", state), std::invalid_argument);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(badOp, "BadOp", state),
                      Catch::Matchers::ContainsSubstring("BadOp") && Catch::Matchers::ContainsSubstring("BlendOp") &&
                          Catch::Matchers::ContainsSubstring("200"));
}

TEST_CASE("PSODesc: invalid sample counts and stencil operations throw from the conversion", "[PSODesc]")
{
    PSODesc desc{};
    desc.multisampleState.sampleCount = 3;
    PSODescVulkanState state{};
    CHECK_THROWS_AS(BuildPSODescVulkanState(desc, "BadSamples", state), std::invalid_argument);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(desc, "BadSamples", state),
                      Catch::Matchers::ContainsSubstring("BadSamples") &&
                          Catch::Matchers::ContainsSubstring("sampleCount") && Catch::Matchers::ContainsSubstring("3"));

    PSODesc badStencil{};
    badStencil.depthStencilState.stencilEnable = true;
    badStencil.depthStencilState.front.failOp = static_cast<uint8_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP) + 1;
    CHECK_THROWS_AS(BuildPSODescVulkanState(badStencil, "BadStencil", state), std::invalid_argument);
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(badStencil, "BadStencil", state),
        Catch::Matchers::ContainsSubstring("BadStencil") && Catch::Matchers::ContainsSubstring("VkStencilOp"));
}

TEST_CASE("PSODesc: blend attachment count above the limit is rejected by name", "[PSODesc]")
{
    PSODesc desc{};
    desc.blendState.attachmentCount = MAX_COLOR_ATTACHMENTS + 1;
    PSODescVulkanState state{};
    CHECK_THROWS_AS(BuildPSODescVulkanState(desc, "TooManyBlends", state), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(desc, "TooManyBlends", state),
                      Catch::Matchers::ContainsSubstring("TooManyBlends") &&
                          Catch::Matchers::ContainsSubstring("attachmentCount") &&
                          Catch::Matchers::ContainsSubstring("9") && Catch::Matchers::ContainsSubstring("8"));

    desc.blendState.attachmentCount = MAX_COLOR_ATTACHMENTS;
    CHECK_NOTHROW(BuildPSODescVulkanState(desc, "AtTheLimit", state));
    CHECK(state.colorBlending.attachmentCount == MAX_COLOR_ATTACHMENTS);
}

TEST_CASE("PSODesc: CreatePipelineFromPSODesc rejects bad blend counts and module counts before Vulkan", "[PSODesc]")
{
    const std::vector<VkShaderModule> twoModules{VkShaderModule{}, VkShaderModule{}};
    const std::vector<VkShaderModule> noModules;

    VkPipelineRenderingCreateInfo renderingInfo{};
    renderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    renderingInfo.colorAttachmentCount = 2;

    PSODesc mismatched{};
    mismatched.blendState.attachmentCount = 1;
    CHECK_THROWS_AS(CreatePipelineFromPSODesc(mismatched, VK_NULL_HANDLE, twoModules, renderingInfo),
                    std::runtime_error);
    CHECK_THROWS_WITH(CreatePipelineFromPSODesc(mismatched, VK_NULL_HANDLE, twoModules, renderingInfo),
                      Catch::Matchers::ContainsSubstring("attachmentCount") &&
                          Catch::Matchers::ContainsSubstring("1") && Catch::Matchers::ContainsSubstring("2"));

    PSODesc matched{};
    matched.blendState.attachmentCount = 1;
    renderingInfo.colorAttachmentCount = 1;
    CHECK_THROWS_AS(CreatePipelineFromPSODesc(matched, VK_NULL_HANDLE, noModules, renderingInfo),
                    std::invalid_argument);
    CHECK_THROWS_WITH(
        CreatePipelineFromPSODesc(matched, VK_NULL_HANDLE, noModules, renderingInfo),
        Catch::Matchers::ContainsSubstring("setShaderModules") && Catch::Matchers::ContainsSubstring("2"));

    PSODesc tooMany{};
    tooMany.blendState.attachmentCount = MAX_COLOR_ATTACHMENTS + 1;
    renderingInfo.colorAttachmentCount = 0;
    CHECK_THROWS_WITH(CreatePipelineFromPSODesc(tooMany, VK_NULL_HANDLE, twoModules, renderingInfo),
                      Catch::Matchers::ContainsSubstring("MAX_COLOR_ATTACHMENTS"));
}

TEST_CASE("PSODesc: CreatePipelineFromPSODesc rejects a disabled optional feature before Vulkan", "[PSODesc]")
{
    const std::vector<VkShaderModule> twoModules{VkShaderModule{}, VkShaderModule{}};
    VkPipelineRenderingCreateInfo renderingInfo{};
    renderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    renderingInfo.colorAttachmentCount = 0;

    PSODesc desc{};
    desc.rasterState.depthClamp = true;
    CHECK_THROWS_AS(CreatePipelineFromPSODesc(desc, VK_NULL_HANDLE, twoModules, renderingInfo), std::runtime_error);
    CHECK_THROWS_WITH(CreatePipelineFromPSODesc(desc, VK_NULL_HANDLE, twoModules, renderingInfo),
                      Catch::Matchers::ContainsSubstring("depthClamp"));

    // M13a (#405): the blend-state and depth-bias feature declarations fail before Vulkan through the same
    // entry point, so a direct caller gets the named error without a device.
    PSODesc independent{};
    independent.blendState.independentBlendEnable = true;
    CHECK_THROWS_WITH(CreatePipelineFromPSODesc(independent, VK_NULL_HANDLE, twoModules, renderingInfo),
                      Catch::Matchers::ContainsSubstring("independentBlend"));

    PSODesc logic{};
    logic.blendState.logicOpEnable = true;
    logic.blendState.logicOp = LogicOp::XOR;
    CHECK_THROWS_WITH(
        CreatePipelineFromPSODesc(logic, VK_NULL_HANDLE, twoModules, renderingInfo),
        Catch::Matchers::ContainsSubstring("logicOpEnable") && Catch::Matchers::ContainsSubstring("logicOp"));

    PSODesc clamp{};
    clamp.rasterState.depthBias = true;
    clamp.rasterState.depthBiasClamp = 0.5F;
    CHECK_THROWS_WITH(CreatePipelineFromPSODesc(clamp, VK_NULL_HANDLE, twoModules, renderingInfo),
                      Catch::Matchers::ContainsSubstring("depthBiasClamp"));
}

namespace
{
/// A valid custom layout with two bindings and three attributes: position (vec2, float), colour
/// (vec4, half) interleaved in binding 0, and an RGBA8 attribute in binding 1.
PSODesc CustomVertexInputPSODesc()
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
    return desc;
}

constexpr std::array<VkShaderStageFlagBits, 2> kMeshStages{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
}  // namespace

TEST_CASE("PSODesc: vertex input modes resolve built-in, custom and no-vertex-input layouts", "[PSODesc]")
{
    {
        // The BUILTIN default still resolves GENERIC (one binding, three attributes) and maps UI's table.
        PSODesc desc{};
        PSODescVulkanState state{};
        BuildPSODescVulkanState(desc, {}, state);
        CHECK(state.vertexInput.vertexBindingDescriptionCount == 1);
        CHECK(state.vertexInput.vertexAttributeDescriptionCount == 3);
        const VertexInputLayout generic = ToVertexLayout(VertexType::GENERIC);
        REQUIRE(state.vertexInputLayout.bindings.size() == 1);
        CHECK(state.vertexInputLayout.bindings[0].stride == generic.bindings[0].stride);
        REQUIRE(state.vertexInputLayout.attributes.size() == 3);
        CHECK(state.vertexInputLayout.attributes[0].format == generic.attributes[0].format);
        CHECK(state.vertexInputLayout.attributes[2].offset == generic.attributes[2].offset);

        desc.vertexType = VertexType::UI;
        BuildPSODescVulkanState(desc, {}, state);
        const VertexInputLayout ui = ToVertexLayout(VertexType::UI);
        REQUIRE(state.vertexInputLayout.bindings.size() == 1);
        CHECK(state.vertexInputLayout.bindings[0].stride == ui.bindings[0].stride);
        REQUIRE(state.vertexInputLayout.attributes.size() == 3);
        CHECK(state.vertexInputLayout.attributes[0].format == ui.attributes[0].format);
        CHECK(state.vertexInputLayout.attributes[2].offset == ui.attributes[2].offset);
    }
    {
        // NONE is an explicit zero-binding, zero-attribute declaration, not a zero-filled create info.
        PSODesc desc{};
        desc.vertexInputMode = VertexInputMode::NONE;
        PSODescVulkanState state{};
        CHECK_NOTHROW(BuildPSODescVulkanState(desc, "NoneNode", state));
        CHECK(state.vertexInput.sType == VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        CHECK(state.vertexInput.vertexBindingDescriptionCount == 0);
        CHECK(state.vertexInput.pVertexBindingDescriptions == nullptr);
        CHECK(state.vertexInput.vertexAttributeDescriptionCount == 0);
        CHECK(state.vertexInput.pVertexAttributeDescriptions == nullptr);
        CHECK(state.vertexInputLayout.bindings.empty());
        CHECK(state.vertexInputLayout.attributes.empty());
    }
    {
        // CUSTOM carries every caller-supplied binding and attribute field to Vulkan.
        const PSODesc desc = CustomVertexInputPSODesc();
        PSODescVulkanState state{};
        CHECK_NOTHROW(BuildPSODescVulkanState(desc, "CustomNode", state));
        REQUIRE(state.vertexInputLayout.bindings.size() == 2);
        REQUIRE(state.vertexInputLayout.attributes.size() == 3);
        CHECK(state.vertexInput.vertexBindingDescriptionCount == 2);
        CHECK(state.vertexInput.pVertexBindingDescriptions == state.vertexInputLayout.bindings.data());
        CHECK(state.vertexInput.vertexAttributeDescriptionCount == 3);
        CHECK(state.vertexInput.pVertexAttributeDescriptions == state.vertexInputLayout.attributes.data());
        CHECK(state.vertexInputLayout.bindings[0].binding == 0);
        CHECK(state.vertexInputLayout.bindings[0].stride == 16);
        CHECK(state.vertexInputLayout.bindings[0].inputRate == VK_VERTEX_INPUT_RATE_VERTEX);
        CHECK(state.vertexInputLayout.bindings[1].binding == 1);
        CHECK(state.vertexInputLayout.bindings[1].stride == 4);
        CHECK(state.vertexInputLayout.bindings[1].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE);
        CHECK(state.vertexInputLayout.attributes[0].location == 0);
        CHECK(state.vertexInputLayout.attributes[0].format == VK_FORMAT_R32G32_SFLOAT);
        CHECK(state.vertexInputLayout.attributes[0].offset == 0);
        CHECK(state.vertexInputLayout.attributes[1].location == 1);
        CHECK(state.vertexInputLayout.attributes[1].format == VK_FORMAT_R16G16B16A16_SFLOAT);
        CHECK(state.vertexInputLayout.attributes[1].offset == 8);
        CHECK(state.vertexInputLayout.attributes[2].location == 2);
        CHECK(state.vertexInputLayout.attributes[2].binding == 1);
        CHECK(state.vertexInputLayout.attributes[2].format == VK_FORMAT_R8G8B8A8_UNORM);
        CHECK(state.vertexInputLayout.attributes[2].offset == 0);
    }
}

TEST_CASE("PSODesc: vertex input validation rejects malformed declarations by name", "[PSODesc]")
{
    PSODescVulkanState state{};

    // Invalid enum value and contradictory mode/field combinations.
    PSODesc badMode{};
    badMode.vertexInputMode = OutOfRangeEnum<VertexInputMode>(200);
    CHECK_THROWS_AS(BuildPSODescVulkanState(badMode, "BadMode", state), std::invalid_argument);
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(badMode, "BadMode", state),
        Catch::Matchers::ContainsSubstring("BadMode") && Catch::Matchers::ContainsSubstring("VertexInputMode"));

    // The built-in type is still enum-validated when CUSTOM or NONE selects another layout.
    PSODesc customBadType = CustomVertexInputPSODesc();
    customBadType.vertexType = VertexType::COUNT;
    CHECK_THROWS_AS(BuildPSODescVulkanState(customBadType, "CustomBadType", state), std::invalid_argument);
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(customBadType, "CustomBadType", state),
        Catch::Matchers::ContainsSubstring("CustomBadType") && Catch::Matchers::ContainsSubstring("VertexType"));

    PSODesc noneBadType{};
    noneBadType.vertexInputMode = VertexInputMode::NONE;
    noneBadType.vertexType = VertexType::COUNT;
    CHECK_THROWS_AS(BuildPSODescVulkanState(noneBadType, "NoneBadType", state), std::invalid_argument);

    PSODesc builtinWithData = CustomVertexInputPSODesc();
    builtinWithData.vertexInputMode = VertexInputMode::BUILTIN;
    CHECK_THROWS_AS(BuildPSODescVulkanState(builtinWithData, "BuiltinData", state), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(builtinWithData, "BuiltinData", state),
                      Catch::Matchers::ContainsSubstring("BuiltinData") &&
                          Catch::Matchers::ContainsSubstring("BUILTIN") &&
                          Catch::Matchers::ContainsSubstring("vertexInputMode = CUSTOM"));

    PSODesc noneWithData = CustomVertexInputPSODesc();
    noneWithData.vertexInputMode = VertexInputMode::NONE;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(noneWithData, "NoneData", state),
                      Catch::Matchers::ContainsSubstring("NoneData") &&
                          Catch::Matchers::ContainsSubstring("vertexInputMode is NONE"));

    PSODesc emptyCustom{};
    emptyCustom.vertexInputMode = VertexInputMode::CUSTOM;
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(emptyCustom, "NoBindings", state),
        Catch::Matchers::ContainsSubstring("NoBindings") && Catch::Matchers::ContainsSubstring("no vertex bindings"));

    emptyCustom.vertexInput.bindings = CustomVertexInputPSODesc().vertexInput.bindings;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(emptyCustom, "NoAttributes", state),
                      Catch::Matchers::ContainsSubstring("NoAttributes") &&
                          Catch::Matchers::ContainsSubstring("no vertex attributes"));

    // Binding rules: count/limit, duplicate binding, zero stride, stride limit and input rate.
    PSODesc bindingLimit = CustomVertexInputPSODesc();
    const PSODescFeatureSupport oneBinding{.maxVertexInputBindings = 1};
    CHECK_THROWS_WITH(BuildPSODescVulkanState(bindingLimit, "BindingLimit", state, oneBinding),
                      Catch::Matchers::ContainsSubstring("BindingLimit") &&
                          Catch::Matchers::ContainsSubstring("maxVertexInputBindings"));

    PSODesc duplicateBinding = CustomVertexInputPSODesc();
    duplicateBinding.vertexInput.bindings[1].binding = 0;
    duplicateBinding.vertexInput.attributes[2].binding = 0;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(duplicateBinding, "DupBinding", state),
                      Catch::Matchers::ContainsSubstring("DupBinding") &&
                          Catch::Matchers::ContainsSubstring("bindings[1]") &&
                          Catch::Matchers::ContainsSubstring("00616"));

    PSODesc zeroStride = CustomVertexInputPSODesc();
    zeroStride.vertexInput.bindings[0].stride = 0;
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(zeroStride, "ZeroStride", state),
        Catch::Matchers::ContainsSubstring("ZeroStride") && Catch::Matchers::ContainsSubstring("stride = 0"));

    PSODesc strideLimit = CustomVertexInputPSODesc();
    strideLimit.vertexInput.bindings[0].stride = 4096;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(strideLimit, "StrideLimit", state,
                                              PSODescFeatureSupport{.maxVertexInputBindingStride = 2048}),
                      Catch::Matchers::ContainsSubstring("StrideLimit") &&
                          Catch::Matchers::ContainsSubstring("maxVertexInputBindingStride"));

    PSODesc badInputRate = CustomVertexInputPSODesc();
    badInputRate.vertexInput.bindings[0].inputRate = OutOfRangeEnum<VkVertexInputRate>(99);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(badInputRate, "BadRate", state),
                      Catch::Matchers::ContainsSubstring("BadRate") && Catch::Matchers::ContainsSubstring("inputRate"));

    // Attribute rules: location limit/duplicate, undeclared binding, undefined format, offset limit and
    // offset outside the declared stride.
    PSODesc attrLimit = CustomVertexInputPSODesc();
    attrLimit.vertexInput.attributes[0].location = 16;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(attrLimit, "AttrLimit", state),
                      Catch::Matchers::ContainsSubstring("AttrLimit") &&
                          Catch::Matchers::ContainsSubstring("maxVertexInputAttributes"));

    PSODesc duplicateLocation = CustomVertexInputPSODesc();
    duplicateLocation.vertexInput.attributes[1].location = 0;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(duplicateLocation, "DupLocation", state),
                      Catch::Matchers::ContainsSubstring("DupLocation") &&
                          Catch::Matchers::ContainsSubstring("attributes[1]") &&
                          Catch::Matchers::ContainsSubstring("00617"));

    PSODesc undeclaredBinding = CustomVertexInputPSODesc();
    undeclaredBinding.vertexInput.attributes[0].binding = 7;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(undeclaredBinding, "UndeclaredBinding", state),
                      Catch::Matchers::ContainsSubstring("UndeclaredBinding") &&
                          Catch::Matchers::ContainsSubstring("binding = 7") &&
                          Catch::Matchers::ContainsSubstring("00615"));

    PSODesc undefinedFormat = CustomVertexInputPSODesc();
    undefinedFormat.vertexInput.attributes[0].format = VK_FORMAT_UNDEFINED;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(undefinedFormat, "UndefinedFormat", state),
                      Catch::Matchers::ContainsSubstring("UndefinedFormat") &&
                          Catch::Matchers::ContainsSubstring("VK_FORMAT_UNDEFINED"));

    PSODesc offsetLimit = CustomVertexInputPSODesc();
    offsetLimit.vertexInput.attributes[0].offset = 2048;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(offsetLimit, "OffsetLimit", state),
                      Catch::Matchers::ContainsSubstring("OffsetLimit") &&
                          Catch::Matchers::ContainsSubstring("maxVertexInputAttributeOffset"));

    PSODesc offsetPastStride = CustomVertexInputPSODesc();
    offsetPastStride.vertexInput.attributes[0].offset = 16;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(offsetPastStride, "OffsetPastStride", state),
                      Catch::Matchers::ContainsSubstring("OffsetPastStride") &&
                          Catch::Matchers::ContainsSubstring("offset = 16") &&
                          Catch::Matchers::ContainsSubstring("stride (16)"));

    PSODesc attributeCountLimit = CustomVertexInputPSODesc();
    CHECK_THROWS_WITH(BuildPSODescVulkanState(attributeCountLimit, "AttrCount", state,
                                              PSODescFeatureSupport{.maxVertexInputAttributes = 2}),
                      Catch::Matchers::ContainsSubstring("AttrCount") &&
                          Catch::Matchers::ContainsSubstring("maxVertexInputAttributes"));

    // The valid declaration at the default limits passes, so the rejections above are not a validator that
    // rejects every custom layout.
    CHECK_NOTHROW(BuildPSODescVulkanState(CustomVertexInputPSODesc(), "ValidCustom", state));
    CHECK(state.vertexInputLayout.bindings.size() == 2);
}

TEST_CASE("PSODesc: dynamic-state list is validated, canonical and folds in the M13a flags", "[PSODesc]")
{
    PSODescVulkanState state{};

    // The default list is the graph-owned viewport/scissor pair.
    PSODesc desc{};
    CHECK_NOTHROW(BuildPSODescVulkanState(desc, {}, state));
    CHECK(state.dynamicStates == std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR});

    // Declaration order does not change the canonical list the pipeline receives.
    desc.dynamicStates = {DynamicState::SCISSOR, DynamicState::VIEWPORT};
    CHECK_NOTHROW(BuildPSODescVulkanState(desc, {}, state));
    CHECK(state.dynamicStates == std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR});

    // Additional states are applied in enum order and cover both graph-owned and callback-owned states.
    desc.dynamicStates = {DynamicState::VIEWPORT, DynamicState::SCISSOR, DynamicState::CULL_MODE,
                          DynamicState::LINE_WIDTH};
    CHECK_NOTHROW(BuildPSODescVulkanState(desc, {}, state));
    CHECK(state.dynamicStates == std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                                             VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_CULL_MODE});

    // M13a's dynamic flags add their states to the list; listing the same state explicitly is not a duplicate.
    PSODesc flagged{};
    flagged.rasterState.dynamicDepthBias = true;
    flagged.blendState.dynamicBlendConstants = true;
    CHECK_NOTHROW(BuildPSODescVulkanState(flagged, {}, state));
    CHECK(state.dynamicStates == std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                                             VK_DYNAMIC_STATE_DEPTH_BIAS,
                                                             VK_DYNAMIC_STATE_BLEND_CONSTANTS});
    flagged.dynamicStates.push_back(DynamicState::DEPTH_BIAS);
    flagged.dynamicStates.push_back(DynamicState::BLEND_CONSTANTS);
    CHECK_NOTHROW(BuildPSODescVulkanState(flagged, {}, state));
    CHECK(state.dynamicStates == std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                                             VK_DYNAMIC_STATE_DEPTH_BIAS,
                                                             VK_DYNAMIC_STATE_BLEND_CONSTANTS});

    // Invalid enumerator.
    PSODesc badState{};
    badState.dynamicStates.push_back(OutOfRangeEnum<DynamicState>(200));
    CHECK_THROWS_AS(BuildPSODescVulkanState(badState, "BadState", state), std::invalid_argument);
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(badState, "BadState", state),
        Catch::Matchers::ContainsSubstring("BadState") && Catch::Matchers::ContainsSubstring("DynamicState"));

    // Duplicate entry in the declaration.
    PSODesc duplicateState{};
    duplicateState.dynamicStates = {DynamicState::VIEWPORT, DynamicState::SCISSOR, DynamicState::CULL_MODE,
                                    DynamicState::CULL_MODE};
    CHECK_THROWS_WITH(BuildPSODescVulkanState(duplicateState, "DupState", state),
                      Catch::Matchers::ContainsSubstring("DupState") &&
                          Catch::Matchers::ContainsSubstring("DynamicState::CULL_MODE") &&
                          Catch::Matchers::ContainsSubstring("01442"));

    // Viewport and scissor are always dynamic and cannot be omitted.
    PSODesc missingViewport{};
    missingViewport.dynamicStates = {DynamicState::SCISSOR};
    CHECK_THROWS_WITH(BuildPSODescVulkanState(missingViewport, "NoViewport", state),
                      Catch::Matchers::ContainsSubstring("NoViewport") &&
                          Catch::Matchers::ContainsSubstring("DynamicState::VIEWPORT"));
    PSODesc missingScissor{};
    missingScissor.dynamicStates = {DynamicState::VIEWPORT};
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(missingScissor, "NoScissor", state),
        Catch::Matchers::ContainsSubstring("NoScissor") && Catch::Matchers::ContainsSubstring("DynamicState::SCISSOR"));

    // Vertex-input dynamic state requires the extension feature and reaches the list when it is enabled.
    PSODesc dynamicVertexInput{};
    dynamicVertexInput.dynamicStates.push_back(DynamicState::VERTEX_INPUT);
    CHECK_THROWS_AS(BuildPSODescVulkanState(dynamicVertexInput, "DynamicVertexNoFeature", state), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(dynamicVertexInput, "DynamicVertexNoFeature", state),
                      Catch::Matchers::ContainsSubstring("DynamicVertexNoFeature") &&
                          Catch::Matchers::ContainsSubstring("DynamicState::VERTEX_INPUT") &&
                          Catch::Matchers::ContainsSubstring("vertexInputDynamicState") &&
                          Catch::Matchers::ContainsSubstring("VK_EXT_vertex_input_dynamic_state"));
    CHECK_NOTHROW(BuildPSODescVulkanState(dynamicVertexInput, "DynamicVertexFeature", state,
                                          PSODescFeatureSupport{.vertexInputDynamicState = true}));
    CHECK(state.dynamicStates == std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                                             VK_DYNAMIC_STATE_VERTEX_INPUT_EXT});
}

TEST_CASE("PSODesc: mesh pipelines reject custom vertex input and mesh-forbidden dynamic states", "[PSODesc]")
{
    PSODescVulkanState state{};
    const PSODescFeatureSupport meshOnly{.meshShader = true};

    // The default BUILTIN declaration remains accepted and ignored for a mesh pipeline.
    PSODesc desc{};
    CHECK_NOTHROW(BuildPSODescVulkanState(desc, "MeshDefault", state, meshOnly, kMeshStages));
    CHECK(state.vertexInput.sType == 0);
    CHECK(state.vertexInputLayout.bindings.empty());
    CHECK(state.dynamicStates == std::vector<VkDynamicState>{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR});

    // An explicit NONE declaration is accepted as the no-vertex-input mode.
    PSODesc none{};
    none.vertexInputMode = VertexInputMode::NONE;
    CHECK_NOTHROW(BuildPSODescVulkanState(none, "MeshNone", state, meshOnly, kMeshStages));

    // A custom layout is rejected by name.
    PSODesc custom = CustomVertexInputPSODesc();
    CHECK_THROWS_WITH(BuildPSODescVulkanState(custom, "MeshCustom", state, meshOnly, kMeshStages),
                      Catch::Matchers::ContainsSubstring("MeshCustom") &&
                          Catch::Matchers::ContainsSubstring("CUSTOM") &&
                          Catch::Matchers::ContainsSubstring("mesh pipeline"));

    // Bindings declared under BUILTIN are rejected too: a mesh pipeline has no vertex input stage.
    PSODesc data = CustomVertexInputPSODesc();
    data.vertexInputMode = VertexInputMode::BUILTIN;
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(data, "MeshData", state, meshOnly, kMeshStages),
        Catch::Matchers::ContainsSubstring("MeshData") && Catch::Matchers::ContainsSubstring("mesh pipeline"));

    // Vulkan forbids PRIMITIVE_TOPOLOGY and VERTEX_INPUT dynamic state on a mesh pipeline (VUIDs 07065/07067).
    PSODesc topology{};
    topology.dynamicStates.push_back(DynamicState::PRIMITIVE_TOPOLOGY);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(topology, "MeshTopology", state, meshOnly, kMeshStages),
                      Catch::Matchers::ContainsSubstring("MeshTopology") &&
                          Catch::Matchers::ContainsSubstring("PRIMITIVE_TOPOLOGY") &&
                          Catch::Matchers::ContainsSubstring("07065"));

    PSODesc dynamicInput{};
    dynamicInput.dynamicStates.push_back(DynamicState::VERTEX_INPUT);
    const PSODescFeatureSupport meshWithDynamicInput{.meshShader = true, .vertexInputDynamicState = true};
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(dynamicInput, "MeshDynamicInput", state, meshWithDynamicInput, kMeshStages),
        Catch::Matchers::ContainsSubstring("MeshDynamicInput") && Catch::Matchers::ContainsSubstring("VERTEX_INPUT") &&
            Catch::Matchers::ContainsSubstring("07067"));

    // The vertex-type enum is still validated for a mesh pipeline.
    PSODesc badType{};
    badType.vertexType = VertexType::COUNT;
    CHECK_THROWS_AS(BuildPSODescVulkanState(badType, "MeshBadType", state, meshOnly, kMeshStages),
                    std::invalid_argument);
}

TEST_CASE("PSODesc: vertex-input mode and dynamic-state helpers map and validate their enums", "[PSODesc]")
{
    CHECK(std::string(ToVertexInputModeName(VertexInputMode::BUILTIN)) == "BUILTIN");
    CHECK(std::string(ToVertexInputModeName(VertexInputMode::CUSTOM)) == "CUSTOM");
    CHECK(std::string(ToVertexInputModeName(VertexInputMode::NONE)) == "NONE");
    CHECK_THROWS_AS(ToVertexInputModeName(VertexInputMode::COUNT), std::invalid_argument);
    CHECK_THROWS_AS(ToVertexInputModeName(OutOfRangeEnum<VertexInputMode>(200)), std::invalid_argument);

    CHECK(ToVkDynamicState(DynamicState::VIEWPORT) == VK_DYNAMIC_STATE_VIEWPORT);
    CHECK(ToVkDynamicState(DynamicState::SCISSOR) == VK_DYNAMIC_STATE_SCISSOR);
    CHECK(ToVkDynamicState(DynamicState::LINE_WIDTH) == VK_DYNAMIC_STATE_LINE_WIDTH);
    CHECK(ToVkDynamicState(DynamicState::DEPTH_BIAS) == VK_DYNAMIC_STATE_DEPTH_BIAS);
    CHECK(ToVkDynamicState(DynamicState::BLEND_CONSTANTS) == VK_DYNAMIC_STATE_BLEND_CONSTANTS);
    CHECK(ToVkDynamicState(DynamicState::STENCIL_COMPARE_MASK) == VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK);
    CHECK(ToVkDynamicState(DynamicState::STENCIL_WRITE_MASK) == VK_DYNAMIC_STATE_STENCIL_WRITE_MASK);
    CHECK(ToVkDynamicState(DynamicState::STENCIL_REFERENCE) == VK_DYNAMIC_STATE_STENCIL_REFERENCE);
    CHECK(ToVkDynamicState(DynamicState::CULL_MODE) == VK_DYNAMIC_STATE_CULL_MODE);
    CHECK(ToVkDynamicState(DynamicState::FRONT_FACE) == VK_DYNAMIC_STATE_FRONT_FACE);
    CHECK(ToVkDynamicState(DynamicState::PRIMITIVE_TOPOLOGY) == VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY);
    CHECK(ToVkDynamicState(DynamicState::VERTEX_INPUT) == VK_DYNAMIC_STATE_VERTEX_INPUT_EXT);
    CHECK_THROWS_AS(ToVkDynamicState(DynamicState::COUNT), std::invalid_argument);
    CHECK_THROWS_WITH(ToVkDynamicState(OutOfRangeEnum<DynamicState>(200)),
                      Catch::Matchers::ContainsSubstring("DynamicState") && Catch::Matchers::ContainsSubstring("200"));
    CHECK(std::string(DynamicStateName(DynamicState::DEPTH_BIAS)) == "DEPTH_BIAS");
    CHECK_THROWS_AS(DynamicStateName(OutOfRangeEnum<DynamicState>(200)), std::invalid_argument);

    CHECK(IsGraphOwnedDynamicState(DynamicState::VIEWPORT));
    CHECK(IsGraphOwnedDynamicState(DynamicState::SCISSOR));
    CHECK(IsGraphOwnedDynamicState(DynamicState::DEPTH_BIAS));
    CHECK(IsGraphOwnedDynamicState(DynamicState::BLEND_CONSTANTS));
    CHECK(IsGraphOwnedDynamicState(DynamicState::VERTEX_INPUT));
    CHECK_FALSE(IsGraphOwnedDynamicState(DynamicState::CULL_MODE));
    CHECK_FALSE(IsGraphOwnedDynamicState(DynamicState::LINE_WIDTH));
    CHECK_FALSE(IsGraphOwnedDynamicState(DynamicState::STENCIL_REFERENCE));

    const std::array<VkDynamicState, 2> list{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_CULL_MODE};
    CHECK(HasDynamicState(list, VK_DYNAMIC_STATE_VIEWPORT));
    CHECK(HasDynamicState(list, VK_DYNAMIC_STATE_CULL_MODE));
    CHECK_FALSE(HasDynamicState(list, VK_DYNAMIC_STATE_DEPTH_BIAS));

    // The limits a direct caller gets without a device are the Vulkan minimum required limits.
    const PSODescFeatureSupport defaultLimits{};
    CHECK(defaultLimits.maxVertexInputBindings == 16);
    CHECK(defaultLimits.maxVertexInputAttributes == 16);
    CHECK(defaultLimits.maxVertexInputBindingStride == 2048);
    CHECK(defaultLimits.maxVertexInputAttributeOffset == 2047);
}

TEST_CASE("PSODesc: CreatePipelineFromPSODesc rejects malformed vertex input and dynamic states before Vulkan",
          "[PSODesc]")
{
    const std::vector<VkShaderModule> twoModules{VkShaderModule{}, VkShaderModule{}};
    VkPipelineRenderingCreateInfo renderingInfo{};
    renderingInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    renderingInfo.colorAttachmentCount = 0;

    PSODesc badCustom = CustomVertexInputPSODesc();
    badCustom.vertexInput.attributes[0].location = badCustom.vertexInput.attributes[1].location;
    CHECK_THROWS_AS(CreatePipelineFromPSODesc(badCustom, VK_NULL_HANDLE, twoModules, renderingInfo),
                    std::runtime_error);
    CHECK_THROWS_WITH(
        CreatePipelineFromPSODesc(badCustom, VK_NULL_HANDLE, twoModules, renderingInfo),
        Catch::Matchers::ContainsSubstring("attributes[1]") && Catch::Matchers::ContainsSubstring("00617"));

    PSODesc missingViewport{};
    missingViewport.dynamicStates = {DynamicState::SCISSOR};
    CHECK_THROWS_WITH(CreatePipelineFromPSODesc(missingViewport, VK_NULL_HANDLE, twoModules, renderingInfo),
                      Catch::Matchers::ContainsSubstring("DynamicState::VIEWPORT"));

    PSODesc dynamicVertexInput{};
    dynamicVertexInput.dynamicStates.push_back(DynamicState::VERTEX_INPUT);
    CHECK_THROWS_WITH(CreatePipelineFromPSODesc(dynamicVertexInput, VK_NULL_HANDLE, twoModules, renderingInfo),
                      Catch::Matchers::ContainsSubstring("vertexInputDynamicState"));

    const std::array<VkShaderStageFlagBits, 2> meshStages{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
    PSODesc meshDynamicInput{};
    meshDynamicInput.dynamicStates.push_back(DynamicState::VERTEX_INPUT);
    CHECK_THROWS_WITH(
        CreatePipelineFromPSODesc(meshDynamicInput, VK_NULL_HANDLE, twoModules, renderingInfo, nullptr, VK_NULL_HANDLE,
                                  PSODescFeatureSupport{.meshShader = true, .vertexInputDynamicState = true},
                                  meshStages),
        Catch::Matchers::ContainsSubstring("VERTEX_INPUT") && Catch::Matchers::ContainsSubstring("07067"));
}

// M13c (#405): depth bounds and sample locations validate by name before Vulkan and convert into the
// state the pipeline builder consumes.
TEST_CASE("PSODesc: depth bounds and sample locations validate and convert", "[PSODesc]")
{
    PSODescVulkanState state{};
    const PSODescFeatureSupport noFeatures{};

    PSODesc bounds{};
    bounds.depthStencilState.depthBoundsTestEnable = true;
    CHECK_THROWS_AS(BuildPSODescVulkanState(bounds, "BoundsNode", state, noFeatures), std::runtime_error);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(bounds, "BoundsNode", state, noFeatures),
                      Catch::Matchers::ContainsSubstring("BoundsNode") &&
                          Catch::Matchers::ContainsSubstring("depthBoundsTestEnable") &&
                          Catch::Matchers::ContainsSubstring("00598"));

    const PSODescFeatureSupport depthBoundsOnly{.depthBounds = true};
    PSODesc outOfRange{};
    outOfRange.depthStencilState.depthBoundsTestEnable = true;
    outOfRange.depthStencilState.depthBoundsMinValue = -0.5F;
    CHECK_THROWS_AS(BuildPSODescVulkanState(outOfRange, "RangeNode", state, depthBoundsOnly), std::invalid_argument);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(outOfRange, "RangeNode", state, depthBoundsOnly),
                      Catch::Matchers::ContainsSubstring("02510"));

    PSODesc inverted{};
    inverted.depthStencilState.depthBoundsTestEnable = true;
    inverted.depthStencilState.depthBoundsMinValue = 0.75F;
    inverted.depthStencilState.depthBoundsMaxValue = 0.25F;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(inverted, "InvertedNode", state, depthBoundsOnly),
                      Catch::Matchers::ContainsSubstring("10913"));

    PSODesc enabledBounds{};
    enabledBounds.depthStencilState.depthBoundsTestEnable = true;
    enabledBounds.depthStencilState.depthBoundsMinValue = 0.25F;
    enabledBounds.depthStencilState.depthBoundsMaxValue = 0.75F;
    CHECK_NOTHROW(BuildPSODescVulkanState(enabledBounds, "EnabledBoundsNode", state, depthBoundsOnly));
    CHECK(state.depthStencil.depthBoundsTestEnable == VK_TRUE);
    CHECK(state.depthStencil.minDepthBounds == 0.25F);
    CHECK(state.depthStencil.maxDepthBounds == 0.75F);

    PSODesc locations{};
    locations.multisampleState.sampleLocations.sampleLocationsEnable = true;
    CHECK_THROWS_AS(BuildPSODescVulkanState(locations, "LocNode", state, noFeatures), std::runtime_error);
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(locations, "LocNode", state, noFeatures),
        Catch::Matchers::ContainsSubstring("LocNode") && Catch::Matchers::ContainsSubstring("sampleLocations"));

    const PSODescFeatureSupport supported{.sampleLocations = true,
                                          .maxSampleLocationGridSize = {.width = 2, .height = 2}};
    // sampleLocationsPerPixel must name a count the device reports (01526) and equal the sample count
    // of the pipeline (07612).
    PSODesc unsupportedCount{};
    unsupportedCount.multisampleState.sampleCount = 4;
    unsupportedCount.multisampleState.sampleLocations.sampleLocationsEnable = true;
    unsupportedCount.multisampleState.sampleLocations.sampleLocationsPerPixel = 4;
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(
            unsupportedCount, "CountNode", state,
            PSODescFeatureSupport{.sampleLocations = true, .sampleLocationSampleCounts = VK_SAMPLE_COUNT_1_BIT}),
        Catch::Matchers::ContainsSubstring("01526"));

    PSODesc mismatchedCount{};
    mismatchedCount.multisampleState.sampleCount = 4;
    mismatchedCount.multisampleState.sampleLocations.sampleLocationsEnable = true;
    mismatchedCount.multisampleState.sampleLocations.sampleLocationsPerPixel = 2;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(mismatchedCount, "MismatchNode", state, supported),
                      Catch::Matchers::ContainsSubstring("07612"));

    PSODesc zeroGrid{};
    zeroGrid.multisampleState.sampleCount = 4;
    zeroGrid.multisampleState.sampleLocations.sampleLocationsEnable = true;
    zeroGrid.multisampleState.sampleLocations.sampleLocationsPerPixel = 4;
    zeroGrid.multisampleState.sampleLocations.sampleLocationGridWidth = 0;
    CHECK_THROWS_AS(BuildPSODescVulkanState(zeroGrid, "ZeroGridNode", state, supported), std::invalid_argument);

    PSODesc wideGrid{};
    wideGrid.multisampleState.sampleCount = 4;
    wideGrid.multisampleState.sampleLocations.sampleLocationsEnable = true;
    wideGrid.multisampleState.sampleLocations.sampleLocationsPerPixel = 4;
    wideGrid.multisampleState.sampleLocations.sampleLocationGridWidth = 3;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(wideGrid, "WideGridNode", state, supported),
                      Catch::Matchers::ContainsSubstring("07610"));

    PSODesc tallGrid{};
    tallGrid.multisampleState.sampleCount = 4;
    tallGrid.multisampleState.sampleLocations.sampleLocationsEnable = true;
    tallGrid.multisampleState.sampleLocations.sampleLocationsPerPixel = 4;
    tallGrid.multisampleState.sampleLocations.sampleLocationGridHeight = 3;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(tallGrid, "TallGridNode", state, supported),
                      Catch::Matchers::ContainsSubstring("07611"));

    PSODesc shortList{};
    shortList.multisampleState.sampleCount = 4;
    shortList.multisampleState.sampleLocations.sampleLocationsEnable = true;
    shortList.multisampleState.sampleLocations.sampleLocationsPerPixel = 4;
    shortList.multisampleState.sampleLocations.sampleLocations.assign(3, SampleLocation{0.0F, 0.0F});
    CHECK_THROWS_WITH(BuildPSODescVulkanState(shortList, "ShortListNode", state, supported),
                      Catch::Matchers::ContainsSubstring("01527"));

    PSODesc outOfCoordinates{};
    outOfCoordinates.multisampleState.sampleCount = 4;
    outOfCoordinates.multisampleState.sampleLocations.sampleLocationsEnable = true;
    outOfCoordinates.multisampleState.sampleLocations.sampleLocationsPerPixel = 4;
    outOfCoordinates.multisampleState.sampleLocations.sampleLocations.assign(4, SampleLocation{2.0F, 0.0F});
    CHECK_THROWS_WITH(BuildPSODescVulkanState(outOfCoordinates, "CoordNode", state, supported),
                      Catch::Matchers::ContainsSubstring("coordinate range"));

    PSODesc valid{};
    valid.multisampleState.sampleCount = 4;
    valid.multisampleState.sampleLocations.sampleLocationsEnable = true;
    valid.multisampleState.sampleLocations.sampleLocationsPerPixel = 4;
    valid.multisampleState.sampleLocations.sampleLocationGridWidth = 2;
    valid.multisampleState.sampleLocations.sampleLocationGridHeight = 2;
    valid.multisampleState.sampleLocations.sampleLocations.assign(16, SampleLocation{0.25F, -0.25F});
    PSODescVulkanState validState{};
    CHECK_NOTHROW(BuildPSODescVulkanState(valid, "ValidLocationsNode", validState, supported));
    CHECK(validState.sampleLocationsState.sampleLocationsEnable == VK_TRUE);
    CHECK(validState.sampleLocationsInfo.sampleLocationsPerPixel == VK_SAMPLE_COUNT_4_BIT);
    CHECK(validState.sampleLocationsInfo.sampleLocationGridSize.width == 2);
    CHECK(validState.sampleLocationsInfo.sampleLocationGridSize.height == 2);
    CHECK(validState.sampleLocationsInfo.sampleLocationsCount == 16);
    CHECK(validState.sampleLocations.size() == 16);
    CHECK(validState.sampleLocations[0].x == 0.25F);

    // Reusing one PSODescVulkanState resets the sample-locations state instead of accumulating: a second
    // build with sample locations disabled clears what the first filled, and a third refills it (C1).
    PSODescVulkanState reuseState{};
    CHECK_NOTHROW(BuildPSODescVulkanState(valid, "ReuseNode", reuseState, supported));
    CHECK(reuseState.sampleLocationsState.sType == VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT);
    valid.multisampleState.sampleLocations.sampleLocationsEnable = false;
    CHECK_NOTHROW(BuildPSODescVulkanState(valid, "ReuseDisabledNode", reuseState, supported));
    CHECK(reuseState.sampleLocations.empty());
    CHECK(reuseState.sampleLocationsInfo.sType == 0);
    CHECK(reuseState.sampleLocationsState.sType == 0);
    valid.multisampleState.sampleLocations.sampleLocationsEnable = true;
    valid.multisampleState.sampleLocations.sampleLocations.assign(16, SampleLocation{0.5F, -0.5F});
    CHECK_NOTHROW(BuildPSODescVulkanState(valid, "ReuseAgainNode", reuseState, supported));
    CHECK(reuseState.sampleLocations.size() == 16);
    CHECK(reuseState.sampleLocations[0].x == 0.5F);

    // An unsupported per-pixel count names the field it came from, not the pipeline's sample count (P1).
    PSODesc badPerPixel{};
    badPerPixel.multisampleState.sampleCount = 4;
    badPerPixel.multisampleState.sampleLocations.sampleLocationsEnable = true;
    badPerPixel.multisampleState.sampleLocations.sampleLocationsPerPixel = 3;
    CHECK_THROWS_WITH(BuildPSODescVulkanState(badPerPixel, "PerPixelNode", state, supported),
                      Catch::Matchers::ContainsSubstring("SampleLocationsState::sampleLocationsPerPixel"));
}
