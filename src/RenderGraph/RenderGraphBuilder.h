#pragma once
/// @file
/// @brief Declares a frame as resources and nodes; `Build()` compiles it and `Execute()` runs it
///        (RenderGraph).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// The public headers below are the builder's *entire* interface. Its private state lives in an
// out-of-line `Impl` (defined in RenderGraphBuilder.cpp), so this header no longer pulls in the
// implementation headers that describe that state - the package can install the public surface only
// (#297). Do not include an internal header here: the out-of-tree consumer probe compiles against an
// installed prefix with no `include/Muyo/detail/RenderGraph/`.
#include "CompiledRenderGraph.h"
#include "DescriptorHeapService.h"
#include "PSODesc.h"
#include "RenderGraphExecuteInfo.h"
#include "RenderGraphExecutionPlan.h"
#include "RenderGraphNodeContext.h"
#include "RenderGraphNodeResource.h"
#include "RenderGraphResourceDesc.h"
#include "RenderGraphResourceHandle.h"
#include "RenderGraphResources.h"
#include "RenderGraphTrace.h"
#include "ShaderSourceProvider.h"
#include "TransientMemoryPlan.h"

namespace Muyo
{
class VkRenderDevice;
}  // namespace Muyo

namespace Muyo::RenderGraph
{
class PipelineCache;
class ShaderCache;

/// Map of every declared resource handle to its allocation description.
using ResourceDescRegistry = std::unordered_map<ResourceHandle, ResourceDesc>;

/// Maximum number of shader stages a node may declare (vertex + fragment, or raygen/miss/hit...).
static constexpr int MAX_SHADER_STAGES = 8;

/// A value supplied for one of a shader's specialization constants.
///
/// Its width is deliberately absent: the shader's reflection knows whether the constant is 8, 16, 32 or
/// 64 bits, so the graph takes the width from there. A caller therefore cannot disagree with the shader
/// about the size of its own constant, which is the failure a raw byte array invites.
struct SpecializationValue
{
    uint32_t id = 0;     ///< The `constant_id` the shader declared.
    uint64_t value = 0;  ///< Interpreted as the constant's declared width, little-endian.
};

/// User-facing declaration of a single render graph node (pass).
struct RenderGraphNodeCreateInfo
{
    std::string nodeName;                       ///< Unique node name (used by AddDependency).
    QueueType queueType = QueueType::GRAPHICS;  ///< Queue the node runs on.
    /// Opt-in: only when set (and queueType == COMPUTE) may the node run concurrently with the graphics
    /// queue. Without it the node is recorded on the graphics queue, so no cross-queue work is generated.
    ///
    /// On a device without a dedicated compute family the node still gets its own compute segment, but on
    /// the graphics family, so it is **serialised rather than concurrent**. `Build()` warns once, and
    /// `RenderDevice::IsComputeQueueDedicated()` is the query an author uses to choose per device.
    bool async = false;
    std::vector<ResourceUse> resourceUses;  ///< Resources the node reads/writes.
    /// Shader names for graphics (vertex + fragment, mesh + fragment, or task + mesh + fragment) or compute.
    /// Must be empty on `CPU` and `COPY` nodes, which create no pipeline.
    ///
    /// For a graphics node the stage each module implements is derived from its reflected `main` entry
    /// point, so declaration order is not significant; the layout must be one of the three supported sets
    /// and is rejected by name otherwise. A mesh pipeline has no vertex input stage and rejects
    /// `VERTEX_BUFFER`/`INDEX_BUFFER` uses; its vertex-input and `inputAssembly` fields are ignored by the
    /// vertex pipeline path, and `Build()` rejects a non-empty `PSODesc::vertexInput`,
    /// `VertexInputMode::CUSTOM`, or mesh-forbidden dynamic states by name.
    std::vector<std::string> shaderNames;
    /// Values for this node's shader specialization constants, by `constant_id`.
    ///
    /// A shader that declares a constant and is not given one keeps the default baked into its SPIR-V,
    /// which is rarely what a caller wants: llama.cpp's compute shaders make the workgroup size and the
    /// operand types specialization constants, so the baked defaults read out of bounds or compute the
    /// wrong shape. An id that none of the node's shaders declare is a Build() error rather than an
    /// ignored entry, because the driver ignores unknown ids silently and the symptom would be a wrong
    /// number rather than a failure.
    std::vector<SpecializationValue> specializationConstants;
    /// Ray tracing only: ray generation / miss / closest-hit shader names, in that order. Must be empty on
    /// `CPU` and `COPY` nodes, which create no pipeline.
    /// When queueType == RAY_TRACING these are compiled into a heap-flagged ray tracing pipeline (with a
    /// graph-managed shader binding table) and the node automatically issues vkCmdTraceRaysKHR over the
    /// extent of its first STORAGE_IMAGE resource. A TLAS reaches the shaders as a device address in root
    /// data (`GetAccelerationStructureAddress`, converted with `OpConvertUToAccelerationStructureKHR`), and
    /// the storage image and buffer handles reach them through `GetHeapIndex` and `PushData`, like every
    /// other heap node; acceleration structures have no heap slot (M5, #399).
    std::vector<std::string> rtShaderNames;
    /// Graphics pipeline state (ignored for compute/RT). `Build()` validates the complete descriptor,
    /// including a custom/no-vertex-input declaration and the configurable dynamic-state list.
    PSODesc psoDesc = {};
    uint32_t costHint = 1;  ///< Reserved for the future scheduler.
    /// Optional clear values for the node's colour and present attachments, in attachment declaration order.
    /// Depth/stencil attachments use `depthStencilClearValue` instead; this vector does not index them.
    std::vector<VkClearValue> attachmentClearValues;
    /// Optional clear value for the node's depth/stencil attachment.
    ///
    /// Used only when the node's first use of its depth/stencil attachment is a `WRITE`, so the graph
    /// clears it. When unset, the attachment keeps the graph's default clear `{1.0f, 0}`. A reversed-Z
    /// node declares `{.depth = 0.0f, .stencil = 0}`; `depth` must be finite and in [0, 1] because the
    /// graph does not enable `VK_EXT_depth_range_unrestricted`, and `stencil` must be in [0, 255].
    /// `AddNode()` rejects a declared value on a node without a `DEPTH_STENCIL_ATTACHMENT` use, and a
    /// non-zero `stencil` on a depth-only format.
    std::optional<VkClearDepthStencilValue> depthStencilClearValue = std::nullopt;
    /// Multisample resolves the node performs. Each entry pairs a multisampled rendered attachment use with a
    /// single-sampled `RESOLVE_ATTACHMENT` target use and gives the resolve mode(s); see `ResolveAttachment`.
    ///
    /// The target must also appear in `resourceUses` as a `WRITE` use with role `RESOLVE_ATTACHMENT`, and
    /// every `RESOLVE_ATTACHMENT` use must be named as a target; `AddNode()` rejects an unpaired or malformed
    /// declaration by name. `Build()` and `Execute()` validate the pairing (source multisampled, target
    /// single-sampled, same format and effective extent, device-supported modes and target attachment usage)
    /// and set the source attachment's `VkRenderingAttachmentInfo::resolveMode`, `resolveImageView` and
    /// `resolveImageLayout`, so the resolve runs as part of the node's dynamic-rendering instance.
    std::vector<ResolveAttachment> resolveAttachments;
    RenderGraphNodeCallback execute;  ///< Records the node's work.
};

/// Check a node declaration's shape without building a graph.
///
/// `AddNode()` runs this before storing a node, so a declaration error is reported at the call that made
/// it rather than later at `Build()`. A host can call it directly to validate a declaration before it
/// constructs a builder or a device.
/// This is the pre-shader-load half of graph validation: it checks counts and queue types but cannot see
/// reflected stage sets. `AddNode()` additionally derives and validates the graphics stage layout from
/// the loaded shaders.
/// @param nodeCreateInfo Declaration to validate.
/// @throws std::runtime_error if a node that is not `CPU` has no `execute` callback; a graphics node
///         declares shaders other than two (vertex + fragment or mesh + fragment) or three (task + mesh +
///         fragment); a compute node declares anything other than one shader; a graphics or compute node
///         declares `rtShaderNames`, or a ray-tracing node declares `shaderNames`; or a `CPU`/`COPY` node
///         declares any `shaderNames` or `rtShaderNames` (those queue types create no pipeline, so shader
///         names on them would be ignored - and before #375 still acquired heap descriptors no pipeline
///         read). It also rejects a `depthStencilClearValue` without a `DEPTH_STENCIL_ATTACHMENT` use, a
///         depth outside [0, 1], a stencil above 255, or more than one depth/stencil attachment use. A
///         `resolveAttachments` declaration is rejected when an entry names a source that is not a rendered
///         attachment use, a target that is not a `RESOLVE_ATTACHMENT` `WRITE` use, a duplicate source or
///         target, a colour source with `MIN`/`MAX`/`NONE` or a stencil mode, a depth/stencil source with
///         both modes `NONE`, or an invalid mode value; and a `RESOLVE_ATTACHMENT` use with no pairing is
///         rejected by name.
void ValidateNodeShape(const RenderGraphNodeCreateInfo& nodeCreateInfo);

/// The host's capture-tool marker for a node scope.
///
/// A capture backend is host policy, and the graph must not reach one: `src/Debug/ScopedMarker.h` composes
/// this behaviour for the engine, and the graph used to depend on it just to emit a node marker (#272).
/// A host that wants marker scopes implements this interface around its backend and passes it in
/// `RenderGraphServices::captureMarker`; without one the graph emits only the Vulkan debug label.
class IGraphCaptureMarker
{
public:
    /// Destroy the marker. The host owns it and must outlive the builder that refers to it.
    virtual ~IGraphCaptureMarker() = default;
    /// Open a marker for a node.
    /// @param name Marker name, which is the node's name.
    virtual void Begin(const std::string& name) = 0;
    /// Close the marker opened by the matching `Begin`.
    virtual void End() = 0;
};

/// The services a graph is *given*, rather than looking up as globals (#53).
///
/// The split follows the design document: the graph owns the **policy** - transient lifetimes, barriers,
/// scheduling, descriptor content - while the **mechanism** belongs to the host. The device, the memory
/// and the descriptors are the host's, so they arrive by construction. The graph has no process-wide
/// fallback: the caller supplies the device and the resource allocator; when `descriptorHeap` is null and
/// the device has the descriptor heap enabled, the builder creates a default heap service it owns.
///
/// A host may also supply the shader **bytes** instead of relying on the graph's file lookup: see
/// `shaderSource`. The graph owns pipeline creation, so it still compiles the pipelines, but no longer
/// owns the decision of where a shader lives.
struct RenderGraphServices
{
    /// Device the graph creates pipelines, command buffers and synchronisation with. Required.
    VkRenderDevice* device = nullptr;
    /// Allocates the graph's declared resources. Required.
    ///
    /// The graph owns the policy (what to allocate, aliasing, reuse) and receives the mechanism as this
    /// interface. In this repository `muyo_device`'s `VkGraphResourceAllocator` implements it; a consumer
    /// with its own memory manager implements it instead. No engine resource type appears here (#272).
    IGraphResourceAllocator* resourceAllocator = nullptr;
    /// The B-track heap service. Required for every GPU node since B1b; the graph rejects a missing
    /// service by name. The descriptor-set allocator is no longer a graph service.
    ///
    /// The graph's `Build()` capacity preflight counts only the descriptors the graph itself acquires;
    /// direct host `Acquire*` calls on the same service are not in that ledger. When the host shares the
    /// service, `DescriptorHeapService`'s own exhaustion errors still name the region, the count needed
    /// and the configured capacity (#340).
    DescriptorHeapService* descriptorHeap = nullptr;
    /// Optional pipeline cache shared by every builder that is given the same instance (#17).
    ///
    /// When null, each builder keeps the per-builder cache it has always had and owns its entries. When
    /// set, a cached pipeline belongs to this object and the builder only borrows it: destroying one
    /// builder, or calling its `ReleaseCachedDeviceObjects()` for a swapchain recreation, therefore does
    /// not invalidate a pipeline another builder or graph still uses. The cache is device-scoped, must
    /// outlive every builder that refers to it, and is validated against the builder's `VkDevice` at
    /// construction. See `PipelineCache`. The cache also owns a `VkPipelineCache`, and every pipeline a
    /// builder creates is recorded in it, so its serialized data survives a process restart when the
    /// caller loads it back.
    PipelineCache* pipelineCache = nullptr;
    /// Optional host capture-tool marker, opened and closed around each node's recorded scope.
    ///
    /// Null means no capture markers; the Vulkan debug label is emitted either way. See
    /// `IGraphCaptureMarker` for why this is injected rather than reached through the engine.
    IGraphCaptureMarker* captureMarker = nullptr;
    /// Optional shader module/reflection cache shared by every builder that is given the same instance
    /// (#17). When null, each builder loads and owns its shader modules as before.
    ///
    /// A shared entry is keyed by shader name and SPIR-V content and owns its `VkShaderModule`; the
    /// builder only resolves it. The cache must outlive every builder that refers to it and is validated
    /// against the builder's `VkDevice` at construction. See `ShaderCache`.
    ShaderCache* shaderCache = nullptr;
    /// Optional source of every shader a node declares (#292).
    ///
    /// Null selects the graph's default, which reads `shaders/<shaderName>.spv` from the process's
    /// working directory - the behaviour the renderer relies on. Set this to a
    /// `FileShaderSourceProvider` with another search path, or to a host implementation that returns
    /// SPIR-V words from memory, and the graph asks it instead of opening a file. The builder does not
    /// own the provider: it must outlive the builder, and every shader is loaded during `AddNode()`.
    /// A missing shader makes `AddNode()` throw its named "could not be loaded" error; see
    /// `IShaderSourceProvider` for the failure modes a provider may report.
    const IShaderSourceProvider* shaderSource = nullptr;
};

/// Declares and runs a render graph.
///
/// Typical use:
/// @code
/// RenderGraphBuilder builder(RenderGraphServices{.device = device,
///                                               .resourceAllocator = &allocator,
///                                               .descriptorHeap = &heap});
/// builder.AddResource("Color", ImageResourceDesc{ .format = ..., .extent = ..., .usage = ... });
/// builder.ImportResource("Vertices", &vertexBuffer);  // an IGraphBuffer the caller owns
/// builder.AddNode({ .nodeName = "Opaque", .queueType = QueueType::GRAPHICS, ... });
/// builder.Build();
/// builder.Execute();
/// @endcode
///
/// `Build()` is idempotent for a fixed declaration: it topologically sorts the nodes, allocates
/// graph-owned resources, writes descriptor-heap slots, compiles pipelines and plans barriers. A repeated
/// build reuses the allocations, the compiled pipelines, the descriptor slots and - crucially - the
/// per-slot transient arenas, so a per-frame `Build()` does not reallocate a graph-owned transient. A
/// changed transient declaration or plan drains every in-flight execution before the old arenas are
/// destroyed; an unchanged plan never drains. `Execute()` records and submits the frame, splitting work
/// across queues when nodes opt into async compute.
class RenderGraphBuilder
{
public:
    /// Creates a builder over services the caller owns.
    /// @param services The device, resource allocator and descriptor allocator the graph uses. Each is
    ///                 required; a missing one is reported by name rather than dereferenced later, and
    ///                 the check throws so it survives `NDEBUG`.
    /// @param inFlightCount How many executions may be in flight at once. The default of 1 serialises
    ///                 them. Above 1, each slot owns its command buffers, root arena and a complete copy
    ///                 of the graph's transients (see `GetTransientMemoryPlan()`), and imported resources
    ///                 are bound per execution from that slot's descriptor ring. A graph-owned
    ///                 `Persistent` resource is shared by every execution and is therefore rejected
    ///                 above one slot; a caller that needs per-execution content imports it and
    ///                 re-points the handle between executions (#83).
    explicit RenderGraphBuilder(const RenderGraphServices& services, uint32_t inFlightCount = 1);
    /// Releases the pipelines this builder created and its command buffers. A pipeline borrowed from an
    /// injected `PipelineCache` is not released: that cache owns it and may still serve another builder.
    ~RenderGraphBuilder();

