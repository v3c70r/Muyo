// Device-free M4 (#398) policy tests: the capability-tier names, what SPIR-V reflection reports as a
// shader's required features, and the queue- and tier-aware acceleration-structure stage policy.
//
// These run in the device-free `tests` binary. They pin the two halves of M4's acceptance without a GPU:
// a shader's required feature maps to a device tier by name, and an acceleration-structure use resolves to
// the stage its queue and tier require - compute for a ray query, the ray-tracing stage for a trace, the
// build stage for a build - with unsupported tiers and queues rejected by name.

#include <vulkan/vulkan.h>

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <string>
#include <vector>

#include "DeviceTestShaders.h"
#include "MeshTestShaders.h"
#include "RayQueryTestShaders.h"
#include "RayTracingTestShaders.h"
#include "RenderGraph/ResourceUseResolver.h"
#include "ShaderReflectionFetcher.h"
#include "TestShaderSources.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

ResourceUse MakeAccelUse(const char* sHandle, ResourceIOType io)
{
    return ResourceUse{.handle = ResourceHandle(sHandle),
                       .io = io,
                       .usage = ResourceUsage::ACCEL_STRUCTURE,
                       .kind = ResourceKind::ACCELERATION_STRUCTURE};
}

bool HasFeature(const ShaderReflection& reflection, const std::string& sFeature)
{
    return std::find(reflection.requiredFeatures.begin(), reflection.requiredFeatures.end(), sFeature) !=
           reflection.requiredFeatures.end();
}
}  // namespace

TEST_CASE("Device feature tiers: names round-trip and unknown names have no tier", "[RenderDevice]")
{
    // A tier's name is its Vulkan feature name, so reflection's `requiredFeatures` and the device's tier
    // queries speak the same vocabulary. A consumer can round-trip every tier; an invented name maps to
    // nothing rather than to an arbitrary entry.
    constexpr FeatureTier kExpectedOrder[] = {
        FeatureTier::MeshShader,
        FeatureTier::TaskShader,
        FeatureTier::AccelerationStructure,
        FeatureTier::RayQuery,
        FeatureTier::RayTracingPipeline,
        FeatureTier::StorageBuffer16BitAccess,
        FeatureTier::UniformAndStorageBuffer16BitAccess,
        FeatureTier::Float16Arithmetic,
        FeatureTier::Int16,
        FeatureTier::Int8,
        FeatureTier::StorageBuffer8BitAccess,
        FeatureTier::UniformAndStorageBuffer8BitAccess,
        FeatureTier::IntegerDotProduct,
        FeatureTier::BufferInt64Atomics,
        FeatureTier::SharedInt64Atomics,
        FeatureTier::CooperativeMatrix,
        FeatureTier::VertexInputDynamicState,
    };
    for (const FeatureTier tier : kExpectedOrder)
    {
        const std::string sName = FeatureTierName(tier);
        CHECK(sName != "(unknown feature tier)");
        const std::optional<FeatureTier> found = FindFeatureTier(sName);
        REQUIRE(found.has_value());
        CHECK(*found == tier);
    }
    CHECK(FindFeatureTier("rayQuery") == FeatureTier::RayQuery);
    CHECK(FindFeatureTier("rayTracingPipeline") == FeatureTier::RayTracingPipeline);
    CHECK(FindFeatureTier("shaderFloat16") == FeatureTier::Float16Arithmetic);
    CHECK(FindFeatureTier("vertexInputDynamicState") == FeatureTier::VertexInputDynamicState);
    CHECK_FALSE(FindFeatureTier("notAFeature").has_value());
    CHECK(std::string(FeatureTierName(FeatureTier::COUNT)) == "(unknown feature tier)");
}

