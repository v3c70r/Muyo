/// @file
/// @brief Fluent builders for graphics, compute and ray-tracing pipelines and their state, plus shader
///        module helpers (device layer).
#pragma once
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_core.h>

#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "VkRenderDevice.h"

namespace Muyo
{
// Fluent builder
/// \cond INTERNAL
template <typename T>
class VertexBuffer;
/// \endcond

/// Fluent builder that accumulates the state of a graphics pipeline and creates it as a `VkPipeline`.
///
/// Each setter stores one piece of state and returns the builder, so calls chain. `Build` assembles a
/// `VkGraphicsPipelineCreateInfo` from what was set, with `main` as every stage's entry point, and
/// hands it to `vkCreateGraphicsPipelines`. The render graph drives it through
/// `CreatePipelineFromPSODesc` (`RenderGraph/PSODesc.h`) with the `*CIBuilder` classes in this header.
///
/// A state no setter set is passed to Vulkan zero-filled, `sType` included, for rasterization,
/// multisampling, color blending and depth/stencil. Vertex input and input assembly are passed as
/// null pointers until `setVertexInput` (or `setVertextInfo`) and `setAssembly` are called. The
/// viewport state gets one viewport and one scissor slot with null pointers when `setViewport` was
/// not called, and the dynamic state an empty list until `setDynamicStates` is called.
///
/// `Build` requires at least one shader stage, and either a pipeline layout (`setPipelineLayout`) or the
/// descriptor-heap flag (`setDescriptorHeap`); a missing stage or layout is reported by name rather than
/// passed to Vulkan.
class PipelineStateBuilder
{
public:
    /// Add one shader stage. Repeated calls build the stage list in call order.
    /// @param shaderModule Module for the stage; the caller owns it.
    /// @param shaderStageBit Stage this module implements.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& SetShaderModule(VkShaderModule shaderModule, VkShaderStageFlagBits shaderStageBit);

    /// Adds the vertex and fragment stages from a pair of modules, replacing the stage list.
    /// @param shaderModules Vertex shader module followed by the fragment shader module.
    /// @param pSpecializationInfo Applied to both stages; entries naming constants a stage does not
    ///        declare are ignored by Vulkan, so one map can serve both.
    /// @return `*this`, for chaining.
    /// @throws std::invalid_argument if `shaderModules` does not hold exactly two modules.
    PipelineStateBuilder& setShaderModules(const std::vector<VkShaderModule>& shaderModules,
                                           const VkSpecializationInfo* pSpecializationInfo = nullptr);

    /// Set the vertex input bindings and attributes.
    /// @param bindingDescriptions Vertex buffer bindings; the vector must outlive `Build`.
    /// @param attribDescriptions Vertex attributes that reference them; the vector must outlive `Build`.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setVertextInfo(const std::vector<VkVertexInputBindingDescription>& bindingDescriptions,
                                         const std::vector<VkVertexInputAttributeDescription>& attribDescriptions);

    /// Set the vertex input state from an already-built create info.
    /// @param vertexInputInfo Binding and attribute descriptions. The pointers it carries must outlive
    ///        `Build`.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setVertexInput(const VkPipelineVertexInputStateCreateInfo& vertexInputInfo)
    {
        m_vertexInputInfo = vertexInputInfo;
        return *this;
    }

    /// Set the input assembly state.
    /// @param assemblyInfo Primitive topology and restart state.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setAssembly(const VkPipelineInputAssemblyStateCreateInfo& assemblyInfo)
    {
        m_inputAssemblyInfo = assemblyInfo;
        return *this;
    }

    /// Set the viewport and scissor.
    /// @param viewport Viewport rectangle; must outlive `Build`, which passes its address to Vulkan.
    /// @param scissor Scissor rectangle; must outlive `Build`, which passes its address to Vulkan.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setViewport(const VkViewport& viewport, const VkRect2D& scissor);

    /// Set the rasterization state.
    /// @param rasterizerInfo Fill/cull/depth-bias state.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setRasterizer(const VkPipelineRasterizationStateCreateInfo& rasterizerInfo)
    {
        m_rasterizerInfo = rasterizerInfo;
        return *this;
    }

