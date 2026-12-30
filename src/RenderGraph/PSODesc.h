#pragma once
/// @file
/// @brief The pipeline-state description a node declares, and its conversions to Vulkan enumerators
///        (RenderGraph).

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "PipelineStateBuilder.h"

namespace Muyo::RenderGraph
{

/// The built-in vertex layout a vertex + fragment pipeline uses when `PSODesc::vertexInputMode` is
/// `VertexInputMode::BUILTIN`.
enum class VertexType : uint8_t
{
    GENERIC,  ///< `Vertex` (position/normal/texcoord) used by scene geometry.
    UI,       ///< ImGui's `ImDrawVert` used by the UI pass.
    COUNT     ///< Number of values; not a valid value, only the bound for the layout table.
};

/// How a vertex + fragment pipeline declares its vertex input.
///
/// `BUILTIN` selects one of the two layouts `ToVertexLayout` states; `CUSTOM` uses the caller-supplied
/// `PSODesc::vertexInput` bindings and attributes; `NONE` is the explicit no-vertex-input mode for a
/// vertex pipeline whose vertex shader reads no attributes (a procedural/fullscreen draw). A mesh pipeline
/// has no vertex input stage at all: it accepts `BUILTIN` (ignored, for compatibility) and `NONE`, and
/// rejects `CUSTOM` or a non-empty `PSODesc::vertexInput` by name.
enum class VertexInputMode : uint8_t
{
    BUILTIN,  ///< Use the built-in layout named by `PSODesc::vertexType` (`GENERIC` or `UI`).
    CUSTOM,   ///< Use the caller-supplied bindings and attributes in `PSODesc::vertexInput`.
    NONE,     ///< Declare no vertex input: zero bindings and zero attributes.
    COUNT     ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps VertexInputMode to its name for diagnostics.
/// @param mode The mode to name.
/// @return `"BUILTIN"`, `"CUSTOM"` or `"NONE"`.
/// @throws std::invalid_argument when `mode` is not one of its enumerators.
inline const char* ToVertexInputModeName(VertexInputMode mode)
{
    constexpr std::array<const char*, static_cast<std::size_t>(VertexInputMode::COUNT)> kNames{"BUILTIN", "CUSTOM",
                                                                                               "NONE"};
    const std::size_t index = static_cast<std::size_t>(mode);
    if (index >= kNames.size())
    {
        throw std::invalid_argument("VertexInputMode value " + std::to_string(index) +
                                    " is not one of its enumerators.");
    }
    return kNames[index];
}

/// A vertex input layout: its vertex buffer bindings and attribute descriptions.
///
/// `ToVertexLayout` returns the built-in layouts (one binding, binding 0) for `VertexType::GENERIC` and
/// `VertexType::UI`; a `VertexInputMode::CUSTOM` declaration supplies its own layout through
/// `PSODesc::vertexInput`. `PSODescVulkanState` owns one of these while its create info points into it.
struct VertexInputLayout
{
    std::vector<VkVertexInputBindingDescription> bindings;      ///< Vertex buffer bindings, one per binding.
    std::vector<VkVertexInputAttributeDescription> attributes;  ///< Attribute descriptions, in location order.
};

/// Primitive topology for a graphics pipeline.
enum class PrimitiveTopology : uint8_t
{
    TRIANGLES,       ///< Triangle list.
    TRIANGLE_STRIP,  ///< Triangle strip.
    LINES,           ///< Line list.
    LINE_STRIP,      ///< Line strip.
    POINTS,          ///< Point list.
    COUNT            ///< Number of values; not a valid value, only the bound for the table below.
};

/// @brief Map an enum value through a table indexed by its underlying value.
///
/// A table rather than a `switch` because a `switch`'s exhaustiveness was a *belief*: the seven conversions in this
/// header fell off the end of a non-void function for any value outside the enum, which is undefined behaviour, and
/// `-Wreturn-type` reported all seven unnoticed (issue #174). Indexing makes the mapping total by construction, and
/// the table's size is **deduced from its initialisers** and checked against the enum's `COUNT`: adding an enumerator
/// without adding its mapping, or removing a mapping, is a compile error. The first version of this fix sized each
/// table *by* `COUNT`, which made that assertion vacuous - an added enumerator simply extended the array with a
/// zero - and a mutation test caught it.
///
/// The bounds check is a runtime check and not an `assert`, per AGENTS section 3: the value can be falsified by
/// *input* - a `psoDesc` a graph user filled in - so it has to survive `NDEBUG`.
///
/// @tparam Enum    Enum whose enumerators are contiguous from zero, with a trailing `COUNT`.
/// @tparam VkEnum  Vulkan enumerator type the table holds.
/// @tparam N       Table size, which must equal `Enum::COUNT`.
/// @param value    Value to map.
/// @param table    One Vulkan enumerator per `Enum` value, in declaration order.
/// @param typeName Enum name, used in the exception so the message says which type was wrong.
/// @return The mapped Vulkan enumerator.
/// @throws std::invalid_argument when `value` is not one of the enumerators.
template <typename Enum, typename VkEnum, std::size_t N>
constexpr VkEnum ToVkIndexed(Enum value, const std::array<VkEnum, N>& table, const char* typeName)
{
    static_assert(N == static_cast<std::size_t>(Enum::COUNT), "the table must cover every enumerator");
    const std::size_t index = static_cast<std::size_t>(value);
    if (index >= N)
    {
        throw std::invalid_argument(std::string(typeName) + " value " + std::to_string(index) +
                                    " is not one of its enumerators, so it has no Vulkan mapping.");
    }
    return table[index];
}

/// Maps PrimitiveTopology to the Vulkan enum.
/// @param topology The graph's topology value to convert.
/// @return The `VkPrimitiveTopology` it maps to.
/// @throws std::invalid_argument when `topology` is not one of its enumerators.
constexpr VkPrimitiveTopology ToVkInputAssembly(PrimitiveTopology topology)
{
    constexpr std::array kMap{VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
                              VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
                              VK_PRIMITIVE_TOPOLOGY_POINT_LIST};
    return ToVkIndexed(topology, kMap, "PrimitiveTopology");
}

/// Input assembly state (topology and primitive restart).
struct InputAssemblyState
{
    PrimitiveTopology topology = PrimitiveTopology::TRIANGLES;  ///< Primitive topology.
    bool primitiveRestart = false;                              ///< Enable primitive restart.
};

/// Polygon fill mode.
enum class FillMode : uint8_t
{
    SOLID,      ///< Filled polygons.
    WIREFRAME,  ///< Wireframe (`VK_POLYGON_MODE_LINE`); requires the device's `fillModeNonSolid` feature.
    COUNT       ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps FillMode to the Vulkan enum.
/// @param fillMode The graph's fill mode value to convert.
/// @return The `VkPolygonMode` it maps to.
/// @throws std::invalid_argument when `fillMode` is not one of its enumerators.
constexpr VkPolygonMode ToVkPolygonMode(FillMode fillMode)
{
    constexpr std::array kMap{VK_POLYGON_MODE_FILL, VK_POLYGON_MODE_LINE};
    return ToVkIndexed(fillMode, kMap, "FillMode");
}

/// Face culling mode.
enum class CullMode : uint8_t
{
    NONE,   ///< No culling.
    FRONT,  ///< Cull front faces.
    BACK,   ///< Cull back faces.
    COUNT   ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps CullMode to the Vulkan enum.
/// @param cullMode The graph's cull mode value to convert.
/// @return The `VkCullModeFlagBits` it maps to.
/// @throws std::invalid_argument when `cullMode` is not one of its enumerators.
constexpr VkCullModeFlagBits ToVkCullMode(CullMode cullMode)
{
    constexpr std::array kMap{VK_CULL_MODE_NONE, VK_CULL_MODE_FRONT_BIT, VK_CULL_MODE_BACK_BIT};
    return ToVkIndexed(cullMode, kMap, "CullMode");
}

/// Winding considered to be the front face.
enum class FrontFace : uint8_t
{
    CW,    ///< Clockwise.
    CCW,   ///< Counter-clockwise.
    COUNT  ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps FrontFace to the Vulkan enum.
/// @param frontFace The graph's front face value to convert.
/// @return The `VkFrontFace` it maps to.
/// @throws std::invalid_argument when `frontFace` is not one of its enumerators.
constexpr VkFrontFace ToVkFrontFace(FrontFace frontFace)
{
    constexpr std::array kMap{VK_FRONT_FACE_CLOCKWISE, VK_FRONT_FACE_COUNTER_CLOCKWISE};
    return ToVkIndexed(frontFace, kMap, "FrontFace");
}

/// Rasterization state.
struct RasterState
{
    FillMode fillMode = FillMode::SOLID;   ///< Polygon fill mode.
    CullMode cullMode = CullMode::BACK;    ///< Face culling.
    FrontFace frontFace = FrontFace::CCW;  ///< Front-face winding.

    bool depthClamp = false;  ///< Enable depth clamping; requires the device's `depthClamp` feature.
    bool depthBias = false;   ///< Enable depth bias.

    /// Constant depth bias factor, added to every fragment's depth. A float, as Vulkan takes it
    /// (`VkPipelineRasterizationStateCreateInfo::depthBiasConstantFactor`); before M13a (#405) this was an
    /// integer cast to float.
    float depthBiasConstant = 0.0F;
    /// Upper bound on the depth bias when positive and lower bound when negative (the Vulkan `dbclamp`
    /// rule), or 0.0 for no clamp. A non-zero value requires the device's `depthBiasClamp` feature
    /// (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-00754` and, for dynamic depth bias,
    /// `VUID-vkCmdSetDepthBias-depthBiasClamp-00790`).
    float depthBiasClamp = 0.0F;
    float depthBiasSlope = 0.0F;  ///< Slope depth bias factor.

