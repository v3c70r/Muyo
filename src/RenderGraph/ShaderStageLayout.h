#pragma once
// Internal to muyo_rg: implementation detail, not part of the public surface. See docs/RenderGraph.md.
//
// Derives a graphics node's shader stage layout from the reflected entry points of its loaded shaders.
// The node's shader list is just names; the stage each module implements is a property of the SPIR-V,
// not a position in that list. This is where that property is read and checked before the pipeline is
// compiled, so a malformed layout fails at the declaration instead of at vkCreateGraphicsPipelines.
#include <vulkan/vulkan.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "PSODesc.h"
#include "ShaderReflection.h"

namespace Muyo::RenderGraph
{
/// One graphics pipeline stage derived from a shader module's reflection.
struct DerivedShaderStage
{
    VkShaderStageFlagBits stage;  ///< Stage the module implements.
    uint32_t moduleIndex;         ///< Index of the module in the node's declared `shaderNames` list.
};

/// Derive and validate a graphics node's shader stage layout from its shaders' reflections.
///
/// Each module must declare an entry point named `main` (the entry point every graph pipeline uses). The
/// stage sets `ValidateGraphicsShaderStages` accepts are the only ones returned, in canonical pipeline
/// order: vertex + fragment, mesh + fragment, or task + mesh + fragment.
/// @param reflections One reflection per declared shader, in declaration order.
/// @param shaderNames Shader names in the same order as `reflections`, used in error messages.
/// @param nodeName Node name prefixed to error messages.
/// @return The stages, each paired with the index of the module that implements it, in canonical order.
/// @throws std::runtime_error if the lists differ in length, a module has no `main` entry point or names
///         `main` for more than one stage, or the stage set is not a supported graphics layout.
inline std::vector<DerivedShaderStage> DeriveGraphicsShaderStages(const std::vector<ShaderReflection>& reflections,
                                                                  const std::vector<std::string>& shaderNames,
                                                                  std::string_view nodeName)
{
    if (reflections.size() != shaderNames.size())
    {
        throw std::runtime_error("Node '" + std::string(nodeName) + "': shader stage derivation got " +
                                 std::to_string(reflections.size()) + " reflection(s) for " +
                                 std::to_string(shaderNames.size()) + " shader name(s).");
    }

    std::vector<VkShaderStageFlagBits> stages;
    stages.reserve(reflections.size());
    for (size_t i = 0; i < reflections.size(); ++i)
    {
        const ShaderReflection& reflection = reflections[i];
        bool bFoundMain = false;
        VkShaderStageFlagBits mainStage = VK_SHADER_STAGE_VERTEX_BIT;
        for (const ShaderReflection::EntryPoint& entryPoint : reflection.entryPoints)
        {
            if (entryPoint.name != "main") continue;
            if (bFoundMain && entryPoint.stage != mainStage)
            {
                throw std::runtime_error("Node '" + std::string(nodeName) + "': shader '" + shaderNames[i] +
                                         "' declares entry point 'main' for more than one stage; one module per "
                                         "graphics stage is required.");
            }
            bFoundMain = true;
            mainStage = entryPoint.stage;
        }
        if (!bFoundMain)
        {
            throw std::runtime_error("Node '" + std::string(nodeName) + "': shader '" + shaderNames[i] +
                                     "' declares no entry point named 'main'; graph graphics pipelines use 'main'.");
        }
        stages.push_back(mainStage);
    }

    ValidateGraphicsShaderStages(stages, nodeName);

    const auto moduleOf = [&stages](VkShaderStageFlagBits stage) -> uint32_t
    {
        for (size_t i = 0; i < stages.size(); ++i)
        {
            if (stages[i] == stage) return static_cast<uint32_t>(i);
        }
        return UINT32_MAX;
    };

    std::vector<DerivedShaderStage> layout;
    layout.reserve(stages.size());
    if (moduleOf(VK_SHADER_STAGE_VERTEX_BIT) != UINT32_MAX)
    {
        layout.push_back(DerivedShaderStage{VK_SHADER_STAGE_VERTEX_BIT, moduleOf(VK_SHADER_STAGE_VERTEX_BIT)});
        layout.push_back(DerivedShaderStage{VK_SHADER_STAGE_FRAGMENT_BIT, moduleOf(VK_SHADER_STAGE_FRAGMENT_BIT)});
        return layout;
    }
    if (moduleOf(VK_SHADER_STAGE_TASK_BIT_EXT) != UINT32_MAX)
    {
        layout.push_back(DerivedShaderStage{VK_SHADER_STAGE_TASK_BIT_EXT, moduleOf(VK_SHADER_STAGE_TASK_BIT_EXT)});
    }
    layout.push_back(DerivedShaderStage{VK_SHADER_STAGE_MESH_BIT_EXT, moduleOf(VK_SHADER_STAGE_MESH_BIT_EXT)});
    layout.push_back(DerivedShaderStage{VK_SHADER_STAGE_FRAGMENT_BIT, moduleOf(VK_SHADER_STAGE_FRAGMENT_BIT)});
    return layout;
}
}  // namespace Muyo::RenderGraph
