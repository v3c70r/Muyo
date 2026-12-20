/// @file
/// @brief The result of SPIR-V reflection: descriptor bindings, push constants, IO variables, entry points
///        and specialization constants (device layer).
#pragma once
#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
namespace Muyo
{
// Interface structure
/// The words of a SPIR-V module, as `ReadSpirvFile` and `FetchShaderReflection` pass them around.
using SpirvCode = std::vector<uint32_t>;
/// The result of reflecting SPIR-V modules: the descriptor bindings, push-constant blocks, IO variables,
/// entry points and specialization constants they declare.
///
/// `FetchShaderReflection` fills one from a single module and `MergeShaderReflections` folds the
/// reflections of several shader stages into one: bindings with the same `set` and `binding` become a
/// single record with the stage flags OR'd, overlapping push-constant ranges are combined, and every
/// other list keeps its unique records. The render graph builds a node from the merged reflection of its
/// shaders: it rejects a node that still declares descriptor bindings (the graph path is heap-only),
/// takes the node's push-constant ranges from `pushConstantRanges` and checks the specialization
/// constants the node supplies against `specializationConstants`.
struct ShaderReflection
{
    /// One descriptor binding a shader declares: where it sits in the set / binding space, and what it is.
    struct DescriptorBinding
    {
        uint32_t set;                           ///< Descriptor set number the shader declares.
        uint32_t binding;                       ///< Binding number within that set.
        VkDescriptorType type;                  ///< The descriptor type of the binding.
        uint32_t count;                         ///< Array count: the product of `arrayDims`; 1 when not an array.
        VkShaderStageFlags stageFlags;          ///< Stage the binding was reflected from; a merge ORs the flags.
        std::string name;                       ///< Reflected name of the binding; empty when reflection reports none.
        std::vector<uint32_t> arrayDims;        ///< Array dimension lengths; empty when the binding is not an array.
        VkDescriptorBindingFlags bindingFlags;  ///< Always zero: SPIRV-Reflect does not expose binding flags.
    };
    std::vector<DescriptorBinding> descriptorBindings;  ///< One record per descriptor binding the shaders declare.

    /// One push-constant block a shader declares, as the byte range it occupies.
    struct PushConstantRange
    {
        uint32_t offset;                ///< Byte offset of the lowest member of the push-constant block.
        uint32_t size;                  ///< Size of the push-constant block in bytes.
        VkShaderStageFlags stageFlags;  ///< Stage the block was reflected from; a merge ORs the flags.
    };
    std::vector<PushConstantRange> pushConstantRanges;  ///< One record per push-constant block the shaders declare.

    /// One input or output variable of a shader: its location, its format and its array shape.
    struct IOVariable
    {
        /// IO location index the variable is assigned to.
        uint32_t location;
        /// Reflected name of the variable; empty when reflection reports none.
        std::string name;
        /// The variable's format as reflection reports it, a `SpvReflectFormat` value stored as a raw number.
        uint32_t type;  // Optionally use VkFormat or custom enum
        /// Array dimension lengths; empty when the variable is not an array.
        std::vector<uint32_t> arrayDims;
        /// True when the variable carries the SPIR-V `BuiltIn` decoration.
        bool isBuiltIn;
        /// Name of the built-in variable, the same string as `name`; empty unless `isBuiltIn` is true.
        std::string builtInName;  // if isBuiltIn
        bool operator==(const IOVariable& other) const
        {
            return location == other.location && name == other.name && type == other.type &&
                   arrayDims == other.arrayDims && isBuiltIn == other.isBuiltIn && builtInName == other.builtInName;
        }
    };
    std::vector<IOVariable> inputVariables;   ///< One record per input variable the shaders declare.
    std::vector<IOVariable> outputVariables;  ///< One record per output variable the shaders declare.

    /// The local size of a compute entry point, in invocations along each workgroup dimension.
    struct WorkgroupSize
    {
        /// @var uint32_t WorkgroupSize::x
        /// Invocations along the x dimension of the workgroup.
        /// @var uint32_t WorkgroupSize::y
        /// Invocations along the y dimension of the workgroup.
        /// @var uint32_t WorkgroupSize::z
        /// Invocations along the z dimension of the workgroup.
        uint32_t x, y, z;
        bool operator==(const WorkgroupSize& other) const { return x == other.x && y == other.y && z == other.z; }
    };
    /// One entry point a module declares: its name, its stage and, for compute shaders, its local size.
    struct EntryPoint
    {
        std::string name;                            ///< Name of the entry point; empty when reflection reports none.
        VkShaderStageFlagBits stage;                 ///< The stage the entry point runs on.
        std::optional<WorkgroupSize> workgroupSize;  ///< Local size of a compute entry point; unset for other stages.

        bool operator==(const EntryPoint& other) const
        {
            return name == other.name && stage == other.stage && workgroupSize == other.workgroupSize;
        }
    };
    std::vector<EntryPoint> entryPoints;  ///< One record per entry point the shaders declare.