    /// Set the multisample state.
    /// @param multisamplingInfo Sample count and coverage state.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setMSAA(const VkPipelineMultisampleStateCreateInfo& multisamplingInfo)
    {
        m_multisamplingInfo = multisamplingInfo;
        return *this;
    }

    /// Set the color-blend state.
    /// @param colorBlendState Attachment blend state and blend constants.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setColorBlending(const VkPipelineColorBlendStateCreateInfo& colorBlendState)
    {
        m_colorBlendStateInfo = colorBlendState;
        return *this;
    }

    /// Set the dynamic states the pipeline expects at bind time.
    /// @param dynamicStates Dynamic states to enable. The builder keeps a pointer to the vector's data,
    ///        so the vector must outlive `Build`.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setDynamicStates(const std::vector<VkDynamicState>& dynamicStates)
    {
        m_dynamicStatesInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
        m_dynamicStatesInfo.dynamicStateCount = static_cast<uint32_t>(dynamicStates.size());
        m_dynamicStatesInfo.pDynamicStates = dynamicStates.data();
        return *this;
    }

    /// Set the pipeline layout.
    /// @param pipelineLayout Layout the pipeline is created with; the caller owns it.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setPipelineLayout(VkPipelineLayout& pipelineLayout)
    {
        m_pipelineLayout = pipelineLayout;
        return *this;
    }

    /// Set the depth/stencil state.
    /// @param depthStencil Depth test, write and stencil state.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setDepthStencil(const VkPipelineDepthStencilStateCreateInfo& depthStencil)
    {
        m_depthStencilInfo = depthStencil;
        return *this;
    }

    /// Set the render pass for the graphics pipeline.
    /// @param renderPass Render pass the pipeline is compatible with.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setRenderPass(VkRenderPass renderPass)
    {
        mRenderPass = renderPass;
        return *this;
    }

    /// Set the subpass index within the render pass.
    /// @param subpassIndex Subpass the pipeline is used in.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setSubpassIndex(uint32_t subpassIndex)
    {
        mSubpassIndex = subpassIndex;
        return *this;
    }

    /// Set the dynamic-rendering attachment formats.
    /// @param renderingInfo Color/depth formats for a dynamic-rendering pipeline. Copied by value; the
    ///        pointers it carries, such as `pColorAttachmentFormats`, must outlive `Build`.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setRenderingCreateInfo(VkPipelineRenderingCreateInfo renderingInfo)
    {
        mRenderingInfo = renderingInfo;
        return *this;
    }

    /// Create with VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT and layout = VK_NULL_HANDLE.
    ///
    /// `Build` then chains a `VkPipelineCreateFlags2CreateInfo` carrying that flag in `pNext` and
    /// passes `VK_NULL_HANDLE` as the layout, whatever `setPipelineLayout` set. Calling this or
    /// `setPipelineLayout` satisfies `Build`'s layout requirement.
    /// @return `*this`, for chaining.
    PipelineStateBuilder& setDescriptorHeap()
    {
        m_bDescriptorHeap = true;
        return *this;
    }

    /// Create the pipeline.
    /// @param device        Logical device to create it on.
    /// @param pipelineCache Optional driver pipeline cache to record the pipeline in; `VK_NULL_HANDLE`
    ///                      creates it without one.
    /// @return The created pipeline; the caller owns it.
    /// @throws std::runtime_error if no shader stage was set, or if neither `setPipelineLayout` nor
    ///         `setDescriptorHeap` was called.
    /// @note Aborts via `VK_ASSERT` if `vkCreateGraphicsPipelines` returns a result other than
    ///       `VK_SUCCESS`.
    VkPipeline Build(VkDevice device, VkPipelineCache pipelineCache = VK_NULL_HANDLE);

private:
    std::vector<VkPipelineShaderStageCreateInfo> m_vShaderStageInfos;
    std::optional<VkPipelineVertexInputStateCreateInfo> m_vertexInputInfo = {};
    std::optional<VkPipelineInputAssemblyStateCreateInfo> m_inputAssemblyInfo = {};

    VkPipelineViewportStateCreateInfo m_viewPortState = {};
    VkPipelineRasterizationStateCreateInfo m_rasterizerInfo = {};