TEST_CASE("Shader reflection: required features come from SPIR-V capabilities", "[RenderDevice]")
{
    // A ray-query module carries OpCapability RayQueryKHR and needs the `rayQuery` tier; the graph uses
    // this list to reject the shader before vkCreateShaderModule when the device did not enable it. The
    // heap and plain variants share the capability, so both report the same requirement.
    const ShaderReflection rayQuery = FetchShaderReflection(WordsOf(Muyo::TestShaders::RayQueryWords));
    CHECK(HasFeature(rayQuery, "rayQuery"));
    CHECK(rayQuery.requiredFeatures.size() == 1);

    const ShaderReflection rayQueryPlain = FetchShaderReflection(WordsOf(Muyo::TestShaders::RayQueryPlainWords));
    CHECK(HasFeature(rayQueryPlain, "rayQuery"));

    // M5 (#399): a shader that reads or traces a TLAS declares an acceleration-structure type, whether it
    // takes the TLAS through a heap handle or a root-data device address. `requiredFeatures` stays the
    // capability list; `bUsesAccelerationStructure` is the separate type-use flag the graph uses to require
    // an ACCEL_STRUCTURE READ use.
    CHECK(rayQuery.bUsesAccelerationStructure);
    CHECK(rayQueryPlain.bUsesAccelerationStructure);
    const ShaderReflection rayQueryRoot = FetchShaderReflection(WordsOf(Muyo::TestShaders::RayQueryRootWords));
    CHECK(HasFeature(rayQueryRoot, "rayQuery"));
    CHECK(rayQueryRoot.bUsesAccelerationStructure);
    const ShaderReflection rayTracingRayGen = FetchShaderReflection(WordsOf(Muyo::TestShaders::RayTracingRayGenWords));
    CHECK(HasFeature(rayTracingRayGen, "rayTracingPipeline"));
    CHECK(rayTracingRayGen.bUsesAccelerationStructure);
    // The miss and closest-hit stages declare no acceleration-structure type of their own.
    const ShaderReflection rayTracingMiss = FetchShaderReflection(WordsOf(Muyo::TestShaders::RayTracingMissWords));
    const ShaderReflection rayTracingClosestHit =
        FetchShaderReflection(WordsOf(Muyo::TestShaders::RayTracingClosestHitWords));
    CHECK_FALSE(rayTracingMiss.bUsesAccelerationStructure);
    CHECK_FALSE(rayTracingClosestHit.bUsesAccelerationStructure);
    const ShaderReflection mergedRayTracing =
        MergeShaderReflections({rayTracingRayGen, rayTracingMiss, rayTracingClosestHit});
    CHECK(mergedRayTracing.bUsesAccelerationStructure);

    // Existing modules gain their capability-derived requirements too: a mesh shader needs meshShader, and
    // the 16-bit storage kernels need the storage and F16-arithmetic features (#78).
    const ShaderReflection mesh = FetchShaderReflection(WordsOf(Muyo::TestShaders::MeshPassWords));
    CHECK(HasFeature(mesh, "meshShader"));
    const ShaderReflection storage16 = FetchShaderReflection(WordsOf(Muyo::TestShaders::Storage16Words));
    CHECK(HasFeature(storage16, "storageBuffer16BitAccess"));
    CHECK(HasFeature(storage16, "shaderFloat16"));
    const ShaderReflection uniformStorage16 = FetchShaderReflection(WordsOf(Muyo::TestShaders::UniformStorage16Words));
    CHECK(HasFeature(uniformStorage16, "storageBuffer16BitAccess"));
    CHECK(HasFeature(uniformStorage16, "uniformAndStorageBuffer16BitAccess"));
    // This module stores 16-bit values inside a block without doing 16-bit arithmetic, so it does not
    // declare the Float16 capability; `requiredFeatures` lists what the SPIR-V actually declares.
    CHECK_FALSE(HasFeature(uniformStorage16, "shaderFloat16"));

    // A plain compute module declares no optional capability, so its requirement list is empty.
    const ShaderReflection plain = FetchShaderReflection(WordsOf(Muyo::TestShaders::PlainComputeWords));
    CHECK(plain.requiredFeatures.empty());
    CHECK_FALSE(plain.bUsesAccelerationStructure);

    // Merging deduplicates: two ray-query stages (or the same stage twice) yield one "rayQuery".
    const ShaderReflection merged = MergeShaderReflections({rayQuery, rayQueryPlain});
    CHECK(std::count(merged.requiredFeatures.begin(), merged.requiredFeatures.end(), "rayQuery") == 1);
}