    /// The graph the last successful `Build()` compiled.
    /// @return The compiled graph; empty before the first `Build()` and after a failed one. Exposed for
    ///         diagnostics and tests that inspect the compiled pipelines.
    const CompiledRenderGraph& GetCompiledGraph() const;

    /// Block until every submitted execution has completed. Does not record or submit work; use it
    /// before reading back an imported resource written by a non-blocking Execute(). Any pending timing
    /// traces are read back and delivered to the timing sink first.
    void WaitIdle();

    /// Release the descriptor slots and the pipelines this builder owns from earlier Builds. Call only
    /// when every execution that used them has completed - the app's swapchain recreation does this right
    /// after `vkDeviceWaitIdle`. The next Build recreates what it needs; graph-owned resources are
    /// untouched.
    ///
    /// A pipeline borrowed from an injected `PipelineCache` is deliberately left alone: another graph may
    /// still be using it, and the cache is the thing that knows when it is safe to release entries. The
    /// swapchain's formats are part of the pipeline key, so a recreated swapchain with a different format
    /// compiles a new pipeline on the next Build rather than reusing one built for the old format.
    void ReleaseCachedDeviceObjects();

    // ── Resource declaration (data) ──────────────────────────────────────────
    /// Declare a graph-owned resource. It is allocated at `Build()` from `desc`.
    /// @param handle Name the graph and the nodes use for it.
    /// @param desc   Allocation: buffer size, or image format/extent/usage, plus its lifetime.
    /// @return `*this` for chaining.
    /// @throws std::runtime_error if `desc` cannot describe an allocation - a zero `count`/`stride`, a
    ///         zero extent, `VK_FORMAT_UNDEFINED`, zero mips/layers, an invalid `sampleCount`, a multisampled
    ///         image with more than one mip level (`VUID-VkImageCreateInfo-samples-02257`), or `usage == 0` -
    ///         or if it asks for `ResourceLifetime::Imported`; use `ImportResource` for a resource the graph
    ///         does not own.
    RenderGraphBuilder& AddResource(const ResourceHandle& handle, ResourceDesc desc);
    /// Register an externally owned resource (mesh buffers, scene data, TLAS...). Not allocated
    /// or freed by the graph.
    ///
    /// A buffer a node binds through the descriptor heap (`STORAGE_BUFFER`, `UNIFORM_BUFFER` or
    /// `DRAW_COMMAND_BUFFER`) must have been created with `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`: the
    /// graph cannot change an imported buffer's usage, and `Build()` rejects one without the bit naming the
    /// resource and the missing usage (#337). A graph-owned buffer bound the same way is allocated with the
    /// bit added automatically.
    ///
    /// Re-importing a handle may re-point it between executions (#83) or before `Build()`, but the
    /// replacement must keep the same `ResourceKind`: `Build()`'s ring-capacity ledger and `Execute()`'s
    /// descriptor binding classify a use from the resolved resource's kind.
    ///
    /// An **acceleration structure** is validated when it is imported (M6, #400): the structure handle, its
    /// backing buffer and device address must be present and the address 256-byte aligned, and the backing
    /// buffer must carry `VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR` and
    /// `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`; `Build()`, `Execute()` and `GetAccelerationStructureAddress()`
    /// re-check them, so an import mutated or re-pointed after import is still rejected. An acceleration
    /// structure import is kind-stable: re-importing that handle with a buffer or image is rejected rather than
    /// silently changing what the AS uses address. Prefer one import per structure; an in-place refit keeps the
    /// handle and address and needs no re-import, while a recreated structure is a new import whose address the
    /// per-execution root data resolves. The imported handle, device address, backing buffer and backing usage
    /// are captured at import: changing any of them in place without re-importing is rejected at `Build()` and
    /// `Execute()`, naming the node and structure.
    ///
    /// The graph only calls the const interface on an imported resource and never writes it itself, but
    /// the resolver hands resources back as mutable pointers for host upload and readback (see
    /// `ResolveResource`); `resource` is therefore `IGraphResource*`. The caller owns the object and must
    /// keep it alive for every builder and execution that names it.
    ///
    /// @param handle Name the graph and the nodes use for it.
    /// @param resource The resource; the graph never frees it.
    /// @param currentLayout For an imported **image**, the layout it is in when an execution begins.
    ///        The default, `VK_IMAGE_LAYOUT_UNDEFINED`, promises nothing about its contents: the first
    ///        node to use it transitions from `UNDEFINED`, which discards them. A caller importing
    ///        content produced outside the graph - a scene pass that has not been ported yet, or a
    ///        capture - passes the layout that content is in, and the graph's first-use barrier
    ///        transitions from there instead. The stated layout covers every mip level and array layer, so
    ///        a first use with an `imageRange` transitions only its rectangle from that layout and leaves
    ///        the rest of the image in it. The graph cannot see the caller's outside writes, so the
    ///        statement has to stay true for every execution; re-import when the layout changes. A
    ///        non-`UNDEFINED` layout on a non-image is rejected.
    ///        An imported image must report its created format, extent, mip/layer counts and sample count
    ///        through `IGraphImage` (`GetImageFormat()`, `GetImageExtent()`, `GetImageMipCount()`,
    ///        `GetImageLayerCount()`, `GetImageSampleCount()`); `Build()` and `Execute()` validate a resolve
    ///        pairing and a pipeline's sample count against those values.
    /// @return `*this` for chaining.
    /// @throws std::runtime_error if `resource` is null, if `currentLayout` is non-`UNDEFINED` on a non-image,
    ///         if an acceleration-structure handle is re-imported with another resource kind, or if an
    ///         imported acceleration structure violates the backing-buffer, handle or 256-byte address
    ///         contract.
    RenderGraphBuilder& ImportResource(const ResourceHandle& handle, IGraphResource* resource,
                                       VkImageLayout currentLayout = VK_IMAGE_LAYOUT_UNDEFINED);

