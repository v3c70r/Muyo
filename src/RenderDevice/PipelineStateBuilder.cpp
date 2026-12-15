#include "PipelineStateBuilder.h"

#include <vulkan/vulkan_core.h>

#include <array>
#include <stdexcept>
#include <string>

#include "Debug.h"

namespace Muyo
{

PipelineStateBuilder& PipelineStateBuilder::SetShaderModule(VkShaderModule shaderModule,
                                                            VkShaderStageFlagBits shaderStageBit)
{
    VkPipelineShaderStageCreateInfo shaderStageInfo = {};
    shaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shaderStageInfo.stage = shaderStageBit;
    shaderStageInfo.module = shaderModule;
    shaderStageInfo.pName = "main";

    m_vShaderStageInfos.push_back(shaderStageInfo);

    return *this;
}

PipelineStateBuilder& PipelineStateBuilder::setShaderModules(const std::vector<VkShaderModule>& shaderModules,
                                                             const VkSpecializationInfo* pSpecializationInfo)
{
    if (shaderModules.size() != 2)
    {
        throw std::invalid_argument(
            "PipelineStateBuilder::setShaderModules expects exactly 2 shader modules "
            "(vertex then fragment), but got " +
            std::to_string(shaderModules.size()) + ".");
    }
    m_vShaderStageInfos.reserve(shaderModules.size());

    VkPipelineShaderStageCreateInfo vertShaderStageInfo = {};
    vertShaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    vertShaderStageInfo.stage = VK_SHADER_STAGE_VERTEX_BIT;
    vertShaderStageInfo.module = shaderModules[0];
    vertShaderStageInfo.pName = "main";
    vertShaderStageInfo.pSpecializationInfo = pSpecializationInfo;

    VkPipelineShaderStageCreateInfo fragShaderStageInfo = {};
    fragShaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    fragShaderStageInfo.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    fragShaderStageInfo.module = shaderModules[1];
    fragShaderStageInfo.pName = "main";
    fragShaderStageInfo.pSpecializationInfo = pSpecializationInfo;

    m_vShaderStageInfos = {vertShaderStageInfo, fragShaderStageInfo};
    return *this;
}

PipelineStateBuilder& PipelineStateBuilder::setVertextInfo(
    const std::vector<VkVertexInputBindingDescription>& bindingDescriptions,
    const std::vector<VkVertexInputAttributeDescription>& attribDescriptions)
{
    VkPipelineVertexInputStateCreateInfo vertexInputInfo{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                         nullptr,
                                                         0,
                                                         static_cast<uint32_t>(bindingDescriptions.size()),
                                                         bindingDescriptions.data(),
                                                         static_cast<uint32_t>(attribDescriptions.size()),
                                                         attribDescriptions.data()

    };
    m_vertexInputInfo = vertexInputInfo;

    return *this;
}

PipelineStateBuilder& PipelineStateBuilder::setViewport(const VkViewport& viewport, const VkRect2D& scissor)
{
    m_viewPortState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    m_viewPortState.viewportCount = 1;
    m_viewPortState.pViewports = &viewport;
    m_viewPortState.scissorCount = 1;
    m_viewPortState.pScissors = &scissor;

    return *this;
}

VkPipeline PipelineStateBuilder::Build(VkDevice device, VkPipelineCache pipelineCache)
{
    if (!m_bDescriptorHeap && m_pipelineLayout == VK_NULL_HANDLE)
    {
        throw std::runtime_error(
            "PipelineStateBuilder::Build: neither a pipeline layout nor the descriptor-heap "
            "flag was set; call setPipelineLayout() or setDescriptorHeap() before Build().");
    }

    VkPipeline res = VK_NULL_HANDLE;
    VkGraphicsPipelineCreateInfo pipelineInfo = {};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.stageCount = static_cast<uint32_t>(m_vShaderStageInfos.size());
    pipelineInfo.pStages = m_vShaderStageInfos.data();

    pipelineInfo.pVertexInputState = m_vertexInputInfo.has_value() ? &m_vertexInputInfo.value() : nullptr;

    pipelineInfo.pInputAssemblyState = m_inputAssemblyInfo.has_value() ? &m_inputAssemblyInfo.value() : nullptr;

    // dynamic viewport and scissor
    if (m_viewPortState.sType != VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO)
    {
        m_viewPortState = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
            .viewportCount = 1,
            .pViewports = nullptr,  // ignored
            .scissorCount = 1,
            .pScissors = nullptr  // ignored
        };
    }

    pipelineInfo.pViewportState = &m_viewPortState;

    pipelineInfo.pRasterizationState = &m_rasterizerInfo;

    pipelineInfo.pMultisampleState = &m_multisamplingInfo;

    pipelineInfo.pDepthStencilState = &m_depthStencilInfo;

    pipelineInfo.pColorBlendState = &m_colorBlendStateInfo;

    pipelineInfo.pDynamicState = &m_dynamicStatesInfo;

    pipelineInfo.layout = m_bDescriptorHeap ? VK_NULL_HANDLE : m_pipelineLayout;

