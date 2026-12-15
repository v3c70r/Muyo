// Device-free cache constructor contracts (#321, restored from the moved cache tests).
//
// `PipelineCache` and `ShaderCache` own Vulkan handles created through a device. A caller that supplies
// none gets a named error at construction, before any Vulkan call, so these run in the device-free
// `tests` binary. The device cases live in `RenderGraphPipelineCacheTests.cpp` and
// `RenderGraphShaderCacheTests.cpp` in `rg_tests`.

#include <vulkan/vulkan.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "RenderGraph/PipelineCache.h"
#include "RenderGraph/ShaderCache.h"

using Catch::Matchers::ContainsSubstring;

TEST_CASE("PipelineCache: a null device is rejected", "[PipelineCache]")
{
    // The cache creates and destroys pipelines through a device. A caller that supplies none gets a
    // named error at construction, not a null-handle VUID on the first entry.
    CHECK_THROWS_WITH(Muyo::RenderGraph::PipelineCache(nullptr), ContainsSubstring("renderDevice is null"));
}

TEST_CASE("ShaderCache: a null device is rejected", "[ShaderCache]")
{
    // Modules are created and destroyed through a device; a caller that supplies none gets a named
    // error rather than a null-handle VUID on the first load.
    CHECK_THROWS_WITH(Muyo::RenderGraph::ShaderCache(VK_NULL_HANDLE), ContainsSubstring("device is VK_NULL_HANDLE"));
}