    /// The allocation description a graph-owned resource was declared with.
    /// @param handle The resource to look up.
    /// @return The allocation description, or an empty optional for an imported or unknown resource.
    std::optional<ResourceDesc> GetResourceDesc(const ResourceHandle& handle) const;

    /// Resolve a handle to the resource it names: an imported resource first, then the execution
    /// slot's transient copy, then a graph-owned persistent resource.
    ///
    /// This is the graph's own resolution order, exposed because a caller that uploads to or reads back
    /// what a node wrote to a graph-owned resource needs the same answer the graph's barrier and
    /// descriptor paths use. A graph-owned resource is deliberately **not** exposed anywhere else: the
    /// graph owns its object and memory, and a second resource under one name would have a different
    /// lifetime and a different address.
    ///
    /// **The returned pointer is mutable.** The host's upload and readback interface on `IGraphBuffer`
    /// (`Map`, `Unmap`, `SetData`) is non-const, and the graph owns the objects it allocates, so a host
    /// uploads to or reads back a graph-owned buffer through the resolved pointer without a `const_cast`.
    /// The method itself is `const` because resolving changes none of the builder's declaration or plan
    /// state; the resource it names is writable. An imported resource is the caller's object and is
    /// returned the same way the caller imported it (mutable, as `ImportResource` takes `IGraphResource*`).
    ///
    /// **A transient is per in-flight slot.** Each execution owns a complete copy of the graph's
    /// transients, so the answer is the copy belonging to the most recent execution's slot; before the
    /// first execution it is slot 0's. A caller reading back after `WaitIdle()` therefore sees what the
    /// last execution used, while a node callback during `Execute()` sees the execution's own copy. A
    /// host write through the resolver lands in that slot's copy too, so a write that must be seen by the
    /// next execution either targets a `Persistent` resource or keeps the graph at one execution in
    /// flight. A caller that needs a *specific* past execution's content must copy it into an imported
    /// resource, or keep at most one execution in flight.
    /// @param handle Resource handle.
    /// @return The resource as a mutable pointer, or nullptr when the handle names nothing the graph can
    ///         see.
    IGraphResource* ResolveResource(const ResourceHandle& handle) const;