    VkPipelineCreateFlags2CreateInfo heapFlags{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
    if (m_bDescriptorHeap)
    {
        heapFlags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
        heapFlags.pNext =
            mRenderingInfo.sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO ? &mRenderingInfo : nullptr;
        pipelineInfo.pNext = &heapFlags;
        pipelineInfo.renderPass = mRenderPass;
    }
    else if (mRenderingInfo.sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
    {
        pipelineInfo.pNext = &mRenderingInfo;
        pipelineInfo.renderPass = mRenderPass;
    }
    else
    {
        pipelineInfo.renderPass = mRenderPass;
    }
    pipelineInfo.subpass = mSubpassIndex;

    pipelineInfo.basePipelineHandle = VK_NULL_HANDLE;
    pipelineInfo.basePipelineIndex = -1;

    VK_ASSERT(vkCreateGraphicsPipelines(device, pipelineCache, 1, &pipelineInfo, nullptr, &res));
    return res;
}
// Helper function
ComputePipelineBuilder& ComputePipelineBuilder::AddShaderModule(const VkShaderModule& shaderModule,
                                                                VkShaderStageFlagBits shaderStage)
{
    // only a single stage for compute pipeline
    if (shaderStage != VK_SHADER_STAGE_COMPUTE_BIT)
    {
        throw std::invalid_argument(
            "ComputePipelineBuilder::AddShaderModule expects VK_SHADER_STAGE_COMPUTE_BIT, "
            "but got stage value " +
            std::to_string(static_cast<int>(shaderStage)) + ".");
    }

    m_shaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    m_shaderStageInfo.stage = shaderStage;
    m_shaderStageInfo.module = shaderModule;
    m_shaderStageInfo.pName = "main";
    m_info.stage = m_shaderStageInfo;

    return *this;
}
RayTracingPipelineBuilder& RayTracingPipelineBuilder::AddShaderModule(const VkShaderModule& shaderModule,
                                                                      VkShaderStageFlagBits shaderStage)
{
    // An any-hit or intersection stage is only valid as part of a hit group. This builder adds one stage
    // per call and cannot form a group over several stages, so it rejects the stage by name instead of
    // listing a stage that no group references.
    if ((shaderStage & (VK_SHADER_STAGE_ANY_HIT_BIT_KHR | VK_SHADER_STAGE_INTERSECTION_BIT_KHR)) != 0)
    {
        const char* stageName = (shaderStage & VK_SHADER_STAGE_ANY_HIT_BIT_KHR) != 0 ? "any-hit" : "intersection";
        throw std::runtime_error(std::string("RayTracingPipelineBuilder::AddShaderModule: ") + stageName +
                                 " shaders are not supported; they must be added as part of a hit group, "
                                 "which this one-stage-per-call builder does not build.");
    }

    VkPipelineShaderStageCreateInfo shaderStageInfo = {};
    shaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shaderStageInfo.stage = shaderStage;
    shaderStageInfo.module = shaderModule;
    shaderStageInfo.pName = "main";

    // A group's shader index is an index into the stage list. It must be the index this stage is about to
    // occupy, not the number of groups added so far: the two diverge as soon as a stage gets no group.
    const uint32_t stageIndex = (uint32_t)m_vShaderStageInfos.size();

    m_vShaderStageInfos.push_back(shaderStageInfo);

    // Add to ray tracing shader group if it's a ray tracing shader
    if (shaderStage &
        (VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR))
    {
        VkRayTracingShaderGroupCreateInfoKHR info = {};
        info.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
        info.pNext = nullptr;
        info.generalShader = VK_SHADER_UNUSED_KHR;
        info.closestHitShader = VK_SHADER_UNUSED_KHR;
        info.anyHitShader = VK_SHADER_UNUSED_KHR;
        info.intersectionShader = VK_SHADER_UNUSED_KHR;
        info.pShaderGroupCaptureReplayHandle = nullptr;
        if (shaderStage & (VK_SHADER_STAGE_RAYGEN_BIT_KHR | VK_SHADER_STAGE_MISS_BIT_KHR))
        {
            info.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR;
            info.generalShader = stageIndex;
        }
        else
        {
            info.type = VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR;
            info.closestHitShader = stageIndex;
        }
        m_vRTShaderGroupInfos.push_back(info);
    }
    // Update related fields
    m_info.pGroups = m_vRTShaderGroupInfos.data();
    m_info.groupCount = (uint32_t)m_vRTShaderGroupInfos.size();
    m_info.pStages = m_vShaderStageInfos.data();
    m_info.stageCount = (uint32_t)m_vShaderStageInfos.size();
    return *this;
}

VkShaderModule CreateShaderModule(VkDevice device, const std::vector<char>& code)
{
    VkShaderModuleCreateInfo createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    createInfo.codeSize = code.size();
    createInfo.pCode = reinterpret_cast<const uint32_t*>(code.data());
    VkShaderModule shdrModule;
    VK_ASSERT(vkCreateShaderModule(device, &createInfo, nullptr, &shdrModule));
    return shdrModule;
}

std::vector<char> ReadSpv(const std::string& fileName)
{
    std::ifstream file(fileName, std::ios::ate | std::ios::binary);
    // Not an assert: under NDEBUG a missing file fell through to tellg() == -1, so fileSize became
    // SIZE_MAX and the failure surfaced as std::bad_alloc from the vector below - loud, but naming
    // nothing. The graph has its own ReadSpirvFile (ShaderReflectionFetcher.h) that throws "Failed to open
    // file"; this is the legacy copy the non-graph passes still use.
    if (!file.is_open())
    {
        FatalError("could not open SPIR-V file: " + fileName);
    }
    size_t fileSize = (size_t)file.tellg();
    std::vector<char> buffer(fileSize);

    file.seekg(0);
    file.read(buffer.data(), fileSize);
    file.close();

    return buffer;
}

}  // namespace Muyo
