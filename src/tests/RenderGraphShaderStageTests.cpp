// Device-free mesh-shader pipeline coverage (#397 M1).
//
// The stage layout of a graphics node is derived from its shaders' reflection, so the selection rules,
// the malformed-set rejections, the mesh-aware PSODesc conversion and the pipeline-cache key are all
// testable without a device. The device case that builds and executes the mesh + fragment pipeline is
// `RenderGraphMeshPipelineTests.cpp` in `rg_tests`.

#include <vulkan/vulkan.h>

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

#include "DepthClearTestShaders.h"
#include "MeshTestShaders.h"
#include "PSODesc.h"
#include "PipelineKey.h"
#include "PipelineStateBuilder.h"
#include "RenderGraphBuilder.h"
#include "ShaderReflectionFetcher.h"
#include "ShaderStageLayout.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using Catch::Matchers::ContainsSubstring;

template <size_t N>
std::vector<uint32_t> WordsOf(const uint32_t (&words)[N])
{
    return {words, words + N};
}

ShaderReflection ReflectionWithEntry(VkShaderStageFlagBits stage, const std::string& name = "main")
{
    ShaderReflection reflection;
    reflection.entryPoints.push_back(ShaderReflection::EntryPoint{.name = name, .stage = stage});
    return reflection;
}

std::vector<DerivedShaderStage> Derive(std::initializer_list<ShaderReflection> reflections,
                                       std::initializer_list<std::string> names, const std::string& nodeName)
{
    return DeriveGraphicsShaderStages(std::vector<ShaderReflection>(reflections), std::vector<std::string>(names),
                                      nodeName);
}

std::vector<VkShaderStageFlagBits> StagesOf(const std::vector<DerivedShaderStage>& layout)
{
    std::vector<VkShaderStageFlagBits> stages;
    for (const DerivedShaderStage& stage : layout) stages.push_back(stage.stage);
    return stages;
}

PSODesc MeshPso()
{
    PSODesc desc{};
    desc.blendState.attachmentCount = 1;
    return desc;
}

VkPipelineRenderingCreateInfo OneColorRenderingInfo()
{
    VkPipelineRenderingCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    info.colorAttachmentCount = 1;
    return info;
}
}  // namespace

