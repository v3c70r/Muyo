#pragma once
/// @file
/// @brief The pipeline-state description a node declares, and its conversions to Vulkan enumerators
///        (RenderGraph).

#include <vulkan/vulkan.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <span>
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
    /// sets it. Sample masks and sample locations are owned by M13 (#405), not here.
    bool alphaToCoverageEnable = false;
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
/// `vertexType` and `inputAssembly` apply to a vertex + fragment pipeline only: a mesh pipeline has no
/// vertex input or input assembly, so those two fields are neither applied nor keyed for it.
struct PSODesc
{
    /// Vertex layout for a vertex + fragment pipeline. Ignored for a mesh pipeline, which has no vertex
    /// input stage (and is not part of that pipeline's cache key).
    VertexType vertexType = VertexType::GENERIC;
    InputAssemblyState inputAssembly{
        .topology = PrimitiveTopology::TRIANGLES,
        .primitiveRestart = false};  ///< Input assembly for a vertex pipeline; ignored for a mesh pipeline.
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
    bool meshShader = false;         ///< `VK_EXT_mesh_shader`'s `meshShader` feature is enabled on the device.
    bool taskShader = false;         ///< `VK_EXT_mesh_shader`'s `taskShader` feature is enabled on the device.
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

    /// Vertex binding and attributes; zero-filled (`sType == 0`) for a mesh pipeline, which has neither.
    VkPipelineVertexInputStateCreateInfo vertexInput{};
    /// Topology and primitive restart; zero-filled (`sType == 0`) for a mesh pipeline, which has neither.
    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    VkPipelineRasterizationStateCreateInfo rasterization{};  ///< Fill, cull, winding, depth clamp and depth bias.
    VkPipelineMultisampleStateCreateInfo multisample{};      ///< Sample count, sample shading and alpha-to-coverage.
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
/// sample count, `minSampleShading`, stencil operations and enum fields are validated. `alphaToCoverageEnable`
/// is core Vulkan state with no feature bit, so it is converted unconditionally. The graph calls this with
/// the node's name, the device's enabled features and the node's derived stage layout; callers outside a
/// graph can leave `nodeName` empty and pass the capabilities of their device.
///
/// A mesh stage layout (`shaderStages` names `VK_SHADER_STAGE_MESH_BIT_EXT` or `VK_SHADER_STAGE_TASK_BIT_EXT`)
/// produces no vertex input or input assembly: `state.vertexInput` and `state.inputAssembly` stay zero-filled,
/// `psoDesc.vertexType` and `psoDesc.inputAssembly` are validated but not converted, and
/// `featureSupport.meshShader` (and `featureSupport.taskShader` for a task stage) must be true.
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
///         if `shaderStages` is not a supported graphics layout, or if the descriptor or stage layout
///         declares an optional feature that `featureSupport` reports disabled; the message names the
///         node, stage or field, and feature when applicable.
/// @throws std::invalid_argument if a rasterization, depth/stencil or blend enumerator, a stencil
///         operation, `psoDesc.multisampleState.sampleCount` or
///         `psoDesc.multisampleState.minSampleShading` is not valid (the last must be finite and in
///         [0, 1]); the message is prefixed with the node name when `nodeName` is not empty.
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
        if (bMeshPipeline)
        {
            // A mesh pipeline has no vertex input or input assembly. The PSODesc fields are still validated
            // for enum validity, but neither create info is filled: the state stays zero-filled for them and
            // CreatePipelineFromPSODesc omits both pointers.
            (void)ToVertexLayout(psoDesc.vertexType);
            (void)ToVkInputAssembly(psoDesc.inputAssembly.topology);
        }
        else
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
        }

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
            .SetMinSampleShading(psoDesc.multisampleState.minSampleShading)
            .SetAlphaToCoverageEnable(psoDesc.multisampleState.alphaToCoverageEnable);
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
///        uses only viewport and scissor dynamic state, both legal for mesh pipelines.
/// @return The created pipeline (caller owns it). Always created with
///         VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT and `layout = VK_NULL_HANDLE` (B1b).
/// @throws std::runtime_error if `psoDesc.blendState.attachmentCount` exceeds `MAX_COLOR_ATTACHMENTS`,
///         differs from `renderingInfo.colorAttachmentCount` when `renderingInfo` is a
///         `VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO` (the dynamic-rendering pipeline requires the
///         two to match), if `shaderStages` is not a supported graphics layout, or if the descriptor or
///         stage layout declares an optional feature `featureSupport` reports disabled.
/// @throws std::invalid_argument if `psoDesc` has a value outside a conversion table, `sampleCount` is not
///         1, 2, 4, 8, 16, 32 or 64, `minSampleShading` is not finite or outside [0, 1], `shaderStages` does
///         not name one stage per module, or the legacy call does not hold exactly two modules.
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

    // Create pipeline
    PipelineStateBuilder psoBuilder;
    // Viewport and scissor are legal for both vertex and mesh pipelines. No vertex-input, input-assembly
    // or primitive-topology dynamic state is enabled, so a mesh pipeline carries only mesh-legal state.
    std::vector<VkDynamicState> dynamicStates = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};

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
        psoBuilder.setVertexInput(state.vertexInput).setAssembly(state.inputAssembly);
    }
    return psoBuilder.setDynamicStates(dynamicStates)
        .setRasterizer(state.rasterization)
        .setMSAA(state.multisample)
        .setColorBlending(state.colorBlending)
        .setDepthStencil(state.depthStencil)
        .setRenderingCreateInfo(renderingInfo)
        .Build(vkDevice, pipelineCache);
}

}  // namespace Muyo::RenderGraph