    VkPipelineMultisampleStateCreateInfo m_multisamplingInfo = {};
    VkPipelineColorBlendStateCreateInfo m_colorBlendStateInfo = {};
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipelineDepthStencilStateCreateInfo m_depthStencilInfo = {};
    VkPipelineDynamicStateCreateInfo m_dynamicStatesInfo = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                            nullptr, 0, 0, nullptr};
    VkRenderPass mRenderPass = {};
    uint32_t mSubpassIndex = 0;
    VkPipelineRenderingCreateInfo mRenderingInfo = {};
    bool m_bDescriptorHeap = false;
};

/// Interface of a builder that produces a value of type `T` from the state its setters accumulated.
/// @tparam T Type of the value the builder produces.
template <class T>
class IBuilder
{
public:
    /// Returns the value accumulated so far.
    /// @return The accumulated value.
    virtual T Build() const = 0;
};

/// Base class of the builders in this header whose product is a Vulkan create-info or state struct.
///
/// Holds the struct in `m_info`, value-initialised, for the concrete builder's constructor and setters
/// to fill. A pointer the info carries into the builder's own storage stays valid only while the
/// builder does.
/// @tparam T The create-info or state struct the builder accumulates.
template <class T>
class InfoBuilder : public IBuilder<T>
{
public:
    /// Returns the accumulated info.
    /// @return The accumulated info, by value.
    T Build() const override { return m_info; }

protected:
    /// The accumulated info, value-initialised; the concrete builder's constructor and setters fill it.
    T m_info = {};
};

/// Builder for a `VkComputePipelineCreateInfo`: one compute stage and a pipeline layout.
///
/// The constructor sets `sType` and clears `pNext`; every other field starts zeroed, so the layout is
/// `VK_NULL_HANDLE` until `SetPipelineLayout` sets it. No in-tree caller: the graph builds its
/// pipelines from `PSODesc` through `PipelineStateBuilder` and the state builders it names.
class ComputePipelineBuilder : public InfoBuilder<VkComputePipelineCreateInfo>
{
public:
    /// Zeroes the create info, then sets its `sType` and clears `pNext`.
    ComputePipelineBuilder()
    {
        m_info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        m_info.pNext = nullptr;
    }
    /// Sets the pipeline layout the compute pipeline is created with.
    /// @param layout Layout the pipeline is created with; the caller owns it.
    /// @return `*this`, for chaining.
    ComputePipelineBuilder& SetPipelineLayout(VkPipelineLayout layout)
    {
        m_info.layout = layout;
        return *this;
    }
    /// Sets the compute stage from a shader module, replacing any stage set before.
    ///
    /// The entry point is `main`.
    /// @param shaderModule Module for the stage; the caller owns it.
    /// @param shaderStage Stage the module implements. Defaults to `VK_SHADER_STAGE_COMPUTE_BIT`.
    /// @return `*this`, for chaining.
    /// @throws std::invalid_argument if `shaderStage` is not `VK_SHADER_STAGE_COMPUTE_BIT`.
    ComputePipelineBuilder& AddShaderModule(const VkShaderModule& shaderModule,
                                            VkShaderStageFlagBits shaderStage = VK_SHADER_STAGE_COMPUTE_BIT);

private:
    VkPipelineShaderStageCreateInfo m_shaderStageInfo = {};
};

