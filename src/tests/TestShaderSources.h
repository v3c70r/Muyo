#pragma once
// In-memory shader sources for the library-only tests.
//
// The SPIR-V words live in HeapTestShaders.h and DeviceTestShaders.h; no shader target and no `shaders/`
// corpus are required to build or run these cases. `TestShaderSource` serves the fixed names the graph
// and cache tests declare; `MemoryShaderSource` serves one custom name, which is what lets a test prove
// the builder asked the provider instead of reading a file.

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "DeviceTestShaders.h"
#include "HeapTestShaders.h"
#include "RenderGraph/ShaderSourceProvider.h"

namespace Muyo::TestSupport
{
/// Copy an embedded word array into the vector `IShaderSourceProvider::LoadShader` returns.
template <size_t N>
std::vector<uint32_t> WordsOf(const uint32_t (&words)[N])
{
    return {words, words + N};
}

/// A shader source with no files behind it: the graph gets these exact words for one name.
class MemoryShaderSource final : public RenderGraph::IShaderSourceProvider
{
public:
    /// @param name Shader name this source answers to.
    /// @param words SPIR-V words returned for that name.
    MemoryShaderSource(std::string name, std::vector<uint32_t> words)
        : m_name(std::move(name)), m_words(std::move(words))
    {
    }

    /// @param shaderName Name the graph asked for.
    /// @return The stored words for `m_name`, or `std::nullopt` for any other name.
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName != m_name) return std::nullopt;
        return m_words;
    }

private:
    std::string m_name;
    std::vector<uint32_t> m_words;
};

/// The fixed-name source used by the heap and cache cases: names map to the embedded test shaders.
class TestShaderSource final : public RenderGraph::IShaderSourceProvider
{
public:
    /// @param shaderName Name the graph or cache asked for.
    /// @return The embedded words for a known test shader, or `std::nullopt` for any other name.
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        if (shaderName == "heapCopy") return WordsOf(Muyo::RenderGraph::TestShaders::HeapCopyWords);
        if (shaderName == "heapDynIndex") return WordsOf(Muyo::RenderGraph::TestShaders::HeapDynIndexWords);
        if (shaderName == "heapSpecConstant") return WordsOf(Muyo::RenderGraph::TestShaders::HeapSpecConstantWords);
        if (shaderName == "heapImageFill") return WordsOf(Muyo::RenderGraph::TestShaders::HeapImageFillWords);
        if (shaderName == "plainCompute") return WordsOf(Muyo::TestShaders::PlainComputeWords);
        if (shaderName == "storage16") return WordsOf(Muyo::TestShaders::Storage16Words);
        if (shaderName == "uniformStorage16") return WordsOf(Muyo::TestShaders::UniformStorage16Words);
        // M8 (#80): the 8-bit storage/arithmetic and DP4a kernels, for the graph tier-policy cases.
        if (shaderName == "storage8") return WordsOf(Muyo::TestShaders::Storage8Words);
        if (shaderName == "dp4a") return WordsOf(Muyo::TestShaders::DotProductWords);
        return std::nullopt;
    }
};
}  // namespace Muyo::TestSupport