    /// The transient memory plan of the last build.
    /// @return The last build's transient memory plan: the blocks, their slots, and the two byte totals
    ///         for **one in-flight slot**. The builder allocates one copy of this plan per slot, so the
    ///         graph's total transient memory is `reservedBytes * inFlightCount`; the plan is shared
    ///         because every slot binds the same resources at the same offsets. `reservedBytes <
    ///         individualBytes` is what sharing memory looks like from outside, and `reservedBytes ==
    ///         individualBytes` is a legitimate answer for a graph whose transients all overlap in time.
    ///         Empty before the first build.
    const TransientMemoryPlan& GetTransientMemoryPlan() const;

    // ── Node declaration ─────────────────────────────────────────────────────
    /// Declare a node.
    /// @param nodeCreateInfo The node's name, queue, shaders, resource uses, pipeline state and execute
    ///                       callback.
    /// @throws std::runtime_error if the name is already used; a resource use names something neither
    ///         declared with `AddResource` nor imported; a use's `kind` or `usage` does not agree with the
    ///         resource it names (a sampled-only image bound as `STORAGE_IMAGE`, an image role on a
    ///         buffer); a node's shader count does not match its queue type; a `CPU`/`COPY` node declares
    ///         any shaders; a non-CPU node has no `execute` callback; its attachments resolve to different
    ///         extents; a graphics node's reflected stage layout is malformed (duplicate stages, vertex
    ///         mixed with mesh, a missing fragment, a task stage without a mesh stage, or a non-graphics
    ///         stage); a mesh or task shader stage is used on a device that did not enable its feature; or
    ///         a mesh pipeline declares a `VERTEX_BUFFER` or `INDEX_BUFFER` use. A shader whose SPIR-V
    ///         capabilities require a tier the device did not enable (`rayQuery`, `rayTracingPipeline`,
    ///         `shaderFloat16`, `shaderInt8`, the 8-bit/dot-product bits...) is rejected by name, as is a
    ///         ray-tracing shader stage without the RT pipeline tier. A shader that declares an
    ///         acceleration-structure type (`OpTypeAccelerationStructureKHR`) requires the
    ///         `accelerationStructure` tier and an `ACCEL_STRUCTURE` READ use on the node: the graph binds
    ///         the structure through a root-data device address, not a descriptor-heap slot (M5, #399), and
    ///         the use is what emits the build-to-read barrier and keeps it alive. An acceleration-structure
    ///         use is stage- and tier-aware: a compute or graphics read needs `rayQuery`, a ray-tracing read
    ///         needs `rayTracingPipeline`, a write needs `accelerationStructure`, and each is rejected naming
    ///         the node, resource and missing tier. Shader load and stage feature failures are reported before
    ///         a module is created, so a missing feature is a named graph error rather than a
    ///         validation-layer abort.
    ///
    ///         It also validates each image's optional `imageRange` against the declared or imported mip
    ///         level and array layer counts, naming the node and resource; a range on a non-image, an empty
    ///         range, or one extending past the image is rejected here. For a rendered attachment
    ///         (`COLOR_ATTACHMENT`, `DEPTH_STENCIL_ATTACHMENT` or `PRESENT`) or resolve target
    ///         (`RESOLVE_ATTACHMENT`) the effective range must cover exactly one mip level and one array
    ///         layer: without a range the graph attaches the image's whole-image view, so a multi-mip or
    ///         multi-layer image is rejected by name (a multi-mip view would violate
    ///         `VUID-VkRenderingAttachmentInfo-imageView-12486`, and a multi-layer view would render only
    ///         layer 0); with an explicit single-mip, single-layer `imageRange` a graph-owned image attaches
    ///         a per-use view of that cell (#404, M12b). An imported image attaches the caller's whole-image
    ///         view, so it still needs a single-mip, single-layer image and a partial range on it is rejected
    ///         by name.
    ///
    ///         A `resolveAttachments` entry must pair a rendered attachment source with a
    ///         `RESOLVE_ATTACHMENT` `WRITE` image target; every `RESOLVE_ATTACHMENT` use must be a target,
    ///         sources and targets are unique and distinct, a colour source accepts only `SAMPLE_ZERO` or
    ///         `AVERAGE`, and a depth/stencil source needs at least one non-`NONE` mode. Those declaration
    ///         errors are reported here by name; the compatibility and device-support checks run at
    ///         `Build()`/`Execute()`.
    void AddNode(const RenderGraphNodeCreateInfo& nodeCreateInfo);
    /// Add an ordering edge: `toNode` runs after `fromNode`. Throws if either node is unknown or
    /// if the edge would create a cycle.
    /// @param fromNode The node that must run first.
    /// @param toNode The node that runs after it.
    void AddDependency(const std::string& fromNode, const std::string& toNode);

