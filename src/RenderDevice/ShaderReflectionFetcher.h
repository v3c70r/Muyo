/// @file
/// @brief Reflection of one SPIR-V module and the merge of several stages' reflections, plus the
///        SPIR-V file reader (device layer).
#pragma once
#include <spirv_reflect.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "ShaderReflection.h"

namespace Muyo
{
/// Reflects one SPIR-V module into a `ShaderReflection`.
///
/// Fills the descriptor bindings, push-constant ranges, input variables, output variables, entry
/// points (a compute entry point with its workgroup size), specialization constants and required
/// feature names the module declares; the stage flags of the bindings and ranges are the module's
/// stage. `requiredFeatures` carries the Vulkan feature names the module's SPIR-V capabilities demand
/// (`rayQuery`, `shaderFloat16`, `shaderInt8`, `storageBuffer8BitAccess`...) in first-seen order; the
/// ray-tracing, input-attachment, resource-decoration and required-extension lists stay empty.
/// `bUsesAccelerationStructure` reports an `OpTypeAccelerationStructureKHR` type in the module, which a
/// root-data device-address TLAS also emits (M5, #399). Only a failure to create the reflection module
/// throws; a later enumeration that fails leaves its list empty.
/// @param spirvCode Words of the SPIR-V module to reflect.
/// @return The reflection of that one module.
/// @throws std::runtime_error if SPIRV-Reflect cannot create its module from the code; the message
///         names the `SpvReflectResult`.
ShaderReflection FetchShaderReflection(const SpirvCode& spirvCode);

/// Folds the reflections of several shader stages into one `ShaderReflection`.
///
/// Descriptor bindings are keyed by `set` and `binding`: a key seen again keeps its first record and
/// merges the stage flags in with a bitwise OR, and the merged list is sorted by `set`, then
/// `binding`. A push-constant range that overlaps one already merged is joined with it into one range
/// spanning both, with the stage flags OR'd; the others are appended unchanged. Input variables,
/// output variables, entry points, specialization constants and the remaining lists keep each record
/// once, in first-seen order. `bUsesAccelerationStructure` is true when any merged stage declares it.
/// @param reflections One reflection per shader stage, as `FetchShaderReflection` produces them.
/// @return The merged reflection.
/// @throws std::runtime_error if two stages declare the same `set` and `binding` with a different
///         type, count or name, or if an entry point name appears twice for the same stage.
ShaderReflection MergeShaderReflections(const std::vector<ShaderReflection>& reflections);

/// Read a SPIR-V file into 32-bit words.
///
/// The device layer reads shader files because both the pipeline-state builder and the graph need the
/// words; before it moved here it lived in the engine's shader-asset header, which is what kept `muyo_rg`
/// on the engine's headers (#272).
/// @param spvPath Path to a `.spv` file.
/// @return Its words.
/// @throws std::runtime_error when the file cannot be opened, read, or is not a whole number of words.
inline SpirvCode ReadSpirvFile(const std::filesystem::path& spvPath)
{
    std::ifstream file(spvPath, std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("Failed to open file");
    const std::streamsize size = file.tellg();
    if (size % static_cast<std::streamsize>(sizeof(uint32_t)) != 0)
        throw std::runtime_error("SPIR-V file size is not a multiple of 4");
    file.seekg(0, std::ios::beg);
    SpirvCode code(static_cast<size_t>(size) / sizeof(uint32_t));
    if (!file.read(reinterpret_cast<char*>(code.data()), size)) throw std::runtime_error("Failed to read file");
    return code;
}

}  // namespace Muyo