    /// Make depth bias dynamic: equivalent to adding `DynamicState::DEPTH_BIAS` to `PSODesc::dynamicStates`.
    /// The pipeline enables `VK_DYNAMIC_STATE_DEPTH_BIAS` and the graph calls `vkCmdSetDepthBias` at
    /// `BeginRendering` with `depthBiasConstant`, `depthBiasClamp` and `depthBiasSlope`. A node callback may
    /// override the bias with `vkCmdSetDepthBias` before its draws. `depthBias` (the enable) stays static in
    /// the pipeline. A direct caller of `CreatePipelineFromPSODesc` that makes depth bias dynamic must call
    /// `vkCmdSetDepthBias` itself before drawing.
    bool dynamicDepthBias = false;
};

/// Comparison operation used by depth/stencil state.
enum class CompareOp : uint8_t
{
    NEVER,          ///< Never passes.
    LESS,           ///< Passes if the new value is less.
    EQUAL,          ///< Passes if equal.
    LESS_EQUAL,     ///< Passes if less or equal.
    GREATER,        ///< Passes if greater.
    NOT_EQUAL,      ///< Passes if not equal.
    GREATER_EQUAL,  ///< Passes if greater or equal.
    ALWAYS,         ///< Always passes.
    COUNT           ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps CompareOp to the Vulkan enum.
/// @param compareOp The graph's comparison operator value to convert.
/// @return The `VkCompareOp` it maps to.
/// @throws std::invalid_argument when `compareOp` is not one of its enumerators.
constexpr VkCompareOp ToVkCompareOp(CompareOp compareOp)
{
    constexpr std::array kMap{VK_COMPARE_OP_NEVER,
                              VK_COMPARE_OP_LESS,
                              VK_COMPARE_OP_EQUAL,
                              VK_COMPARE_OP_LESS_OR_EQUAL,
                              VK_COMPARE_OP_GREATER,
                              VK_COMPARE_OP_NOT_EQUAL,
                              VK_COMPARE_OP_GREATER_OR_EQUAL,
                              VK_COMPARE_OP_ALWAYS};
    return ToVkIndexed(compareOp, kMap, "CompareOp");
}

/// Stencil operations for one face.
struct StencilOpState
{
    uint8_t failOp = 0;       ///< Operation when the stencil test fails; a `VkStencilOp` value.
    uint8_t passOp = 0;       ///< Operation when the stencil test passes; a `VkStencilOp` value.
    uint8_t depthFailOp = 0;  ///< Operation when the stencil passes but depth fails; a `VkStencilOp` value.
    CompareOp compareOp = CompareOp::NEVER;  ///< Stencil comparison operation.
    uint32_t compareMask = 0xFF;             ///< Bits of the stencil value and `reference` compared.
    uint32_t writeMask = 0xFF;               ///< Bits of the stencil value the stencil operations write.
    uint32_t reference = 0;                  ///< Reference value the stencil test compares against.
};

/// Maps a `VkStencilOp` value stored in `StencilOpState` to the Vulkan enumerator.
/// @param stencilOp Stencil operation value.
/// @return The `VkStencilOp` it names.
/// @throws std::invalid_argument when `stencilOp` is not one of the `VkStencilOp` enumerators.
constexpr VkStencilOp ToVkStencilOp(uint8_t stencilOp)
{
    constexpr std::array<uint8_t, 8> kValues{static_cast<uint8_t>(VK_STENCIL_OP_KEEP),
                                             static_cast<uint8_t>(VK_STENCIL_OP_ZERO),
                                             static_cast<uint8_t>(VK_STENCIL_OP_REPLACE),
                                             static_cast<uint8_t>(VK_STENCIL_OP_INCREMENT_AND_CLAMP),
                                             static_cast<uint8_t>(VK_STENCIL_OP_DECREMENT_AND_CLAMP),
                                             static_cast<uint8_t>(VK_STENCIL_OP_INVERT),
                                             static_cast<uint8_t>(VK_STENCIL_OP_INCREMENT_AND_WRAP),
                                             static_cast<uint8_t>(VK_STENCIL_OP_DECREMENT_AND_WRAP)};
    constexpr std::array<VkStencilOp, 8> kOps{VK_STENCIL_OP_KEEP,
                                              VK_STENCIL_OP_ZERO,
                                              VK_STENCIL_OP_REPLACE,
                                              VK_STENCIL_OP_INCREMENT_AND_CLAMP,
                                              VK_STENCIL_OP_DECREMENT_AND_CLAMP,
                                              VK_STENCIL_OP_INVERT,
                                              VK_STENCIL_OP_INCREMENT_AND_WRAP,
                                              VK_STENCIL_OP_DECREMENT_AND_WRAP};
    for (std::size_t i = 0; i < kValues.size(); ++i)
    {
        if (kValues[i] == stencilOp) return kOps[i];
    }
    throw std::invalid_argument("StencilOpState operation value " + std::to_string(static_cast<int>(stencilOp)) +
                                " is not one of the VkStencilOp enumerators.");
}

/// Depth and stencil state.
struct DepthStencilState
{
    bool depthTestEnable = true;                     ///< Enable depth testing.
    bool depthWriteEnable = true;                    ///< Enable depth writes.
    CompareOp depthCompare = CompareOp::LESS_EQUAL;  ///< Depth comparison operation.
    /// Enable depth bounds testing; requires the Vulkan `depthBounds` feature, which the graph's device
    /// enables when the physical device reports it (VUID-VkPipelineDepthStencilStateCreateInfo-
    /// depthBoundsTestEnable-00598). Only meaningful with the depth test on.
    bool depthBoundsTestEnable = false;
    /// Lower depth bound; finite, in [0, 1] and no greater than `depthBoundsMaxValue`. This conversion
    /// enforces [0, 1] unconditionally (VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-02510); the spec
    /// relaxes the range with `VK_EXT_depth_range_unrestricted`, which M13c does not request.
    float depthBoundsMinValue = 0.0F;
    /// Upper depth bound; finite, in [0, 1] (VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-02510) and no
    /// smaller than `depthBoundsMinValue` (VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-10913).
    float depthBoundsMaxValue = 1.0F;

    bool stencilEnable = false;  ///< Enable stencil testing.
    StencilOpState front;        ///< Front-face stencil state.
    StencilOpState back;         ///< Back-face stencil state.
};

/// Maximum number of color attachments a node can declare.
constexpr uint32_t MAX_COLOR_ATTACHMENTS = 8;

/// Blend factor for color/alpha blending.
enum class BlendFactor : uint8_t
{
    ONE,                       ///< 1.0.
    ZERO,                      ///< 0.0.
    SRC_ALPHA,                 ///< Source alpha.
    ONE_MINUS_SRC_ALPHA,       ///< 1 - source alpha.
    SRC_COLOR,                 ///< Source colour.
    ONE_MINUS_SRC_COLOR,       ///< 1 - source colour.
    DST_COLOR,                 ///< Destination colour.
    ONE_MINUS_DST_COLOR,       ///< 1 - destination colour.
    DST_ALPHA,                 ///< Destination alpha.
    ONE_MINUS_DST_ALPHA,       ///< 1 - destination alpha.
    CONSTANT_COLOR,            ///< The colour from `BlendState::blendConstants`.
    ONE_MINUS_CONSTANT_COLOR,  ///< 1 - `BlendState::blendConstants`.
    CONSTANT_ALPHA,            ///< The alpha from `BlendState::blendConstants`.
    ONE_MINUS_CONSTANT_ALPHA,  ///< 1 - `BlendState::blendConstants` alpha.
    SRC_ALPHA_SATURATE,        ///< min(source alpha, 1 - destination alpha).
    SRC1_COLOR,                ///< Dual-source second colour; requires the device's `dualSrcBlend` feature.
    ONE_MINUS_SRC1_COLOR,      ///< 1 - dual-source second colour; requires `dualSrcBlend`.
    SRC1_ALPHA,                ///< Dual-source second alpha; requires the device's `dualSrcBlend` feature.
    ONE_MINUS_SRC1_ALPHA,      ///< 1 - dual-source second alpha; requires `dualSrcBlend`.
    COUNT                      ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps BlendFactor to the Vulkan enum.
/// @param blendFactor The graph's blend factor value to convert.
/// @return The `VkBlendFactor` it maps to.
/// @throws std::invalid_argument when `blendFactor` is not one of its enumerators.
constexpr VkBlendFactor ToVkBlendFactor(BlendFactor blendFactor)
{
    constexpr std::array kMap{VK_BLEND_FACTOR_ONE,
                              VK_BLEND_FACTOR_ZERO,
                              VK_BLEND_FACTOR_SRC_ALPHA,
                              VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                              VK_BLEND_FACTOR_SRC_COLOR,
                              VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
                              VK_BLEND_FACTOR_DST_COLOR,
                              VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
                              VK_BLEND_FACTOR_DST_ALPHA,
                              VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
                              VK_BLEND_FACTOR_CONSTANT_COLOR,
                              VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
                              VK_BLEND_FACTOR_CONSTANT_ALPHA,
                              VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
                              VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
                              VK_BLEND_FACTOR_SRC1_COLOR,
                              VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
                              VK_BLEND_FACTOR_SRC1_ALPHA,
                              VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA};
    return ToVkIndexed(blendFactor, kMap, "BlendFactor");
}

/// Blend operation.
enum class BlendOp : uint8_t
{
    ADD,               ///< source + destination.
    SUBTRACT,          ///< source - destination.
    REVERSE_SUBTRACT,  ///< destination - source.
    MIN,               ///< Minimum of source and destination.
    MAX,               ///< Maximum of source and destination.
    COUNT              ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps BlendOp to the Vulkan enum.
/// @param blendOp The graph's blend operation value to convert.
/// @return The `VkBlendOp` it maps to.
/// @throws std::invalid_argument when `blendOp` is not one of its enumerators.
constexpr VkBlendOp ToVkBlendOp(BlendOp blendOp)
{
    constexpr std::array kMap{VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN,
                              VK_BLEND_OP_MAX};
    return ToVkIndexed(blendOp, kMap, "BlendOp");
}

/// Logic operation applied to a colour attachment when `BlendState::logicOpEnable` is true.
enum class LogicOp : uint8_t
{
    CLEAR,          ///< Destination is cleared to 0.
    AND,            ///< Source AND destination.
    AND_REVERSE,    ///< Source AND NOT destination.
    COPY,           ///< Source replaces destination.
    AND_INVERTED,   ///< NOT source AND destination.
    NO_OP,          ///< Destination is unchanged.
    XOR,            ///< Source XOR destination.
    OR,             ///< Source OR destination.
    NOR,            ///< NOT (source OR destination).
    EQUIVALENT,     ///< NOT (source XOR destination).
    INVERT,         ///< NOT destination.
    OR_REVERSE,     ///< Source OR NOT destination.
    COPY_INVERTED,  ///< NOT source.
    OR_INVERTED,    ///< NOT source OR destination.
    NAND,           ///< NOT (source AND destination).
    SET,            ///< Destination is set to all ones.
    COUNT           ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps LogicOp to the Vulkan enum.
/// @param logicOp The graph's logic operation value to convert.
/// @return The `VkLogicOp` it maps to.
/// @throws std::invalid_argument when `logicOp` is not one of its enumerators.
constexpr VkLogicOp ToVkLogicOp(LogicOp logicOp)
{
    constexpr std::array kMap{
        VK_LOGIC_OP_CLEAR,         VK_LOGIC_OP_AND,         VK_LOGIC_OP_AND_REVERSE, VK_LOGIC_OP_COPY,
        VK_LOGIC_OP_AND_INVERTED,  VK_LOGIC_OP_NO_OP,       VK_LOGIC_OP_XOR,         VK_LOGIC_OP_OR,
        VK_LOGIC_OP_NOR,           VK_LOGIC_OP_EQUIVALENT,  VK_LOGIC_OP_INVERT,      VK_LOGIC_OP_OR_REVERSE,
        VK_LOGIC_OP_COPY_INVERTED, VK_LOGIC_OP_OR_INVERTED, VK_LOGIC_OP_NAND,        VK_LOGIC_OP_SET};
    return ToVkIndexed(logicOp, kMap, "LogicOp");
}

/// Per-attachment blend state.
struct ColorBlendAttachment
{
    bool blendEnable = true;  ///< Enable blending for this attachment.

    BlendFactor srcColor = BlendFactor::ONE;   ///< Source color factor.
    BlendFactor dstColor = BlendFactor::ZERO;  ///< Destination color factor.
    BlendOp colorOp = BlendOp::ADD;            ///< Color blend operation.

    BlendFactor srcAlpha = BlendFactor::ONE;   ///< Source alpha factor.
    BlendFactor dstAlpha = BlendFactor::ZERO;  ///< Destination alpha factor.
    BlendOp alphaOp = BlendOp::ADD;            ///< Alpha blend operation.