    // ── Build / Execute ──────────────────────────────────────────────────────
    /// Compile the graph: topological sort, resource allocation, pipeline/descriptor compilation
    /// and barrier planning. Call after all resources and nodes are declared.
    ///
    /// Pipelines are cached across builds - including ray-tracing pipelines - on the builder or the
    /// injected `PipelineCache`, so a per-frame `Build()` borrows a pipeline an in-flight execution may
    /// still use instead of destroying it (#253). The ray-tracing shader binding table is retained per
    /// node: an unchanged handle set is not rewritten, and a changed one is written only after the
    /// in-flight executions have drained (#307).
    /// @throws std::runtime_error for a declaration error, naming the node and resource: a dependency
    ///         cycle; a transient read with no writer; an image use range that is empty or outside the mip
    ///         level or array layer counts the image, or a re-pointed import, currently reports; a rendered
    ///         attachment whose effective range does not cover one mip and one layer; a heap-bound imported
    ///         buffer created without `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`; a heap buffer range that
    ///         is out of bounds, misaligned, or above the device's `maxStorageBufferRange` /
    ///         `maxUniformBufferRange`; a graph whose static or per-execution descriptor requirement exceeds
    ///         the injected heap's `Config` (the error names the requirement and the configured capacity); a
    ///         `PSODesc` or shader stage layout that needs an optional device feature the device did not
    ///         enable (for example `meshShader`, `taskShader`, `sampleRateShading`, `rayQuery`,
    ///         `rayTracingPipeline` or `vertexInputDynamicState`); a malformed vertex-input declaration
    ///         (duplicate binding or location, attribute referencing an undeclared binding, zero stride,
    ///         offset outside its stride, undefined format, or a count above the device limits); a
    ///         `VERTEX_BUFFER` use count that does not match the pipeline's vertex binding count; a vertex
    ///         attribute format the device does not report `VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT` for; a
    ///         malformed dynamic-state list (duplicate entry, missing `VIEWPORT`/`SCISSOR`, or
    ///         `VERTEX_INPUT`/`PRIMITIVE_TOPOLOGY` on a mesh pipeline); a graphics node whose rendered
    ///         attachments do not share one
    ///         sample count (`VUID-VkRenderingInfo-multisampledRenderToSingleSampled-06857`) or whose
    ///         pipeline's `PSODesc::multisampleState.sampleCount` does not match them (named with the node,
    ///         image and pipeline sample count); an image format/sample-count pair the device does not support;
    ///         a resolve pairing that is incompatible (source not multisampled, target not single-sampled,
    ///         different format or extent, unsupported resolve mode, missing target attachment usage, or
    ///         depth/stencil resolve modes the device does not report); an
    ///         acceleration-structure use on a queue or device tier that cannot stage it; an acceleration
    ///         structure whose imported handle or backing buffer is null, whose backing buffer lacks a required
    ///         usage bit, whose device address is zero or not 256-byte aligned, or whose identity changed since
    ///         import (M5, #399; M6, #400); and anything else
    ///         `CompileRenderGraphNode` rejects (shader load, specialization ids, a missing heap service).
    ///         `docs/RenderGraph.md` has the failure index.
    void Build();
    /// Run every node once in execution order, inserting barriers between nodes and synchronising
    /// cross-queue handovers.
    void Execute();
    /// Receive the synchronous structural trace of every execution from now on.
    ///
    /// The sink's presence *is* the switch: there is no separate enabled flag to get out of step with it. The trace
    /// is handed over by value, so a sink that keeps history owns it, and a sink that formats it can drop it.
    ///
    /// This trace is structural: it is delivered when the execution is submitted, every GPU interval is
    /// invalid, and `capabilities.timings` is false. Timings are a separate, opt-in asynchronous result; see
    /// `SetTimingSink` and `PollTimings`.
    ///
    /// Cost when unset is one null check per node and per submit; when set, the plan half is strings the compiled
    /// graph already owns.
    /// @param sink Called after each execution is submitted, with that execution's structural record.
    void SetTraceSink(std::function<void(RenderGraphTrace)> sink);