/// Builder for a `VkRayTracingPipelineCreateInfoKHR`: shader stages with their shader groups, the
/// recursion depth and the pipeline layout.
///
/// The constructor sets `sType` and clears `pNext` and the base pipeline fields; the rest starts
/// zeroed, so the recursion depth is 0 and the layout is `VK_NULL_HANDLE` until their setters run.
/// `AddShaderModule` appends to stage and group lists the builder owns, and the create info's `pStages`
/// and `pGroups` point into them: the builder must outlive every use of the info `Build` returns.
/// Every stage this one-stage-per-call builder accepts gets a shader group: raygen, miss and callable
/// get a general group, closest-hit a triangles hit group. Any other stage, including any-hit and
/// intersection, is rejected by name rather than appended without a group.
class RayTracingPipelineBuilder : public InfoBuilder<VkRayTracingPipelineCreateInfoKHR>
{
public:
    /// Zeroes the create info, then sets its `sType` and clears `pNext` and the base pipeline fields.
    RayTracingPipelineBuilder()
    {
        m_info.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR;
        m_info.pNext = nullptr;
        m_info.basePipelineHandle = nullptr;
        m_info.basePipelineIndex = 0;
    }
    /// Adds one shader stage and its shader group.
    ///
    /// The stage uses the entry point `main` and goes to the end of the stage list. A raygen, miss or
    /// callable stage gets a general group; a closest-hit stage gets a triangles hit group with no
    /// any-hit or intersection shader. Every other stage kind is rejected by name: this builder adds one
    /// stage per call and does not build the multi-stage hit groups any-hit and intersection stages
    /// need, and has no group for a stage outside ray tracing.
    /// @param shaderModule Module for the stage; the caller owns it.
    /// @param shaderStage Stage the module implements.
    /// @return `*this`, for chaining.
    /// @throws std::runtime_error if `shaderStage` is not `VK_SHADER_STAGE_RAYGEN_BIT_KHR`,
    ///         `VK_SHADER_STAGE_MISS_BIT_KHR`, `VK_SHADER_STAGE_CALLABLE_BIT_KHR` or
    ///         `VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR`; the message names the rejected stage.
    RayTracingPipelineBuilder& AddShaderModule(const VkShaderModule& shaderModule, VkShaderStageFlagBits shaderStage);
    /// Sets the maximum ray recursion depth the pipeline is created with.
    /// @param nDepth Maximum recursion depth, written to `maxPipelineRayRecursionDepth`.
    /// @return `*this`, for chaining.
    RayTracingPipelineBuilder& SetMaxRecursionDepth(uint32_t nDepth)
    {
        m_info.maxPipelineRayRecursionDepth = nDepth;
        return *this;
    }
    /// Sets the pipeline layout the ray-tracing pipeline is created with.
    /// @param layout Layout the pipeline is created with; the caller owns it.
    /// @return `*this`, for chaining.
    RayTracingPipelineBuilder& SetPipelineLayout(VkPipelineLayout layout)
    {
        m_info.layout = layout;
        return *this;
    }

    /// Returns a copy of the shader stages added so far.
    /// @return The stage descriptions, in the order they were added.
    std::vector<VkPipelineShaderStageCreateInfo> GetShaderStageInfos() const { return m_vShaderStageInfos; }
    /// Returns a copy of the shader groups added so far.
    /// @return The group descriptions, in the order they were added.
    std::vector<VkRayTracingShaderGroupCreateInfoKHR> GetShaderGroupInfos() const { return m_vRTShaderGroupInfos; }

private:
    std::vector<VkPipelineShaderStageCreateInfo> m_vShaderStageInfos;
    std::vector<VkRayTracingShaderGroupCreateInfoKHR> m_vRTShaderGroupInfos;
};

/// Builder for a `VkViewport`: position, size and depth range.
///
/// The viewport starts at the origin, with zero width and height and a depth range of 0 to 1. No
/// in-tree caller: the graph builds its pipelines from `PSODesc` through `PipelineStateBuilder` and
/// the state builders it names.
class ViewportBuilder : public InfoBuilder<VkViewport>
{
public:
    /// Sets the viewport to the origin, zero size and a depth range of 0 to 1.
    ViewportBuilder()
    {
        m_info.x = 0.0;
        m_info.y = 0.0;
        m_info.width = 0.0;
        m_info.height = 0.0;
        m_info.minDepth = 0.0;
        m_info.maxDepth = 1.0;
    }
    /// Sets the viewport's position.
    /// @param x Horizontal offset of the viewport.
    /// @param y Vertical offset of the viewport.
    /// @return `*this`, for chaining.
    ViewportBuilder& setXY(float x, float y)
    {
        m_info.x = x;
        m_info.y = y;
        return *this;
    }
    /// Sets the viewport's width and height.
    /// @param w Width.
    /// @param h Height.
    /// @return `*this`, for chaining.
    ViewportBuilder& setWH(float w, float h)
    {
        m_info.width = w;
        m_info.height = h;
        return *this;
    }

    /// Sets the viewport's width and height from an extent.
    /// @param wh Extent whose `width` and `height` become the viewport's, converted to `float`.
    /// @return `*this`, for chaining.
    ViewportBuilder& setWH(VkExtent2D wh)
    {
        m_info.width = (float)wh.width;
        m_info.height = (float)wh.height;
        return *this;
    }