    uint8_t colorWriteMask =  ///< Which color channels are written.
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
};

/// Blend state for all color attachments of a node.
struct BlendState
{
    /// Number of used attachments. A graphics node with shaders must set it to the number of colour and
    /// present attachments it declares; `Build` rejects a mismatch or a value above
    /// `MAX_COLOR_ATTACHMENTS`. A graphics node with no shaders builds no pipeline, so its `PSODesc` is
    /// a no-op and is not checked.
    uint32_t attachmentCount = 0;
    std::array<ColorBlendAttachment, MAX_COLOR_ATTACHMENTS> attachments;  ///< Per-attachment state.
    /// Declare that the per-attachment states may differ. Requires the device's `independentBlend` feature.
    ///
    /// When false, the used attachment entries must be identical
    /// (`VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605`); a declaration whose entries differ is
    /// rejected by name at `Build()`. Set it to true when any two used entries differ.
    bool independentBlendEnable = false;
    /// Constant colour blend factors, used by the `CONSTANT_*` and `ONE_MINUS_CONSTANT_*` factors. The four
    /// values reach `VkPipelineColorBlendStateCreateInfo::blendConstants`, or `vkCmdSetBlendConstants` at
    /// `BeginRendering` when `dynamicBlendConstants` is true.
    std::array<float, 4> blendConstants = {0.0F, 0.0F, 0.0F, 0.0F};
    /// Enable logic operations; requires the device's `logicOp` feature
    /// (`VUID-VkPipelineColorBlendStateCreateInfo-logicOpEnable-00606`). When enabled, the logic operation
    /// replaces blending and `logicOp` must be a valid `LogicOp`.
    bool logicOpEnable = false;
    /// Logic operation applied to each active colour attachment when `logicOpEnable` is true
    /// (`VUID-VkPipelineColorBlendStateCreateInfo-logicOpEnable-00607`). Ignored by Vulkan when
    /// `logicOpEnable` is false; still converted, validated and recorded in the pipeline key.
    LogicOp logicOp = LogicOp::COPY;
    /// Make blend constants dynamic: equivalent to adding `DynamicState::BLEND_CONSTANTS` to
    /// `PSODesc::dynamicStates`. The pipeline enables `VK_DYNAMIC_STATE_BLEND_CONSTANTS` and the graph calls
    /// `vkCmdSetBlendConstants` at `BeginRendering` with `blendConstants`. A node callback may override them
    /// with `vkCmdSetBlendConstants` before its draws. A direct caller of `CreatePipelineFromPSODesc` that
    /// makes blend constants dynamic must call `vkCmdSetBlendConstants` itself before drawing.
    bool dynamicBlendConstants = false;
};

/// One sample's position within a pixel, in the extension's coordinate space.
///
/// Mirrors `VkSampleLocationEXT`: two floats. `BuildPSODescVulkanState` requires every entry to be finite
/// and to lie within `PSODescFeatureSupport::sampleLocationCoordinateRange`.
struct SampleLocation
{
    float x = 0.0F;  ///< Horizontal position; 0.0 is the pixel centre.
    float y = 0.0F;  ///< Vertical position; 0.0 is the pixel centre.
};

/// `VK_EXT_sample_locations` pipeline state: where each sample of a pixel sits.
///
/// Enabling it chains `VkPipelineSampleLocationsStateCreateInfoEXT` into the pipeline and requires
/// `PSODescFeatureSupport::sampleLocations`. `sampleLocationsPerPixel` must equal
/// `MultisampleState::sampleCount`
/// (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07612`), each grid dimension must evenly divide the
/// device's per-sample-count maximum (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07610` for width,
/// `-07611` for height), and `sampleLocations` must hold exactly
/// `sampleLocationsPerPixel * sampleLocationGridWidth * sampleLocationGridHeight` entries
/// (`VUID-VkSampleLocationsInfoEXT-sampleLocationsCount-01527`).
struct SampleLocationsState
{
    bool sampleLocationsEnable = false;  ///< Chain the state into the pipeline; requires device support.
    /// Samples per pixel for the location grid: one of 1, 2, 4, 8, 16, 32 or 64, and its bit must be set in
    /// `PSODescFeatureSupport::sampleLocationSampleCounts`
    /// (`VUID-VkSampleLocationsInfoEXT-sampleLocationsPerPixel-01526`).
    uint8_t sampleLocationsPerPixel = 1;
    uint32_t sampleLocationGridWidth = 1;   ///< Grid width; at least 1 and at most the device's maximum.
    uint32_t sampleLocationGridHeight = 1;  ///< Grid height; at least 1 and at most the device's maximum.
    /// One position per grid cell times samples per pixel, in row-major order; see `SampleLocation`.
    std::vector<SampleLocation> sampleLocations = {};
};

/// Multisample state.
struct MultisampleState
{
    /// Number of samples per pixel; one of 1, 2, 4, 8, 16, 32 or 64. For a graphics node with shaders, the
    /// graph requires it to equal the sample count of every rendered attachment and rejects a mismatch at
    /// `Build()` naming the node, the attachment image(s) and this value; `alphaToCoverageEnable` is applied
    /// with no optional feature bit.
    uint8_t sampleCount = 1;
    bool sampleShadingEnable = false;  ///< Enable sample shading; requires the device's `sampleRateShading` feature.
    float minSampleShading = 0.0F;     ///< Minimum fraction of sample shading; finite and in [0, 1].
    /// Generate coverage from the fragment's alpha.
    ///
    /// The graph applies this to the pipeline's `VkPipelineMultisampleStateCreateInfo::alphaToCoverageEnable`
    /// and records it in the pipeline key. Alpha-to-coverage is core Vulkan 1.0 functionality with no
    /// `VkPhysicalDeviceFeatures` bit (the feature struct carries `alphaToOne`, not `alphaToCoverage`), so
    /// there is nothing to enable, query or reject; the field reaches the pipeline whenever the declaration
    /// sets it.
    bool alphaToCoverageEnable = false;
    /// Per-sample coverage mask, one bit per sample in `ceil(sampleCount / 32)` words. Empty (the default)
    /// passes a null `pSampleMask`, which enables every sample; bits beyond `sampleCount` are ignored by
    /// Vulkan. A mask holding fewer words than the sample count requires is rejected at
    /// `BuildPSODescVulkanState`.
    std::vector<uint32_t> sampleMask = {};
    /// Per-sample positions from `VK_EXT_sample_locations`; see `SampleLocationsState`. The default state
    /// chains nothing; enabling it requires the device's sample-locations support.
    SampleLocationsState sampleLocations{};
};

/// Maps a sample count to the Vulkan sample-count bit it names.
/// @param sampleCount Number of samples per pixel; one of 1, 2, 4, 8, 16, 32 or 64.
/// @return The `VkSampleCountFlagBits` for that count.
/// @throws std::invalid_argument when `sampleCount` is not one of those values.
constexpr VkSampleCountFlagBits ToVkSampleCount(uint8_t sampleCount)
{
    constexpr std::array<uint8_t, 7> kCounts{1, 2, 4, 8, 16, 32, 64};
    constexpr std::array<VkSampleCountFlagBits, 7> kSampleCounts{
        VK_SAMPLE_COUNT_1_BIT,  VK_SAMPLE_COUNT_2_BIT,  VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_8_BIT,
        VK_SAMPLE_COUNT_16_BIT, VK_SAMPLE_COUNT_32_BIT, VK_SAMPLE_COUNT_64_BIT};
    for (std::size_t i = 0; i < kCounts.size(); ++i)
    {
        if (kCounts[i] == sampleCount) return kSampleCounts[i];
    }
    throw std::invalid_argument("MultisampleState::sampleCount value " + std::to_string(static_cast<int>(sampleCount)) +
                                " is not a supported Vulkan sample count (1, 2, 4, 8, 16, 32 or 64).");
}

/// A pipeline state a `PSODesc` can leave dynamic.
///
/// `PSODesc::dynamicStates` is the declaration for a graphics pipeline. `VIEWPORT` and `SCISSOR` are
/// required: the graph carries no static viewport/scissor state and sets both at `BeginRendering` from the
/// render area. `DEPTH_BIAS`, `BLEND_CONSTANTS` and `VERTEX_INPUT` are graph-owned too: when one is in the
/// effective list, `BeginRendering` sets the declared values (`vkCmdSetDepthBias`, `vkCmdSetBlendConstants`
/// or `vkCmdSetVertexInputEXT`) before the node callback, which may override them with the matching
/// `vkCmdSet*` call. The remaining states are callback-owned: the pipeline enables them, the graph does not
/// call the matching `vkCmdSet*`, and the node callback must set them before its first draw.
enum class DynamicState : uint8_t
{
    VIEWPORT,              ///< Graph-owned: `vkCmdSetViewport` at `BeginRendering` from the render area.
    SCISSOR,               ///< Graph-owned: `vkCmdSetScissor` at `BeginRendering` from the render area.
    LINE_WIDTH,            ///< Callback-owned: `vkCmdSetLineWidth`.
    DEPTH_BIAS,            ///< Graph-owned: `vkCmdSetDepthBias` at `BeginRendering` from `RasterState`.
    BLEND_CONSTANTS,       ///< Graph-owned: `vkCmdSetBlendConstants` at `BeginRendering` from `BlendState`.
    STENCIL_COMPARE_MASK,  ///< Callback-owned: `vkCmdSetStencilCompareMask`.
    STENCIL_WRITE_MASK,    ///< Callback-owned: `vkCmdSetStencilWriteMask`.
    STENCIL_REFERENCE,     ///< Callback-owned: `vkCmdSetStencilReference`.
    CULL_MODE,             ///< Callback-owned: `vkCmdSetCullMode`.
    FRONT_FACE,            ///< Callback-owned: `vkCmdSetFrontFace`.
    PRIMITIVE_TOPOLOGY,    ///< Callback-owned: `vkCmdSetPrimitiveTopology`; not legal for a mesh pipeline.
    VERTEX_INPUT,          ///< Graph-owned: `vkCmdSetVertexInputEXT`; requires `VK_EXT_vertex_input_dynamic_state`.
    COUNT                  ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps DynamicState to its name for diagnostics.
/// @param state The state to name.
/// @return The enumerator name, such as `"DEPTH_BIAS"`.
/// @throws std::invalid_argument when `state` is not one of its enumerators.
inline const char* DynamicStateName(DynamicState state)
{
    constexpr std::array<const char*, static_cast<std::size_t>(DynamicState::COUNT)> kNames{
        "VIEWPORT",           "SCISSOR",
        "LINE_WIDTH",         "DEPTH_BIAS",
        "BLEND_CONSTANTS",    "STENCIL_COMPARE_MASK",
        "STENCIL_WRITE_MASK", "STENCIL_REFERENCE",
        "CULL_MODE",          "FRONT_FACE",
        "PRIMITIVE_TOPOLOGY", "VERTEX_INPUT"};
    const std::size_t index = static_cast<std::size_t>(state);
    if (index >= kNames.size())
    {
        throw std::invalid_argument("DynamicState value " + std::to_string(index) + " is not one of its enumerators.");
    }
    return kNames[index];
}

/// Maps DynamicState to the Vulkan enumerator.
/// @param state The graph's dynamic-state value to convert.
/// @return The `VkDynamicState` it maps to.
/// @throws std::invalid_argument when `state` is not one of its enumerators.
constexpr VkDynamicState ToVkDynamicState(DynamicState state)
{
    constexpr std::array kMap{VK_DYNAMIC_STATE_VIEWPORT,           VK_DYNAMIC_STATE_SCISSOR,
                              VK_DYNAMIC_STATE_LINE_WIDTH,         VK_DYNAMIC_STATE_DEPTH_BIAS,
                              VK_DYNAMIC_STATE_BLEND_CONSTANTS,    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                              VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                              VK_DYNAMIC_STATE_CULL_MODE,          VK_DYNAMIC_STATE_FRONT_FACE,
                              VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT};
    return ToVkIndexed(state, kMap, "DynamicState");
}

/// Reports whether the graph sets `state` at `BeginRendering` rather than leaving it to the node callback.
/// @param state The dynamic state to classify.
/// @return True for the graph-owned states (`VIEWPORT`, `SCISSOR`, `DEPTH_BIAS`, `BLEND_CONSTANTS`,
///         `VERTEX_INPUT`); false for the callback-owned states.
constexpr bool IsGraphOwnedDynamicState(DynamicState state)
{
    return state == DynamicState::VIEWPORT || state == DynamicState::SCISSOR || state == DynamicState::DEPTH_BIAS ||
           state == DynamicState::BLEND_CONSTANTS || state == DynamicState::VERTEX_INPUT;
}

/// Reports whether a Vulkan dynamic-state list contains `state`.
/// @param states Dynamic-state list to search.
/// @param state  State to look for.
/// @return True when `states` contains `state`.
inline bool HasDynamicState(std::span<const VkDynamicState> states, VkDynamicState state)
{
    return std::find(states.begin(), states.end(), state) != states.end();
}

/// Full pipeline state for a graphics node.
///
/// The graph turns this into a `VkPipeline` (via `CreatePipelineFromPSODesc`), deriving the
/// rendering attachment formats from the node's declared resource uses. Every field is applied to the
/// created pipeline or its dynamic-state declaration and recorded in the pipeline cache key; attachments at
/// or beyond `attachmentCount` are ignored, and front/back stencil state is keyed only when `stencilEnable`
/// is true. A field that enables a dynamic state (`RasterState::dynamicDepthBias`,
/// `BlendState::dynamicBlendConstants`) still contributes its declared value to the key, so changing a
/// declaration misses the cache; the graph sets the declared value at `BeginRendering` and a node callback
/// may override it with the matching `vkCmdSet*` call. `dynamicStates` is the full list of pipeline states
/// the pipeline leaves dynamic (the M13a flags are aliases that add `DEPTH_BIAS` / `BLEND_CONSTANTS` to it),
/// and it is keyed together with the declared values of every dynamic field; `VIEWPORT` and `SCISSOR` must
/// remain in the list because the graph sets them at `BeginRendering`.
/// Vertex input and `inputAssembly` apply to a vertex + fragment pipeline only: a mesh pipeline has no vertex
/// input or input assembly, so those fields are neither applied nor keyed for it. `dynamicStates` applies to
/// both: a mesh pipeline still declares its dynamic states and they are keyed.
struct PSODesc
{
    /// How a vertex + fragment pipeline declares its vertex input. `BUILTIN` uses `vertexType`, `CUSTOM`
    /// uses `vertexInput`, and `NONE` is the explicit no-vertex-input mode. A mesh pipeline has no vertex
    /// input stage: `BUILTIN` is accepted and ignored (for compatibility) and `NONE` is an explicit
    /// declaration of no vertex input, while `CUSTOM` is rejected by name.
    VertexInputMode vertexInputMode = VertexInputMode::BUILTIN;
    /// Built-in vertex layout for a vertex + fragment pipeline, used when `vertexInputMode` is `BUILTIN`.
    /// Ignored for a mesh pipeline, which has no vertex input stage (and is not part of that pipeline's
    /// cache key).
    VertexType vertexType = VertexType::GENERIC;
    /// Caller-supplied vertex bindings and attributes, used when `vertexInputMode` is `CUSTOM`. Must be
    /// empty for `BUILTIN` and `NONE` and for a mesh pipeline; `BuildPSODescVulkanState` rejects a
    /// declaration that leaves bindings here while another mode is selected.
    VertexInputLayout vertexInput{};
    InputAssemblyState inputAssembly{
        .topology = PrimitiveTopology::TRIANGLES,
        .primitiveRestart = false};  ///< Input assembly for a vertex pipeline; ignored for a mesh pipeline.
    RasterState rasterState{.fillMode = FillMode::SOLID,
                            .cullMode = CullMode::BACK,
                            .frontFace = FrontFace::CW,
                            .depthClamp = false,
                            .depthBias = false,
                            .depthBiasConstant = 0.0F,
                            .depthBiasClamp = 0.0F,
                            .depthBiasSlope = 0.0F,
                            .dynamicDepthBias = false};  ///< Rasterization state.
    DepthStencilState depthStencilState{.depthTestEnable = true,
                                        .depthWriteEnable = true,
                                        .depthCompare = CompareOp::LESS_EQUAL,
                                        .stencilEnable = false};  ///< Depth/stencil state.
    BlendState blendState{.attachmentCount = 0,
                          .attachments = {},
                          .independentBlendEnable = false,
                          .blendConstants = {0.0F, 0.0F, 0.0F, 0.0F},
                          .logicOpEnable = false,
                          .logicOp = LogicOp::COPY,
                          .dynamicBlendConstants = false};  ///< Blend state.
    MultisampleState multisampleState{
        .sampleCount = 1, .sampleShadingEnable = false, .minSampleShading = 0.0F};  ///< Multisample state.
    /// Pipeline states the pipeline leaves dynamic, in declaration order. `VIEWPORT` and `SCISSOR` are
    /// required and default; M13a's `RasterState::dynamicDepthBias` and `BlendState::dynamicBlendConstants`
    /// are aliases that add `DEPTH_BIAS` and `BLEND_CONSTANTS` to the effective list. A duplicate entry is
    /// rejected at `BuildPSODescVulkanState`; the key and pipeline use the deduplicated canonical order.
    std::vector<DynamicState> dynamicStates{DynamicState::VIEWPORT, DynamicState::SCISSOR};
};

/// Validate a graphics pipeline's shader stage layout.
///
/// A graphics pipeline uses one of three stage sets: vertex + fragment, mesh + fragment, or task + mesh +
/// fragment. The render graph derives a node's layout from its shaders' reflection; this function is the
/// single definition of a valid layout, and `BuildPSODescVulkanState` and `CreatePipelineFromPSODesc`
/// call it too, so a direct caller gets the same named rejection.
///
/// Stage order is not significant: the validator checks the set of stages.
/// @param shaderStages Stages of the pipeline's shader modules, one per module.
/// @param nodeName Name prefixed to the error message; empty when there is no node.
/// @throws std::runtime_error if `shaderStages` is empty, contains a stage more than once, mixes vertex
///         with mesh or task stages, omits a fragment stage, declares a task stage without a mesh stage,
///         or names a stage a graphics pipeline cannot use; the message names the rejected stage and,
///         when given, the node.
inline void ValidateGraphicsShaderStages(std::span<const VkShaderStageFlagBits> shaderStages,
                                         std::string_view nodeName = {})
{
    const std::string subject =
        nodeName.empty() ? std::string("Graphics pipeline") : "Node '" + std::string(nodeName) + "'";
    const auto stageName = [](VkShaderStageFlagBits stage) -> std::string
    {
        switch (stage)
        {
            case VK_SHADER_STAGE_VERTEX_BIT:
                return "vertex";
            case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT:
                return "tessellation-control";
            case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT:
                return "tessellation-evaluation";
            case VK_SHADER_STAGE_GEOMETRY_BIT:
                return "geometry";
            case VK_SHADER_STAGE_FRAGMENT_BIT:
                return "fragment";
            case VK_SHADER_STAGE_COMPUTE_BIT:
                return "compute";
            case VK_SHADER_STAGE_TASK_BIT_EXT:
                return "task";
            case VK_SHADER_STAGE_MESH_BIT_EXT:
                return "mesh";
            case VK_SHADER_STAGE_RAYGEN_BIT_KHR:
                return "raygen";
            case VK_SHADER_STAGE_ANY_HIT_BIT_KHR:
                return "any-hit";
            case VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR:
                return "closest-hit";
            case VK_SHADER_STAGE_MISS_BIT_KHR:
                return "miss";
            case VK_SHADER_STAGE_INTERSECTION_BIT_KHR:
                return "intersection";
            case VK_SHADER_STAGE_CALLABLE_BIT_KHR:
                return "callable";
            default:
                return "value " + std::to_string(static_cast<uint32_t>(stage));
        }
    };

    if (shaderStages.empty())
    {
        throw std::runtime_error(subject +
                                 " declares no shader stages; a graphics pipeline needs vertex + fragment, mesh + "
                                 "fragment, or task + mesh + fragment.");
    }

    constexpr const char* kSupported =
        "; supported layouts are vertex + fragment, mesh + fragment, and task + mesh + fragment.";
    bool bHasVertex = false;
    bool bHasFragment = false;
    bool bHasMesh = false;
    bool bHasTask = false;
    for (size_t i = 0; i < shaderStages.size(); ++i)
    {
        const VkShaderStageFlagBits stage = shaderStages[i];
        const VkShaderStageFlags bits = static_cast<VkShaderStageFlags>(stage);
        const bool bSingleStage = bits != 0 && (bits & (bits - 1)) == 0;
        const bool bGraphicsStage = stage == VK_SHADER_STAGE_VERTEX_BIT || stage == VK_SHADER_STAGE_FRAGMENT_BIT ||
                                    stage == VK_SHADER_STAGE_MESH_BIT_EXT || stage == VK_SHADER_STAGE_TASK_BIT_EXT;
        if (!bSingleStage || !bGraphicsStage)
        {
            throw std::runtime_error(subject + " declares shader stage " + stageName(stage) +
                                     ", which a graphics pipeline cannot use" + kSupported);
        }
        for (size_t j = 0; j < i; ++j)
        {
            if (shaderStages[j] == stage)
            {
                throw std::runtime_error(subject + " declares the " + stageName(stage) +
                                         " shader stage more than once; each graphics stage may appear once.");
            }
        }
        if (stage == VK_SHADER_STAGE_VERTEX_BIT)
            bHasVertex = true;
        else if (stage == VK_SHADER_STAGE_FRAGMENT_BIT)
            bHasFragment = true;
        else if (stage == VK_SHADER_STAGE_MESH_BIT_EXT)
            bHasMesh = true;
        else
            bHasTask = true;
    }

    if (bHasVertex && (bHasMesh || bHasTask))
    {
        throw std::runtime_error(subject +
                                 " mixes vertex and mesh shader stages; a graphics pipeline uses "
                                 "either vertex + fragment or mesh + fragment (optionally with a task "
                                 "stage).");
    }
    if (bHasTask && !bHasMesh)
    {
        throw std::runtime_error(subject +
                                 " declares a task shader stage without a mesh stage; task + mesh + "
                                 "fragment requires both.");
    }
    if (!bHasFragment)
    {
        throw std::runtime_error(subject +
                                 " declares no fragment shader stage; a graphics pipeline needs a fragment stage.");
    }
}

/// Reports whether a stage layout describes a mesh pipeline.
/// @param shaderStages Stages of the pipeline's shader modules.
/// @return True when `shaderStages` names a mesh or task shader stage; false for a vertex + fragment
///         layout or an empty span.
inline bool IsMeshPipeline(std::span<const VkShaderStageFlagBits> shaderStages)
{
    for (const VkShaderStageFlagBits stage : shaderStages)
    {
        if (stage == VK_SHADER_STAGE_MESH_BIT_EXT || stage == VK_SHADER_STAGE_TASK_BIT_EXT) return true;
    }
    return false;
}

/// Map a `VertexType` to the vertex input layout its pipeline must declare.
///
/// A table indexed by the enum, for the reason `ToVkIndexed` records: a `switch` made "this type has a layout" a
/// belief, and a value outside the enum left both vectors empty. The pipeline was then created with no vertex input
/// at all, and the failure surfaced at draw time as a validation error far from the value that caused it (issue
/// #178). The table's size is checked against `VertexType::COUNT`, so adding an enumerator without its layout is a
/// compile error rather than a runtime throw nobody notices.
///
/// @param vertexType Vertex layout to map.
/// @return The binding and attribute descriptions for that layout.
/// @throws std::invalid_argument when `vertexType` is not one of the enumerators.
inline VertexInputLayout ToVertexLayout(VertexType vertexType)
{
    // The layouts are stated here rather than read from the consumer's vertex structs, because a public
    // graph header may not include the engine's `MeshVertex.h` (#272). The consumer keeps the matching
    // structs and asserts their size and member offsets against these numbers - `MeshVertex.h` does -
    // so a change to either side is a compile error rather than a silently wrong pipeline.
    constexpr VkVertexInputBindingDescription kGenericBinding{
        .binding = 0, .stride = 40, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX};
    constexpr VkVertexInputAttributeDescription kGenericAttributes[] = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0},
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 12},
        {.location = 2, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 24}};
    constexpr VkVertexInputBindingDescription kUIBinding{
        .binding = 0, .stride = 20, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX};
    constexpr VkVertexInputAttributeDescription kUIAttributes[] = {
        {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 0},
        {.location = 1, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 8},
        {.location = 2, .binding = 0, .format = VK_FORMAT_R8G8B8A8_UNORM, .offset = 16}};