    /// Receive asynchronous GPU timings for every execution from now on.
    ///
    /// Installing a sink opts in to timestamp queries. The graph creates one timestamp query pool per
    /// in-flight slot and queue that can timestamp, records timestamps around each GPU node, each segment
    /// and each whole queue, and reads them back after the execution's timeline value has been reached,
    /// without a queue wait. Each delivered trace is the execution's structural record with its GPU
    /// intervals filled and `capabilities.timings` true; `TraceInterval::valid` is false (never zero) for a
    /// lane that cannot timestamp or a query that was unavailable.
    ///
    /// The sink is called from `PollTimings()`, from `Execute()` when an earlier execution has completed, and
    /// from `WaitIdle()` when it drains, always in execution order. The synchronous `SetTraceSink` trace is
    /// unchanged. Setting a null sink disables timing for subsequent executions; already-recorded results
    /// are delivered to the sink present when they are polled, or dropped when none is installed. Results
    /// still pending when the builder is destroyed are dropped; call `PollTimings()` or `WaitIdle()` first.
    ///
    /// The sink must not re-enter the builder. When no queue family reports a usable `timestampValidBits`,
    /// timing is unavailable and the sink is not called; the structural trace still reports
    /// `capabilities.timings` false and every interval invalid.
    /// @param sink Called once per timed execution, after its query results were read back, in execution
    ///        order.
    void SetTimingSink(std::function<void(RenderGraphTrace)> sink);

