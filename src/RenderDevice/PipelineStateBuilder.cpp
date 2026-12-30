#include "PipelineStateBuilder.h"

#include <vulkan/vulkan_core.h>

#include <array>
#include <stdexcept>
#include <string>

#include "Debug.h"

namespace Muyo
{
namespace
{
struct NamedShaderStage
{
    VkShaderStageFlagBits stage;
    const char* name;
};

/// @param shaderStage Stage value to name in an error message.
/// @return The stage's Vulkan name or names, or its numeric value when no known bit is set.
std::string NameOfShaderStage(VkShaderStageFlagBits shaderStage)
{
    constexpr std::array<NamedShaderStage, 16> kNames{{
        {VK_SHADER_STAGE_VERTEX_BIT, "vertex"},
        {VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, "tessellation-control"},
        {VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, "tessellation-evaluation"},
        {VK_SHADER_STAGE_GEOMETRY_BIT, "geometry"},
        {VK_SHADER_STAGE_FRAGMENT_BIT, "fragment"},
        {VK_SHADER_STAGE_COMPUTE_BIT, "compute"},
        {VK_SHADER_STAGE_TASK_BIT_EXT, "task"},
        {VK_SHADER_STAGE_MESH_BIT_EXT, "mesh"},
        {VK_SHADER_STAGE_RAYGEN_BIT_KHR, "raygen"},
        {VK_SHADER_STAGE_ANY_HIT_BIT_KHR, "any-hit"},
        {VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, "closest-hit"},
        {VK_SHADER_STAGE_MISS_BIT_KHR, "miss"},
        {VK_SHADER_STAGE_INTERSECTION_BIT_KHR, "intersection"},
        {VK_SHADER_STAGE_CALLABLE_BIT_KHR, "callable"},
        {VK_SHADER_STAGE_SUBPASS_SHADING_BIT_HUAWEI, "subpass-shading"},
        {VK_SHADER_STAGE_CLUSTER_CULLING_BIT_HUAWEI, "cluster-culling"},
    }};
    const VkShaderStageFlags bits = static_cast<VkShaderStageFlags>(shaderStage);
    std::string name;
    for (const NamedShaderStage& entry : kNames)
    {
        if ((bits & static_cast<VkShaderStageFlags>(entry.stage)) == 0) continue;
        if (!name.empty()) name += "|";
        name += entry.name;
    }
    if (!name.empty()) return name;
    return "value " + std::to_string(static_cast<uint32_t>(shaderStage));
}

struct GroupedRayTracingStage
{
    VkShaderStageFlagBits stage;
    VkRayTracingShaderGroupTypeKHR groupType;
};

/// The ray-tracing stages this builder can turn into a shader group on their own. Any other stage is
/// rejected by name, so a stage that is appended is always referenced by a group.
constexpr std::array<GroupedRayTracingStage, 4> kGroupedRayTracingStages{{
    {VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR},
    {VK_SHADER_STAGE_MISS_BIT_KHR, VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR},
    {VK_SHADER_STAGE_CALLABLE_BIT_KHR, VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR},
    {VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR, VK_RAY_TRACING_SHADER_GROUP_TYPE_TRIANGLES_HIT_GROUP_KHR},
}};

/// @param stages Pipeline shader stages.
/// @return True when any stage is a mesh or task stage (`VK_EXT_mesh_shader`).
bool UsesMeshShaderStage(const std::vector<VkPipelineShaderStageCreateInfo>& stages)
{
    for (const VkPipelineShaderStageCreateInfo& stage : stages)
    {
        if (stage.stage == VK_SHADER_STAGE_MESH_BIT_EXT || stage.stage == VK_SHADER_STAGE_TASK_BIT_EXT) return true;
    }
    return false;
}
}  // namespace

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
    constexpr std::array<VkShaderStageFlagBits, 2> kStages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    return setShaderStages(shaderModules, kStages, pSpecializationInfo);
}