    static const std::array kMap{
        VertexInputLayout{.bindings = {kGenericBinding},
                          .attributes = {std::begin(kGenericAttributes), std::end(kGenericAttributes)}},
        VertexInputLayout{.bindings = {kUIBinding},
                          .attributes = {std::begin(kUIAttributes), std::end(kUIAttributes)}}};
    return ToVkIndexed(vertexType, kMap, "VertexType");
}

/// Optional device features a `PSODesc` declaration may require.
///
/// `VkPhysicalDeviceFeatures` reports the rasterization features as optional, and `VK_EXT_mesh_shader`
/// reports the mesh stages as optional, so a device may create without them. `VkRenderDevice::CreateDevice`
/// enables each that the physical device reports (mesh shading when `VK_EXT_mesh_shader` is requested,
/// with `taskShader` only when the caller asks for it) and exposes the result through its `Is*Enabled()`
/// queries; the graph fills this support set from those queries. A direct caller of
/// `BuildPSODescVulkanState` or `CreatePipelineFromPSODesc` reports the capabilities of the device that
/// will create the pipeline. Defaults to none enabled, so a declaration or stage layout that needs one is
/// rejected until the caller says it is available.
struct PSODescFeatureSupport
{
    bool depthClamp = false;         ///< `VkPhysicalDeviceFeatures::depthClamp` is enabled on the device.
    bool fillModeNonSolid = false;   ///< `VkPhysicalDeviceFeatures::fillModeNonSolid` is enabled.
    bool sampleRateShading = false;  ///< `VkPhysicalDeviceFeatures::sampleRateShading` is enabled.
    bool independentBlend = false;   ///< `VkPhysicalDeviceFeatures::independentBlend` is enabled.
    bool logicOp = false;            ///< `VkPhysicalDeviceFeatures::logicOp` is enabled.
    bool dualSrcBlend = false;       ///< `VkPhysicalDeviceFeatures::dualSrcBlend` is enabled.
    bool depthBiasClamp = false;     ///< `VkPhysicalDeviceFeatures::depthBiasClamp` is enabled.
    bool depthBounds = false;        ///< `VkPhysicalDeviceFeatures::depthBounds` is enabled.
    bool meshShader = false;         ///< `VK_EXT_mesh_shader`'s `meshShader` feature is enabled on the device.
    bool taskShader = false;         ///< `VK_EXT_mesh_shader`'s `taskShader` feature is enabled on the device.
    /// `VK_EXT_vertex_input_dynamic_state`'s `vertexInputDynamicState` feature is enabled on the device;
    /// a declaration that lists `DynamicState::VERTEX_INPUT` requires it.
    bool vertexInputDynamicState = false;
    /// `VkPhysicalDeviceLimits::maxVertexInputBindings`; defaults to the Vulkan minimum (16) so a direct
    /// caller without a device still validates against a determined limit.
    uint32_t maxVertexInputBindings = 16;
    /// `VkPhysicalDeviceLimits::maxVertexInputAttributes`; defaults to the Vulkan minimum (16).
    uint32_t maxVertexInputAttributes = 16;
    /// `VkPhysicalDeviceLimits::maxVertexInputBindingStride`; defaults to the Vulkan minimum (2048).
    uint32_t maxVertexInputBindingStride = 2048;
    /// `VkPhysicalDeviceLimits::maxVertexInputAttributeOffset`; defaults to the Vulkan minimum (2047).
    uint32_t maxVertexInputAttributeOffset = 2047;
    /// The VK_EXT_sample_locations extension is enabled on the device, not merely supported: a declaration
    /// that enables `MultisampleState::sampleLocations` requires the enablement, since the pipeline cannot
    /// chain `VkPipelineSampleLocationsStateCreateInfoEXT` without it.
    bool sampleLocations = false;
    /// `VkPhysicalDeviceSampleLocationsPropertiesEXT::sampleLocationCoordinateRange` lower bound; defaults to
    /// the Vulkan minimum (-1, -1).
    VkSampleLocationEXT sampleLocationCoordinateRangeMin = {.x = -1.0F, .y = -1.0F};
    /// `VkPhysicalDeviceSampleLocationsPropertiesEXT::sampleLocationCoordinateRange` upper bound; defaults to
    /// the Vulkan maximum (1, 1).
    VkSampleLocationEXT sampleLocationCoordinateRangeMax = {.x = 1.0F, .y = 1.0F};
    /// The `maxSampleLocationGridSize` of `VkMultisamplePropertiesEXT` for the sample count being
    /// converted, as `vkGetPhysicalDeviceMultisamplePropertiesEXT` reports it; defaults to 16 x 16. The
    /// graph fills it from the device for the node's `sampleCount`; each grid dimension must evenly
    /// divide it (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07610`/`-07611`).
    VkExtent2D maxSampleLocationGridSize = {.width = 16, .height = 16};
    /// `VkPhysicalDeviceSampleLocationsPropertiesEXT::sampleLocationSubPixelBits`; defaults to 4.
    uint32_t sampleLocationSubPixelBits = 4;
    /// `VkPhysicalDeviceSampleLocationsPropertiesEXT::sampleLocationSampleCounts`; defaults to every sample
    /// count bit (0x7F).
    uint32_t sampleLocationSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT |
                                          VK_SAMPLE_COUNT_8_BIT | VK_SAMPLE_COUNT_16_BIT | VK_SAMPLE_COUNT_32_BIT |
                                          VK_SAMPLE_COUNT_64_BIT;
};

/// A Vulkan pipeline-state snapshot whose create infos point into its own storage.
///
/// `BuildPSODescVulkanState` fills a default-constructed instance in place. The create infos point into
/// this object's own `vertexInputLayout` and `colorBlendAttachments`, and `CreatePipelineFromPSODesc` passes
/// its `dynamicStates`, so the object must outlive every use of them. It is deliberately non-copyable and
/// non-movable: a copy or move would leave create infos naming the source object's arrays. Call
/// `BuildPSODescVulkanState` again on the same object to reset and refill it.
struct PSODescVulkanState
{
    /// Constructs an empty state for `BuildPSODescVulkanState` to fill.
    PSODescVulkanState() = default;
    /// Deleted: the create infos point into this object's own arrays, so a copy would name the source
    /// object's storage.
    PSODescVulkanState(const PSODescVulkanState&) = delete;
    /// Deleted for the same reason as the copy constructor.
    PSODescVulkanState& operator=(const PSODescVulkanState&) = delete;
    /// Deleted: moving would leave the create infos pointing at the moved-from object's arrays.
    PSODescVulkanState(PSODescVulkanState&&) = delete;
    /// Deleted for the same reason as the move constructor.
    PSODescVulkanState& operator=(PSODescVulkanState&&) = delete;

