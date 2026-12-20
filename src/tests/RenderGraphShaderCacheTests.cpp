// #17, slice B: a shader module and reflection cache shared across builders (#321, restored from the
// moved `RenderGraphShaderCacheTests.cpp`).
//
// Each builder used to load the `.spv`, create a module and run reflection for itself, and the module
// lived only as long as that builder. These cases prove an injected cache creates the module once and
// that a second builder resolves the same module/reflection after the first builder is gone. The
// provider cases prove a shader can come from memory or a non-default search path, and that the default
// `shaders/<name>.spv` lookup still works - now against a temporary `shaders/` directory the test
// creates, because the shader corpus moved to `muyo-renderer` in #318.
//
// The device-free null-device constructor case lives in `RenderGraphCacheTests.cpp` in `tests`.

#include <vulkan/vulkan.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "DescriptorHeapService.h"
#include "DeviceTestShaders.h"
#include "LibraryTestDevice.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/ShaderCache.h"
#include "RenderGraph/ShaderSourceProvider.h"
#include "ShaderReflectionFetcher.h"
#include "TestShaderSources.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

namespace
{
using namespace Muyo;
using namespace Muyo::RenderGraph;
using namespace Muyo::TestSupport;
using Catch::Matchers::ContainsSubstring;

/// A compute node that writes two uint32s through the heap, declaring the shader the cache should reuse.
RenderGraphNodeCreateInfo MakeShaderCacheNode(const std::string& name, const std::string& shaderName)
{
    return RenderGraphNodeCreateInfo{.nodeName = name,
                                     .queueType = QueueType::COMPUTE,
                                     .resourceUses = {{.handle = ResourceHandle("ShaderCacheOut"),
                                                       .io = ResourceIOType::WRITE,
                                                       .usage = ResourceUsage::STORAGE_BUFFER,
                                                       .kind = ResourceKind::BUFFER}},
                                     .shaderNames = {shaderName},
                                     .specializationConstants = {{.id = 0, .value = 7}, {.id = 1, .value = 3}},
                                     .execute = [](RenderGraphNodeContext& ctx)
                                     {
                                         const std::optional<uint32_t> output =
                                             ctx.GetHeapIndex("ShaderCacheOut", ResourceUsage::STORAGE_BUFFER);
                                         REQUIRE(output.has_value());
                                         struct Push
                                         {
                                             uint32_t outputIndex;
                                             uint32_t padding;
                                         };
                                         const Push push{*output, 0};
                                         ctx.PushData(0, std::as_bytes(std::span{&push, 1}));
                                         vkCmdDispatch(ctx.commandBuffer, 1, 1, 1);
                                     }};
}

/// The imported output buffer the cached nodes write through their heap handle.
std::unique_ptr<IGraphBuffer> CreateShaderCacheOutput(VkGraphResourceAllocator& allocator)
{
    return allocator.CreateBuffer(2 * sizeof(uint32_t),
                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                  GraphMemoryUsage::CpuToGpu, "ShaderCacheOut", GraphBufferPool::Default);
}

/// A unique temporary directory removed when the guard goes out of scope.
class TempDirectory
{
public:
    /// @param prefix Name prefix for the directory under the system temporary directory.
    explicit TempDirectory(const std::string& prefix)
        : m_path(std::filesystem::temp_directory_path() /
                 (prefix + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
    {
        std::error_code ec;
        std::filesystem::remove_all(m_path, ec);
        std::filesystem::create_directories(m_path, ec);
        REQUIRE(!ec);
    }

    ~TempDirectory()
    {
        std::error_code ec;
        std::filesystem::remove_all(m_path, ec);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    /// @return The directory path.
    const std::filesystem::path& Path() const { return m_path; }

private:
    std::filesystem::path m_path;
};

/// Changes the process working directory for a scope and restores it on destruction.
class ScopedCurrentPath
{
public:
    /// @param path Directory to make current until this guard is destroyed.
    explicit ScopedCurrentPath(const std::filesystem::path& path) : m_previous(std::filesystem::current_path())
    {
        std::filesystem::current_path(path);
    }

    ~ScopedCurrentPath()
    {
        std::error_code ec;
        std::filesystem::current_path(m_previous, ec);
    }

    ScopedCurrentPath(const ScopedCurrentPath&) = delete;
    ScopedCurrentPath& operator=(const ScopedCurrentPath&) = delete;

private:
    std::filesystem::path m_previous;
};

/// Writes SPIR-V words to `path` in binary, in host byte order (the reader consumes the same order).
void WriteSpirvFile(const std::filesystem::path& path, const std::vector<uint32_t>& words)
{
    std::ofstream file(path, std::ios::binary);
    REQUIRE(file.good());
    file.write(reinterpret_cast<const char*>(words.data()),
               static_cast<std::streamsize>(words.size() * sizeof(uint32_t)));
    REQUIRE(file.good());
}

/// The compiled node with `name`, or `VK_NULL_HANDLE` when it is absent.
VkPipeline FindPipeline(RenderGraphBuilder& builder, const std::string& name)
{
    for (const CompiledRenderGraphNode& node : builder.GetCompiledGraph().GetNodes())
    {
        if (node.name == name) return node.pipeline;
    }
    return VK_NULL_HANDLE;
}
}  // namespace

TEST_CASE("RenderGraphBuilder: two builders reuse one shader module",
          "[RenderGraphBuilder][ShaderCache][DescriptorHeap]")
{
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);
    const TestShaderSource shaderSource;

    std::unique_ptr<IGraphBuffer> pOut = CreateShaderCacheOutput(graphAllocator);
    REQUIRE(pOut != nullptr);

    // Declared before the builders so it outlives both: modules belong to the cache, not to a builder.
    ShaderCache cache(fixture.device.GetDevice());
    CHECK(cache.GetDevice() == fixture.device.GetDevice());
    CHECK(cache.GetModuleCount() == 0);
    CHECK(cache.GetModuleCreateCount() == 0);

    // The cache's own contract first: the same name and content is one module and one reflection.
    const std::optional<ShaderAssetKey> firstKey = cache.LoadShader("heapSpecConstant", shaderSource);
    REQUIRE(firstKey.has_value());
    const ShaderAsset* firstAsset = cache.GetShaderAsset(*firstKey);
    REQUIRE(firstAsset != nullptr);
    const std::optional<ShaderAssetKey> secondKey = cache.LoadShader("heapSpecConstant", shaderSource);
    REQUIRE(secondKey.has_value());
    CHECK(*secondKey == *firstKey);
    CHECK(cache.GetShaderAsset(*secondKey) == firstAsset);
    CHECK(cache.GetModuleCount() == 1);
    CHECK(cache.GetModuleCreateCount() == 1);

    // A different shader is a different key and a second module, so a hit is not name-insensitive.
    const std::optional<ShaderAssetKey> otherKey = cache.LoadShader("heapCopy", shaderSource);
    REQUIRE(otherKey.has_value());
    CHECK(*otherKey != *firstKey);
    CHECK(cache.GetModuleCount() == 2);
    CHECK(cache.GetModuleCreateCount() == 2);

    const RenderGraphServices services{.device = &fixture.device,
                                       .resourceAllocator = &graphAllocator,
                                       .descriptorHeap = &heap,
                                       .shaderCache = &cache,
                                       .shaderSource = &shaderSource};
    const RenderGraphNodeCreateInfo node = MakeShaderCacheNode("ShaderCacheNode", "heapSpecConstant");

    VkPipeline firstPipeline = VK_NULL_HANDLE;
    {
        RenderGraphBuilder firstBuilder(services);
        firstBuilder.ImportResource("ShaderCacheOut", pOut.get());
        firstBuilder.AddNode(node);
        CHECK(cache.GetModuleCount() == 2);        // the builder's shader was already cached
        CHECK(cache.GetModuleCreateCount() == 2);  // and therefore created no module
        firstBuilder.Build();
        firstPipeline = FindPipeline(firstBuilder, "ShaderCacheNode");
        REQUIRE(firstPipeline != VK_NULL_HANDLE);
        firstBuilder.Execute();
    }  // firstBuilder destroyed: the modules it did not own must survive.

    RenderGraphBuilder secondBuilder(services);
    secondBuilder.ImportResource("ShaderCacheOut", pOut.get());
    secondBuilder.AddNode(node);
    CHECK(cache.GetModuleCount() == 2);
    CHECK(cache.GetModuleCreateCount() == 2);
    secondBuilder.Build();
    REQUIRE(FindPipeline(secondBuilder, "ShaderCacheNode") != VK_NULL_HANDLE);

    // The module cache is still alive after the first builder; resolving the key in the second Build and
    // recording a dispatch with the resulting pipeline is what proves it was not destroyed with it.
    secondBuilder.Execute();
}

TEST_CASE("ShaderCache: a shader can be supplied from memory", "[ShaderCache]")
{
    // Device-only, so this runs on every machine the suite runs on: the provider is asked for words that
    // come from a translation unit's input rather than a file. `memoryOnly.comp` deliberately does not
    // exist under `shaders/`, so nothing here can succeed through the file path. The words are the
    // non-heap module: this case must run on a device without `shaderUntypedPointers` too, and creating
    // a module from heap SPIR-V there is a validation error.
    ValidatedDevice fixture;
    const std::vector<uint32_t> words = WordsOf(Muyo::TestShaders::PlainComputeWords);
    REQUIRE(!words.empty());
    const std::string shaderName = "memoryOnly.comp";
    const MemoryShaderSource source(shaderName, words);

    // The cache contract with an explicit source: the key hashes the words the provider returned, and
    // the module was created from them.
    ShaderCache cache(fixture.device.GetDevice());
    const std::optional<ShaderAssetKey> key = cache.LoadShader(shaderName, source);
    REQUIRE(key.has_value());
    CHECK(key->contentHash == HashSpirv(words));
    const ShaderAsset* asset = cache.GetShaderAsset(*key);
    REQUIRE(asset != nullptr);
    CHECK(asset->spirv == words);
    CHECK(cache.GetModuleCount() == 1);
    CHECK(cache.GetModuleCreateCount() == 1);

    // A name the provider does not have is a load failure, not an exception: the graph names it.
    CHECK(!cache.LoadShader("absent.comp.heap", source).has_value());
}

TEST_CASE("RenderGraphBuilder: a shader can be supplied from memory",
          "[RenderGraphBuilder][ShaderCache][DescriptorHeap]")
{
    // The teeth case for #292, at the builder level. `memoryOnly.comp.heap` has no `.spv` under `shaders/`,
    // so both builder paths below can only succeed by asking the provider. With the provider reverted to
    // the old file-only path, AddNode throws "Failed to open file".
    HeapTestDevice fixture;
    fixture.RequireHeap();
    VkGraphResourceAllocator graphAllocator(fixture.device, fixture.allocator);
    DescriptorHeapService heap;
    heap.Initialize(&fixture.device);

    std::unique_ptr<IGraphBuffer> pOut = CreateShaderCacheOutput(graphAllocator);
    REQUIRE(pOut != nullptr);

    const std::vector<uint32_t> words = WordsOf(Muyo::RenderGraph::TestShaders::HeapSpecConstantWords);
    REQUIRE(!words.empty());
    const std::string shaderName = "memoryOnly.comp.heap";
    const MemoryShaderSource source(shaderName, words);
    const RenderGraphNodeCreateInfo node = MakeShaderCacheNode("MemoryShaderNode", shaderName);

    // Path 1: services with a shared cache. The cache must be handed the same provider, or it would look
    // for a file that does not exist.
    ShaderCache cache(fixture.device.GetDevice());
    const RenderGraphServices cachedServices{.device = &fixture.device,
                                             .resourceAllocator = &graphAllocator,
                                             .descriptorHeap = &heap,
                                             .shaderCache = &cache,
                                             .shaderSource = &source};
    {
        RenderGraphBuilder cachedBuilder(cachedServices);
        cachedBuilder.ImportResource("ShaderCacheOut", pOut.get());
        cachedBuilder.AddNode(node);
        CHECK(cache.GetModuleCount() == 1);  // the provider supplied the words; one module exists
        CHECK(cache.GetModuleCreateCount() == 1);
        cachedBuilder.Build();
        REQUIRE(FindPipeline(cachedBuilder, "MemoryShaderNode") != VK_NULL_HANDLE);
        cachedBuilder.Execute();
    }

    // Path 2: services with no cache, so the builder's internal ShaderAssetManager does the loading. This
    // is the other half of the threading: the provider has to reach it too.
    const RenderGraphServices directServices{.device = &fixture.device,
                                             .resourceAllocator = &graphAllocator,
                                             .descriptorHeap = &heap,
                                             .shaderSource = &source};
    {
        RenderGraphBuilder directBuilder(directServices);
        directBuilder.ImportResource("ShaderCacheOut", pOut.get());
        directBuilder.AddNode(node);
        directBuilder.Build();
        REQUIRE(FindPipeline(directBuilder, "MemoryShaderNode") != VK_NULL_HANDLE);
        directBuilder.Execute();
    }

    // A name the provider does not have is the graph's named load error, not a file open.
    const RenderGraphNodeCreateInfo missing = MakeShaderCacheNode("MissingShaderNode", "absent.comp.heap");
    RenderGraphBuilder missingBuilder(directServices);
    CHECK_THROWS_WITH(missingBuilder.AddNode(missing), ContainsSubstring("could not be loaded"));
}

TEST_CASE("ShaderCache: a non-default search path is used", "[ShaderCache]")
{
    ValidatedDevice fixture;
    const TempDirectory searchDirectory("muyo-rg-shader-source-test-");
    const std::filesystem::path searchPath = searchDirectory.Path();

    // Write a shader under a name that exists only in the custom directory, so the default path cannot
    // supply it: success below is evidence about the configured search path and nothing else. The
    // non-heap words keep this case runnable on a device without `shaderUntypedPointers`.
    const std::string shaderName = "searchPathOnly.comp";
    const std::filesystem::path spvPath = searchPath / (shaderName + ".spv");
    const std::vector<uint32_t> expected = WordsOf(Muyo::TestShaders::PlainComputeWords);
    WriteSpirvFile(spvPath, expected);

    const FileShaderSourceProvider customSource(searchPath);
    CHECK(customSource.GetSearchPath() == searchPath);

    const std::vector<uint32_t> readBack = Muyo::ReadSpirvFile(spvPath);
    REQUIRE(readBack == expected);

    ShaderCache cache(fixture.device.GetDevice());
    const std::optional<ShaderAssetKey> key = cache.LoadShader(shaderName, customSource);
    REQUIRE(key.has_value());
    CHECK(key->contentHash == HashSpirv(expected));

    // The same name is absent from the default `shaders/` directory, which is what makes the load above
    // the configured path's doing rather than the default path's.
    CHECK_THROWS_WITH(cache.LoadShader(shaderName), ContainsSubstring("Failed to open file"));
}

TEST_CASE("ShaderCache: the default file source loads shaders/<name>.spv", "[ShaderCache]")
{
    // Every consumer that supplies no provider gets the historical `shaders/<name>.spv` lookup. The
    // shader corpus moved to `muyo-renderer` in #318, so the test brings its own temporary `shaders/`
    // directory and makes it the working directory for the scope; the lookup itself is unchanged.
    ValidatedDevice fixture;
    const TempDirectory root("muyo-rg-shader-default-test-");

    const std::string shaderName = "defaultSourceOnly.comp.slang";
    const std::filesystem::path shadersDir = root.Path() / "shaders";
    std::error_code ec;
    std::filesystem::create_directories(shadersDir, ec);
    REQUIRE(!ec);
    const std::vector<uint32_t> expected = WordsOf(Muyo::TestShaders::PlainComputeWords);
    WriteSpirvFile(shadersDir / (shaderName + ".spv"), expected);

    {
        ScopedCurrentPath workingDirectory(root.Path());

        ShaderCache cache(fixture.device.GetDevice());
        const std::optional<ShaderAssetKey> key = cache.LoadShader(shaderName);
        REQUIRE(key.has_value());
        CHECK(key->contentHash == HashSpirv(expected));
        const ShaderAsset* asset = cache.GetShaderAsset(*key);
        REQUIRE(asset != nullptr);
        CHECK(asset->spirv == expected);
        CHECK(cache.GetModuleCreateCount() == 1);

        const FileShaderSourceProvider defaultSource;
        CHECK(defaultSource.GetSearchPath() == std::filesystem::path("shaders"));
        const std::optional<ShaderAssetKey> viaProvider = cache.LoadShader(shaderName, defaultSource);
        REQUIRE(viaProvider.has_value());
        CHECK(*viaProvider == *key);  // same name and content: a hit, not a second module
        CHECK(cache.GetModuleCreateCount() == 1);
    }
}

TEST_CASE("ShaderCache: a reflection validator rejects a shader before its module is created", "[ShaderCache]")
{
    // The render graph uses this hook to reject a mesh or task shader on a device without the feature
    // before vkCreateShaderModule would raise a validation error naming neither the node nor the reason.
    ValidatedDevice fixture;
    const MemoryShaderSource source("validated.comp", WordsOf(Muyo::TestShaders::PlainComputeWords));
    ShaderCache cache(fixture.device.GetDevice());

    bool bCalled = false;
    const ShaderReflectionValidator reject = [&bCalled](const ShaderReflection& reflection)
    {
        bCalled = true;
        REQUIRE(!reflection.entryPoints.empty());
        throw std::runtime_error("reflection rejected by the graph");
    };
    CHECK_THROWS_WITH(cache.LoadShader("validated.comp", source, reject),
                      ContainsSubstring("reflection rejected by the graph"));
    CHECK(bCalled);
    CHECK(cache.GetModuleCount() == 0);
    CHECK(cache.GetModuleCreateCount() == 0);

    // Without a rejecting validator the same load creates and caches the module.
    const std::optional<ShaderAssetKey> key = cache.LoadShader("validated.comp", source);
    REQUIRE(key.has_value());
    CHECK(cache.GetModuleCount() == 1);
    CHECK(cache.GetModuleCreateCount() == 1);

    // A hit returns before the validator runs, because the module already exists on this device.
    bool bHitValidatorCalled = false;
    const ShaderReflectionValidator accept = [&bHitValidatorCalled](const ShaderReflection&)
    { bHitValidatorCalled = true; };
    const std::optional<ShaderAssetKey> hit = cache.LoadShader("validated.comp", source, accept);
    REQUIRE(hit.has_value());
    CHECK(*hit == *key);
    CHECK_FALSE(bHitValidatorCalled);
    CHECK(cache.GetModuleCreateCount() == 1);
}
