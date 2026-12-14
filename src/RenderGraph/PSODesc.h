#pragma once
/// @file
/// @brief The pipeline-state description a node declares, and its conversions to Vulkan enumerators
///        (RenderGraph).

#include <vulkan/vulkan.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

#include "PipelineStateBuilder.h"

namespace Muyo::RenderGraph
{

/// Which vertex layout a graphics node's pipeline expects.
enum class VertexType : uint8_t
{
    GENERIC,  ///< `Vertex` (position/normal/texcoord) used by scene geometry.
    UI,       ///< ImGui's `ImDrawVert` used by the UI pass.
    COUNT     ///< Number of values; not a valid value, only the bound for the layout table.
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

    int32_t depthBiasConstant = 0;  ///< Constant depth bias factor.
    float depthBiasSlope = 0.0F;    ///< Slope depth bias factor.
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

    bool stencilEnable = false;  ///< Enable stencil testing.
    StencilOpState front;        ///< Front-face stencil state.
    StencilOpState back;         ///< Back-face stencil state.
};

/// Maximum number of color attachments a node can declare.
constexpr uint32_t MAX_COLOR_ATTACHMENTS = 8;

/// Blend factor for color/alpha blending.
enum class BlendFactor : uint8_t
{
    ONE,                  ///< 1.0.
    ZERO,                 ///< 0.0.
    SRC_ALPHA,            ///< Source alpha.
    ONE_MINUS_SRC_ALPHA,  ///< 1 - source alpha.
    COUNT                 ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps BlendFactor to the Vulkan enum.
/// @param blendFactor The graph's blend factor value to convert.
/// @return The `VkBlendFactor` it maps to.
/// @throws std::invalid_argument when `blendFactor` is not one of its enumerators.
constexpr VkBlendFactor ToVkBlendFactor(BlendFactor blendFactor)
{
    constexpr std::array kMap{VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_SRC_ALPHA,
                              VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA};
    return ToVkIndexed(blendFactor, kMap, "BlendFactor");
}

/// Blend operation.
enum class BlendOp : uint8_t
{
    ADD,       ///< source + destination.
    SUBTRACT,  ///< source - destination.
    COUNT      ///< Number of values; not a valid value, only the bound for the table below.
};

/// Maps BlendOp to the Vulkan enum.
/// @param blendOp The graph's blend operation value to convert.
/// @return The `VkBlendOp` it maps to.
/// @throws std::invalid_argument when `blendOp` is not one of its enumerators.
constexpr VkBlendOp ToVkBlendOp(BlendOp blendOp)
{
    constexpr std::array kMap{VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT};
    return ToVkIndexed(blendOp, kMap, "BlendOp");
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
};

/// Multisample state.
struct MultisampleState
{
    uint8_t sampleCount = 1;           ///< Number of samples per pixel; one of 1, 2, 4, 8, 16, 32 or 64.
    bool sampleShadingEnable = false;  ///< Enable sample shading; requires the device's `sampleRateShading` feature.
    float minSampleShading = 0.0F;     ///< Minimum fraction of sample shading; finite and in [0, 1].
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

/// Full pipeline state for a graphics node.
///
/// The graph turns this into a `VkPipeline` (via `CreatePipelineFromPSODesc`), deriving the
/// rendering attachment formats from the node's declared resource uses. Every field the pipeline
/// cache key records is applied to the created pipeline; attachments at or beyond `attachmentCount`
/// are ignored, and front/back stencil state is keyed only when `stencilEnable` is true.
struct PSODesc
{
    VertexType vertexType = VertexType::GENERIC;  ///< Vertex layout to use.
    InputAssemblyState inputAssembly{.topology = PrimitiveTopology::TRIANGLES,
                                     .primitiveRestart = false};  ///< Input assembly.
    RasterState rasterState{.fillMode = FillMode::SOLID,
                            .cullMode = CullMode::BACK,
                            .frontFace = FrontFace::CW,
                            .depthClamp = false,
                            .depthBias = false,
                            .depthBiasConstant = 0,
                            .depthBiasSlope = 0.0F};  ///< Rasterization state.
    DepthStencilState depthStencilState{.depthTestEnable = true,
                                        .depthWriteEnable = true,
                                        .depthCompare = CompareOp::LESS_EQUAL,
                                        .stencilEnable = false};     ///< Depth/stencil state.
    BlendState blendState{.attachmentCount = 0, .attachments = {}};  ///< Blend state.
    MultisampleState multisampleState{
        .sampleCount = 1, .sampleShadingEnable = false, .minSampleShading = 0.0F};  ///< Multisample state.
};

/// Vertex input layout selected by a `VertexType`.
struct VertexInputLayout
{
    VkVertexInputBindingDescription binding;                    ///< The layout's single binding (binding 0).
    std::vector<VkVertexInputAttributeDescription> attributes;  ///< Attribute descriptions, in location order.
};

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
        VertexInputLayout{kGenericBinding, {std::begin(kGenericAttributes), std::end(kGenericAttributes)}},
        VertexInputLayout{kUIBinding, {std::begin(kUIAttributes), std::end(kUIAttributes)}}};
    return ToVkIndexed(vertexType, kMap, "VertexType");
}

/// Optional device features a `PSODesc` declaration may require.
///
/// `VkPhysicalDeviceFeatures` reports these three as optional, so a device may create without them.
/// `VkRenderDevice::CreateDevice` enables each that the physical device reports and exposes the result
/// through its `Is*Enabled()` queries; the graph fills this support set from those queries. A direct
/// caller of `BuildPSODescVulkanState` or `CreatePipelineFromPSODesc` reports the capabilities of the
/// device that will create the pipeline. Defaults to none enabled, so a declaration that needs one is
/// rejected until the caller says it is available.
struct PSODescFeatureSupport
{
    bool depthClamp = false;         ///< `VkPhysicalDeviceFeatures::depthClamp` is enabled on the device.
    bool fillModeNonSolid = false;   ///< `VkPhysicalDeviceFeatures::fillModeNonSolid` is enabled.
    bool sampleRateShading = false;  ///< `VkPhysicalDeviceFeatures::sampleRateShading` is enabled.
};

/// A Vulkan pipeline-state snapshot whose create infos point into its own storage.
///
/// `BuildPSODescVulkanState` fills a default-constructed instance in place. The create infos point into
/// this object's own `vertexInputLayout` and `colorBlendAttachments`, so the object must outlive every
/// use of them. It is deliberately non-copyable and non-movable: a copy or move would leave create infos
/// naming the source object's arrays. Call `BuildPSODescVulkanState` again on the same object to reset
/// and refill it.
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