TEST_CASE("Shader stages: the three graphics layouts are accepted and malformed sets are named",
          "[ShaderStages][DeviceFree]")
{
    const std::array<std::vector<VkShaderStageFlagBits>, 3> allowed{
        std::vector<VkShaderStageFlagBits>{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT},
        std::vector<VkShaderStageFlagBits>{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT},
        std::vector<VkShaderStageFlagBits>{VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT,
                                           VK_SHADER_STAGE_FRAGMENT_BIT},
    };
    for (const auto& layout : allowed) CHECK_NOTHROW(ValidateGraphicsShaderStages(layout, "AllowedNode"));

    // Order is not part of the layout: the same set declared fragment-first is still valid.
    const std::array<VkShaderStageFlagBits, 2> reversed{VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_VERTEX_BIT};
    CHECK_NOTHROW(ValidateGraphicsShaderStages(reversed, "ReversedNode"));

    CHECK_THROWS_WITH(ValidateGraphicsShaderStages(std::array<VkShaderStageFlagBits, 0>{}, "EmptyNode"),
                      ContainsSubstring("EmptyNode") && ContainsSubstring("no shader stages"));

    // Duplicate stages: two fragments, or the same mesh stage twice.
    const std::array<VkShaderStageFlagBits, 2> duplicateFragment{VK_SHADER_STAGE_FRAGMENT_BIT,
                                                                 VK_SHADER_STAGE_FRAGMENT_BIT};
    CHECK_THROWS_WITH(ValidateGraphicsShaderStages(duplicateFragment, "DuplicateFragmentNode"),
                      ContainsSubstring("DuplicateFragmentNode") && ContainsSubstring("fragment") &&
                          ContainsSubstring("more than once"));
    const std::array<VkShaderStageFlagBits, 3> duplicateMesh{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT,
                                                             VK_SHADER_STAGE_FRAGMENT_BIT};
    CHECK_THROWS_WITH(ValidateGraphicsShaderStages(duplicateMesh, "DuplicateMeshNode"),
                      ContainsSubstring("mesh") && ContainsSubstring("more than once"));

    // A vertex stage mixed with a mesh or task stage.
    const std::array<VkShaderStageFlagBits, 3> mixedVertexMesh{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_MESH_BIT_EXT,
                                                               VK_SHADER_STAGE_FRAGMENT_BIT};
    CHECK_THROWS_WITH(ValidateGraphicsShaderStages(mixedVertexMesh, "MixedNode"),
                      ContainsSubstring("MixedNode") && ContainsSubstring("mixes vertex and mesh"));
    const std::array<VkShaderStageFlagBits, 3> mixedVertexTask{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TASK_BIT_EXT,
                                                               VK_SHADER_STAGE_FRAGMENT_BIT};
    CHECK_THROWS_WITH(ValidateGraphicsShaderStages(mixedVertexTask, "MixedTaskNode"),
                      ContainsSubstring("mixes vertex and mesh"));

    // A task stage in a 2-stage set is a task without its mesh stage, not an accepted layout.
    const std::array<VkShaderStageFlagBits, 2> taskFragment{VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
    CHECK_THROWS_WITH(
        ValidateGraphicsShaderStages(taskFragment, "TaskWithoutMeshNode"),
        ContainsSubstring("TaskWithoutMeshNode") && ContainsSubstring("task shader stage without a mesh stage"));
    const std::array<VkShaderStageFlagBits, 2> taskMesh{VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT};
    CHECK_THROWS_WITH(ValidateGraphicsShaderStages(taskMesh, "TaskMeshNoFragNode"),
                      ContainsSubstring("declares no fragment shader stage"));

    // Missing fragment: vertex alone or mesh alone.
    const std::array<VkShaderStageFlagBits, 1> meshOnly{VK_SHADER_STAGE_MESH_BIT_EXT};
    CHECK_THROWS_WITH(ValidateGraphicsShaderStages(meshOnly, "MeshOnlyNode"),
                      ContainsSubstring("MeshOnlyNode") && ContainsSubstring("no fragment shader stage"));
    const std::array<VkShaderStageFlagBits, 1> vertexOnly{VK_SHADER_STAGE_VERTEX_BIT};
    CHECK_THROWS_WITH(ValidateGraphicsShaderStages(vertexOnly, "VertexOnlyNode"),
                      ContainsSubstring("no fragment shader stage"));

    // Stages a graphics pipeline cannot use.
    const std::array<VkShaderStageFlagBits, 1> computeOnly{VK_SHADER_STAGE_COMPUTE_BIT};
    CHECK_THROWS_WITH(
        ValidateGraphicsShaderStages(computeOnly, "ComputeStageNode"),
        ContainsSubstring("ComputeStageNode") && ContainsSubstring("compute") && ContainsSubstring("cannot use"));
    const std::array<VkShaderStageFlagBits, 1> geometry{VK_SHADER_STAGE_GEOMETRY_BIT};
    CHECK_THROWS_WITH(ValidateGraphicsShaderStages(geometry, "GeometryNode"),
                      ContainsSubstring("geometry") && ContainsSubstring("cannot use"));
}

TEST_CASE("Shader stages: reflection selects the layout and the canonical module order", "[ShaderStages][DeviceFree]")
{
    // Declared fragment first: the derived order is canonical, and each entry names its module index.
    const auto vertexFirst =
        Derive({ReflectionWithEntry(VK_SHADER_STAGE_FRAGMENT_BIT), ReflectionWithEntry(VK_SHADER_STAGE_VERTEX_BIT)},
               {"pass.frag", "pass.vert"}, "VertexPass");
    REQUIRE(vertexFirst.size() == 2);
    CHECK(vertexFirst[0].stage == VK_SHADER_STAGE_VERTEX_BIT);
    CHECK(vertexFirst[0].moduleIndex == 1);
    CHECK(vertexFirst[1].stage == VK_SHADER_STAGE_FRAGMENT_BIT);
    CHECK(vertexFirst[1].moduleIndex == 0);

    const auto meshFragment =
        Derive({ReflectionWithEntry(VK_SHADER_STAGE_MESH_BIT_EXT), ReflectionWithEntry(VK_SHADER_STAGE_FRAGMENT_BIT)},
               {"pass.mesh", "pass.frag"}, "MeshPass");
    REQUIRE(meshFragment.size() == 2);
    CHECK(meshFragment[0].stage == VK_SHADER_STAGE_MESH_BIT_EXT);
    CHECK(meshFragment[0].moduleIndex == 0);
    CHECK(meshFragment[1].stage == VK_SHADER_STAGE_FRAGMENT_BIT);
    CHECK(meshFragment[1].moduleIndex == 1);

    const auto taskMeshFragment =
        Derive({ReflectionWithEntry(VK_SHADER_STAGE_TASK_BIT_EXT), ReflectionWithEntry(VK_SHADER_STAGE_MESH_BIT_EXT),
                ReflectionWithEntry(VK_SHADER_STAGE_FRAGMENT_BIT)},
               {"pass.task", "pass.mesh", "pass.frag"}, "TaskPass");
    REQUIRE(taskMeshFragment.size() == 3);
    CHECK(taskMeshFragment[0].stage == VK_SHADER_STAGE_TASK_BIT_EXT);
    CHECK(taskMeshFragment[1].stage == VK_SHADER_STAGE_MESH_BIT_EXT);
    CHECK(taskMeshFragment[2].stage == VK_SHADER_STAGE_FRAGMENT_BIT);

    // A module's stage comes from the `main` entry point, not from another entry point it also declares.
    ShaderReflection withHelper = ReflectionWithEntry(VK_SHADER_STAGE_FRAGMENT_BIT);
    withHelper.entryPoints.push_back(
        ShaderReflection::EntryPoint{.name = "helper", .stage = VK_SHADER_STAGE_VERTEX_BIT});
    CHECK_NOTHROW(Derive({ReflectionWithEntry(VK_SHADER_STAGE_MESH_BIT_EXT), withHelper}, {"pass.mesh", "pass.frag"},
                         "HelperPass"));

    // Every malformed reflection set is rejected by name through the same rules.
    CHECK_THROWS_WITH(
        Derive({ReflectionWithEntry(VK_SHADER_STAGE_MESH_BIT_EXT), ReflectionWithEntry(VK_SHADER_STAGE_MESH_BIT_EXT),
                ReflectionWithEntry(VK_SHADER_STAGE_FRAGMENT_BIT)},
               {"a.mesh", "b.mesh", "pass.frag"}, "DuplicateReflectionNode"),
        ContainsSubstring("DuplicateReflectionNode") && ContainsSubstring("more than once"));
    CHECK_THROWS_WITH(
        Derive({ReflectionWithEntry(VK_SHADER_STAGE_VERTEX_BIT), ReflectionWithEntry(VK_SHADER_STAGE_MESH_BIT_EXT),
                ReflectionWithEntry(VK_SHADER_STAGE_FRAGMENT_BIT)},
               {"pass.vert", "pass.mesh", "pass.frag"}, "MixedReflectionNode"),
        ContainsSubstring("mixes vertex and mesh"));
    CHECK_THROWS_WITH(
        Derive({ReflectionWithEntry(VK_SHADER_STAGE_TASK_BIT_EXT), ReflectionWithEntry(VK_SHADER_STAGE_FRAGMENT_BIT)},
               {"pass.task", "pass.frag"}, "TaskTwoStageNode"),
        ContainsSubstring("task shader stage without a mesh stage"));
    CHECK_THROWS_WITH(Derive({ReflectionWithEntry(VK_SHADER_STAGE_MESH_BIT_EXT)}, {"pass.mesh"}, "MeshNoFragNode"),
                      ContainsSubstring("no fragment shader stage"));

    // A module without `main` cannot be mapped to a graph pipeline stage.
    CHECK_THROWS_WITH(Derive({ReflectionWithEntry(VK_SHADER_STAGE_MESH_BIT_EXT, "notMain"),
                              ReflectionWithEntry(VK_SHADER_STAGE_FRAGMENT_BIT)},
                             {"pass.mesh", "pass.frag"}, "NoMainNode"),
                      ContainsSubstring("NoMainNode") && ContainsSubstring("shader 'pass.mesh'") &&
                          ContainsSubstring("no entry point named 'main'"));
    // A module naming `main` for two different stages is ambiguous.
    ShaderReflection twoMain = ReflectionWithEntry(VK_SHADER_STAGE_MESH_BIT_EXT);
    twoMain.entryPoints.push_back(ShaderReflection::EntryPoint{.name = "main", .stage = VK_SHADER_STAGE_FRAGMENT_BIT});
    CHECK_THROWS_WITH(Derive({twoMain}, {"ambiguous.mesh"}, "TwoMainNode"), ContainsSubstring("more than one stage"));
}

TEST_CASE("Shader stages: embedded mesh, task, vertex and fragment SPIR-V reflect to the expected stages",
          "[ShaderStages][DeviceFree]")
{
    const ShaderReflection vertex = FetchShaderReflection(WordsOf(Muyo::TestShaders::DepthClearVertexWords));
    const ShaderReflection fragment = FetchShaderReflection(WordsOf(Muyo::TestShaders::MeshPassFragmentWords));
    const ShaderReflection mesh = FetchShaderReflection(WordsOf(Muyo::TestShaders::MeshPassWords));
    const ShaderReflection task = FetchShaderReflection(WordsOf(Muyo::TestShaders::MeshTaskWords));

    REQUIRE(vertex.entryPoints.size() == 1);
    CHECK(vertex.entryPoints[0].stage == VK_SHADER_STAGE_VERTEX_BIT);
    REQUIRE(fragment.entryPoints.size() == 1);
    CHECK(fragment.entryPoints[0].stage == VK_SHADER_STAGE_FRAGMENT_BIT);
    REQUIRE(mesh.entryPoints.size() == 1);
    CHECK(mesh.entryPoints[0].stage == VK_SHADER_STAGE_MESH_BIT_EXT);
    REQUIRE(task.entryPoints.size() == 1);
    CHECK(task.entryPoints[0].stage == VK_SHADER_STAGE_TASK_BIT_EXT);

    CHECK(StagesOf(DeriveGraphicsShaderStages({vertex, fragment}, {"clear.vert", "clear.frag"}, "ClearPass")) ==
          std::vector<VkShaderStageFlagBits>{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT});
    CHECK(StagesOf(DeriveGraphicsShaderStages({mesh, fragment}, {"meshPass.mesh", "meshPass.frag"}, "MeshPass")) ==
          std::vector<VkShaderStageFlagBits>{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT});
    CHECK(StagesOf(DeriveGraphicsShaderStages({task, mesh, fragment},
                                              {"meshTask.task", "meshPass.mesh", "meshPass.frag"}, "TaskPass")) ==
          std::vector<VkShaderStageFlagBits>{VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT,
                                             VK_SHADER_STAGE_FRAGMENT_BIT});
}

TEST_CASE("PSODesc: a mesh pipeline has no vertex input or input assembly and checks the mesh features",
          "[PSODesc][ShaderStages][DeviceFree]")
{
    const std::array<VkShaderStageFlagBits, 2> meshStages{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const std::array<VkShaderStageFlagBits, 3> taskMeshStages{
        VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
    CHECK(IsMeshPipeline(meshStages));
    CHECK(IsMeshPipeline(taskMeshStages));
    const std::array<VkShaderStageFlagBits, 2> vertexStages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    CHECK_FALSE(IsMeshPipeline(vertexStages));
    CHECK_FALSE(IsMeshPipeline(std::array<VkShaderStageFlagBits, 0>{}));

    // The same PSODesc converts to vertex input/assembly for a vertex pipeline and to neither for a mesh
    // pipeline; the remaining raster/blend/depth state is the same.
    PSODesc desc{};
    desc.blendState.attachmentCount = 1;
    PSODescVulkanState vertexState{};
    BuildPSODescVulkanState(desc, "VertexNode", vertexState, PSODescFeatureSupport{}, vertexStages);
    CHECK(vertexState.vertexInput.sType == VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
    CHECK(vertexState.vertexInput.vertexBindingDescriptionCount == 1);
    CHECK(vertexState.inputAssembly.sType == VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);

    PSODescVulkanState meshState{};
    BuildPSODescVulkanState(desc, "MeshNode", meshState, PSODescFeatureSupport{.meshShader = true}, meshStages);
    CHECK(meshState.vertexInput.sType == 0);
    CHECK(meshState.vertexInput.vertexBindingDescriptionCount == 0);
    CHECK(meshState.vertexInput.pVertexBindingDescriptions == nullptr);
    CHECK(meshState.inputAssembly.sType == 0);
    CHECK(meshState.vertexInputLayout.bindings.empty());
    CHECK(meshState.vertexInputLayout.attributes.empty());
    CHECK(meshState.rasterization.sType == VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
    CHECK(meshState.multisample.sType == VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
    CHECK(meshState.colorBlending.sType == VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
    CHECK(meshState.depthStencil.sType == VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);

    // A task + mesh + fragment layout needs both features; either missing one is a named error.
    CHECK_NOTHROW(BuildPSODescVulkanState(desc, "TaskMeshNode", meshState,
                                          PSODescFeatureSupport{.meshShader = true, .taskShader = true},
                                          taskMeshStages));
    CHECK(meshState.vertexInput.sType == 0);
    CHECK_THROWS_WITH(BuildPSODescVulkanState(desc, "TaskMeshNode", meshState,
                                              PSODescFeatureSupport{.meshShader = true}, taskMeshStages),
                      ContainsSubstring("TaskMeshNode") && ContainsSubstring("taskShader") &&
                          ContainsSubstring("VK_EXT_mesh_shader"));
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(desc, "MeshNoFeatureNode", meshState, PSODescFeatureSupport{}, meshStages),
        ContainsSubstring("MeshNoFeatureNode") && ContainsSubstring("meshShader") &&
            ContainsSubstring("VK_EXT_mesh_shader"));
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(desc, "TaskNoMeshFeatureNode", meshState, PSODescFeatureSupport{}, taskMeshStages),
        ContainsSubstring("TaskNoMeshFeatureNode") && ContainsSubstring("meshShader"));

    // The stage layout itself is validated through the conversion too.
    const std::array<VkShaderStageFlagBits, 3> mixed{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_MESH_BIT_EXT,
                                                     VK_SHADER_STAGE_FRAGMENT_BIT};
    CHECK_THROWS_WITH(
        BuildPSODescVulkanState(desc, "MixedStateNode", meshState, PSODescFeatureSupport{.meshShader = true}, mixed),
        ContainsSubstring("MixedStateNode") && ContainsSubstring("mixes vertex and mesh"));

    // A mesh PSODesc still rejects an invalid VertexType/InputAssembly value rather than ignoring garbage.
    PSODesc badVertexType{};
    badVertexType.vertexType = VertexType::COUNT;
    badVertexType.blendState.attachmentCount = 1;
    CHECK_THROWS_AS(BuildPSODescVulkanState(badVertexType, "BadMeshVertexType", meshState,
                                            PSODescFeatureSupport{.meshShader = true}, meshStages),
                    std::invalid_argument);
}

TEST_CASE("PSODesc: CreatePipelineFromPSODesc rejects bad mesh stages and features before Vulkan",
          "[PSODesc][ShaderStages][DeviceFree]")
{
    const std::vector<VkShaderModule> twoModules{VkShaderModule{}, VkShaderModule{}};
    const std::vector<VkShaderModule> threeModules{VkShaderModule{}, VkShaderModule{}, VkShaderModule{}};
    const VkPipelineRenderingCreateInfo renderingInfo = OneColorRenderingInfo();
    const PSODesc desc = MeshPso();

    const std::array<VkShaderStageFlagBits, 2> meshStages{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const std::array<VkShaderStageFlagBits, 3> taskStages{VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT,
                                                          VK_SHADER_STAGE_FRAGMENT_BIT};
    const std::array<VkShaderStageFlagBits, 3> mixedStages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_MESH_BIT_EXT,
                                                           VK_SHADER_STAGE_FRAGMENT_BIT};

    // Missing features are named errors before any Vulkan call (the null device would abort otherwise).
    CHECK_THROWS_WITH(CreatePipelineFromPSODesc(desc, VK_NULL_HANDLE, twoModules, renderingInfo, nullptr,
                                                VK_NULL_HANDLE, PSODescFeatureSupport{}, meshStages),
                      ContainsSubstring("meshShader"));
    CHECK_THROWS_WITH(CreatePipelineFromPSODesc(desc, VK_NULL_HANDLE, threeModules, renderingInfo, nullptr,
                                                VK_NULL_HANDLE, PSODescFeatureSupport{.meshShader = true}, taskStages),
                      ContainsSubstring("taskShader"));
    CHECK_THROWS_AS(CreatePipelineFromPSODesc(desc, VK_NULL_HANDLE, threeModules, renderingInfo, nullptr,
                                              VK_NULL_HANDLE, PSODescFeatureSupport{.meshShader = true}, mixedStages),
                    std::runtime_error);

    // The stage list must describe exactly the supplied modules.
    CHECK_THROWS_AS(CreatePipelineFromPSODesc(
                        desc, VK_NULL_HANDLE, twoModules, renderingInfo, nullptr, VK_NULL_HANDLE,
                        PSODescFeatureSupport{.meshShader = true, .taskShader = true},
                        std::array<VkShaderStageFlagBits, 3>{VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT,
                                                             VK_SHADER_STAGE_FRAGMENT_BIT}),
                    std::invalid_argument);
    CHECK_THROWS_WITH(
        CreatePipelineFromPSODesc(
            desc, VK_NULL_HANDLE, twoModules, renderingInfo, nullptr, VK_NULL_HANDLE,
            PSODescFeatureSupport{.meshShader = true, .taskShader = true},
            std::array<VkShaderStageFlagBits, 3>{VK_SHADER_STAGE_TASK_BIT_EXT, VK_SHADER_STAGE_MESH_BIT_EXT,
                                                 VK_SHADER_STAGE_FRAGMENT_BIT}),
        ContainsSubstring("one shader module per stage") && ContainsSubstring("2") && ContainsSubstring("3"));
}

TEST_CASE("PipelineStateBuilder: setShaderStages pairs modules with stages and rejects mesh input state",
          "[PipelineStateBuilder][ShaderStages][DeviceFree]")
{
    const std::array<VkShaderStageFlagBits, 2> meshStages{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const std::vector<VkShaderModule> twoModules{VkShaderModule{}, VkShaderModule{}};

    PipelineStateBuilder builder;
    CHECK_THROWS_AS(builder.setShaderStages({}, meshStages), std::invalid_argument);
    CHECK_THROWS_AS(
        builder.setShaderStages(twoModules, std::array<VkShaderStageFlagBits, 1>{VK_SHADER_STAGE_MESH_BIT_EXT}),
        std::invalid_argument);
    CHECK_THROWS_WITH(
        builder.setShaderStages(twoModules, std::array<VkShaderStageFlagBits, 1>{VK_SHADER_STAGE_MESH_BIT_EXT}),
        ContainsSubstring("one shader module per stage") && ContainsSubstring("2") && ContainsSubstring("1"));
    CHECK_NOTHROW(builder.setShaderStages(twoModules, meshStages));

    // A mesh pipeline must not set vertex input or input assembly; the builder rejects it before Vulkan.
    PipelineStateBuilder meshBuilder;
    meshBuilder.setDescriptorHeap();
    meshBuilder.setShaderStages(twoModules, meshStages);
    meshBuilder.setVertexInput(VkPipelineVertexInputStateCreateInfo{});
    CHECK_THROWS_WITH(meshBuilder.Build(VK_NULL_HANDLE),
                      ContainsSubstring("mesh shader stage") && ContainsSubstring("no vertex input or input assembly"));
    PipelineStateBuilder meshAssemblyBuilder;
    meshAssemblyBuilder.setDescriptorHeap();
    meshAssemblyBuilder.setShaderStages(twoModules, meshStages);
    meshAssemblyBuilder.setAssembly(VkPipelineInputAssemblyStateCreateInfo{});
    CHECK_THROWS_WITH(meshAssemblyBuilder.Build(VK_NULL_HANDLE),
                      ContainsSubstring("mesh shader stage") && ContainsSubstring("no vertex input or input assembly"));
}

TEST_CASE("Pipeline cache key: the stage layout is part of the key", "[PipelineKey][ShaderStages][DeviceFree]")
{
    const std::vector<std::uint64_t> hashes{0x1111, 0x2222};
    const std::vector<VkFormat> colorFormats{VK_FORMAT_R8G8B8A8_UNORM};
    const PSODesc pso = MeshPso();
    const std::vector<SpecializationValue> constants;
    const std::array<VkShaderStageFlagBits, 2> vertexStages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const std::array<VkShaderStageFlagBits, 2> meshStages{VK_SHADER_STAGE_MESH_BIT_EXT, VK_SHADER_STAGE_FRAGMENT_BIT};

    const std::string vertexKey =
        MakePipelineKey(QueueType::GRAPHICS, hashes, vertexStages, pso, colorFormats, VK_FORMAT_UNDEFINED, constants);
    const std::string meshKey =
        MakePipelineKey(QueueType::GRAPHICS, hashes, meshStages, pso, colorFormats, VK_FORMAT_UNDEFINED, constants);
    CHECK(vertexKey == MakePipelineKey(QueueType::GRAPHICS, hashes, vertexStages, pso, colorFormats,
                                       VK_FORMAT_UNDEFINED, constants));
    // Same shaders, same PSODesc, different stage layout: a missed stage would reuse the wrong pipeline.
    CHECK(meshKey != vertexKey);
    CHECK(meshKey.size() != vertexKey.size());

    // A different stage order is a different layout too.
    const std::array<VkShaderStageFlagBits, 2> reversedVertex{VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_VERTEX_BIT};
    CHECK(MakePipelineKey(QueueType::GRAPHICS, hashes, reversedVertex, pso, colorFormats, VK_FORMAT_UNDEFINED,
                          constants) != vertexKey);

    // A mesh pipeline does not key the vertex input/assembly fields it does not apply; a vertex pipeline does.
    PSODesc meshOtherInput = pso;
    meshOtherInput.vertexType = VertexType::UI;
    meshOtherInput.inputAssembly.topology = PrimitiveTopology::TRIANGLES;
    meshOtherInput.inputAssembly.primitiveRestart = true;
    CHECK(MakePipelineKey(QueueType::GRAPHICS, hashes, meshStages, meshOtherInput, colorFormats, VK_FORMAT_UNDEFINED,
                          constants) == meshKey);
    PSODesc vertexOtherInput = pso;
    vertexOtherInput.vertexType = VertexType::UI;
    CHECK(MakePipelineKey(QueueType::GRAPHICS, hashes, vertexStages, vertexOtherInput, colorFormats,
                          VK_FORMAT_UNDEFINED, constants) != vertexKey);

    // Fields that are applied to both paths remain part of the key.
    PSODesc otherCull = pso;
    otherCull.rasterState.cullMode = CullMode::NONE;
    CHECK(MakePipelineKey(QueueType::GRAPHICS, hashes, meshStages, otherCull, colorFormats, VK_FORMAT_UNDEFINED,
                          constants) != meshKey);
    CHECK(MakePipelineKey(QueueType::GRAPHICS, hashes, meshStages, pso, colorFormats, VK_FORMAT_D32_SFLOAT,
                          constants) != meshKey);
}

TEST_CASE("RenderGraph node shape: mesh-capable shader counts and queue-appropriate shader lists",
          "[RenderGraph][NodeShape][ShaderStages][DeviceFree]")
{
    const auto graphicsWith = [](size_t count)
    {
        RenderGraphNodeCreateInfo info;
        info.nodeName = "GraphicsNode" + std::to_string(count);
        info.queueType = QueueType::GRAPHICS;
        info.execute = [](RenderGraphNodeContext&) {};
        for (size_t i = 0; i < count; ++i) info.shaderNames.push_back("shader" + std::to_string(i));
        return info;
    };
    CHECK_NOTHROW(ValidateNodeShape(graphicsWith(2)));
    CHECK_NOTHROW(ValidateNodeShape(graphicsWith(3)));
    CHECK_THROWS_WITH(ValidateNodeShape(graphicsWith(1)), ContainsSubstring("declares 1 shader(s)"));
    CHECK_THROWS_WITH(ValidateNodeShape(graphicsWith(4)),
                      ContainsSubstring("declares 4 shader(s)") && ContainsSubstring("task + mesh + fragment"));

    // Shader lists are queue-specific: rtShaderNames belongs to ray tracing, shaderNames does not.
    RenderGraphNodeCreateInfo graphicsWithRt = graphicsWith(2);
    graphicsWithRt.rtShaderNames = {"raygen"};
    CHECK_THROWS_WITH(ValidateNodeShape(graphicsWithRt),
                      ContainsSubstring("rtShaderNames is only for RAY_TRACING nodes"));

    RenderGraphNodeCreateInfo compute = graphicsWith(1);
    compute.nodeName = "ComputeWithRt";
    compute.queueType = QueueType::COMPUTE;
    compute.rtShaderNames = {"raygen"};
    CHECK_THROWS_WITH(ValidateNodeShape(compute), ContainsSubstring("rtShaderNames is only for RAY_TRACING nodes"));

    RenderGraphNodeCreateInfo rt;
    rt.nodeName = "RtWithGraphicsShaders";
    rt.queueType = QueueType::RAY_TRACING;
    rt.execute = [](RenderGraphNodeContext&) {};
    rt.shaderNames = {"pass.vert", "pass.frag"};
    rt.rtShaderNames = {"raygen", "miss", "closest-hit"};
    CHECK_THROWS_WITH(ValidateNodeShape(rt), ContainsSubstring("use rtShaderNames for ray tracing stages"));
}