    /// Read back completed executions' timings, in execution order, and deliver them to the timing sink.
    ///
    /// Never waits for the GPU and never records or submits work. An execution whose timeline has not
    /// completed stays pending and stops delivery of later executions, so traces arrive in submission order.
    /// Call it after waiting on the execution's own timeline (`RenderGraphExecuteInfo::signalSemaphore` or
    /// `signalFence`), or once per frame; `Execute()` also drains completed executions and `WaitIdle()`
    /// drains all of them.
    /// @return How many timing traces were delivered to the timing sink. Zero when no timing sink is
    ///         installed (pending results are discarded) or no execution has completed yet.
    std::size_t PollTimings();

    /// Record and submit without waiting for the GPU. With `inFlightCount > 1` a second call may record
    /// and submit while the first is still in flight; its transients come from its own arena, and its
    /// imported resources from its own descriptor ring. The builder is single-threaded: one `Execute()`
    /// must return before the next begins, and `Build()` must not run concurrently with one. When a timing
    /// sink is installed, completed earlier executions are read and delivered to it before this execution
    /// is recorded; this execution's own timing trace is read by a later `PollTimings()`, `Execute()` or
    /// `WaitIdle()`.
    ///
    /// An acceleration structure re-pointed since `Build()` is re-validated before recording, so a null
    /// handle, missing backing buffer or zero/misaligned device address fails naming the node and resource
    /// instead of producing a zero-hit trace or a barrier on a null buffer (#399).
    ///
    /// Rebuilding or refitting an imported acceleration structure that an in-flight execution of this builder
    /// is using is rejected by name, naming the node and resource: the graph's barriers are per execution and
    /// do not order one execution against another. Double-buffer the structure with two imports or construct the
    /// builder with `inFlightCount = 1`; sharing a structure read-only across in-flight executions is allowed
    /// (#400). The guard is per builder: two builders that import the same structure must coordinate their
    /// executions themselves.
    ///
    /// Every GPU node's use of an imported or transient image or buffer acquires one slot per execution
    /// from the injected heap's ring, so the heap's `Config::ringSlots` must cover the graph's
    /// per-execution use count; acceleration structures are bound through root data and acquire no slot
    /// (#399). `Build()` rejects an over-capacity graph naming the needed and configured counts, and
    /// `DescriptorHeapService` throws if an execution acquires past the configured ring.
    /// @param info External semaphores to wait on before, and signal after, this execution.
    void Execute(const RenderGraphExecuteInfo& info);