    /// A shader specialization constant, as the SPIR-V declares it.
    ///
    /// The value is raw rather than typed because that is what reflection reports: a type description
    /// plus a byte size, not one of the `SpvReflectFormat` values an earlier revision assumed (there is
    /// no `format` field on the reflect struct at all, which is why the original fill-in was left
    /// unimplemented). Raw is also what `VkSpecializationInfo` consumes, and it is correct where a `uint32_t`
    /// was not: a 64-bit constant's default is 8 bytes.
    struct SpecializationConstant
    {
        uint32_t id = 0;                          ///< `constant_id` as declared by the shader.
        std::string name;                         ///< Debug name, from reflection.
        uint32_t size = 0;                        ///< Default size in bytes: 4 for 8/16/32-bit, 8 for 64-bit.
        std::array<std::byte, 8> defaultValue{};  ///< Little-endian raw bytes; the first `size` are meaningful.
        bool operator==(const SpecializationConstant& other) const
        {
            return id == other.id && name == other.name && size == other.size && defaultValue == other.defaultValue;
        }
    };
    std::vector<SpecializationConstant> specializationConstants;  ///< One record per specialization constant.

    /// One ray-tracing entry point: its stage, its name, and the sizes of its ray payload and hit attributes.
    struct RayTracingInfo
    {
        VkShaderStageFlagBits stage;  ///< Stage the ray-tracing shader runs on.
        std::string entryPoint;       ///< Name of the ray-tracing entry point.
        uint32_t payloadSize;         ///< Ray payload size in bytes.
        uint32_t attributeSize;       ///< Hit attribute size in bytes.
        bool operator==(const RayTracingInfo& other) const
        {
            return stage == other.stage && entryPoint == other.entryPoint && payloadSize == other.payloadSize &&
                   attributeSize == other.attributeSize;
        }
    };
    std::vector<RayTracingInfo> rayTracingInfos;  ///< Ray-tracing records; not filled by `FetchShaderReflection`.

    /// One input attachment a shader declares: its descriptor binding and input attachment index.
    struct InputAttachment
    {
        uint32_t set;                   ///< Descriptor set number of the input attachment.
        uint32_t binding;               ///< Binding number of the input attachment.
        uint32_t inputAttachmentIndex;  ///< Input attachment index the shader assigns.
        std::string name;               ///< Reflected name of the input attachment.
        bool operator==(const InputAttachment& other) const
        {
            return set == other.set && binding == other.binding && inputAttachmentIndex == other.inputAttachmentIndex &&
                   name == other.name;
        }
    };
    std::vector<InputAttachment> inputAttachments;  ///< Input attachments; not filled by `FetchShaderReflection`.

    /// One descriptor binding's SPIR-V decorations: whether the shader reads or writes the resource, and
    /// whether the resource is coherent and volatile.
    struct ResourceDecoration
    {
        uint32_t set;      ///< Descriptor set number of the decorated resource.
        uint32_t binding;  ///< Binding number of the decorated resource.
        bool readonly;     ///< True when the shader declares the resource read-only (`NonWritable`).
        bool writeonly;    ///< True when the shader declares the resource write-only (`NonReadable`).
        bool coherent;     ///< True when the shader declares the resource `Coherent`.
        bool volatile_;    ///< True when the shader declares the resource `Volatile`.
        bool operator==(const ResourceDecoration& other) const
        {
            return set == other.set && binding == other.binding && readonly == other.readonly &&
                   writeonly == other.writeonly && coherent == other.coherent && volatile_ == other.volatile_;
        }
    };
    /// Resource decoration records; not filled by `FetchShaderReflection`.
    std::vector<ResourceDecoration> resourceDecorations;

    /// Required Vulkan feature names, as the module's SPIR-V capabilities demand them (`rayQuery`,
    /// `shaderFloat16`, `shaderInt8`, `storageBuffer8BitAccess`...). Filled by `FetchShaderReflection` from the
    /// module's `OpCapability` instructions and deduplicated in first-seen order; the names match
    /// `FeatureTierName(FeatureTier)` for the tiers the device models, so a graph can reject a shader whose
    /// optional feature the device did not enable before `vkCreateShaderModule` runs.
    std::vector<std::string> requiredFeatures;
    /// True when the module declares an acceleration-structure type (`OpTypeAccelerationStructureKHR`).
    ///
    /// A module that reads or traces a TLAS declares the type even when it obtains the structure as a
    /// root-data device address converted with `OpConvertUToAccelerationStructureKHR` (M5, #399). The
    /// graph uses this flag to require an `ACCEL_STRUCTURE` READ use on the node and to verify the
    /// acceleration-structure tier before `vkCreateShaderModule` runs.
    bool bUsesAccelerationStructure = false;
    std::vector<std::string> requiredExtensions;  ///< Required extension names; not filled by `FetchShaderReflection`.
};
}  // namespace Muyo