    /// Sets the viewport's depth range.
    /// @param minDepth Smallest depth value the viewport maps to.
    /// @param maxDepth Largest depth value the viewport maps to.
    /// @return `*this`, for chaining.
    ViewportBuilder& setMinMaxDepth(float minDepth, float maxDepth)
    {
        m_info.minDepth = minDepth;
        m_info.maxDepth = maxDepth;
        return *this;
    }
};

/// Builder for a `VkPipelineRasterizationStateCreateInfo` with fixed defaults and seven setters.
///
/// Defaults: depth clamp off, rasterizer discard off, `VK_POLYGON_MODE_FILL`, line width 1.0,
/// `VK_CULL_MODE_BACK_BIT`, `VK_FRONT_FACE_CLOCKWISE`, and depth bias off with all three factors 0.
/// `pNext` stays null.
class RasterizationStateCIBuilder : public InfoBuilder<VkPipelineRasterizationStateCreateInfo>
{
public:
    /// Sets `sType` and fills in the defaults above.
    RasterizationStateCIBuilder()
    {
        m_info.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        m_info.depthClampEnable = VK_FALSE;
        m_info.rasterizerDiscardEnable = VK_FALSE;
        m_info.polygonMode = VK_POLYGON_MODE_FILL;
        m_info.lineWidth = 1.0f;
        m_info.cullMode = VK_CULL_MODE_BACK_BIT;
        m_info.frontFace = VK_FRONT_FACE_CLOCKWISE;
        m_info.depthBiasEnable = VK_FALSE;
        m_info.depthBiasConstantFactor = 0.0f;  // Optional
        m_info.depthBiasClamp = 0.0f;           // Optional
        m_info.depthBiasSlopeFactor = 0.0f;     // Optional
    }
    /// Enables or disables depth clamping.
    /// @param isEnabled True to set `depthClampEnable`; false to clear it.
    /// @return `*this`, for chaining.
    RasterizationStateCIBuilder& SetDepthClampEnable(bool isEnabled)
    {
        m_info.depthClampEnable = isEnabled;
        return *this;
    }
    /// Sets the polygon fill mode.
    /// @param polygonMode Fill mode for polygons, such as `VK_POLYGON_MODE_FILL`.
    /// @return `*this`, for chaining.
    RasterizationStateCIBuilder& SetPolygonMode(VkPolygonMode polygonMode)
    {
        m_info.polygonMode = polygonMode;
        return *this;
    }

    /// Sets which winding counts as the front face.
    /// @param frontFace Front-face winding.
    /// @return `*this`, for chaining.
    RasterizationStateCIBuilder& SetFrontFace(VkFrontFace frontFace)
    {
        m_info.frontFace = frontFace;
        return *this;
    }
    /// Sets which faces are culled.
    /// @param uCullMode Face culling flags.
    /// @return `*this`, for chaining.
    RasterizationStateCIBuilder& SetCullMode(VkCullModeFlags uCullMode)
    {
        m_info.cullMode = uCullMode;
        return *this;
    }
    /// Enables or disables depth bias.
    /// @param isEnabled True to set `depthBiasEnable`; false to clear it.
    /// @return `*this`, for chaining.
    RasterizationStateCIBuilder& SetDepthBiasEnable(bool isEnabled)
    {
        m_info.depthBiasEnable = isEnabled;
        return *this;
    }
    /// Sets the constant depth-bias factor.
    /// @param factor Constant factor added to every fragment's depth.
    /// @return `*this`, for chaining.
    RasterizationStateCIBuilder& SetDepthBiasConstantFactor(float factor)
    {
        m_info.depthBiasConstantFactor = factor;
        return *this;
    }
    /// Sets the slope-scaled depth-bias factor.
    /// @param factor Factor multiplied by the fragment's depth slope.
    /// @return `*this`, for chaining.
    RasterizationStateCIBuilder& SetDepthBiasSlopeFactor(float factor)
    {
        m_info.depthBiasSlopeFactor = factor;
        return *this;
    }
};