TEST_CASE("Device feature tiers: 8-bit and integer-dot-product shaders map to the four optional tiers",
          "[RenderDevice]")
{
    // M8 (#80): the four optional 8-bit/integer-dot-product features are independent tiers in M4's
    // model. The embedded M8 kernels carry the SPIR-V capabilities that demand them, and each
    // requirement maps to the tier the device line reports, so the graph's generic required-feature
    // check can reject a shader on a device whose tier was not enabled. This is the device-free half of
    // the unsupported-tier policy; Device8BitDotTierTests.cpp exercises the device and profiles halves.
    const ShaderReflection storage8 = FetchShaderReflection(WordsOf(Muyo::TestShaders::Storage8Words));
    CHECK(storage8.requiredFeatures.size() == 3);
    CHECK(HasFeature(storage8, "shaderInt8"));
    CHECK(HasFeature(storage8, "storageBuffer8BitAccess"));
    CHECK(HasFeature(storage8, "uniformAndStorageBuffer8BitAccess"));
    CHECK_FALSE(HasFeature(storage8, "shaderIntegerDotProduct"));

    const ShaderReflection dotProduct = FetchShaderReflection(WordsOf(Muyo::TestShaders::DotProductWords));
    CHECK(dotProduct.requiredFeatures.size() == 1);
    CHECK(HasFeature(dotProduct, "shaderIntegerDotProduct"));
    CHECK_FALSE(HasFeature(dotProduct, "shaderInt8"));
    CHECK_FALSE(HasFeature(dotProduct, "storageBuffer8BitAccess"));
    CHECK_FALSE(HasFeature(dotProduct, "uniformAndStorageBuffer8BitAccess"));

    // Each requirement maps back to a distinct tier and the tier's name is the feature name, so the
    // graph's `FindFeatureTier` lookup and the device's tier report speak the same vocabulary.
    struct TierMapping
    {
        const char* sFeature;
        FeatureTier tier;
    };
    const TierMapping mappings[] = {
        {"shaderInt8", FeatureTier::Int8},
        {"storageBuffer8BitAccess", FeatureTier::StorageBuffer8BitAccess},
        {"uniformAndStorageBuffer8BitAccess", FeatureTier::UniformAndStorageBuffer8BitAccess},
        {"shaderIntegerDotProduct", FeatureTier::IntegerDotProduct},
    };
    std::vector<FeatureTier> vMapped;
    for (const TierMapping& mapping : mappings)
    {
        const std::optional<FeatureTier> found = FindFeatureTier(mapping.sFeature);
        REQUIRE(found.has_value());
        CHECK(*found == mapping.tier);
        CHECK(std::string(FeatureTierName(mapping.tier)) == mapping.sFeature);
        vMapped.push_back(*found);
    }
    std::sort(vMapped.begin(), vMapped.end());
    CHECK(std::adjacent_find(vMapped.begin(), vMapped.end()) == vMapped.end());
}