    /// Vertex binding and attributes; zero-filled (`sType == 0`) for a mesh pipeline, which has neither.
    VkPipelineVertexInputStateCreateInfo vertexInput{};
    /// Topology and primitive restart; zero-filled (`sType == 0`) for a mesh pipeline, which has neither.
    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    /// Fill, cull, winding, depth clamp and depth bias, including the float constant and the clamp.
    VkPipelineRasterizationStateCreateInfo rasterization{};
    VkPipelineMultisampleStateCreateInfo multisample{};  ///< Sample count, sample shading and alpha-to-coverage.
    /// Per-attachment blend state, blend constants, logic-op enable/op and the blend-attachment count.
    VkPipelineColorBlendStateCreateInfo colorBlending{};
    VkPipelineDepthStencilStateCreateInfo depthStencil{};  ///< Depth test/write/compare and stencil state.
    VertexInputLayout vertexInputLayout{};  ///< Storage `vertexInput` points into (empty for a mesh pipeline).
    /// Canonical effective dynamic-state list (`VkDynamicState` values in `DynamicState` order) the pipeline
    /// enables, including `VIEWPORT`, `SCISSOR` and the M13a dynamic-state flags. The graph reads this to
    /// decide which states `BeginRendering` sets; `CreatePipelineFromPSODesc` passes it to the pipeline.
    std::vector<VkDynamicState> dynamicStates;
    std::array<VkPipelineColorBlendAttachmentState, MAX_COLOR_ATTACHMENTS>
        colorBlendAttachments{};  ///< Storage `colorBlending.pAttachments` points into.
    /// Storage `multisample.pSampleMask` points into; empty when no mask is declared, and
    /// `multisample.pSampleMask` is then null (every sample enabled). Owned by this non-copyable state:
    /// the vector buffer moves with the object, so a copy would leave `pSampleMask` naming the source's
    /// buffer - one more reason the copy and move operations are deleted above.
    std::vector<uint32_t> sampleMask;
    /// Storage `sampleLocationsInfo.pSampleLocations` points into; empty when sample locations are not
    /// enabled. Owned by this non-copyable state, like `sampleMask`.
    std::vector<VkSampleLocationEXT> sampleLocations;
    /// `VK_EXT_sample_locations` location info; zero-filled (`sType == 0`) when not enabled.
    VkSampleLocationsInfoEXT sampleLocationsInfo{};
    /// Pipeline sample-locations state chained into the pipeline's `pNext`; zero-filled (`sType == 0`) when
    /// not enabled. `CreatePipelineFromPSODesc` passes it to the builder.
    VkPipelineSampleLocationsStateCreateInfoEXT sampleLocationsState{};
};

/// Fill `state` with the Vulkan pipeline state that `psoDesc` describes, without creating a pipeline.
///
/// The conversion validates the descriptor's caller-supplied values and its optional feature
/// prerequisites before any Vulkan call: the blend attachment count is bounded, declarations needing
/// `depthClamp`, `fillModeNonSolid`, `sampleRateShading`, `depthBounds`, `independentBlend`, `logicOp`,
/// `dualSrcBlend`, `depthBiasClamp`, `vertexInputDynamicState` or `VK_EXT_sample_locations` support are
/// checked against `featureSupport`; the sample count,
/// `minSampleShading`, stencil operations and enum fields are validated. Enabled sample locations are
/// checked against the extension's rules (per-pixel count bit and rasterization-sample equality, per-count
/// grid divisibility, entry count and coordinate range). A declaration whose used attachment
/// entries differ must set `independentBlendEnable`; when it is false the entries must be identical
/// (`VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605`). `alphaToCoverageEnable` is core Vulkan
/// state with no feature bit, so it is converted unconditionally. The graph calls this with the node's name,
/// the device's enabled features and the node's derived stage layout; callers outside a graph can leave
/// `nodeName` empty and pass the capabilities of their device.
///
/// Vertex input follows `PSODesc::vertexInputMode`. `BUILTIN` resolves `vertexType` through `ToVertexLayout`,
/// `CUSTOM` uses `PSODesc::vertexInput`, and `NONE` produces an explicit zero-binding, zero-attribute state.
/// The resolved layout is validated against the binding/attribute rules (distinct locations and bindings,
/// attributes referencing declared bindings, non-zero stride, offset inside the stride, input rate, defined
/// format) and against the `featureSupport` limits (`maxVertexInputBindings`, `maxVertexInputAttributes`,
/// `maxVertexInputBindingStride`, `maxVertexInputAttributeOffset`, defaulting to the Vulkan minimum limits).
/// A `CUSTOM` layout with no bindings or no attributes, a `BUILTIN`/`NONE` declaration that leaves
/// `PSODesc::vertexInput` filled, and any custom layout on a mesh pipeline are rejected by name.
///
/// `PSODesc::dynamicStates` is validated for enum validity, duplicates, the required `VIEWPORT`/`SCISSOR`
/// pair, the mesh-pipeline restrictions (`PRIMITIVE_TOPOLOGY` and `VERTEX_INPUT` are rejected) and the
/// `VERTEX_INPUT` feature requirement; `state.dynamicStates` receives the canonical effective list
/// (`DynamicState` order, M13a flags folded in) that `CreatePipelineFromPSODesc` passes to the pipeline.
///
/// A mesh stage layout (`shaderStages` names `VK_SHADER_STAGE_MESH_BIT_EXT` or `VK_SHADER_STAGE_TASK_BIT_EXT`)
/// produces no vertex input or input assembly: `state.vertexInput` and `state.inputAssembly` stay zero-filled,
/// `psoDesc.vertexType` and `psoDesc.inputAssembly` are validated but not converted, `psoDesc.vertexInput`
/// must be empty and `vertexInputMode` cannot be `CUSTOM`, and `featureSupport.meshShader` (and
/// `featureSupport.taskShader` for a task stage) must be true.
///
/// @param psoDesc  Pipeline state to convert.
/// @param nodeName Node whose descriptor this is, prefixed to error messages; empty when there is no node.
/// @param state    Receives the state and owns the arrays its create infos point into; the call resets
///        it first, so it must be default-constructed and must outlive every use of those create infos.
/// @param featureSupport Optional device features available for this pipeline; see
///        `PSODescFeatureSupport`.
/// @param shaderStages Optional stage layout, one stage per shader module; empty selects the historical
///        vertex + fragment layout. A non-empty layout is validated with `ValidateGraphicsShaderStages`,
///        and mesh or task stages require the matching `featureSupport` flag.
/// @throws std::runtime_error if `psoDesc.blendState.attachmentCount` exceeds `MAX_COLOR_ATTACHMENTS`,
///         if the used blend attachment entries differ while `independentBlendEnable` is false, if
///         `shaderStages` is not a supported graphics layout, if the vertex input or dynamic-state declaration
///         is malformed, or if the descriptor or stage layout declares an optional feature that
///         `featureSupport` reports disabled; the message names the node, stage or field, and feature when
///         applicable.
/// @throws std::invalid_argument if a rasterization, depth/stencil or blend enumerator (including a
///         `BlendFactor`, `BlendOp` or `LogicOp`), a stencil operation,
///         `psoDesc.multisampleState.sampleCount` or `psoDesc.multisampleState.minSampleShading` is not
///         valid (the last must be finite and in [0, 1]), or if `vertexInputMode` or an entry of
///         `dynamicStates` is not one of its enumerators; the message is prefixed with the node name when
///         `nodeName` is not empty.
inline void BuildPSODescVulkanState(const PSODesc& psoDesc, std::string_view nodeName, PSODescVulkanState& state,
                                    const PSODescFeatureSupport& featureSupport = {},
                                    std::span<const VkShaderStageFlagBits> shaderStages = {})
{
    const std::string subject = nodeName.empty() ? std::string("PSODesc") : "Node '" + std::string(nodeName) + "'";
    if (psoDesc.blendState.attachmentCount > MAX_COLOR_ATTACHMENTS)
    {
        throw std::runtime_error(subject + " sets PSODesc::blendState.attachmentCount = " +
                                 std::to_string(psoDesc.blendState.attachmentCount) +
                                 ", above MAX_COLOR_ATTACHMENTS (" + std::to_string(MAX_COLOR_ATTACHMENTS) + ").");
    }
    if (psoDesc.rasterState.depthClamp && !featureSupport.depthClamp)
    {
        throw std::runtime_error(subject +
                                 " sets PSODesc::rasterState.depthClamp = true, which requires the Vulkan "
                                 "depthClamp feature; this device did not enable it.");
    }
    if (psoDesc.rasterState.fillMode == FillMode::WIREFRAME && !featureSupport.fillModeNonSolid)
    {
        throw std::runtime_error(subject +
                                 " sets PSODesc::rasterState.fillMode = FillMode::WIREFRAME, which requires "
                                 "the Vulkan fillModeNonSolid feature; this device did not enable it.");
    }
    if (psoDesc.multisampleState.sampleShadingEnable && !featureSupport.sampleRateShading)
    {
        throw std::runtime_error(subject +
                                 " sets PSODesc::multisampleState.sampleShadingEnable = true, which requires "
                                 "the Vulkan sampleRateShading feature; this device did not enable it.");
    }
    if (psoDesc.depthStencilState.depthBoundsTestEnable)
    {
        if (!featureSupport.depthBounds)
        {
            throw std::runtime_error(subject +
                                     " sets PSODesc::depthStencilState.depthBoundsTestEnable = true, which "
                                     "requires the Vulkan depthBounds feature; this device did not enable it "
                                     "(VUID-VkPipelineDepthStencilStateCreateInfo-depthBoundsTestEnable-00598).");
        }
        const float boundsMin = psoDesc.depthStencilState.depthBoundsMinValue;
        const float boundsMax = psoDesc.depthStencilState.depthBoundsMaxValue;
        if (!std::isfinite(boundsMin) || !std::isfinite(boundsMax) || boundsMin < 0.0F || boundsMin > 1.0F ||
            boundsMax < 0.0F || boundsMax > 1.0F)
        {
            throw std::invalid_argument("DepthStencilState::depthBounds values [" + std::to_string(boundsMin) + ", " +
                                        std::to_string(boundsMax) +
                                        "] must be finite and in [0, 1] (VUID-VkGraphicsPipelineCreateInfo-"
                                        "pDynamicStates-02510).");
        }
        if (boundsMin > boundsMax)
        {
            throw std::invalid_argument("DepthStencilState::depthBoundsMinValue " + std::to_string(boundsMin) +
                                        " must not exceed depthBoundsMaxValue " + std::to_string(boundsMax) +
                                        " (VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-10913).");
        }
    }
    if (psoDesc.multisampleState.sampleLocations.sampleLocationsEnable)
    {
        if (!featureSupport.sampleLocations)
        {
            throw std::runtime_error(subject +
                                     " enables PSODesc::multisampleState.sampleLocations, which requires the "
                                     "VK_EXT_sample_locations extension; this device did not report its "
                                     "sample-locations properties.");
        }
        const SampleLocationsState& locations = psoDesc.multisampleState.sampleLocations;
        // sampleLocationsPerPixel is the caller's own field, so an unsupported value must name it;
        // ToVkSampleCount below would report the pipeline's sampleCount instead.
        constexpr std::array<uint8_t, 7> kSupportedSampleCounts{1, 2, 4, 8, 16, 32, 64};
        if (std::find(kSupportedSampleCounts.begin(), kSupportedSampleCounts.end(),
                      locations.sampleLocationsPerPixel) == kSupportedSampleCounts.end())
        {
            throw std::invalid_argument("SampleLocationsState::sampleLocationsPerPixel value " +
                                        std::to_string(locations.sampleLocationsPerPixel) +
                                        " is not a supported Vulkan sample count (1, 2, 4, 8, 16, 32 or 64).");
        }
        const VkSampleCountFlagBits perPixel = ToVkSampleCount(locations.sampleLocationsPerPixel);
        if ((featureSupport.sampleLocationSampleCounts & perPixel) == 0)
        {
            throw std::runtime_error(subject + " sets SampleLocationsState::sampleLocationsPerPixel to " +
                                     std::to_string(locations.sampleLocationsPerPixel) +
                                     ", whose sample-count bit is not in the device's sampleLocationSampleCounts "
                                     "(VUID-VkSampleLocationsInfoEXT-sampleLocationsPerPixel-01526).");
        }
        if (perPixel != ToVkSampleCount(psoDesc.multisampleState.sampleCount))
        {
            throw std::invalid_argument(
                "SampleLocationsState::sampleLocationsPerPixel (" + std::to_string(locations.sampleLocationsPerPixel) +
                ") must equal MultisampleState::sampleCount (" + std::to_string(psoDesc.multisampleState.sampleCount) +
                ") (VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07612).");
        }
        if (locations.sampleLocationGridWidth == 0 || locations.sampleLocationGridHeight == 0)
        {
            throw std::invalid_argument("SampleLocationsState grid dimensions must be at least 1x1, got " +
                                        std::to_string(locations.sampleLocationGridWidth) + "x" +
                                        std::to_string(locations.sampleLocationGridHeight) + ".");
        }
        if (locations.sampleLocationGridWidth > featureSupport.maxSampleLocationGridSize.width ||
            featureSupport.maxSampleLocationGridSize.width % locations.sampleLocationGridWidth != 0)
        {
            throw std::runtime_error(subject + " sets SampleLocationsState::sampleLocationGridWidth = " +
                                     std::to_string(locations.sampleLocationGridWidth) +
                                     ", which must evenly divide the device's per-sample-count "
                                     "maxSampleLocationGridSize.width of " +
                                     std::to_string(featureSupport.maxSampleLocationGridSize.width) +
                                     " (VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07610).");
        }
        if (locations.sampleLocationGridHeight > featureSupport.maxSampleLocationGridSize.height ||
            featureSupport.maxSampleLocationGridSize.height % locations.sampleLocationGridHeight != 0)
        {
            throw std::runtime_error(subject + " sets SampleLocationsState::sampleLocationGridHeight = " +
                                     std::to_string(locations.sampleLocationGridHeight) +
                                     ", which must evenly divide the device's per-sample-count "
                                     "maxSampleLocationGridSize.height of " +
                                     std::to_string(featureSupport.maxSampleLocationGridSize.height) +
                                     " (VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07611).");
        }
        const uint64_t requiredCount = static_cast<uint64_t>(locations.sampleLocationsPerPixel) *
                                       locations.sampleLocationGridWidth * locations.sampleLocationGridHeight;
        if (locations.sampleLocations.size() != requiredCount)
        {
            throw std::invalid_argument(
                "SampleLocationsState::sampleLocations holds " + std::to_string(locations.sampleLocations.size()) +
                " entries; "
                "sampleLocationsPerPixel x gridWidth x gridHeight requires " +
                std::to_string(requiredCount) + " (VUID-VkSampleLocationsInfoEXT-sampleLocationsCount-01527).");
        }
        for (const SampleLocation& location : locations.sampleLocations)
        {
            if (!std::isfinite(location.x) || !std::isfinite(location.y) ||
                location.x < featureSupport.sampleLocationCoordinateRangeMin.x ||
                location.x > featureSupport.sampleLocationCoordinateRangeMax.x ||
                location.y < featureSupport.sampleLocationCoordinateRangeMin.y ||
                location.y > featureSupport.sampleLocationCoordinateRangeMax.y)
            {
                throw std::invalid_argument("SampleLocationsState::sampleLocations entry (" +
                                            std::to_string(location.x) + ", " + std::to_string(location.y) +
                                            ") must be finite and inside the device's coordinate range.");
            }
        }
    }
    if (psoDesc.rasterState.depthBiasClamp != 0.0F && !featureSupport.depthBiasClamp)
    {
        throw std::runtime_error(subject + " sets PSODesc::rasterState.depthBiasClamp = " +
                                 std::to_string(psoDesc.rasterState.depthBiasClamp) +
                                 ", which requires the Vulkan depthBiasClamp feature; this device did not "
                                 "enable it.");
    }
    if (psoDesc.blendState.independentBlendEnable && !featureSupport.independentBlend)
    {
        throw std::runtime_error(subject +
                                 " sets PSODesc::blendState.independentBlendEnable = true, which requires the "
                                 "Vulkan independentBlend feature; this device did not enable it.");
    }
    if (psoDesc.blendState.logicOpEnable && !featureSupport.logicOp)
    {
        throw std::runtime_error(subject +
                                 " sets PSODesc::blendState.logicOpEnable = true, which requires the Vulkan "
                                 "logicOp feature; this device did not enable it.");
    }
    const auto isDualSourceFactor = [](BlendFactor factor)
    {
        return factor == BlendFactor::SRC1_COLOR || factor == BlendFactor::ONE_MINUS_SRC1_COLOR ||
               factor == BlendFactor::SRC1_ALPHA || factor == BlendFactor::ONE_MINUS_SRC1_ALPHA;
    };
    if (!featureSupport.dualSrcBlend)
    {
        for (uint32_t i = 0; i < psoDesc.blendState.attachmentCount; ++i)
        {
            const ColorBlendAttachment& attachment = psoDesc.blendState.attachments[i];
            if (isDualSourceFactor(attachment.srcColor) || isDualSourceFactor(attachment.dstColor) ||
                isDualSourceFactor(attachment.srcAlpha) || isDualSourceFactor(attachment.dstAlpha))
            {
                throw std::runtime_error(subject + " sets PSODesc::blendState.attachments[" + std::to_string(i) +
                                         "] to a SRC1_* blend factor, which requires the Vulkan dualSrcBlend "
                                         "feature; this device did not enable it.");
            }
        }
    }
    if (psoDesc.blendState.attachmentCount > 1 && !psoDesc.blendState.independentBlendEnable)
    {
        const auto sameState = [](const ColorBlendAttachment& a, const ColorBlendAttachment& b)
        {
            return a.blendEnable == b.blendEnable && a.srcColor == b.srcColor && a.dstColor == b.dstColor &&
                   a.colorOp == b.colorOp && a.srcAlpha == b.srcAlpha && a.dstAlpha == b.dstAlpha &&
                   a.alphaOp == b.alphaOp && a.colorWriteMask == b.colorWriteMask;
        };
        const ColorBlendAttachment& first = psoDesc.blendState.attachments[0];
        for (uint32_t i = 1; i < psoDesc.blendState.attachmentCount; ++i)
        {
            if (!sameState(first, psoDesc.blendState.attachments[i]))
            {
                throw std::runtime_error(
                    subject + " sets PSODesc::blendState.attachments[" + std::to_string(i) +
                    "] differently from attachments[0], but PSODesc::blendState.independentBlendEnable is "
                    "false; per-attachment blend states must be identical when independent blending is not "
                    "declared (VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605). Set "
                    "independentBlendEnable = true (requires the Vulkan independentBlend feature) or make "
                    "the attachment states identical.");
            }
        }
    }
    if (!shaderStages.empty()) ValidateGraphicsShaderStages(shaderStages, nodeName);
    const bool bMeshPipeline = IsMeshPipeline(shaderStages);
    bool bHasTaskStage = false;
    for (const VkShaderStageFlagBits stage : shaderStages)
    {
        bHasTaskStage = bHasTaskStage || stage == VK_SHADER_STAGE_TASK_BIT_EXT;
    }
    if (bMeshPipeline && !featureSupport.meshShader)
    {
        throw std::runtime_error(subject +
                                 " uses a mesh shader stage, which requires the VK_EXT_mesh_shader meshShader "
                                 "feature; this device did not enable it.");
    }
    if (bHasTaskStage && !featureSupport.taskShader)
    {
        throw std::runtime_error(subject +
                                 " uses a task shader stage, which requires the VK_EXT_mesh_shader taskShader "
                                 "feature; this device did not enable it.");
    }

    // Validate a resolved vertex input layout against the structural rules and the device limits. The
    // limits default to the Vulkan minimum required limits, so a direct caller without a device gets the
    // same named errors the graph produces from the physical device's properties.
    const auto validateVertexInputLayout = [&subject, &featureSupport](const VertexInputLayout& layout, bool bCustom)
    {
        if (bCustom && layout.bindings.empty())
        {
            throw std::runtime_error(subject +
                                     " sets PSODesc::vertexInputMode = CUSTOM with no vertex bindings; use "
                                     "VertexInputMode::NONE for a pipeline with no vertex input, or declare at least "
                                     "one binding.");
        }
        if (bCustom && layout.attributes.empty())
        {
            throw std::runtime_error(subject +
                                     " sets PSODesc::vertexInputMode = CUSTOM with no vertex attributes; use "
                                     "VertexInputMode::NONE for a pipeline with no vertex input, or declare at least "
                                     "one attribute.");
        }
        if (layout.bindings.size() > static_cast<std::size_t>(featureSupport.maxVertexInputBindings))
        {
            throw std::runtime_error(subject + " declares " + std::to_string(layout.bindings.size()) +
                                     " vertex binding(s) in PSODesc::vertexInput, above this device's "
                                     "maxVertexInputBindings (" +
                                     std::to_string(featureSupport.maxVertexInputBindings) + ").");
        }
        if (layout.attributes.size() > static_cast<std::size_t>(featureSupport.maxVertexInputAttributes))
        {
            throw std::runtime_error(subject + " declares " + std::to_string(layout.attributes.size()) +
                                     " vertex attribute(s) in PSODesc::vertexInput, above this device's "
                                     "maxVertexInputAttributes (" +
                                     std::to_string(featureSupport.maxVertexInputAttributes) + ").");
        }
        for (std::size_t i = 0; i < layout.bindings.size(); ++i)
        {
            const VkVertexInputBindingDescription& binding = layout.bindings[i];
            const std::string field = "PSODesc::vertexInput.bindings[" + std::to_string(i) + "]";
            if (binding.binding >= featureSupport.maxVertexInputBindings)
            {
                throw std::runtime_error(subject + " sets " + field + ".binding = " + std::to_string(binding.binding) +
                                         ", which is not below maxVertexInputBindings (" +
                                         std::to_string(featureSupport.maxVertexInputBindings) +
                                         ") (VUID-VkVertexInputBindingDescription-binding-00618).");
            }
            for (std::size_t j = 0; j < i; ++j)
            {
                if (layout.bindings[j].binding == binding.binding)
                {
                    throw std::runtime_error(
                        subject + " sets " + field + ".binding = " + std::to_string(binding.binding) +
                        ", which duplicates PSODesc::vertexInput.bindings[" + std::to_string(j) +
                        "]; binding numbers must be distinct "
                        "(VUID-VkPipelineVertexInputStateCreateInfo-pVertexBindingDescriptions-00616).");
                }
            }
            if (binding.stride == 0)
            {
                throw std::runtime_error(subject + " sets " + field +
                                         ".stride = 0; a vertex binding stride must be positive.");
            }
            if (binding.stride > featureSupport.maxVertexInputBindingStride)
            {
                throw std::runtime_error(subject + " sets " + field + ".stride = " + std::to_string(binding.stride) +
                                         ", above this device's maxVertexInputBindingStride (" +
                                         std::to_string(featureSupport.maxVertexInputBindingStride) +
                                         ") (VUID-VkVertexInputBindingDescription-stride-00619).");
            }
            if (binding.inputRate != VK_VERTEX_INPUT_RATE_VERTEX && binding.inputRate != VK_VERTEX_INPUT_RATE_INSTANCE)
            {
                throw std::runtime_error(subject + " sets " + field +
                                         ".inputRate = " + std::to_string(static_cast<uint32_t>(binding.inputRate)) +
                                         ", which is not VK_VERTEX_INPUT_RATE_VERTEX or "
                                         "VK_VERTEX_INPUT_RATE_INSTANCE.");
            }
        }
        for (std::size_t i = 0; i < layout.attributes.size(); ++i)
        {
            const VkVertexInputAttributeDescription& attribute = layout.attributes[i];
            const std::string field = "PSODesc::vertexInput.attributes[" + std::to_string(i) + "]";
            if (attribute.location >= featureSupport.maxVertexInputAttributes)
            {
                throw std::runtime_error(subject + " sets " + field +
                                         ".location = " + std::to_string(attribute.location) +
                                         ", which is not below maxVertexInputAttributes (" +
                                         std::to_string(featureSupport.maxVertexInputAttributes) +
                                         ") (VUID-VkVertexInputAttributeDescription-location-00620).");
            }
            for (std::size_t j = 0; j < i; ++j)
            {
                if (layout.attributes[j].location == attribute.location)
                {
                    throw std::runtime_error(
                        subject + " sets " + field + ".location = " + std::to_string(attribute.location) +
                        ", which duplicates PSODesc::vertexInput.attributes[" + std::to_string(j) +
                        "]; attribute locations must be distinct "
                        "(VUID-VkPipelineVertexInputStateCreateInfo-pVertexAttributeDescriptions-00617).");
                }
            }
            const auto pBinding = std::find_if(layout.bindings.begin(), layout.bindings.end(),
                                               [&attribute](const VkVertexInputBindingDescription& candidate)
                                               { return candidate.binding == attribute.binding; });
            if (pBinding == layout.bindings.end())
            {
                throw std::runtime_error(subject + " sets " + field +
                                         ".binding = " + std::to_string(attribute.binding) +
                                         ", but no PSODesc::vertexInput.bindings entry declares that binding "
                                         "(VUID-VkPipelineVertexInputStateCreateInfo-binding-00615).");
            }
            if (attribute.format == VK_FORMAT_UNDEFINED)
            {
                throw std::runtime_error(subject + " sets " + field +
                                         ".format = VK_FORMAT_UNDEFINED; a vertex attribute needs a defined format.");
            }
            if (attribute.offset > featureSupport.maxVertexInputAttributeOffset)
            {
                throw std::runtime_error(subject + " sets " + field + ".offset = " + std::to_string(attribute.offset) +
                                         ", above this device's maxVertexInputAttributeOffset (" +
                                         std::to_string(featureSupport.maxVertexInputAttributeOffset) +
                                         ") (VUID-VkVertexInputAttributeDescription-offset-00622).");
            }
            if (attribute.offset >= pBinding->stride)
            {
                throw std::runtime_error(subject + " sets " + field + ".offset = " + std::to_string(attribute.offset) +
                                         ", which is not below the stride (" + std::to_string(pBinding->stride) +
                                         ") of binding " + std::to_string(pBinding->binding) +
                                         "; a vertex attribute must start inside its vertex record.");
            }
        }
    };

    // Validate and canonicalise the dynamic-state list. `VIEWPORT` and `SCISSOR` are required because the
    // graph owns them; the M13a flags add their states to the list; a mesh pipeline rejects the two states
    // Vulkan forbids for mesh shaders; and a vertex pipeline requires the vertex-input dynamic-state
    // extension to declare `VERTEX_INPUT`.
    std::vector<DynamicState> effectiveDynamicStates;
    const auto validateDynamicStates = [&]()
    {
        std::array<bool, static_cast<std::size_t>(DynamicState::COUNT)> bDeclared{};
        for (std::size_t i = 0; i < psoDesc.dynamicStates.size(); ++i)
        {
            const DynamicState dynamicState = psoDesc.dynamicStates[i];
            const char* sStateName = DynamicStateName(dynamicState);
            const std::size_t index = static_cast<std::size_t>(dynamicState);
            if (bDeclared[index])
            {
                throw std::runtime_error(subject + " lists DynamicState::" + sStateName +
                                         " more than once in PSODesc::dynamicStates (entry " + std::to_string(i) +
                                         "); each dynamic state may appear once "
                                         "(VUID-VkPipelineDynamicStateCreateInfo-pDynamicStates-01442).");
            }
            bDeclared[index] = true;
        }
        if (psoDesc.rasterState.dynamicDepthBias) bDeclared[static_cast<std::size_t>(DynamicState::DEPTH_BIAS)] = true;
        if (psoDesc.blendState.dynamicBlendConstants)
        {
            bDeclared[static_cast<std::size_t>(DynamicState::BLEND_CONSTANTS)] = true;
        }
        const auto missing = [&bDeclared, &subject](DynamicState state)
        {
            if (!bDeclared[static_cast<std::size_t>(state)])
            {
                throw std::runtime_error(subject + " omits DynamicState::" + DynamicStateName(state) +
                                         " from PSODesc::dynamicStates; viewport and scissor are always dynamic "
                                         "and are set by the graph at BeginRendering.");
            }
        };
        missing(DynamicState::VIEWPORT);
        missing(DynamicState::SCISSOR);
        if (bMeshPipeline)
        {
            if (bDeclared[static_cast<std::size_t>(DynamicState::PRIMITIVE_TOPOLOGY)])
            {
                throw std::runtime_error(subject +
                                         " lists DynamicState::PRIMITIVE_TOPOLOGY in PSODesc::dynamicStates for a mesh "
                                         "pipeline, which has no input assembly "
                                         "(VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07065).");
            }
            if (bDeclared[static_cast<std::size_t>(DynamicState::VERTEX_INPUT)])
            {
                throw std::runtime_error(subject +
                                         " lists DynamicState::VERTEX_INPUT in PSODesc::dynamicStates for a mesh "
                                         "pipeline, which has no vertex input stage "
                                         "(VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07067).");
            }
        }
        if (bDeclared[static_cast<std::size_t>(DynamicState::VERTEX_INPUT)] && !featureSupport.vertexInputDynamicState)
        {
            throw std::runtime_error(subject +
                                     " lists DynamicState::VERTEX_INPUT in PSODesc::dynamicStates, which requires "
                                     "VK_EXT_vertex_input_dynamic_state's vertexInputDynamicState feature; this "
                                     "device did not enable it.");
        }
        for (std::size_t i = 0; i < bDeclared.size(); ++i)
        {
            if (bDeclared[i]) effectiveDynamicStates.push_back(static_cast<DynamicState>(i));
        }
    };

    state.vertexInput = {};
    state.inputAssembly = {};
    state.rasterization = {};
    state.multisample = {};
    state.colorBlending = {};
    state.depthStencil = {};
    state.vertexInputLayout = {};
    state.dynamicStates.clear();
    state.colorBlendAttachments = {};
    state.sampleLocations.clear();
    state.sampleLocationsInfo = {};
    state.sampleLocationsState = {};

    try
    {
        (void)ToVertexInputModeName(psoDesc.vertexInputMode);
        // The built-in type is enum-validated even when another mode selects the layout, for the same reason
        // a mesh pipeline validates it: a value outside the enum is malformed input wherever it is declared.
        (void)ToVertexLayout(psoDesc.vertexType);
        validateDynamicStates();
        const bool bHasDeclaredVertexInput =
            !psoDesc.vertexInput.bindings.empty() || !psoDesc.vertexInput.attributes.empty();
        if (bMeshPipeline)
        {
            // A mesh pipeline has no vertex input or input assembly. The PSODesc fields are still validated
            // for enum validity, but neither create info is filled: the state stays zero-filled for them and
            // CreatePipelineFromPSODesc omits both pointers.
            (void)ToVkInputAssembly(psoDesc.inputAssembly.topology);
            if (psoDesc.vertexInputMode == VertexInputMode::CUSTOM)
            {
                throw std::runtime_error(subject +
                                         " sets PSODesc::vertexInputMode = CUSTOM on a mesh pipeline, which has no "
                                         "vertex input stage; use VertexInputMode::NONE or leave the BUILTIN default.");
            }
            if (bHasDeclaredVertexInput)
            {
                throw std::runtime_error(subject +
                                         " sets PSODesc::vertexInput bindings/attributes on a mesh pipeline, which has "
                                         "no vertex input stage; remove them.");
            }
        }
        else
        {
            if (psoDesc.vertexInputMode == VertexInputMode::BUILTIN && bHasDeclaredVertexInput)
            {
                throw std::runtime_error(subject +
                                         " sets PSODesc::vertexInput but PSODesc::vertexInputMode is BUILTIN; set "
                                         "vertexInputMode = CUSTOM to use the caller-supplied layout, or clear "
                                         "vertexInput.");
            }
            if (psoDesc.vertexInputMode == VertexInputMode::NONE && bHasDeclaredVertexInput)
            {
                throw std::runtime_error(subject +
                                         " sets PSODesc::vertexInput but PSODesc::vertexInputMode is NONE; remove "
                                         "vertexInput for the explicit no-vertex-input mode.");
            }
            VertexInputLayout resolvedLayout;
            if (psoDesc.vertexInputMode == VertexInputMode::BUILTIN)
            {
                resolvedLayout = ToVertexLayout(psoDesc.vertexType);
            }
            else if (psoDesc.vertexInputMode == VertexInputMode::CUSTOM)
            {
                resolvedLayout = psoDesc.vertexInput;
            }
            validateVertexInputLayout(resolvedLayout, psoDesc.vertexInputMode == VertexInputMode::CUSTOM);
            state.vertexInputLayout = std::move(resolvedLayout);
            state.vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
            state.vertexInput.vertexBindingDescriptionCount =
                static_cast<uint32_t>(state.vertexInputLayout.bindings.size());
            state.vertexInput.pVertexBindingDescriptions =
                state.vertexInputLayout.bindings.empty() ? nullptr : state.vertexInputLayout.bindings.data();
            state.vertexInput.vertexAttributeDescriptionCount =
                static_cast<uint32_t>(state.vertexInputLayout.attributes.size());
            state.vertexInput.pVertexAttributeDescriptions =
                state.vertexInputLayout.attributes.empty() ? nullptr : state.vertexInputLayout.attributes.data();

            InputAssemblyStateCIBuilder inputAssemblyBuilder;
            inputAssemblyBuilder.setPrimitiveRestartEnabled(psoDesc.inputAssembly.primitiveRestart)
                .setTopology(ToVkInputAssembly(psoDesc.inputAssembly.topology));
            state.inputAssembly = inputAssemblyBuilder.Build();
        }

        for (const DynamicState dynamicState : effectiveDynamicStates)
        {
            state.dynamicStates.push_back(ToVkDynamicState(dynamicState));
        }

        RasterizationStateCIBuilder rasterizationBuilder;
        rasterizationBuilder.SetCullMode(ToVkCullMode(psoDesc.rasterState.cullMode))
            .SetPolygonMode(ToVkPolygonMode(psoDesc.rasterState.fillMode))
            .SetFrontFace(ToVkFrontFace(psoDesc.rasterState.frontFace))
            .SetDepthClampEnable(psoDesc.rasterState.depthClamp)
            .SetDepthBiasEnable(psoDesc.rasterState.depthBias)
            .SetDepthBiasConstantFactor(psoDesc.rasterState.depthBiasConstant)
            .SetDepthBiasClamp(psoDesc.rasterState.depthBiasClamp)
            .SetDepthBiasSlopeFactor(psoDesc.rasterState.depthBiasSlope);
        state.rasterization = rasterizationBuilder.Build();

        const float minSampleShading = psoDesc.multisampleState.minSampleShading;
        if (!std::isfinite(minSampleShading) || minSampleShading < 0.0F || minSampleShading > 1.0F)
        {
            throw std::invalid_argument("MultisampleState::minSampleShading value " + std::to_string(minSampleShading) +
                                        " must be finite and in [0, 1].");
        }
        state.sampleMask = psoDesc.multisampleState.sampleMask;
        MultisampleStateCIBuilder multisampleBuilder;
        multisampleBuilder.SetRasterizationSamples(ToVkSampleCount(psoDesc.multisampleState.sampleCount))
            .SetSampleShadingEnable(psoDesc.multisampleState.sampleShadingEnable)
            .SetMinSampleShading(psoDesc.multisampleState.minSampleShading)
            .SetAlphaToCoverageEnable(psoDesc.multisampleState.alphaToCoverageEnable)
            .SetSampleMask(state.sampleMask.data());
        state.multisample = multisampleBuilder.Build();
        const uint32_t requiredMaskWords = (static_cast<uint32_t>(psoDesc.multisampleState.sampleCount) + 31) / 32;
        if (!state.sampleMask.empty() && state.sampleMask.size() < requiredMaskWords)
        {
            throw std::invalid_argument(
                "MultisampleState::sampleMask holds " + std::to_string(state.sampleMask.size()) +
                " words, fewer than the " + std::to_string(requiredMaskWords) + " words " +
                std::to_string(psoDesc.multisampleState.sampleCount) + " samples per pixel require.");
        }
        state.multisample.pSampleMask = state.sampleMask.empty() ? nullptr : state.sampleMask.data();

        state.colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        state.colorBlending.logicOpEnable = psoDesc.blendState.logicOpEnable ? VK_TRUE : VK_FALSE;
        state.colorBlending.logicOp = ToVkLogicOp(psoDesc.blendState.logicOp);
        for (size_t i = 0; i < 4; ++i)
        {
            state.colorBlending.blendConstants[i] = psoDesc.blendState.blendConstants[i];
        }
        state.colorBlending.attachmentCount = psoDesc.blendState.attachmentCount;
        state.colorBlending.pAttachments = state.colorBlendAttachments.data();
        for (uint32_t i = 0; i < psoDesc.blendState.attachmentCount; ++i)
        {
            const ColorBlendAttachment& srcAttachment = psoDesc.blendState.attachments[i];
            VkPipelineColorBlendAttachmentState& dstAttachment = state.colorBlendAttachments[i];
            dstAttachment.blendEnable = srcAttachment.blendEnable ? VK_TRUE : VK_FALSE;
            dstAttachment.srcColorBlendFactor = ToVkBlendFactor(srcAttachment.srcColor);
            dstAttachment.dstColorBlendFactor = ToVkBlendFactor(srcAttachment.dstColor);
            dstAttachment.colorBlendOp = ToVkBlendOp(srcAttachment.colorOp);
            dstAttachment.srcAlphaBlendFactor = ToVkBlendFactor(srcAttachment.srcAlpha);
            dstAttachment.dstAlphaBlendFactor = ToVkBlendFactor(srcAttachment.dstAlpha);
            dstAttachment.alphaBlendOp = ToVkBlendOp(srcAttachment.alphaOp);
            dstAttachment.colorWriteMask = srcAttachment.colorWriteMask;
        }

        const auto toVkStencilOpState = [](const StencilOpState& source)
        {
            return VkStencilOpState{
                .failOp = ToVkStencilOp(source.failOp),
                .passOp = ToVkStencilOp(source.passOp),
                .depthFailOp = ToVkStencilOp(source.depthFailOp),
                .compareOp = ToVkCompareOp(source.compareOp),
                .compareMask = source.compareMask,
                .writeMask = source.writeMask,
                .reference = source.reference,
            };
        };
        DepthStencilCIBuilder depthStencilBuilder;
        depthStencilBuilder.setDepthTestEnabled(psoDesc.depthStencilState.depthTestEnable)
            .setDepthWriteEnabled(psoDesc.depthStencilState.depthWriteEnable)
            .setDepthCompareOp(ToVkCompareOp(psoDesc.depthStencilState.depthCompare))
            .setDepthBounds(psoDesc.depthStencilState.depthBoundsTestEnable,
                            psoDesc.depthStencilState.depthBoundsMinValue,
                            psoDesc.depthStencilState.depthBoundsMaxValue)
            .setStencilTestEnabled(psoDesc.depthStencilState.stencilEnable)
            .setFrontStencil(toVkStencilOpState(psoDesc.depthStencilState.front))
            .setBackStencil(toVkStencilOpState(psoDesc.depthStencilState.back));
        state.depthStencil = depthStencilBuilder.Build();

        if (psoDesc.multisampleState.sampleLocations.sampleLocationsEnable)
        {
            const SampleLocationsState& locations = psoDesc.multisampleState.sampleLocations;
            for (const SampleLocation& location : locations.sampleLocations)
            {
                state.sampleLocations.push_back({.x = location.x, .y = location.y});
            }
            state.sampleLocationsInfo = {.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT,
                                         .pNext = nullptr,
                                         .sampleLocationsPerPixel = ToVkSampleCount(locations.sampleLocationsPerPixel),
                                         .sampleLocationGridSize = {.width = locations.sampleLocationGridWidth,
                                                                    .height = locations.sampleLocationGridHeight},
                                         .sampleLocationsCount = static_cast<uint32_t>(state.sampleLocations.size()),
                                         .pSampleLocations = state.sampleLocations.data()};
            state.sampleLocationsState = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT,
                                          .pNext = nullptr,
                                          .sampleLocationsEnable = VK_TRUE,
                                          .sampleLocationsInfo = state.sampleLocationsInfo};
        }
    }
    catch (const std::invalid_argument& error)
    {
        if (nodeName.empty()) throw;
        throw std::invalid_argument("Node '" + std::string(nodeName) + "': " + error.what());
    }
}

/// Build a graphics pipeline from a PSODesc using dynamic rendering.
///
/// @param psoDesc        Pipeline state.
/// @param vkDevice       Logical device.
/// @param shaderModules  Shader modules for the pipeline: one per stage in `shaderStages` when that is
///        given, or the vertex module followed by the fragment module for the legacy two-module call.
/// @param renderingInfo  Dynamic-rendering attachment formats.
/// @param pSpecializationInfo Values for the shaders' specialization constants, applied to every stage,
///        or nullptr. Entries naming a constant a stage does not declare are ignored by Vulkan, so one
///        map can serve several stages.
/// @param pipelineCache Optional driver pipeline cache to record this pipeline in, or `VK_NULL_HANDLE`.
///        It is the caller's cache; this function neither keeps nor destroys it.
/// @param featureSupport Optional device features available for this pipeline; see
///        `PSODescFeatureSupport`. Defaults to none enabled, so a descriptor that needs an optional
///        feature is rejected unless the caller reports it; the graph fills this from `VkRenderDevice`.
/// @param shaderStages Optional stage layout, one stage per module in the same order; empty selects the
///        legacy vertex + fragment layout. A mesh layout (`MESH` or `TASK`) creates the pipeline without
///        vertex input or input assembly and requires the matching `featureSupport` flags. Every pipeline
///        enables the dynamic states `state.dynamicStates` holds - built from `psoDesc.dynamicStates` plus
///        the M13a `dynamicDepthBias`/`dynamicBlendConstants` flags - including the required
///        `VK_DYNAMIC_STATE_VIEWPORT`/`VK_DYNAMIC_STATE_SCISSOR`. A pipeline with
///        `VK_DYNAMIC_STATE_VERTEX_INPUT_EXT` is created without a static vertex input state, so a direct
///        caller must issue `vkCmdSetVertexInputEXT` before drawing; the graph does so at `BeginRendering`
///        from the same declaration. The graph sets `vkCmdSetDepthBias` and `vkCmdSetBlendConstants` at
///        `BeginRendering` for the graph-owned states, and a node callback must set any callback-owned
///        dynamic state itself.
/// @return The created pipeline (caller owns it). Always created with
///         VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT and `layout = VK_NULL_HANDLE` (B1b).
/// @throws std::runtime_error if `psoDesc.blendState.attachmentCount` exceeds `MAX_COLOR_ATTACHMENTS`,
///         if the used blend attachment entries differ while `independentBlendEnable` is false,
///         if it differs from `renderingInfo.colorAttachmentCount` when `renderingInfo` is a
///         `VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO` (the dynamic-rendering pipeline requires the
///         two to match), if `shaderStages` is not a supported graphics layout, or if the descriptor or
///         stage layout declares an optional feature `featureSupport` reports disabled.
/// @throws std::invalid_argument if `psoDesc` has a value outside a conversion table, `sampleCount` is not
///         1, 2, 4, 8, 16, 32 or 64, `minSampleShading` is not finite or outside [0, 1], a `BlendFactor`,
///         `BlendOp` or `LogicOp` is outside its enum, `shaderStages` does not name one stage per module,
///         or the legacy call does not hold exactly two modules.
/// @note Aborts via `VK_ASSERT` if `vkCreateGraphicsPipelines` returns a result other than `VK_SUCCESS`.
inline VkPipeline CreatePipelineFromPSODesc(const PSODesc& psoDesc, VkDevice vkDevice,
                                            const std::vector<VkShaderModule>& shaderModules,
                                            VkPipelineRenderingCreateInfo renderingInfo,
                                            const VkSpecializationInfo* pSpecializationInfo = nullptr,
                                            VkPipelineCache pipelineCache = VK_NULL_HANDLE,
                                            const PSODescFeatureSupport& featureSupport = {},
                                            std::span<const VkShaderStageFlagBits> shaderStages = {})
{
    PSODescVulkanState state{};
    BuildPSODescVulkanState(psoDesc, {}, state, featureSupport, shaderStages);

    if (renderingInfo.sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO &&
        psoDesc.blendState.attachmentCount != renderingInfo.colorAttachmentCount)
    {
        throw std::runtime_error("PSODesc::blendState.attachmentCount (" +
                                 std::to_string(psoDesc.blendState.attachmentCount) +
                                 ") does not match VkPipelineRenderingCreateInfo::colorAttachmentCount (" +
                                 std::to_string(renderingInfo.colorAttachmentCount) + ").");
    }

    if (shaderStages.empty())
    {
        // Legacy two-module call: setShaderModules owns the "exactly 2" contract and its message.
        if (shaderModules.size() != 2)
        {
            throw std::invalid_argument(
                "PipelineStateBuilder::setShaderModules expects exactly 2 shader modules "
                "(vertex then fragment), but got " +
                std::to_string(shaderModules.size()) + ".");
        }
    }
    else if (shaderModules.size() != shaderStages.size())
    {
        throw std::invalid_argument("CreatePipelineFromPSODesc expects one shader module per stage, but got " +
                                    std::to_string(shaderModules.size()) + " module(s) and " +
                                    std::to_string(shaderStages.size()) + " stage(s).");
    }

    // Create pipeline. The dynamic-state list is the state's canonical list, built and validated from the
    // declaration; the graph sets the graph-owned states at BeginRendering and the callback owns the rest.
    PipelineStateBuilder psoBuilder;
    psoBuilder.setDescriptorHeap();
    if (shaderStages.empty())
    {
        psoBuilder.setShaderModules(shaderModules, pSpecializationInfo);
    }
    else
    {
        psoBuilder.setShaderStages(shaderModules, shaderStages, pSpecializationInfo);
    }
    if (!IsMeshPipeline(shaderStages))
    {
        psoBuilder.setAssembly(state.inputAssembly);
        // With VK_DYNAMIC_STATE_VERTEX_INPUT_EXT the pipeline carries no static vertex input state; the
        // graph sets it at BeginRendering and a direct caller must call vkCmdSetVertexInputEXT before drawing.
        if (!HasDynamicState(state.dynamicStates, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT))
        {
            psoBuilder.setVertexInput(state.vertexInput);
        }
    }
    return psoBuilder.setDynamicStates(state.dynamicStates)
        .setRasterizer(state.rasterization)
        .setMSAA(state.multisample)
        .setColorBlending(state.colorBlending)
        .setDepthStencil(state.depthStencil)
        .setRenderingCreateInfo(renderingInfo)
        .setSampleLocations(state.sampleLocationsState)
        .Build(vkDevice, pipelineCache);
}

}  // namespace Muyo::RenderGraph