    VkPipelineVertexInputStateCreateInfo vertexInput{};      ///< Vertex binding and attributes.
    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};  ///< Topology and primitive restart.
    VkPipelineRasterizationStateCreateInfo rasterization{};  ///< Fill, cull, winding, depth clamp and depth bias.
    VkPipelineMultisampleStateCreateInfo multisample{};      ///< Sample count and sample shading.
    VkPipelineColorBlendStateCreateInfo colorBlending{};     ///< Per-attachment blend state.
    VkPipelineDepthStencilStateCreateInfo depthStencil{};    ///< Depth test/write/compare and stencil state.
    VertexInputLayout vertexInputLayout{};                   ///< Storage `vertexInput` points into.
    std::array<VkPipelineColorBlendAttachmentState, MAX_COLOR_ATTACHMENTS>
        colorBlendAttachments{};  ///< Storage `colorBlending.pAttachments` points into.
};

/// Fill `state` with the Vulkan pipeline state that `psoDesc` describes, without creating a pipeline.
///
/// The conversion validates the descriptor's caller-supplied values and its optional feature
/// prerequisites before any Vulkan call: the blend attachment count is bounded, declarations needing
/// `depthClamp`, `fillModeNonSolid` or `sampleRateShading` are checked against `featureSupport`, and the
/// sample count, `minSampleShading`, stencil operations and enum fields are validated. The graph calls
/// this with the node's name and the device's enabled features; callers outside a graph can leave
/// `nodeName` empty and pass the capabilities of their device.
///
/// @param psoDesc  Pipeline state to convert.
/// @param nodeName Node whose descriptor this is, prefixed to error messages; empty when there is no node.
/// @param state    Receives the state and owns the arrays its create infos point into; the call resets
///        it first, so it must be default-constructed and must outlive every use of those create infos.
/// @param featureSupport Optional device features available for this pipeline; see
///        `PSODescFeatureSupport`.
/// @throws std::runtime_error if `psoDesc.blendState.attachmentCount` exceeds `MAX_COLOR_ATTACHMENTS`,
///         or if the descriptor declares an optional feature that `featureSupport` reports disabled;
///         the message names the node, field and feature when applicable.
/// @throws std::invalid_argument if a rasterization, depth/stencil or blend enumerator, a stencil
///         operation, `psoDesc.multisampleState.sampleCount` or
///         `psoDesc.multisampleState.minSampleShading` is not valid (the last must be finite and in
///         [0, 1]); the message is prefixed with the node name when `nodeName` is not empty.
inline void BuildPSODescVulkanState(const PSODesc& psoDesc, std::string_view nodeName, PSODescVulkanState& state,
                                    const PSODescFeatureSupport& featureSupport = {})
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

    state.vertexInput = {};
    state.inputAssembly = {};
    state.rasterization = {};
    state.multisample = {};
    state.colorBlending = {};
    state.depthStencil = {};
    state.vertexInputLayout = {};
    state.colorBlendAttachments = {};

    try
    {
        state.vertexInputLayout = ToVertexLayout(psoDesc.vertexType);
        state.vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        state.vertexInput.vertexBindingDescriptionCount = 1;
        state.vertexInput.pVertexBindingDescriptions = &state.vertexInputLayout.binding;
        state.vertexInput.vertexAttributeDescriptionCount =
            static_cast<uint32_t>(state.vertexInputLayout.attributes.size());
        state.vertexInput.pVertexAttributeDescriptions = state.vertexInputLayout.attributes.data();

        InputAssemblyStateCIBuilder inputAssemblyBuilder;
        inputAssemblyBuilder.setPrimitiveRestartEnabled(psoDesc.inputAssembly.primitiveRestart)
            .setTopology(ToVkInputAssembly(psoDesc.inputAssembly.topology));
        state.inputAssembly = inputAssemblyBuilder.Build();

        RasterizationStateCIBuilder rasterizationBuilder;
        rasterizationBuilder.SetCullMode(ToVkCullMode(psoDesc.rasterState.cullMode))
            .SetPolygonMode(ToVkPolygonMode(psoDesc.rasterState.fillMode))
            .SetFrontFace(ToVkFrontFace(psoDesc.rasterState.frontFace))
            .SetDepthClampEnable(psoDesc.rasterState.depthClamp)
            .SetDepthBiasEnable(psoDesc.rasterState.depthBias)
            .SetDepthBiasConstantFactor(static_cast<float>(psoDesc.rasterState.depthBiasConstant))
            .SetDepthBiasSlopeFactor(psoDesc.rasterState.depthBiasSlope);
        state.rasterization = rasterizationBuilder.Build();

        const float minSampleShading = psoDesc.multisampleState.minSampleShading;
        if (!std::isfinite(minSampleShading) || minSampleShading < 0.0F || minSampleShading > 1.0F)
        {
            throw std::invalid_argument("MultisampleState::minSampleShading value " + std::to_string(minSampleShading) +
                                        " must be finite and in [0, 1].");
        }
        MultisampleStateCIBuilder multisampleBuilder;
        multisampleBuilder.SetRasterizationSamples(ToVkSampleCount(psoDesc.multisampleState.sampleCount))
            .SetSampleShadingEnable(psoDesc.multisampleState.sampleShadingEnable)
            .SetMinSampleShading(psoDesc.multisampleState.minSampleShading);
        state.multisample = multisampleBuilder.Build();

        state.colorBlending.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        state.colorBlending.logicOpEnable = VK_FALSE;
        state.colorBlending.logicOp = VK_LOGIC_OP_COPY;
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
            .setStencilTestEnabled(psoDesc.depthStencilState.stencilEnable)
            .setFrontStencil(toVkStencilOpState(psoDesc.depthStencilState.front))
            .setBackStencil(toVkStencilOpState(psoDesc.depthStencilState.back));
        state.depthStencil = depthStencilBuilder.Build();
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
/// @param shaderModuels  Vertex shader module followed by the fragment shader module.
/// @param renderingInfo  Dynamic-rendering attachment formats.
/// @param pSpecializationInfo Values for the shaders' specialization constants, applied to both stages,
///        or nullptr. Entries naming a constant a stage does not declare are ignored by Vulkan, so one
///        map can serve both.
/// @param pipelineCache Optional driver pipeline cache to record this pipeline in, or `VK_NULL_HANDLE`.
///        It is the caller's cache; this function neither keeps nor destroys it.
/// @param featureSupport Optional device features available for this pipeline; see
///        `PSODescFeatureSupport`. Defaults to none enabled, so a descriptor that needs an optional
///        feature is rejected unless the caller reports it; the graph fills this from `VkRenderDevice`.
/// @return The created pipeline (caller owns it). Always created with
///         VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT and `layout = VK_NULL_HANDLE` (B1b).
/// @throws std::runtime_error if `psoDesc.blendState.attachmentCount` exceeds `MAX_COLOR_ATTACHMENTS`, or
///         differs from `renderingInfo.colorAttachmentCount` when `renderingInfo` is a
///         `VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO` (the dynamic-rendering pipeline requires the
///         two to match), or if the descriptor declares an optional feature `featureSupport` reports
///         disabled.
/// @throws std::invalid_argument if `psoDesc` has a value outside a conversion table, `sampleCount` is not
///         1, 2, 4, 8, 16, 32 or 64, `minSampleShading` is not finite or outside [0, 1], or
///         `shaderModuels` does not hold exactly two modules.
/// @note Aborts via `VK_ASSERT` if `vkCreateGraphicsPipelines` returns a result other than `VK_SUCCESS`.
inline VkPipeline CreatePipelineFromPSODesc(const PSODesc& psoDesc, VkDevice vkDevice,
                                            const std::vector<VkShaderModule>& shaderModuels,
                                            VkPipelineRenderingCreateInfo renderingInfo,
                                            const VkSpecializationInfo* pSpecializationInfo = nullptr,
                                            VkPipelineCache pipelineCache = VK_NULL_HANDLE,
                                            const PSODescFeatureSupport& featureSupport = {})
{
    PSODescVulkanState state{};
    BuildPSODescVulkanState(psoDesc, {}, state, featureSupport);

    if (renderingInfo.sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO &&
        psoDesc.blendState.attachmentCount != renderingInfo.colorAttachmentCount)
    {
        throw std::runtime_error("PSODesc::blendState.attachmentCount (" +
                                 std::to_string(psoDesc.blendState.attachmentCount) +
                                 ") does not match VkPipelineRenderingCreateInfo::colorAttachmentCount (" +
                                 std::to_string(renderingInfo.colorAttachmentCount) + ").");
    }

    // Create pipeline
    PipelineStateBuilder psoBuilder;
    std::vector<VkDynamicState> dynamicStates = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};

    psoBuilder.setDescriptorHeap();
    VkPipeline pipeline = psoBuilder.setShaderModules(shaderModuels, pSpecializationInfo)
                              .setVertexInput(state.vertexInput)
                              .setAssembly(state.inputAssembly)
                              .setDynamicStates(dynamicStates)
                              .setRasterizer(state.rasterization)
                              .setMSAA(state.multisample)
                              .setColorBlending(state.colorBlending)
                              .setDepthStencil(state.depthStencil)
                              .setRenderingCreateInfo(renderingInfo)
                              .Build(vkDevice, pipelineCache);
    return pipeline;
}

}  // namespace Muyo::RenderGraph