    /// The node names in the order the last `Build()` will execute them.
    /// @return The node names in dependency (topological) order.
    std::vector<std::string> GetExecutionOrder() const;

    /// The execution plan the last `Build()` produced.
    /// @return The plan the last `Build()` produced: queue segments and cross-queue transfers. Derived,
    ///         read-only state, empty before the first `Build()`. It is what tells a caller whether an
    ///         `async` node actually got a cross-queue handover or was serialised on one family.
    const RenderGraphExecutionPlan& GetExecutionPlan() const;

    /// Render what `Build()` compiled as a Mermaid flowchart, **without executing anything**.
    ///
    /// The diagram is the plan, not a trace: segments as nodes labelled with their queue and node names, and dependency
    /// edges labelled with the resource that forces them. It answers "what did the graph compile to" - which queue each
    /// node landed on, where the segments split, what is handed across a queue-family boundary - and needs no GPU work,
    /// where a `RenderGraphTrace` describes one *execution* and therefore needs an `Execute()`.
    ///
    /// Markdown files and GitHub issues render this inline, so it is the cheapest way to put a graph in a review.
    /// Empty before `Build()`, because there is no plan to draw yet.
    /// @return A Mermaid `flowchart LR` document.
    std::string ToMermaid() const;

    /// Render what `Build()` compiled as Graphviz DOT, for `dot -Tsvg` where no browser is involved.
    /// @return A DOT document. Empty before `Build()`.
    std::string ToDot() const;

private:
    /// Complete definition of the builder's state, in RenderGraphBuilder.cpp.
    ///
    /// Out of line so this header names no implementation type (#297): a consumer compiles the public
    /// surface against an installed prefix with no internal graph headers. The builder's copy and move
    /// operations are deleted, which is the contract it already had when its members were declared
    /// here (a `unique_ptr` member plus a user-declared destructor), now stated rather than implied.
    struct Impl;

    /// Owned implementation. Non-null for the whole lifetime of a constructed builder.
    std::unique_ptr<Impl> m_impl;

public:
    /// The builder owns GPU resources, so copying it is not allowed.
    RenderGraphBuilder(const RenderGraphBuilder&) = delete;
    /// The builder owns GPU resources, so copy-assigning it is not allowed.
    RenderGraphBuilder& operator=(const RenderGraphBuilder&) = delete;
    /// The builder owns GPU resources, so moving it is not allowed.
    RenderGraphBuilder(RenderGraphBuilder&&) = delete;
    /// The builder owns GPU resources, so move-assigning it is not allowed.
    RenderGraphBuilder& operator=(RenderGraphBuilder&&) = delete;
};
}  // namespace Muyo::RenderGraph