/// Builder for a `VkPipelineMultisampleStateCreateInfo` with fixed defaults and three setters.
///
/// Defaults: one sample per pixel (`VK_SAMPLE_COUNT_1_BIT`), sample shading off with a minimum of 1.0,
/// a null sample mask, alpha-to-coverage off and alpha-to-one off. `pNext` stays null.
class MultisampleStateCIBuilder : public InfoBuilder<VkPipelineMultisampleStateCreateInfo>
{
public:
    /// Sets `sType` and fills in the defaults above.
    MultisampleStateCIBuilder()
    {
        m_info.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        m_info.sampleShadingEnable = VK_FALSE;
        m_info.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        m_info.minSampleShading = 1.0f;
        m_info.pSampleMask = nullptr;
        m_info.alphaToCoverageEnable = VK_FALSE;
        m_info.alphaToOneEnable = VK_FALSE;
    }
    /// Sets the number of samples per pixel.
    /// @param rasterizationSamples Sample-count bit the pipeline rasterizes with.
    /// @return `*this`, for chaining.
    MultisampleStateCIBuilder& SetRasterizationSamples(VkSampleCountFlagBits rasterizationSamples)
    {
        m_info.rasterizationSamples = rasterizationSamples;
        return *this;
    }
    /// Enables or disables sample shading.
    /// @param isEnabled True to set `sampleShadingEnable`; false to clear it.
    /// @return `*this`, for chaining.
    MultisampleStateCIBuilder& SetSampleShadingEnable(bool isEnabled)
    {
        m_info.sampleShadingEnable = isEnabled;
        return *this;
    }
    /// Sets the minimum fraction of sample shading.
    /// @param minSampleShading Minimum fraction, between 0.0 and 1.0.
    /// @return `*this`, for chaining.
    MultisampleStateCIBuilder& SetMinSampleShading(float minSampleShading)
    {
        m_info.minSampleShading = minSampleShading;
        return *this;
    }
};

/// Builder for a `VkPipelineColorBlendStateCreateInfo`: a list of per-attachment blend states.
///
/// Defaults: logic op off (`VK_LOGIC_OP_COPY`), no attachments and all four blend constants 0. The
/// attachment list is the builder's own storage and the create info's `pAttachments` points into it,
/// so the builder must outlive every use of the info `Build` returns.
class BlendStateCIBuilder : public InfoBuilder<VkPipelineColorBlendStateCreateInfo>
{
public:
    /// Sets `sType` and fills in the defaults above.
    BlendStateCIBuilder()
    {
        m_info.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        m_info.logicOpEnable = VK_FALSE;
        m_info.logicOp = VK_LOGIC_OP_COPY;  // Optional
        m_info.attachmentCount = 0;
        m_info.pAttachments = nullptr;
        m_info.blendConstants[0] = 0.0f;  // Optional
        m_info.blendConstants[1] = 0.0f;  // Optional
        m_info.blendConstants[2] = 0.0f;  // Optional
        m_info.blendConstants[3] = 0.0f;  // Optional
    }
    /// Sizes the attachment list to `numAttachments` entries.
    ///
    /// Entries the call adds get the default state for `bEnabled`; entries already present keep theirs.
    /// @param numAttachments Number of entries the list is sized to.
    /// @param bEnabled True to add entries that blend: color is source-alpha blended over the
    ///        destination and alpha comes from the source. False to add entries with blending off.
    ///        Both write all color components. Defaults to true.
    /// @return `*this`, for chaining.
    BlendStateCIBuilder& setAttachments(uint32_t numAttachments, bool bEnabled = true)
    {
        blendAttachmentStates.resize(numAttachments, getAttachmentBlendState(bEnabled));
        m_info.attachmentCount = numAttachments;
        m_info.pAttachments = blendAttachmentStates.data();
        return *this;
    }
    /// Appends one per-attachment blend state to the list.
    /// @param attachment Blend state for the next attachment, copied into the builder's list.
    /// @return `*this`, for chaining.
    BlendStateCIBuilder& AddAttachment(VkPipelineColorBlendAttachmentState attachment)