PipelineStateBuilder& PipelineStateBuilder::setShaderStages(const std::vector<VkShaderModule>& shaderModules,
                                                            std::span<const VkShaderStageFlagBits> shaderStages,
                                                            const VkSpecializationInfo* pSpecializationInfo)
{
    if (shaderStages.empty() || shaderModules.size() != shaderStages.size())
    {
        throw std::invalid_argument(
            "PipelineStateBuilder::setShaderStages expects one shader module per stage, but got " +
            std::to_string(shaderModules.size()) + " module(s) and " + std::to_string(shaderStages.size()) +
            " stage(s).");
    }

    m_vShaderStageInfos.clear();
    m_vShaderStageInfos.reserve(shaderModules.size());
    for (size_t i = 0; i < shaderModules.size(); ++i)
    {
        VkPipelineShaderStageCreateInfo stageInfo = {};
        stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stageInfo.stage = shaderStages[i];
        stageInfo.module = shaderModules[i];
        stageInfo.pName = "main";
        stageInfo.pSpecializationInfo = pSpecializationInfo;
        m_vShaderStageInfos.push_back(stageInfo);
    }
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
    if (m_vShaderStageInfos.empty())
    {
        throw std::runtime_error(
            "PipelineStateBuilder::Build: no shader stage was set; call SetShaderModule or "
            "setShaderModules before Build().");
    }
    if (!m_bDescriptorHeap && m_pipelineLayout == VK_NULL_HANDLE)
    {
        throw std::runtime_error(
            "PipelineStateBuilder::Build: neither a pipeline layout nor the descriptor-heap "
            "flag was set; call setPipelineLayout() or setDescriptorHeap() before Build().");
    }
    if (UsesMeshShaderStage(m_vShaderStageInfos) && (m_vertexInputInfo.has_value() || m_inputAssemblyInfo.has_value()))
    {
        throw std::runtime_error(
            "PipelineStateBuilder::Build: a pipeline with a mesh shader stage has no vertex input or input "
            "assembly; omit setVertexInput()/setVertextInfo() and setAssembly().");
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

    // Chain the VK_EXT_sample_locations state when one was set; it is independent of the rendering info and
    // the descriptor-heap flags above, so it goes on top of whatever pNext they produced. The chain links
    // through a copy of the member: writing this call's pNext into m_sampleLocationsState would keep a
    // pointer to a local (heapFlags above) alive in the builder, and the next Build would chain from that
    // dangling address.
    if (m_sampleLocationsState.sType == VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT)
    {
        VkPipelineSampleLocationsStateCreateInfoEXT sampleLocationsState = m_sampleLocationsState;
        sampleLocationsState.pNext = pipelineInfo.pNext;
        pipelineInfo.pNext = &sampleLocationsState;
    }

    pipelineInfo.basePipelineHandle = VK_NULL_HANDLE;
    pipelineInfo.basePipelineIndex = -1;

    VK_ASSERT(vkCreateGraphicsPipelines(device, pipelineCache, 1, &pipelineInfo, nullptr, &res));
    return res;
}
RayTracingPipelineBuilder& RayTracingPipelineBuilder::AddShaderModule(const VkShaderModule& shaderModule,
                                                                      VkShaderStageFlagBits shaderStage)
{
    // Every stage this builder accepts gets a group. Any other stage is rejected by name rather than
    // appended where no group references it; this table is the complete accepted set, so a new Vulkan
    // stage defaults to rejection instead of silently joining an ungrouped list.
    const GroupedRayTracingStage* pGroupedStage = nullptr;
    for (const GroupedRayTracingStage& entry : kGroupedRayTracingStages)
    {
        if (entry.stage == shaderStage)
        {
            pGroupedStage = &entry;
            break;
        }
    }
    if (pGroupedStage == nullptr)
    {
        throw std::runtime_error("RayTracingPipelineBuilder::AddShaderModule: shader stage " +
                                 NameOfShaderStage(shaderStage) +
                                 " is not supported; this builder groups raygen, miss and callable as general "
                                 "groups and closest-hit as a triangles hit group, and does not build the "
                                 "multi-stage hit groups any-hit or intersection stages need.");
    }

    VkPipelineShaderStageCreateInfo shaderStageInfo = {};
    shaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shaderStageInfo.stage = shaderStage;
    shaderStageInfo.module = shaderModule;
    shaderStageInfo.pName = "main";

    // A group's shader index is an index into the stage list, so use the index this stage is about to
    // occupy. Every accepted stage gets a group, so the count would agree today; the stage list is the
    // meaning of the field, and using it keeps that true if a grouped stage is ever added differently.
    const uint32_t stageIndex = (uint32_t)m_vShaderStageInfos.size();

    m_vShaderStageInfos.push_back(shaderStageInfo);

    VkRayTracingShaderGroupCreateInfoKHR info = {};
    info.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR;
    info.pNext = nullptr;
    info.type = pGroupedStage->groupType;
    info.generalShader = VK_SHADER_UNUSED_KHR;
    info.closestHitShader = VK_SHADER_UNUSED_KHR;
    info.anyHitShader = VK_SHADER_UNUSED_KHR;
    info.intersectionShader = VK_SHADER_UNUSED_KHR;
    info.pShaderGroupCaptureReplayHandle = nullptr;
    if (pGroupedStage->groupType == VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR)
    {
        info.generalShader = stageIndex;
    }
    else
    {
        info.closestHitShader = stageIndex;
    }
    m_vRTShaderGroupInfos.push_back(info);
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