TEST_CASE("Resource use resolver: an acceleration-structure read stage follows the node queue", "[RenderGraphBarrier]")
{
    // M4: the table's ACCEL_STRUCTURE READ row was hard-coded to the ray-tracing shader stage, which is
    // wrong for a compute ray query (and unavailable on a ray-query-only device). The resolver now picks
    // the stage the node's queue and tier make legal; the access mask is unchanged.
    const ResourceUse read = MakeAccelUse("TLAS", ResourceIOType::READ);
    const ResourceUse build = MakeAccelUse("TLAS", ResourceIOType::WRITE);

    const ResolvedResourceUse computeRead = ResolveResourceUse(read, QueueType::COMPUTE);
    CHECK(computeRead.stages == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    CHECK(computeRead.access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    const ResolvedResourceUse traceRead = ResolveResourceUse(read, QueueType::RAY_TRACING);
    CHECK(traceRead.stages == VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);
    CHECK(traceRead.access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    const ResolvedResourceUse graphicsRead = ResolveResourceUse(read, QueueType::GRAPHICS);
    CHECK((graphicsRead.stages & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0);
    CHECK((graphicsRead.stages & VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT) != 0);
    CHECK((graphicsRead.stages & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT) != 0);
    CHECK(graphicsRead.access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);

    // A build is the acceleration-structure build stage on every GPU queue; the node records the build
    // command itself, so the queue does not change the stage.
    for (const QueueType queue : {QueueType::GRAPHICS, QueueType::COMPUTE, QueueType::RAY_TRACING, QueueType::COPY})
    {
        const ResolvedResourceUse buildUse = ResolveResourceUse(build, queue);
        CHECK(buildUse.stages == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
        CHECK(buildUse.access == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    }

    // There is no shader stage for a transfer or host read, and no GPU stage for a CPU build. Both are
    // reported rather than mapped to a mask that would be invalid.
    CHECK_THROWS_WITH(ResolveResourceUse(read, QueueType::COPY),
                      ContainsSubstring("ACCEL_STRUCTURE READ") && ContainsSubstring("COPY"));
    CHECK_THROWS_WITH(ResolveResourceUse(read, QueueType::CPU),
                      ContainsSubstring("ACCEL_STRUCTURE READ") && ContainsSubstring("CPU"));
    CHECK_THROWS_WITH(ResolveResourceUse(build, QueueType::CPU),
                      ContainsSubstring("ACCEL_STRUCTURE WRITE") && ContainsSubstring("CPU"));
}

TEST_CASE("Resource use resolver: unsupported feature tiers reject acceleration-structure uses by name",
          "[RenderGraphBarrier]")
{
    // The unsupported-tier path without a device: a node declaring an acceleration-structure use on a
    // device that did not enable the required tier gets the node name, resource and feature in the error.
    const ResolvedResourceUse read = ResolveResourceUse(MakeAccelUse("SceneTLAS", ResourceIOType::READ));
    const ResolvedResourceUse build = ResolveResourceUse(MakeAccelUse("SceneTLAS", ResourceIOType::WRITE));

    const UsageTierPolicy allTiers{
        .bAccelerationStructureEnabled = true,
        .bRayQueryEnabled = true,
        .bRayTracingPipelineEnabled = true,
    };
    CHECK_NOTHROW(ValidateUsageTierPolicy("RayQueryPass", read, QueueType::COMPUTE, allTiers));
    CHECK_NOTHROW(ValidateUsageTierPolicy("GraphicsQueryPass", read, QueueType::GRAPHICS, allTiers));
    CHECK_NOTHROW(ValidateUsageTierPolicy("TracePass", read, QueueType::RAY_TRACING, allTiers));
    CHECK_NOTHROW(ValidateUsageTierPolicy("BuildPass", build, QueueType::COMPUTE, allTiers));

    // A compute or graphics AS read is a ray query; the RT pipeline does not make it legal.
    const UsageTierPolicy rtOnly{
        .bAccelerationStructureEnabled = true,
        .bRayQueryEnabled = false,
        .bRayTracingPipelineEnabled = true,
    };
    CHECK_THROWS_WITH(ValidateUsageTierPolicy("RayQueryPass", read, QueueType::COMPUTE, rtOnly),
                      ContainsSubstring("Node 'RayQueryPass'") && ContainsSubstring("'SceneTLAS'") &&
                          ContainsSubstring("VK_KHR_ray_query") && ContainsSubstring("rayQuery"));
    CHECK_THROWS_WITH(ValidateUsageTierPolicy("GraphicsQueryPass", read, QueueType::GRAPHICS, rtOnly),
                      ContainsSubstring("rayQuery"));

    // A trace reads at the ray-tracing stage; ray query alone does not make the trace stage legal.
    const UsageTierPolicy rayQueryOnly{
        .bAccelerationStructureEnabled = true,
        .bRayQueryEnabled = true,
        .bRayTracingPipelineEnabled = false,
    };
    CHECK_THROWS_WITH(ValidateUsageTierPolicy("TracePass", read, QueueType::RAY_TRACING, rayQueryOnly),
                      ContainsSubstring("Node 'TracePass'") && ContainsSubstring("VK_KHR_ray_tracing_pipeline") &&
                          ContainsSubstring("rayTracingPipeline"));

    // Every AS use needs the acceleration-structure capability: a build cannot be staged without it.
    const UsageTierPolicy noAccelerationStructure{
        .bAccelerationStructureEnabled = false,
        .bRayQueryEnabled = false,
        .bRayTracingPipelineEnabled = false,
    };
    CHECK_THROWS_WITH(ValidateUsageTierPolicy("BuildPass", build, QueueType::COMPUTE, noAccelerationStructure),
                      ContainsSubstring("Node 'BuildPass'") && ContainsSubstring("accelerationStructure"));

    // A COPY node cannot read an acceleration structure as shader work, and a CPU node cannot build one.
    CHECK_THROWS_WITH(ValidateUsageTierPolicy("CopyPass", read, QueueType::COPY, allTiers),
                      ContainsSubstring("Node 'CopyPass'") && ContainsSubstring("COPY"));
    CHECK_THROWS_WITH(
        ValidateUsageTierPolicy("BuildPass", build, QueueType::CPU, allTiers),
        ContainsSubstring("Node 'BuildPass'") && ContainsSubstring("CPU") && ContainsSubstring("cannot build"));
}

TEST_CASE("Resource use resolver: an acceleration structure accepts only WRITE (build/refit) and READ (query/trace)",
          "[RenderGraphBarrier]")
{
    // M6 (#400): the host-owned contract puts builds and refits in a node's callback, which the graph represents
    // as ACCEL_STRUCTURE WRITE, and ray queries/traces as READ. There is no barrier policy for a read-write,
    // host-write or transfer role on an acceleration structure, so such a declaration is rejected by name rather
    // than reaching a barrier the graph cannot derive.
    const ResourceUse readWrite = MakeAccelUse("TLAS", ResourceIOType::READ_WRITE);
    const ResourceUse hostWrite = MakeAccelUse("TLAS", ResourceIOType::HOST_WRITE);
    const ResourceUse transferWrite = MakeAccelUse("TLAS", ResourceIOType::TRANSFER_WRITE);
    for (const ResourceUse& use : {readWrite, hostWrite, transferWrite})
    {
        CHECK_THROWS_WITH(ResolveResourceUse(use, QueueType::COMPUTE), ContainsSubstring("Resource 'TLAS'") &&
                                                                           ContainsSubstring("ACCEL_STRUCTURE") &&
                                                                           ContainsSubstring("no barrier policy"));
    }

    // The two supported roles resolve to the build stage for a write and the queue's shader stage for a read.
    const ResolvedResourceUse build =
        ResolveResourceUse(MakeAccelUse("TLAS", ResourceIOType::WRITE), QueueType::COMPUTE);
    CHECK(build.stages == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    CHECK(build.access == VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
    const ResolvedResourceUse query =
        ResolveResourceUse(MakeAccelUse("TLAS", ResourceIOType::READ), QueueType::COMPUTE);
    CHECK(query.stages == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    CHECK(query.access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    const ResolvedResourceUse trace =
        ResolveResourceUse(MakeAccelUse("TLAS", ResourceIOType::READ), QueueType::RAY_TRACING);
    CHECK(trace.stages == VK_PIPELINE_STAGE_2_RAY_TRACING_SHADER_BIT_KHR);
    CHECK(trace.access == VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
}