    {
        blendAttachmentStates.push_back(attachment);
        m_info.attachmentCount = static_cast<uint32_t>(blendAttachmentStates.size());
        m_info.pAttachments = blendAttachmentStates.data();
        return *this;
    }

private:
    static VkPipelineColorBlendAttachmentState getAttachmentBlendState(bool bEnabled)
    {
        VkPipelineColorBlendAttachmentState defaultBlendState = {};
        if (bEnabled)
        {
            defaultBlendState.blendEnable = VK_TRUE;
            defaultBlendState.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            defaultBlendState.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            defaultBlendState.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            defaultBlendState.colorBlendOp = VK_BLEND_OP_ADD;
            defaultBlendState.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            defaultBlendState.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            defaultBlendState.alphaBlendOp = VK_BLEND_OP_ADD;
        }
        else
        {
            defaultBlendState.blendEnable = VK_FALSE;
            defaultBlendState.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        }
        return defaultBlendState;
    }
    std::vector<VkPipelineColorBlendAttachmentState> blendAttachmentStates;
};

/// Builder for a `VkPipelineInputAssemblyStateCreateInfo`: primitive topology and primitive restart.
///
/// Defaults: `VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST` and primitive restart off. `pNext` stays null.
class InputAssemblyStateCIBuilder : public InfoBuilder<VkPipelineInputAssemblyStateCreateInfo>
{
public:
    /// Sets `sType` and fills in the defaults above.
    InputAssemblyStateCIBuilder()
    {
        m_info.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        m_info.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        m_info.primitiveRestartEnable = false;
    }
    /// Sets the primitive topology.
    /// @param topology Topology the vertex data forms.
    /// @return `*this`, for chaining.
    InputAssemblyStateCIBuilder& setTopology(VkPrimitiveTopology topology)
    {
        m_info.topology = topology;
        return *this;
    }
    /// Enables or disables primitive restart.
    /// @param isEnabled True to set `primitiveRestartEnable`; false to clear it.
    /// @return `*this`, for chaining.
    InputAssemblyStateCIBuilder& setPrimitiveRestartEnabled(bool isEnabled)
    {
        m_info.primitiveRestartEnable = isEnabled;
        return *this;
    }
};

/// Builder for a `VkPipelineDepthStencilStateCreateInfo` with fixed defaults and six depth/stencil setters.
///
/// Defaults: depth test and depth writes on with `VK_COMPARE_OP_LESS_OR_EQUAL`, depth bounds test off,
/// and the stencil test off with both stencil states zeroed. `pNext` stays null.
class DepthStencilCIBuilder : public InfoBuilder<VkPipelineDepthStencilStateCreateInfo>
{
public:
    /// Sets `sType` and fills in the defaults above.
    DepthStencilCIBuilder()
    {
        m_info.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        m_info.depthTestEnable = true;
        m_info.depthWriteEnable = true;
        m_info.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        // depth clamp?
        m_info.depthBoundsTestEnable = VK_FALSE;
        m_info.stencilTestEnable = VK_FALSE;
        m_info.front = {};
        m_info.back = {};
    }
    /// Enables or disables the depth test.
    /// @param isEnabled True to set `depthTestEnable`; false to clear it.
    /// @return `*this`, for chaining.
    DepthStencilCIBuilder& setDepthTestEnabled(bool isEnabled)
    {
        m_info.depthTestEnable = isEnabled;
        return *this;
    }
    /// Enables or disables depth writes.
    /// @param isEnabled True to set `depthWriteEnable`; false to clear it.
    /// @return `*this`, for chaining.
    DepthStencilCIBuilder& setDepthWriteEnabled(bool isEnabled)
    {
        m_info.depthWriteEnable = isEnabled;
        return *this;
    }
    /// Sets the depth comparison operation.
    /// @param compareOp Operation a fragment's depth is tested with.
    /// @return `*this`, for chaining.
    DepthStencilCIBuilder& setDepthCompareOp(VkCompareOp compareOp)
    {
        m_info.depthCompareOp = compareOp;
        return *this;
    }
    /// Enables or disables the stencil test.
    /// @param isEnabled True to set `stencilTestEnable`; false to clear it.
    /// @return `*this`, for chaining.
    DepthStencilCIBuilder& setStencilTestEnabled(bool isEnabled)
    {
        m_info.stencilTestEnable = isEnabled;
        return *this;
    }
    /// Sets the front-face stencil operations, compare operation and masks.
    /// @param stencil Front-face stencil state.
    /// @return `*this`, for chaining.
    DepthStencilCIBuilder& setFrontStencil(const VkStencilOpState& stencil)
    {
        m_info.front = stencil;
        return *this;
    }
    /// Sets the back-face stencil operations, compare operation and masks.
    /// @param stencil Back-face stencil state.
    /// @return `*this`, for chaining.
    DepthStencilCIBuilder& setBackStencil(const VkStencilOpState& stencil)
    {
        m_info.back = stencil;
        return *this;
    }
};

/// Builder for a `VkRenderPassBeginInfo`: render pass, framebuffer, render area and clear values.
///
/// The constructor sets `sType`; every other field starts zeroed, so the render pass and the
/// framebuffer are null handles and there are no clear values. No in-tree caller: the graph builds
/// its pipelines from `PSODesc` through `PipelineStateBuilder` and the state builders it names.
class RenderPassBeginInfoBuilder : public InfoBuilder<VkRenderPassBeginInfo>
{
public:
    /// Sets the create info's `sType` and leaves every other field zeroed.
    RenderPassBeginInfoBuilder() { m_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO; }
    /// Sets the render pass to begin.
    /// @param renderPass Render pass to begin.
    /// @return `*this`, for chaining.
    RenderPassBeginInfoBuilder& setRenderPass(VkRenderPass renderPass)
    {
        m_info.renderPass = renderPass;
        return *this;
    }
    /// Sets the render area.
    /// @param renderArea Render area, as offset and extent.
    /// @return `*this`, for chaining.
    RenderPassBeginInfoBuilder& setRenderArea(VkRect2D renderArea)
    {
        m_info.renderArea = renderArea;
        return *this;
    }
    /// Sets the render area from an extent, at offset (0, 0).
    /// @param WH Extent of the render area; the offset becomes (0, 0).
    /// @return `*this`, for chaining.
    RenderPassBeginInfoBuilder& setRenderArea(VkExtent2D WH)
    {
        m_info.renderArea.offset.x = 0;
        m_info.renderArea.offset.y = 0;
        m_info.renderArea.extent = WH;
        return *this;
    }
    /// Sets the clear values from the caller's vector without copying it.
    /// @param values Clear values, in attachment order. The info keeps a pointer to the vector's data,
    ///        so the vector must outlive every use of the info `Build` returns.
    /// @return `*this`, for chaining.
    RenderPassBeginInfoBuilder& setClearValues(const std::vector<VkClearValue>& values)
    {
        m_info.clearValueCount = static_cast<uint32_t>(values.size());
        m_info.pClearValues = values.data();
        return *this;
    }
    /// Sets the framebuffer to render into.
    /// @param fb Framebuffer to begin the render pass in.
    /// @return `*this`, for chaining.
    RenderPassBeginInfoBuilder& setFramebuffer(VkFramebuffer fb)
    {
        m_info.framebuffer = fb;
        return *this;
    }
};

/// Creates a shader module from SPIR-V code on an explicitly supplied device.
///
/// The owning device is a parameter rather than a lookup: `muyo_device` can be used by a client that
/// constructs its own `VkRenderDevice`, independent of any other device in the process (#276).
/// @param device Device that creates and owns the module.
/// @param code SPIR-V bytecode. `codeSize` must be a multiple of 4.
/// @return The created module; the caller destroys it with `vkDestroyShaderModule` on the same device.
/// @note Aborts via `VK_ASSERT` if `vkCreateShaderModule` returns a result other than `VK_SUCCESS`.
VkShaderModule CreateShaderModule(VkDevice device, const std::vector<char>& code);
/// Reads a SPIR-V file into a byte vector; the legacy counterpart of `ReadSpirvFile`.
///
/// Opens the file in binary mode and returns its whole content as `char`s. The size comes from
/// `tellg()`, and neither a size that is not a multiple of four nor a failed read is reported. No
/// caller in this repository.
/// @param fileName Path to a `.spv` file.
/// @return The file's bytes, in stored order.
/// @throws std::runtime_error if the file cannot be opened; the message names the path.
/// @see ReadSpirvFile
std::vector<char> ReadSpv(const std::string& fileName);

}  // namespace Muyo
