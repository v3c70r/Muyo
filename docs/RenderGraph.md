# Muyo RenderGraph

The RenderGraph is a declarative, data-driven frame graph for the Vulkan renderer. A frame is
described as a set of **resources** and **nodes** (passes); the graph derives execution order,
GPU synchronisation and queue scheduling from the declared reads/writes.

It replaced the hand-written `RenderPassManager` pipeline and is the home for
GPU-driven rendering (compute-generated draws, frustum culling), async compute and ray tracing.

## Status

The RenderGraph drives the **tests**, and the renderer's `helloVulkan` presents and shades entirely
through it. That renderer is a separate repository
([muyo-renderer](https://github.com/v3c70r/muyo-renderer)) since the split (#318): `FrameSync` owns
acquire/present and the `GBUFFER`, direct `OPAQUE_LIGHTING`, `UI` and `FINAL` passes are graph nodes over
graph-owned transients (#20, closed). `RenderPassManager` and `src/RenderPasses/` are deleted (#51,
closed). IBL, RSM and the legacy RT pass were dropped rather than ported; direct lighting is deliberately
direct-only, and the renderer's app still loads the environment map for the UI preview. Note the
following while the library and its consumers evolve:

- **Ordering is explicit.** `AddDependency(from, to)` is the only thing that orders nodes; sharing a
  resource does *not* yet create an implicit edge, so declare every ordering you rely on.
- **In-flight executions are opt-in.** `Execute()` records into a slot, submits, and waits for that
  execution's terminal timeline values; `Execute(RenderGraphExecuteInfo)` submits without waiting. The
  builder defaults to one slot. Passing `inFlightCount = 2` gives each slot its own command buffers, root
  arena and **complete copy of the graph's transients**, and binds imported resources and transient
  descriptors per execution from that slot's descriptor ring, so a caller may re-point an imported handle
  between executions without a Build (#83). A graph-owned <b>`Persistent`</b> resource is still single-instance:
  it survives the frame boundary by definition, so a graph that declares one must stay at one in-flight
  execution. Import it and re-point the handle between executions instead. `Build()` reuses the transient
  arenas when the declaration and the derived plan are unchanged, so a per-frame build does not
  reallocate; a changed declaration waits for every in-flight execution before the old arenas are freed.
- **Acceleration structures stay host-owned (M6, #400).** The graph imports, barriers, hands over and
  tracks them, but it does not allocate, build, refit or compact one; a build or refit is a node callback
  declaring an `ACCEL_STRUCTURE` WRITE. An import is validated at `ImportResource` and re-validated before
  every use, an in-place refit keeps the imported address, and a structure rebuilt while an in-flight
  execution of the same builder uses it is rejected by name. See *Host-owned acceleration-structure
  contract* below; full graph-owned acceleration structures remain a P2 follow-up.
- **Multisampling and resolves (M7, #144).** `ImageResourceDesc::sampleCount` declares a multisampled target
  and reaches the created image and the aliasing class. A node pairs a multisampled rendered attachment with
  a single-sampled `RESOLVE_ATTACHMENT` target in `resolveAttachments`; the graph sets the dynamic-rendering
  resolve fields, validates format/sample support and the device's depth/stencil resolve modes at `Build()`,
  and requires a graphics pipeline's sample count to match its attachments. Alpha-to-coverage is exposed
  through `PSODesc::multisampleState.alphaToCoverageEnable`. See *Multisampling and resolves* below; sample
  masks, sample locations and depth bounds landed with M13c (#405).
- **Complete blend state and dynamic depth bias (M13a, #405).** `PSODesc` carries every core blend factor and
  blend operation, per-attachment state for independent blending (`independentBlendEnable`), blend constants,
  logic-op enable and operation, a float depth-bias constant and `depthBiasClamp`. `RasterState::dynamicDepthBias`
  and `BlendState::dynamicBlendConstants` hand ownership of those two states to the graph at `BeginRendering` (a
  node callback may override them before its draws). The device enables and reports `independentBlend`, `logicOp`,
  `dualSrcBlend` and `depthBiasClamp`, and the graph rejects a declaration that needs a disabled feature by name.
- **Generic vertex input and a configurable dynamic-state list (M13b, #405).** `PSODesc::vertexInputMode` selects
  the built-in `GENERIC`/`UI` layout, a caller-supplied `VertexInputLayout` of bindings and attributes (`CUSTOM`),
  or the explicit no-vertex-input mode (`NONE`); mesh pipelines still have no vertex input and reject a custom
  layout. `PSODesc::dynamicStates` is the declared list of states the pipeline leaves dynamic, with the graph
  setting `VIEWPORT`, `SCISSOR`, `DEPTH_BIAS`, `BLEND_CONSTANTS` and `VERTEX_INPUT` at `BeginRendering` and the
  node callback owning the rest; `DynamicState::VERTEX_INPUT` requires `VK_EXT_vertex_input_dynamic_state`. The
  vertex-input declaration is validated by name, the key covers every vertex-input and dynamic-state field, and
  the graph checks the `VERTEX_BUFFER` use count and attribute formats against the device.
- **Depth bounds, sample masks and sample locations (M13c, #405).** `PSODesc::depthStencilState` carries
  `depthBoundsTestEnable`, `depthBoundsMinValue` and `depthBoundsMaxValue`; the graph rejects a declaration
  that needs the device's `depthBounds` feature or bounds outside finite [0, 1] by name
  (`VUID-VkPipelineDepthStencilStateCreateInfo-depthBoundsTestEnable-00598`,
  `VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-02510` and `-10913`).
  `PSODesc::multisampleState.sampleMask` is part of the pipeline cache key, so declarations differing only
  in their mask get distinct cache entries. `PSODesc::multisampleState.sampleLocations` declares
  per-sample locations through `SampleLocationsState` (per-pixel sample count, grid dimensions and one
  coordinate per location); `Build()` validates the declaration against the device's
  `VK_EXT_sample_locations` properties and rejects a declaration the device cannot honour by name. See
  *Pipeline state* and the failure index.
- **CPU nodes are producers.** They run host-side before any GPU segment is submitted, so they may
  only feed data into the graph; a GPU-to-CPU dependency is rejected. A CPU node creates no pipeline, so it
  must not declare shaders, and neither may a `COPY` node.
- **Transfer queue and async upload/readback (M11, #403).** A `COPY` node runs on the device's selected
  transfer-capable queue: a transfer-only family first, then a second queue on a transfer-capable
  non-graphics family (RADV family 1 queue 1), then the graphics queue as the fallback. The plan names the
  queue (`QueueType::COPY`, its family) and the device's topology line reports all families and the choice;
  two queues in one family get an execution-order dependency wait with no ownership transfer, while a
  resource crossing families gets a release/acquire handover. A streaming upload/readback is a COPY node
  with `Execute(RenderGraphExecuteInfo)` and a caller timeline - no `vkQueueWaitIdle` in steady state - and
  ownership is tracked across executions so a resource transferred every frame is valid. See *Transfer
  queue, async upload and readback* below.
- **The graph path is descriptor-heap-only.** B1b removed descriptor sets, layouts, pools and pipeline
  layouts from `src/RenderGraph/`; every graphics, compute and ray-tracing pipeline is created with
  `VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT` and `layout = VK_NULL_HANDLE`. A node declares the
  resources it uses (`ResourceUse`, with optional buffer and image subresource ranges); the graph writes a
  persistent graph-owned resource's descriptor into the injected `DescriptorHeapService` at `Build()`, and
  acquires an imported or transient descriptor from the executing slot's ring during `Execute()`, exposing
  the slot through `GetHeapIndex`. Acceleration structures are the exception: the graph binds a TLAS through
  **root data** as a 64-bit device address (`GetAccelerationStructureAddress`), not through a
  descriptor-heap slot (M5, #399), so an implementation whose acceleration-structure descriptor is not 8
  bytes is not rejected. Root data and push data are opaque bytes: a node writes them with
  `RenderGraphNodeContext::PushData` (and optionally `AllocateRoot`). Nothing in the graph path calls
  `vkCmdBindDescriptorSets`, `vkCmdPushConstants`, `vkCreateDescriptorSetLayout` or
  `vkCreatePipelineLayout`; `scripts/check_descriptor_path.py` enforces that in CI. The material
  descriptor-set path (`DescriptorManager`) was never used by the graph and moved to `muyo-renderer` in
  #318. The historical descriptor-set design (`DescriptorSet-Lifecycle-Design.md`) is kept in the
  repository, outside this reference.
- **Device floor.** `muyo_device` requires Vulkan 1.4 and enables `synchronization2` and
  `timelineSemaphore` at device creation; both are verified against `vkGetPhysicalDeviceFeatures2`
  and device creation fails with a named error if either is missing. The descriptor-heap path also
  requires `VK_EXT_descriptor_heap` (`descriptorHeap`) and `VK_KHR_shader_untyped_pointers`
  (`shaderUntypedPointers`), verified at device creation; there is no descriptor-set fallback. For GLSL
  heap clients the heap path also enables the Vulkan 1.2 array-indexing features the device reports -
  `shaderStorageBufferArrayNonUniformIndexing` for a dynamically indexed heap buffer array - and records
  any it cannot in the device line; on such a device a GLSL heap client is limited to constant indices
  (`docs/RenderDevice.md`, `docs/Consumers.md`). The executor **uses** timeline
  semaphores rather than merely requiring them: completion is a value on a per-queue timeline, so
  `RenderGraphExecuteInfo` carries `waitSemaphore`/`waitValue` and
  `signalSemaphore`/`signalValue`/`signalFence`. A caller can therefore chain one execution onto
  another's completion by passing a timeline it owns, or wait for an execution through a fence, without
  submitting anything of its own to find out. Optional features are runtime **tiers** rather than
  build-time gates: ray query, the RT pipeline, mesh/task shading and the arithmetic/atomic tiers are
  reported by the device and checked by the graph's shader and acceleration-structure validation (see
  *Ray query and feature tiers*). The descriptor-heap floor stays a separate requirement; M9 owns any
  change to it.

### Supported devices

The descriptor-heap floor above is a supported-device policy, not just a device-creation detail. The
matrix in [RenderDevice.md](RenderDevice.md), "Supported devices", records which OS/driver/GPU
combinations are supported: **Linux/RADV Mesa 26.1+ on RDNA2, RDNA3 and RDNA4** (measured on Mesa 26.3.1,
26.3.2 and 26.3.3 with loader and validation layer 1.4.363, the last on RDNA2 for Batch 4); **Windows RDNA2 pending AMD Windows driver
capability** (not permanently unsupported); **AMDVLK excluded** by the heap floor; **NVIDIA relaxed**
and outside current acceptance; and **non-heap/llvmpipe correctness and validation only**. No
descriptor-set fallback and no second binding tier are scheduled; D1 reopens only if a supported
consumer device is found to lack `VK_EXT_descriptor_heap`, with Windows RDNA2 the candidate to watch.

A device created without the two heap extensions is **heap-less** for the graph: the device layer and a
graph whose nodes declare no shaders (CPU, COPY or shaderless GPU nodes) still work, while a node with a
shader fails at `Build()` naming the node and the descriptor heap. The device test is
`RenderGraph standalone: a shader node on a heap-less device is rejected at Build naming the heap`
(`src/tests/RenderGraphStandaloneTests.cpp`); the standalone CPU and shaderless COPY cases run on the
same heap-less fixture. The failure is in the failure index below.

## Core concepts

| Concept | Type | Description |
| --- | --- | --- |
| Resource handle | `ResourceHandle` | A stable string name for a resource. |
| Resource desc | `ResourceDesc` | `BufferResourceDesc` / `ImageResourceDesc`; how a graph-owned resource is allocated, including an image's `sampleCount`. |
| Resource use | `ResourceUse` | A node's declaration that it reads/writes a resource (usage, optional buffer range, optional image mip/layer range). |
| Resolve pairing | `ResolveAttachment` | One multisampled attachment → single-sampled `RESOLVE_ATTACHMENT` target, with colour or depth/stencil resolve modes. |
| Node | `RenderGraphNodeCreateInfo` | A pass: queue, shaders, resources, resolve pairings, PSO, execute callback. |
| Builder | `RenderGraphBuilder` | Declares the graph, `Build()` compiles it, `Execute()` runs it. |

## Public surface

`muyo_rg` has a **stated public surface**: the headers below are API, and a consumer may include them.
Everything else under `src/RenderGraph/` is implementation detail, is not installed, and a consumer must not
include or name it. The public headers are self-contained: `RenderGraphBuilder`'s private state is an
out-of-line `Impl` in its `.cpp` (#297), and `api_docs.py --check` fails when a public header includes
an internal one.

The list is canonical in `scripts/api_docs.py` (the `RenderGraph` module of `MODULES`) and is
reproduced in the checked block below. `python3 scripts/api_docs.py --check` fails when a new
header under `src/RenderGraph/` is not classified, when a listed header is missing, when this block
and the lists disagree, or when the public surface needs an internal header. The Doxygen reference covers
exactly the public headers, so `RenderGraph-api.md` is the surface rather than the directory.

<!-- public-surface:begin -->
**Public headers (API):**

- `CompiledRenderGraph.h`
- `MuyoVersion.h`
- `PipelineCache.h`
- `PSODesc.h`
- `RenderGraphBuilder.h`
- `RenderGraphExecuteInfo.h`
- `RenderGraphExecutionPlan.h`
- `RenderGraphNodeContext.h`
- `RenderGraphNodeResource.h`
- `RenderGraphResourceDesc.h`
- `RenderGraphResourceHandle.h`
- `RenderGraphResources.h`
- `RenderGraphShader.h`
- `RenderGraphTrace.h`
- `ShaderCache.h`
- `ShaderSourceProvider.h`
- `TransientMemoryPlan.h`

**Internal headers (not API, not installed):**

- `DependencyGraph.h`
- `PipelineKey.h`
- `RenderGraphBarrier.h`
- `RenderGraphExecutor.h`
- `RenderGraphTiming.h`
- `RenderGraphTraceRecorder.h`
- `ResourceUseResolver.h`
- `ShaderAssetManager.h`
- `ShaderStageLayout.h`
- `TransientMemoryPlanner.h`
- `TransientResources.h`
<!-- public-surface:end -->

The line is drawn by type, not only by file. `RenderGraphExecuteInfo.h` holds the `Execute()` sync
argument, `TransientMemoryPlan.h` what `GetTransientMemoryPlan()` returns, and `RenderGraphTrace.h` the
trace data a sink receives; the executor, planner, timing layout and recorder that produce them are
internal. The device-facing allocator interface lives in `RenderGraphResources.h`, because a consumer
with its own memory manager implements it.

### Installed package

`cmake --install` produces a CMake package, so a consumer compiles against the list above without the
source tree:

```cmake
find_package(muyo_rg 0.1 REQUIRED)          # SameMinorVersion while the major is 0
target_link_libraries(app PRIVATE Muyo::muyo_rg)
```

The public headers are installed under `include/RenderGraph/`, so a translation unit includes
`<RenderGraph/RenderGraphBuilder.h>`. `Muyo::muyo_rg` exports those include directories and links
`Muyo::muyo_device`; the package also ships VMA and SPIRV-Reflect as exported targets. Vulkan is the one
external dependency, looked up by `muyo_rgConfig.cmake` at configure time with `find_dependency(Vulkan)`,
so a missing SDK fails there naming Vulkan instead of at a compile or link later. The Vulkan include
directory that `find_package(Vulkan)` resolved is a PUBLIC usage requirement of `Muyo::muyo_device` (and
reaches `Muyo::muyo_rg` through its PUBLIC link to the device), so a consumer names no Vulkan include path
and compiles its own translation units against the same headers the library did (#338). Those headers
must define `VK_EXT_descriptor_heap`; the pinned SDK 1.4.363 does.

Validation remains host policy in the installed package as it is in the source tree: `muyo_debug` is not
shipped, and a consumer enables validation with the `Initialize` + `InitializeDebugMessenger` lines in
[RenderDevice.md](RenderDevice.md), "Validation and the debug messenger", which use only installed
headers (#343, #58).

Only the public headers are installed, under `include/RenderGraph/`; the internal graph headers are not
installed at all, so the package has no `include/Muyo/detail/RenderGraph/` directory. That is possible because
the public headers are self-contained since #297: the builder's private state is an out-of-line `Impl` in
`RenderGraphBuilder.cpp`, and `api_docs.py --check` rejects a public header that includes an internal
one. The device headers are under `include/RenderDevice/`. The installed set is stated and checked against
`scripts/api_docs.py` by the docs check (#73).

`scripts/package-probe/` is the out-of-tree consumer that keeps the installed package honest. Its
`CMakeLists.txt` only does `find_package(muyo_rg 0.1 REQUIRED)` and links `Muyo::muyo_rg`; `main.cpp`
constructs a public graph value, reads a descriptor-heap value from the installed device header,
compiles the documented validation opt-in lines and compiles and links the compute-only allocator route
(`VkGraphResourceAllocator`, constructed from a caller-supplied device and allocator, and
`ResolveResource`), prints the version and exits 0 without creating a device (#338, #342, #343, #324).
`scripts/embed-probe/` is the same check for
the `add_subdirectory` consumer shape: it links only `muyo_rg` and includes Muyo's public headers, with
the Vulkan SDK on `CMAKE_PREFIX_PATH` and no Vulkan include named (#338). The `package` job in
`.github/workflows/ci.yml` builds Release, installs to `$RUNNER_TEMP/muyo-install`, builds and runs the
installed probe with `CMAKE_PREFIX_PATH` naming only the prefix and no source-tree include or link path,
and builds and runs the embed probe with `MUYO_SOURCE_DIR` and the SDK on `CMAKE_PREFIX_PATH`. It checks
the failure path: configuring the installed probe with `CMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON` must fail
with `muyo_rg could not be found because dependency Vulkan could not be found`. It also checks the
*installed* set with `scripts/check_installed_package.py`: `include/RenderGraph/` is exactly the
`PUBLIC_HEADERS` list, and `include/Muyo/detail/RenderGraph/` is absent. Because the probes construct
values only, the job needs no GPU and does not change the device axes the test matrix covers (#298).

A consumer of the graph's public headers needs Vulkan and SPIRV-Reflect: `ShaderAsset` carries the
reflection object, and `ShaderReflectionFetcher.h` includes `spirv_reflect.h`. The graph's headers no longer
name VMA types (#293): memory usage is the graph-owned `GraphMemoryUsage`, so an implementation of
`IGraphResourceAllocator` can be written without including `vk_mem_alloc.h`. The package still ships VMA
and SPIRV-Reflect as exported targets because `muyo_device`'s public headers (`VkMemoryAllocator.h` and
`VkGraphResourceAllocator.h`) speak VMA and `muyo_rg` links `muyo_device`, and it exports the Vulkan include
directory so a consumer names no Vulkan include path (#73, #338).

A compile-only target, `vma_free_header_probe`, is built with the test targets and includes every public
graph header with a shadowing `vk_mem_alloc.h` that `#error`s, so a VMA include returning to the surface
fails the build rather than being caught only by a manual check (#293).

### Memory usage

A graph declaration and the allocator interface use the graph-owned `RenderGraph::GraphMemoryUsage`:
`BufferResourceDesc::memoryProperties` (default `Unknown`), `IGraphBuffer::GetMemoryUsage`,
`TransientMemoryClass::memoryUsage`, and the `memoryUsage` arguments of `IGraphResourceAllocator`'s
`CreateBuffer`, `CreateImage`, `AllocateAliasingBlock` and `AllocateBuffer`. `ImageResourceDesc` has no
memory-usage field; a graph-owned image is always requested as `GpuOnly`.

The graph's host-visible promise is the two-value set `CpuToGpu` and `CpuOnly`. `AddNode()` rejects a
`HOST_WRITE` on a declared buffer with any other value, and a transient buffer that declares no
`TRANSFER_DST` usage bit throws from `SetData()` unless its usage is one of those two. No other value
carries that promise, even where an allocator maps it to host-visible memory: the VMA-backed allocator
maps `GpuToCpu` to VMA's `GPU_TO_CPU`, which guarantees `HOST_VISIBLE`, and `CpuCopy` to a mode that
does not prefer device-local memory, yet the graph still does not treat either as host-visible.

`muyo_device`'s `VkGraphResourceAllocator` maps each value one-to-one to VMA's usage of the same name,
pinned by a compile-time `static_assert` per row in `VkGraphResourceAllocator.cpp`:

| `GraphMemoryUsage` | `VmaMemoryUsage` | Graph host-visible promise |
| --- | --- | --- |
| `Unknown` | `VMA_MEMORY_USAGE_UNKNOWN` | no |
| `GpuOnly` | `VMA_MEMORY_USAGE_GPU_ONLY` | no |
| `CpuOnly` | `VMA_MEMORY_USAGE_CPU_ONLY` | yes |
| `CpuToGpu` | `VMA_MEMORY_USAGE_CPU_TO_GPU` | yes |
| `GpuToCpu` | `VMA_MEMORY_USAGE_GPU_TO_CPU` | no |
| `CpuCopy` | `VMA_MEMORY_USAGE_CPU_COPY` | no |
| `GpuLazilyAllocated` | `VMA_MEMORY_USAGE_GPU_LAZILY_ALLOCATED` | no |
| `Auto` | `VMA_MEMORY_USAGE_AUTO` | no |
| `AutoPreferDevice` | `VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE` | no |
| `AutoPreferHost` | `VMA_MEMORY_USAGE_AUTO_PREFER_HOST` | no |

Failure modes of that mapping are VMA's: a failed allocation aborts through `VK_ASSERT`;
`GpuLazilyAllocated` fails where the device has no lazily allocated memory type; and VMA's `Auto*` modes
need the resource's create info, so `CreateBuffer`, `CreateImage` and `AllocateBuffer` accept them while
`AllocateAliasingBlock` (no create info) does not: VMA asserts on them in a debug build, and the failed
allocation aborts through `VK_ASSERT` in a release build. A transient buffer declared with an `Auto*`
usage is rejected by name at `AddResource` (#381) before any allocation is attempted. VMA also requires
host-access flags to map an `Auto*` allocation, which
`VkMemoryAllocator` does not set, so declare a buffer you intend to map as `CpuToGpu` or `CpuOnly`. A
custom allocator decides what each value means for its own memory manager; the graph relies only on the
host-visibility contract above.

## Resource lifetimes

Every graph-owned resource declares a `ResourceLifetime`, and the three values differ in what content a
node may rely on:

| Lifetime | Content is valid | Who allocates |
| --- | --- | --- |
| `Transient` (default) | from its **first write to its last read within one execution** - nothing carries to the next one | the graph |
| `Persistent` | across execution boundaries (TAA history, accumulation) | the graph |
| `Imported` | wherever the caller says - the graph never writes it unless a node does | the caller, via `ImportResource` |

An imported **image** whose content must survive the graph's first use states that content's layout:
`ImportResource(handle, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)`. Without it the first-use barrier
starts from `VK_IMAGE_LAYOUT_UNDEFINED`, and a transition from `UNDEFINED` discards the content - which is
correct for a resource the graph is about to write and wrong for one it is importing to read. The statement
must hold before every execution; re-import if the caller's outside work leaves a different layout.

`Build()` enforces the first row rather than leaving it as an assumption: a node that **reads a transient
nothing writes first** fails with the node and the resource named, because the read would otherwise take
whatever the memory happens to hold - the first reader's barrier moves an image out of
`VK_IMAGE_LAYOUT_UNDEFINED`, and a transition from `UNDEFINED` discards contents rather than keeping them.
The message names the escape too, since the usual cause is a missing `Persistent`.

The other two are exempt for the same reason: their content is not this execution's to produce. A
graph-owned resource declaring `Imported` is rejected at `AddResource`, because that call is precisely what
makes the graph allocate it.

The check reads each node's **declaration order**, not what its callback does. A node that lists `[READ,
WRITE]` for one transient - the read first - is rejected even if it writes before it reads, because the
graph cannot see inside a callback. Both escapes say what you mean: list the write first, or declare the
single use `READ_WRITE`, which is the flag for "this node both reads and writes it, and the order is its
own business". Conservative is the right default for a graph that cannot look into the callback, but it is
a rule a caller can trip on, so it is worth knowing before the first graph does.

## Declaring a transfer

A node that only moves data - a copy, an upload, a clear, a fill - declares the **role**, not the command:

<!-- example: resource_use_transfer.cpp -->
```cpp
#include "RenderGraph/RenderGraphNodeResource.h"

// The use a node declares for an image it only writes through a transfer.
Muyo::RenderGraph::ResourceUse UploadTarget()
{
    return Muyo::RenderGraph::ResourceUse{
        .handle = "Upload",
        .io = Muyo::RenderGraph::ResourceIOType::TRANSFER_WRITE,
        .usage = Muyo::RenderGraph::ResourceUsage::TRANSFER_DEST,
        .kind = Muyo::RenderGraph::ResourceKind::IMAGE,
    };
}
```

`TRANSFER_SOURCE` and `TRANSFER_DEST` are the two roles, and the graph moves an image into
`TRANSFER_SRC_OPTIMAL` / `TRANSFER_DST_OPTIMAL` accordingly - so a node passes the layout its use declared
to `vkCmdCopy*` and the transition in between is the graph's.

Two things the table is precise about, because they are easy to get wrong. **A copy destination must say
`TRANSFER_WRITE`**, and **a host write must say `HOST_WRITE`**: for a buffer, `WRITE` is a *shader* store, so
none of the three is interchangeable. And **a clear needs no role of its own**: `vkCmdClear*Image`
and `vkCmdFillBuffer` are transfer writes in the specification's own terms, so `TRANSFER_DEST` covers them
and the node records whichever command it means. A pair with no policy is rejected at `Build()` naming the
resource, both values and the likely fix.

**Which queue a transfer runs on (M11, #403).** A `QueueType::COPY` node is scheduled on the device's
selected transfer-capable queue, not the graphics queue: by queue flags, a transfer-only family wins,
then a second queue on a transfer-capable non-graphics family (RADV family 1 queue 1 on RDNA2/RDNA3/RDNA4),
then the graphics queue if the device has neither. The plan carries a `COPY` segment with its family, so
the execution plan and the structural trace name the queue; on a single-family device the COPY node merges
into the graphics segment as before. A COPY node that copies a depth or stencil image aspect runs on the
graphics queue when the device did not enable `VK_KHR_maintenance10`'s `maintenance10` feature, because a
non-graphics queue cannot perform that copy without it. The graph records the barrier, ownership and
execution-order machinery; **the callback records the copy command** (`vkCmdCopy*`). A caller streaming
uploads or readbacks should use a COPY node and `Execute(RenderGraphExecuteInfo)` with a timeline; the
graph's `SetData` helper remains synchronous setup-only (it records through `ExecuteImmediateCommand`,
which waits). See *Transfer queue, async upload and readback*.

**Aliasing.** Non-overlapping transient live ranges are the resource the graph may share memory across,
which is why the lifetime is a *declaration* rather than a hint: two transients whose ranges do not overlap
may occupy the same bytes, and a `Persistent` one never may.

`Build()` consumes the ranges. **Transient buffers and images alike** are created unbound, their
requirements are queried, and they are bound into one block per compatibility class at offsets the planner
chooses - so two transients whose ranges do not overlap share an address. **They must also run on the same
queue.** Each slot's members are in first-use order, and the graph orders the hand-over within one
queue explicitly: the next member's first-use barrier takes its source scope from the previous member's last
use, so it waits for the old resource to finish instead of relying on barrier ordering alone. An aliased
image's own layout transition still starts from `UNDEFINED`; only the execution dependency comes from the
previous occupant. Nothing orders a hand-over across families: the executor waits only on a *shared handle*,
and an aliased pair is two. On RADV compute (family 1 queue 0) and transfer (family 1 queue 1) share a
family but not a queue, so the domain is the exact Vulkan queue: a transient whose uses span queues therefore
shares its bytes with nothing. A
transient with a host-side use - a `CPU` node's use or a `HOST_WRITE` use - also shares its bytes with nothing:
host work runs before the execution's GPU work is submitted, so a later member's host write could land before
an earlier member's GPU use, which no device barrier can order. An image's compatibility class is its create
info, so two images share a block only when format, extent, mips, layers and usage all match; both
the graph path and the resource-manager path take the usage flags from `EffectiveImageUsageFlags`, so the two
cannot disagree about what an image is. An image's **view is created only after it is bound** - a view of an
image with no memory bound is a validation error (`VUID-VkImageViewCreateInfo-image-01020`) - so the order is
create unbound, query, plan, bind, view. `GetTransientMemoryPlan()` reports what a build did **for one
in-flight slot**: `reservedBytes` is what one slot allocates, `individualBytes` is the sum of the
transients, and `SharesMemory()` is the comparison - it answers false for a graph whose transients all
overlap, which is a legitimate result rather than a failure. With `inFlightCount > 1` the builder allocates
one copy of that plan per slot, so total transient memory is `reservedBytes * inFlightCount`: the plan is
shared, the storage is not, and two overlapping executions never write the same bytes.

Two things to read correctly. <b>`reservedBytes` can exceed `individualBytes`</b> on a device with strict
alignment: a slot's offset is aligned up to its widest member's alignment, and alignment limits are device
properties, so padding is real cost and not planner waste. And **a mapping must not outlive the node whose
use declared the resource** - a graph-owned transient is mapped through its block, so nothing else can be
bound to those bytes while the pointer is held, which is exactly what the live range guarantees for that
node and nothing beyond it. `Execute()` **enforces** this rather than only documenting it: after every node
callback it scans the executing slot's aliased buffers, and one still host-mapped throws naming the node
and the resource. Unmap before the callback returns.

**Resolution is slot-aware.** A node reaches a transient through `RenderGraphNodeContext::GetResource`
(which resolves through the context's `resolveResource` callback), and during an execution that returns the
slot's own copy. The public `RenderGraphBuilder::ResolveResource` answers for the most recent execution's
slot (slot 0 before the first execution), so read-back after `WaitIdle()` sees what the last execution used.
A caller that needs an older execution's content must copy it into an imported resource, or keep one
execution in flight.

**Host upload and readback need no cast.** `ResolveResource` returns a mutable `IGraphResource*`: the graph
owns the resources it allocates, and the host's interface on `IGraphBuffer` (`Map`, `Unmap`, `SetData`) is
non-const, so a host can upload to or read back a graph-owned buffer through the resolved pointer directly.
`RenderGraphNodeContext::GetResource` returns the same mutable pointer to a node callback. For an imported
resource the pointer is the object the caller owns and passed to `ImportResource`. A buffer the host maps
is declared with host-visible memory (`VMA_MEMORY_USAGE_CPU_TO_GPU` or `CPU_ONLY`), as for any host write.

<!-- example: host_upload_readback.cpp -->
```cpp
#include <cstdint>
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphResources.h"

// Upload bytes into a graph-owned buffer after Build(), then read them back, without casting away
// constness (#341). A transient is per in-flight slot; a Persistent target (or one execution in
// flight) is what makes a host write visible to the next execution.
bool UploadAndReadBack(Muyo::RenderGraph::RenderGraphBuilder& builder, const Muyo::RenderGraph::ResourceHandle& handle,
                       uint32_t value)
{
    auto* pBuffer = dynamic_cast<Muyo::RenderGraph::IGraphBuffer*>(builder.ResolveResource(handle));
    if (pBuffer == nullptr)
    {
        return false;
    }
    pBuffer->SetData(&value, sizeof(value));
    const auto* pMapped = static_cast<const uint32_t*>(pBuffer->Map());
    const bool bMatches = pMapped != nullptr && *pMapped == value;
    pBuffer->Unmap();
    return bMatches;
}
```

## Image subresource ranges

An image use can address one rectangle of an image's mip levels and array layers through
`ResourceUse::imageRange`, an `ImageSubresourceRange` (`baseMip`, `mipCount`, `baseLayer`, `layerCount`).
Leaving `imageRange` unset addresses the whole image, which is what every whole-image declaration does, and
keeps the whole-image barrier and descriptor paths unchanged (#404, M12b). The range is validated against the
declared or imported mip level and array layer counts: `AddNode()` rejects an empty range, one extending past
the image, or one on a non-image by name, and `Build()`/`Execute()` recheck the counts so a changed
declaration or a re-pointed import is caught before recording.

The aspect is *not* part of the range: it is implied by the image's format. A colour image uses the colour
aspect; a depth or depth/stencil image moves its depth and stencil aspects together. The device enables
`separateDepthStencilLayouts`, but the graph still uses combined depth/stencil layouts and barriers, so a
range never selects one aspect without the other.

### Per-use views and descriptors

`VK_EXT_descriptor_heap` writes an image descriptor from a `VkImageViewCreateInfo`, so the graph's sampled and
storage descriptors take a per-use *view create info*: for a whole-image use (or an explicit range covering
the whole image) it is the image's own whole-image view create info; for a partial range it is a copy with the
range narrowed and `viewType` set to `VK_IMAGE_VIEW_TYPE_2D` for one layer or `VK_IMAGE_VIEW_TYPE_2D_ARRAY`
for more (`VUID-VkImageViewCreateInfo-imageViewType-04973`). The view's image, type, format, components and
subresource range are part of the descriptor content key (`DescriptorKey`), so two ranges of one image get
distinct descriptors and two identical ranges share one. A partial range on a sampled or storage use whose
image's whole-image view type is neither 2D nor
2D-array (a cube view, for example) is rejected by name rather than silently deriving a different view type;
a transfer-only use needs no view, so its range is unaffected.

A node that declares several uses of one image with the same role and different ranges looks each up by
passing its range to `RenderGraphNodeContext::GetHeapIndex(handle, usage, imageRange)`. Pass the range the use
declared, or nothing for a whole-image or non-image use; a use that declared an explicit range covering the
whole image may be looked up either way. A range that is not passed is not guessed: the keys are
`handle#usage` plus a mip/layer suffix when a range was declared.

Rendered attachments (`COLOR_ATTACHMENT`, `DEPTH_STENCIL_ATTACHMENT` and `PRESENT`) need a real
`VkImageView`. Their effective range must cover exactly one mip level and one array layer:

- Without `imageRange`, the graph attaches the image's whole-image view, so a multi-mip or multi-layer image
  is rejected at `AddNode()` by name: a multi-mip attachment view would violate
  `VUID-VkRenderingAttachmentInfo-imageView-12486`, and a multi-layer view would render only layer 0 while
  the graph renders `VkRenderingInfo::layerCount = 1` (#404, M12a).
- With an explicit single-mip, single-layer `imageRange` on a **graph-owned** image, the graph creates and
  caches a per-use `VkImageView` through `IGraphResourceAllocator::CreateImageView` and attaches that cell.
  The view is destroyed when its image is torn down, when `ReleaseCachedDeviceObjects()` runs, or with the
  builder. The render area is the selected mip's extent, and the framebuffer extent check compares effective
  mip extents.
- An **imported** image attaches the caller's whole-image view, because the graph does not create views on
  caller-owned images. It therefore still has to be a single-mip, single-layer image for an attachment use,
  and an explicit partial range on it is rejected by name (#404 follow-up: per-subresource views for imported
  images).

### Per-subresource barrier tracking and fallbacks

The graph records layout and hazard state per subresource for an image whose uses declare ranges. State is a
set of disjoint rectangles covering the image's mip/layer space: a use splits the rectangles it intersects at
its own boundaries, each touched rectangle derives its barrier masks from its own state, untouched rectangles
stay where they were, and only the touched rectangles advance. Adjacent rectangles that need identical masks
are coalesced into one barrier range along mips and along layers; a state with identical history also merges,
so the partition list stays bounded. A whole-image use intersects every partition and emits one barrier per
distinct state group, so it cannot impose one guessed old layout on subresources that are in different layouts.

A disconnected range therefore needs no barrier against work on another range: sampling mip 0 does not order or
transition mip 1, and uploading mip 1 (`TRANSFER_DEST` over mip 1) does not disturb mip 0's sampled layout.
History (`writer*`/`reader*` and `performed*`) is kept per partition, so a later coalesced barrier still
sources the right stages and accesses.

Three situations keep a resource on the whole-image fallback even when a use declares a range. The fallback is
decided per handle before its first use in an execution; a fallback requested after per-subresource state was
recorded is reported rather than guessed:

| Situation | Behaviour | Why |
| --- | --- | --- |
| Transient aliasing hand-over (both slot members) | Every use is whole-image. | Memory reuse is whole-resource: the previous member's bytes and the successor's bytes overlap at whole-image granularity, so the hand-over must order and transition the whole image (#366). |
| Host write (`HOST_WRITE`, or a CPU node's write) | Every later use is whole-image and any per-subresource state is discarded. | A host write covers the whole resource. Images currently have no host write path (both forms are rejected at `AddNode()`); the rule is stated so the state transition is right if one is added. |
| Queue-family transfer | Release, acquire and every use of the resource are whole-image. | A release/acquire barrier with distinct families addresses the whole image and the execution plan schedules hand-overs per handle; subresource ownership transfer is not modelled. A resource whose first and last uses are different families (`crossExecution`) takes the same fallback because its cross-execution acquire is an ownership barrier. A same-family queue dependency (`dependencies`) is only a timeline wait - ownership stays with the family - so ranges remain per-subresource across compute and transfer queues on RADV family 1. |

An **imported image's stated layout** is deliberately *not* a fallback. `ImportResource` states one layout for
the image, which means every mip and layer is in it, so the first use seeds each partition from that layout and
a ranged first use transitions only its rectangle from the stated layout while the rest of the image keeps it.

`PRESENT` is a terminal use: after the node's render pass the graph transitions the present target's effective
range to `PRESENT_SRC_KHR`, and it does not feed that transition back into subsequent barrier state. A later
node that reuses the same present target is not supported; present targets are imported or re-pointed per
execution.

<!-- example: image_subresource_range.cpp -->
```cpp
#include <optional>
#include "RenderGraph/RenderGraphNodeContext.h"
#include "RenderGraph/RenderGraphNodeResource.h"

// A transfer use that uploads only mip 1 of a 4-mip image.
Muyo::RenderGraph::ResourceUse UploadMipOne()
{
    return Muyo::RenderGraph::ResourceUse{
        .handle = "Atlas",
        .io = Muyo::RenderGraph::ResourceIOType::TRANSFER_WRITE,
        .usage = Muyo::RenderGraph::ResourceUsage::TRANSFER_DEST,
        .kind = Muyo::RenderGraph::ResourceKind::IMAGE,
        .imageRange = Muyo::RenderGraph::ImageSubresourceRange{
            .baseMip = 1, .mipCount = 1, .baseLayer = 0, .layerCount = 1},
    };
}

// Looks up the descriptor for a storage-image use over one mip/layer rectangle. A node that declares two
// ranges of the same image passes each range, because each range binds its own per-use view.
std::optional<uint32_t> SampleMipIndex(const Muyo::RenderGraph::RenderGraphNodeContext& context,
                                       const Muyo::RenderGraph::ImageSubresourceRange& range)
{
    return context.GetHeapIndex("Atlas", Muyo::RenderGraph::ResourceUsage::STORAGE_IMAGE, range);
}
```

## Minimal example

Every example in this guide is compiled against the public headers by the build (the `doc_examples`
target), so the calls you read here are calls that exist.

<!-- example: graph_quick_start.cpp -->
```cpp
#include "DescriptorHeapService.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeContext.h"
#include "VkRenderDevice.h"

// Declares, builds and executes one frame with a single opaque pass. The two buffers are the caller's,
// behind the graph's resource interface; see "Bringing your own resources" below.
void RenderOneFrame(Muyo::VkRenderDevice& device, Muyo::DescriptorHeapService& heap,
                    Muyo::RenderGraph::IGraphResourceAllocator& allocator,
                    Muyo::RenderGraph::IGraphBuffer& vertices, Muyo::RenderGraph::IGraphBuffer& indices,
                    uint32_t indexCount, uint32_t width, uint32_t height)
{
    // The graph is given its device, resource allocator and descriptor-heap service. It does not look them up.
    Muyo::RenderGraph::RenderGraphBuilder builder(Muyo::RenderGraph::RenderGraphServices{
        .device = &device,
        .resourceAllocator = &allocator,
        .descriptorHeap = &heap,
    });

    // A graph-owned resource: the graph allocates it at Build().
    builder.AddResource("Color", Muyo::RenderGraph::ImageResourceDesc{
        .format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .extent = {width, height},
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT});

    // Externally owned resources: the mesh buffers stay the caller's, and the graph only reads them.
    builder.ImportResource("Vertices", &vertices);
    builder.ImportResource("Indices", &indices);

    builder.AddNode({
        .nodeName = "OpaquePass",
        .queueType = Muyo::RenderGraph::QueueType::GRAPHICS,
        .resourceUses = {
            {.handle = "Vertices", .io = Muyo::RenderGraph::ResourceIOType::READ,
             .usage = Muyo::RenderGraph::ResourceUsage::VERTEX_BUFFER, .kind = Muyo::RenderGraph::ResourceKind::BUFFER},
            {.handle = "Indices", .io = Muyo::RenderGraph::ResourceIOType::READ,
             .usage = Muyo::RenderGraph::ResourceUsage::INDEX_BUFFER, .kind = Muyo::RenderGraph::ResourceKind::BUFFER},
            {.handle = "Color", .io = Muyo::RenderGraph::ResourceIOType::WRITE,
             .usage = Muyo::RenderGraph::ResourceUsage::COLOR_ATTACHMENT, .kind = Muyo::RenderGraph::ResourceKind::IMAGE},
        },
        .shaderNames = {"forward.vert.heap", "forward.frag"},
        .psoDesc = {.depthStencilState = {.depthTestEnable = false}},
        .execute = [indexCount](Muyo::RenderGraph::RenderGraphNodeContext& ctx) {
            // The graph has already bound the pipeline, the heaps and the render pass.
            vkCmdDrawIndexed(ctx.commandBuffer, indexCount, 1, 0, 0, 0);
        }});

    builder.Build();
    builder.Execute();
}
```

`ImportResource` takes a mutable `RenderGraph::IGraphResource*`: an `IGraphBuffer` for a buffer, and an
`IGraphImage` for an image, with the layout its content is in so the first use transitions from there
instead of discarding it through `VK_IMAGE_LAYOUT_UNDEFINED`. The graph only reads an imported resource,
but the resolver returns the pointer it was given as mutable (as it does for graph-owned resources), so
the caller passes the object it owns. "Bringing your own resources" below has the smallest one. The
caller owns the device and the allocator: there is no constructor that creates one from process-wide
state. When no descriptor heap is injected and the device has the heap enabled, the builder creates a
heap service with the default capacities; injecting one lets a host size the heap.

The allocator, the heap service and the builder are destroyed in the reverse order of construction,
because each was built on the one before it.

## Bringing your own resources

A resource the graph does not own reaches it through `RenderGraph::IGraphResource` (in
`RenderGraph/RenderGraphResources.h`): `IGraphBuffer` for a buffer, `IGraphImage` for an image,
`IGraphAccelerationStructure` for a ray-tracing structure. The graph asks the object what it is -
its Vulkan handle, its usage flags, its size - instead of casting to a concrete class, which is what
lets a consumer's own resource type be imported without an engine type in the graph's headers. The
smallest useful one wraps a buffer the caller allocated and filled:

<!-- example: imported_buffer.cpp -->
```cpp
#include <cstddef>
#include <string>
#include "RenderGraph/RenderGraphResources.h"

// A device-local buffer the caller owns and fills; the graph only reads it.
class ImportedVertexBuffer final : public Muyo::RenderGraph::IGraphBuffer
{
public:
    ImportedVertexBuffer(VkBuffer buffer, size_t size, VkBufferUsageFlags usage)
        : m_buffer(buffer), m_size(size), m_usage(usage)
    {
    }

    VkBuffer buffer() const override { return m_buffer; }
    size_t GetSize() const override { return m_size; }
    size_t GetCapacity() const override { return m_size; }
    VkBufferUsageFlags GetBufferUsage() const override { return m_usage; }
    Muyo::RenderGraph::GraphMemoryUsage GetMemoryUsage() const override
    {
        return Muyo::RenderGraph::GraphMemoryUsage::GpuOnly;
    }
    void* Map() override { return nullptr; }  // device-local memory has no host mapping
    void Unmap() override {}
    void SetData(const void* pData, size_t size) override
    {
        // An imported buffer is filled by its owner, before the graph runs; the graph does not upload into it.
        (void)pData;
        (void)size;
    }
    Muyo::RenderGraph::ResourceKind GetResourceKind() const override
    {
        return Muyo::RenderGraph::ResourceKind::BUFFER;
    }
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_BUFFER; }
    void SetDebugName(const std::string& name) const override
    {
        // Name it with vkSetDebugUtilsObjectNameEXT here, when the instance has debug utils.
        (void)name;
    }

private:
    VkBuffer m_buffer;
    size_t m_size;
    VkBufferUsageFlags m_usage;
};
```

The graph keeps the pointer, so the object has to outlive every builder and execution that names
it. `ImportResource` takes the mutable `IGraphResource*` the caller owns; the graph only reads it, but
the resolver returns it as mutable along with the graph-owned resources. `GetBufferUsage()` is checked
against the roles the nodes declare: a buffer imported without
`VK_BUFFER_USAGE_STORAGE_BUFFER_BIT` cannot be used as a `STORAGE_BUFFER`, and `Build()` says so.

An imported **image** answers `GetImageFormat()`, `GetImageExtent()`, `GetImageMipCount()`,
`GetImageLayerCount()` and `GetImageSampleCount()`. Those counts drive every barrier the graph emits for it,
the attachment check and the sample-count checks, so they must describe the created image; an attachment use
further requires one mip level and one array layer, because the graph attaches the view the resource returns
(`getView()`). A graph-owned view is created by the graph itself, with the `2D`/`2D_ARRAY` type the layer
count requires. `GetImageSampleCount()` is also how the graph validates a resolve pairing when the source or
target is imported; an imported target's usage flags are the host's promise, so the graph does not check its
attachment usage bits.

An imported **acceleration structure** answers `GetAccelerationStructure()`, `GetDeviceAddress()`,
`GetBackingBuffer()` and `GetBackingBufferUsage()`. The graph barriers and hands over the backing buffer,
passes the device address to shaders through root data, and checks the buffer's usage bits and the
address's 256-byte alignment; the host owns the structure, its geometry/instance/scratch buffers and its
build commands. *Host-owned acceleration-structure contract* below states the whole contract.

<!-- example: imported_acceleration_structure.cpp -->
```cpp
#include <string>
#include "RenderGraph/RenderGraphResources.h"

// A host-owned acceleration structure; the graph only barriers its backing buffer and reads its address.
class ImportedAccelerationStructure final : public Muyo::RenderGraph::IGraphAccelerationStructure
{
public:
    ImportedAccelerationStructure(VkAccelerationStructureKHR structure, VkDeviceAddress address, VkBuffer backing,
                                  VkBufferUsageFlags backingUsage)
        : m_structure(structure), m_address(address), m_backing(backing), m_backingUsage(backingUsage)
    {
    }

    const VkAccelerationStructureKHR& GetAccelerationStructure() const override { return m_structure; }
    VkDeviceAddress GetDeviceAddress() const override { return m_address; }
    VkBuffer GetBackingBuffer() const override { return m_backing; }
    VkBufferUsageFlags GetBackingBufferUsage() const override { return m_backingUsage; }
    Muyo::RenderGraph::ResourceKind GetResourceKind() const override
    {
        return Muyo::RenderGraph::ResourceKind::ACCELERATION_STRUCTURE;
    }
    VkObjectType GetVkObjectType() const override { return VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR; }
    void SetDebugName(const std::string& name) const override
    {
        // Name it with vkSetDebugUtilsObjectNameEXT here, when the instance has debug utils.
        (void)name;
    }

private:
    VkAccelerationStructureKHR m_structure;
    VkDeviceAddress m_address;
    VkBuffer m_backing;
    VkBufferUsageFlags m_backingUsage;
};
```

`Build()` topologically sorts the nodes, allocates every graph-owned resource, writes the heap
descriptors, compiles pipelines and plans the barriers. `Execute()` records and submits the frame.
Nodes with no edges are still scheduled.

## What the graph handles for you

- **Dependencies and ordering** — `AddDependency(from, to)` declares edges; cycles are rejected.
- **Barriers** — image layouts, access masks and pipeline stages are derived from each resource's
  `ResourceUsage` (see `K_USAGE_POLICIES` in `ResourceUseResolver.h`). An image use without an `imageRange`
  covers the image's whole mip and array-layer extent; a use with one tracks layout, hazard and history per
  subresource, coalesces adjacent subresources that need the same barrier, and falls back to whole-image
  barriers for aliasing hand-overs, host writes and queue-family transfers (#404, M12b). Two details matter
  when declaring a use: `WRITE` is a **shader** store and `HOST_WRITE` is a write through a mapping — a `CPU`
  node must use the latter, and a host write is rejected unless the buffer's memory usage is one of the
  graph's two host-visible usages (`CpuToGpu` or `CpuOnly`) — and a stage the device does not enable is
  filtered out of the mask rather than emitted.
- **Image views and attachments** — a graph-owned image's whole-image view covers all of its mip levels and
  array layers: `VK_IMAGE_VIEW_TYPE_2D` for one layer and `VK_IMAGE_VIEW_TYPE_2D_ARRAY` for more
  (`VUID-VkImageViewCreateInfo-imageViewType-04973`); an image declared `layers = 6` is a 2D array rather
  than a cube, because graph-owned images are not created cube-compatible. An imported image supplies its
  own view through `IGraphImage`, and its declared mip and layer counts drive the barriers. A sampled,
  storage or transfer use of a multi-mip or multi-layer image is supported; sampled and storage uses bind a
  per-use view derived from the use's range. Rendered attachments (`COLOR_ATTACHMENT`,
  `DEPTH_STENCIL_ATTACHMENT` and `PRESENT`) and resolve targets (`RESOLVE_ATTACHMENT`, recorded as a source
  attachment's `resolveImageView`) need one mip level and one array layer: without an `imageRange` the graph
  attaches the whole-image view, so a multi-mip or multi-layer image is rejected by name; on a graph-owned
  image a single-mip, single-layer `imageRange` attaches a per-use view of that cell. An imported image
  still attaches the caller's whole-image view and must therefore be single-mip, single-layer, and a partial
  range on it is rejected by name (#404 follow-up). `AddNode()` rejects a bad shape by name, and
  `Build()`/`Execute()` recheck it for a re-pointed imported image. `INPUT_ATTACHMENT` remains a barrier role
  only - the graph records no input-attachment view in `VkRenderingInfo`. A node's rendered attachments must
  all share one sample count (`VUID-VkRenderingInfo-multisampledRenderToSingleSampled-06857`), which
  `Build()` checks; a resolve target is single-sampled and is not one of those attachments.
- **Image subresource ranges** — `ResourceUse::imageRange` selects a mip/array-layer rectangle for
  barriers, per-use views and descriptors; see *Image subresource ranges* above for validation, view
  derivation, coalescing and the whole-image fallback rules.
- **Dynamic rendering** — graphics nodes are wrapped in `vkCmdBeginRendering`/`vkCmdEndRendering`
  automatically; the first writer of an attachment clears it. Colour and present clears come from
  `attachmentClearValues`; a depth/stencil clear comes from `depthStencilClearValue` and defaults to
  `{1.0f, 0}`. A reversed-Z node declares `VkClearDepthStencilValue{.depth = 0.0f, .stencil = 0}` and
  `PSODesc::depthStencilState.depthCompare = CompareOp::GREATER`; the value is used only when the
  node's first use of the depth attachment is a `WRITE` (READ/READ_WRITE keeps LOAD). A depth/stencil attachment read and written in one node declares `READ_WRITE`, which has its own barrier policy row (#433): both fragment-test stages and the read and write depth/stencil accesses, so the ordering barrier carries `READ|WRITE` rather than the graph rejecting the declaration. `depth` must be
  finite and in [0, 1] because the graph does not enable `VK_EXT_depth_range_unrestricted`, `stencil`
  must be in [0, 255], and a non-zero `stencil` requires a depth+stencil format. A node declares at
  most one depth/stencil attachment, and a combined depth+stencil attachment is recorded as both the
  depth and stencil attachment so the declared value clears both aspects; a pipeline for it names the
  format in both `VkPipelineRenderingCreateInfo::depthAttachmentFormat` and `stencilAttachmentFormat`
  (`VUID-vkCmdDraw-dynamicRenderingUnusedAttachments-08917`). A paired resolve sets the source's
  `resolveMode`, `resolveImageView` and `resolveImageLayout`; resolve targets are not colour attachments,
  so they do not consume `attachmentClearValues` entry positions or `blendState` attachment counts, and
  their writes are recorded in the first-write set so a later attachment use of the target loads instead
  of clearing over the resolved result.
- **Pipelines and descriptors** — built from the declared shaders, PSO and resource uses; a graphics
  node's stage layout is derived from shader reflection (vertex + fragment, mesh + fragment, or task +
  mesh + fragment), and every active `PSODesc` field is applied to the pipeline and keyed (see *Pipeline
  state*). A graphics pipeline's `PSODesc::multisampleState.sampleCount` must match its rendered
  attachments (`VUID-vkCmdDraw-multisampledRenderToSingleSampled-07285`, `-07286` and `-07287`); `Build()`
  reports a mismatch naming the node, the attachments and the pipeline sample count. Alpha-to-coverage is
  applied from `PSODesc::multisampleState.alphaToCoverageEnable` and keyed.
  `PSODesc::rasterState.dynamicDepthBias` and `PSODesc::blendState.dynamicBlendConstants` make the graph set
  the declared depth-bias factors and blend constants at `BeginRendering`; either way the declaration is
  keyed.
- **Queue scheduling** — async compute and the transfer-capable COPY queue: see *Async compute* and
  *Transfer queue, async upload and readback* below.

## Pipeline state

`PSODesc` is the graphics pipeline's full state, and every active field it carries is applied when the
pipeline is created. `BuildPSODescVulkanState` is the device-free conversion from a `PSODesc` to the
Vulkan create-info structs (`PSODescVulkanState`), taking a `PSODescFeatureSupport` set that defaults
to no optional features; `CreatePipelineFromPSODesc` and the graph call it, so a field the key records
cannot silently stop reaching the pipeline. The graph fills the support set from the device's
`IsDepthClampEnabled()`, `IsFillModeNonSolidEnabled()`, `IsSampleRateShadingEnabled()`,
`IsIndependentBlendEnabled()`, `IsLogicOpEnabled()`, `IsDualSrcBlendEnabled()`,
`IsDepthBiasClampEnabled()`, `IsMeshShaderEnabled()`, `IsTaskShaderEnabled()`,
`IsVertexInputDynamicStateEnabled()`, `IsDepthBoundsEnabled()` and `IsSampleLocationsEnabled()` queries,
together with the sample-location properties (`GetSampleLocationProperties()` and the per-sample-count
`GetMaxSampleLocationGridSize()`) and the physical device's vertex-input limits
(`maxVertexInputBindings`, `maxVertexInputAttributes`, `maxVertexInputBindingStride` and
`maxVertexInputAttributeOffset`). Alpha-to-coverage needs no feature query:
Vulkan 1.0 has no `alphaToCoverage` member in `VkPhysicalDeviceFeatures` (it carries `alphaToOne`;
`alphaToCoverageEnable` is a plain `VkPipelineMultisampleStateCreateInfo` field), so
`PSODesc::multisampleState.alphaToCoverageEnable` is applied unconditionally and keyed. The state owns the
arrays its create infos point into and is non-copyable and non-movable, so a create info cannot be copied
away from that storage.

**Dynamic-state ownership.** `PSODesc::dynamicStates` is the declaration of which pipeline states the pipeline
leaves dynamic. It defaults to `DynamicState::VIEWPORT` and `DynamicState::SCISSOR`, and both are required:
the graph has no static viewport/scissor state and sets them at `BeginRendering` from the render area. The
enum's `DynamicState` documentation records which states the graph owns and which the node callback owns:

- **Graph-owned** (`VIEWPORT`, `SCISSOR`, `DEPTH_BIAS`, `BLEND_CONSTANTS`, `VERTEX_INPUT`): the graph sets the
  declared value at `BeginRendering` (`vkCmdSetViewport`/`vkCmdSetScissor`, `vkCmdSetDepthBias`,
  `vkCmdSetBlendConstants` or `vkCmdSetVertexInputEXT`), so a node that does nothing in its callback already
  draws with its declaration. A node callback may override the value with the matching `vkCmdSet*` call before
  its draws.
- **Callback-owned** (`LINE_WIDTH`, `STENCIL_COMPARE_MASK`, `STENCIL_WRITE_MASK`, `STENCIL_REFERENCE`,
  `CULL_MODE`, `FRONT_FACE`, `PRIMITIVE_TOPOLOGY`): the pipeline enables the state; the graph does not call the
  matching `vkCmdSet*`, and the node callback must do so before its first draw. Declaring one of these without
  setting it is a `vkCmdDraw` validation error.

The M13a `rasterState.dynamicDepthBias` and `blendState.dynamicBlendConstants` flags remain as aliases that add
`DEPTH_BIAS` and `BLEND_CONSTANTS` to the effective list; listing those states explicitly, or setting the flag,
produces the same pipeline. The effective list is deduplicated and ordered by `DynamicState` (declaration order
does not matter), and a duplicate declaration is rejected. `DynamicState::VERTEX_INPUT` requires the device's
`vertexInputDynamicState` feature (`VK_EXT_vertex_input_dynamic_state`) and is rejected on a mesh pipeline; a
mesh pipeline also rejects `PRIMITIVE_TOPOLOGY` (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07065` and
`-07067`). The pipeline key records the effective list *and* the declared value of every dynamic field, so
changing a declaration misses the cache even when the value is set at `BeginRendering`; a callback override does
not change the key. A direct caller of `CreatePipelineFromPSODesc` owns the matching `vkCmdSet*` calls for
every graph-owned dynamic state it declares, because enabling the dynamic state makes Vulkan ignore the static
field (`VUID-vkCmdDraw-None-07834` / `VUID-vkCmdDraw-None-07835`).

### Vertex input

`PSODesc::vertexInputMode` selects how a vertex + fragment pipeline declares its vertex input:

- `VertexInputMode::BUILTIN` (the default) uses `PSODesc::vertexType`: `VertexType::GENERIC` (position, normal
  and tangent at stride 40) or `VertexType::UI` (ImGui's `ImDrawVert` at stride 20). `ToVertexLayout` maps those
  two built-in layouts and throws for any other value.
- `VertexInputMode::CUSTOM` uses the caller-supplied `PSODesc::vertexInput` (`VertexInputLayout`): a vector of
  `VkVertexInputBindingDescription` bindings and a vector of `VkVertexInputAttributeDescription` attributes, with
  their own strides, offsets, formats, locations, bindings and vertex/instance input rates. Every field is keyed,
  so two different custom layouts never share a pipeline.
- `VertexInputMode::NONE` is the explicit no-vertex-input mode for a vertex pipeline whose vertex shader reads
  no attributes (a procedural/fullscreen draw). It produces a zero-binding, zero-attribute vertex input state.

`BuildPSODescVulkanState` validates the resolved layout before pipeline creation and rejects a malformed
declaration by name: a `CUSTOM` mode with no bindings or no attributes; a `BUILTIN`/`NONE` declaration that
leaves `vertexInput` filled; a binding count or index above `maxVertexInputBindings`, an attribute count or
location above `maxVertexInputAttributes`, a stride above `maxVertexInputBindingStride`, or an offset above
`maxVertexInputAttributeOffset`; a zero stride; an input rate other than `VERTEX` or `INSTANCE`; duplicate
binding numbers or attribute locations (`VUID-VkPipelineVertexInputStateCreateInfo-pVertexBindingDescriptions-00616`,
`-pVertexAttributeDescriptions-00617`); an attribute referencing an undeclared binding (`-binding-00615`); an
offset that is not inside its binding's stride; or `VK_FORMAT_UNDEFINED`. `vertexType` is enum-validated even
when `CUSTOM` or `NONE` selects another layout. At `Build()` the graph additionally
requires the number of `VERTEX_BUFFER` resource uses on a graphics node with shaders to equal the pipeline's
vertex binding count (one use per binding; `NONE` and mesh pipelines declare none), and checks every attribute
format for `VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT` on the device
(`VUID-VkVertexInputAttributeDescription-format-00623`). The binding count is the node's declaration of the
vertex buffers it draws from, so a mismatch is reported before any pipeline is created.

A mesh pipeline has no vertex input stage. Its vertex-input fields are ignored and left out of the cache key;
`VertexInputMode::CUSTOM` and a non-empty `PSODesc::vertexInput` are rejected by name, while `VertexInputMode::NONE`
is an explicit way to state the no-vertex-input contract (the default `BUILTIN` is accepted and ignored for
compatibility). A mesh node also rejects `VERTEX_BUFFER` and `INDEX_BUFFER` roles and the `VERTEX_INPUT` /
`PRIMITIVE_TOPOLOGY` dynamic states, as described under *Shader stage layouts* and *Dynamic-state ownership*.

<!-- example: vertex_input_dynamic.cpp -->
```cpp
#include <vulkan/vulkan.h>
#include "RenderGraph/RenderGraphBuilder.h"

// A node with a caller-supplied vertex layout and a configurable dynamic-state list. The graph sets the
// declared vertex input and viewport/scissor at BeginRendering; CULL_MODE is callback-owned, so the node's
// callback sets it before its draw. A real node declares one VERTEX_BUFFER use per binding.
Muyo::RenderGraph::RenderGraphNodeCreateInfo CustomVertexInputNode()
{
    Muyo::RenderGraph::RenderGraphNodeCreateInfo node;
    node.nodeName = "CustomVertexInput";
    node.queueType = Muyo::RenderGraph::QueueType::GRAPHICS;
    node.shaderNames = {"mesh.vert", "mesh.frag"};

    node.psoDesc.vertexInputMode = Muyo::RenderGraph::VertexInputMode::CUSTOM;
    node.psoDesc.vertexInput.bindings = {
        VkVertexInputBindingDescription{.binding = 0, .stride = 16, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX},
        VkVertexInputBindingDescription{.binding = 1, .stride = 8, .inputRate = VK_VERTEX_INPUT_RATE_INSTANCE},
    };
    node.psoDesc.vertexInput.attributes = {
        VkVertexInputAttributeDescription{.location = 0,
                                         .binding = 0,
                                         .format = VK_FORMAT_R32G32B32_SFLOAT,
                                         .offset = 0},
        VkVertexInputAttributeDescription{.location = 1,
                                         .binding = 0,
                                         .format = VK_FORMAT_R8G8B8A8_UNORM,
                                         .offset = 12},
        VkVertexInputAttributeDescription{.location = 2,
                                         .binding = 1,
                                         .format = VK_FORMAT_R32G32_SFLOAT,
                                         .offset = 0},
    };
    node.psoDesc.dynamicStates.push_back(Muyo::RenderGraph::DynamicState::CULL_MODE);
    node.execute = [](Muyo::RenderGraph::RenderGraphNodeContext& context)
    { vkCmdSetCullMode(context.commandBuffer, VK_CULL_MODE_BACK_BIT); };
    return node;
}
```

The example is declaration-only. `CULL_MODE` is callback-owned, so the callback must set it before drawing;
`VIEWPORT` and `SCISSOR` are always in the list and are set by the graph. Adding
`DynamicState::VERTEX_INPUT` to `dynamicStates` instead makes `BeginRendering` call
`vkCmdSetVertexInputEXT` from the same declaration (requires the extension described under
[RenderDevice.md](RenderDevice.md), "Feature tiers"), and a callback may override the layout before its draws.

### Shader stage layouts

A graphics node's shaders are not assigned stages by position in `shaderNames`. `AddNode()` reflects
each loaded module's `main` entry point and derives one of three layouts: vertex + fragment, mesh +
fragment, or task + mesh + fragment. Declaration order is not significant and the graph uses canonical
order; a module without a `main` entry point, a duplicated stage, a vertex stage mixed with mesh, a
missing fragment, a task stage without a mesh stage, or a stage a graphics pipeline cannot use is a
named `AddNode()` error. `ValidateNodeShape()` remains the device-free, pre-load check: it accepts two
or three graphics shader names, rejects ray-tracing shader names on graphics and compute nodes, and
limits a ray-tracing node to `rtShaderNames`.

A mesh pipeline has no vertex input or input assembly. `PSODesc::vertexType`, `PSODesc::inputAssembly` and
`PSODesc::vertexInput` are ignored for it (and left out of its cache key); `CreatePipelineFromPSODesc` omits
both create infos and `PipelineStateBuilder::Build` rejects a mesh pipeline that sets either. `Build()` rejects
`VertexInputMode::CUSTOM` and a non-empty `PSODesc::vertexInput` on a mesh pipeline by name, accepts
`VertexInputMode::NONE` as an explicit no-vertex-input declaration, and keeps the default `BUILTIN` accepted
and ignored for compatibility. Mesh pipelines still require `VIEWPORT` and `SCISSOR` in `dynamicStates`; the
optional depth-bias and blend-constant states and callback-owned states are legal for them, while `VERTEX_INPUT`
and `PRIMITIVE_TOPOLOGY` are rejected (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07065`/`-07067`). A
mesh pipeline enables only the dynamic state its declaration asks for.

Mesh stages require the `VK_EXT_mesh_shader` features. Requesting the extension in
`VkRenderDevice::CreateDevice` enables `meshShader`; `taskShader` is optional and off by default (pass a
`VkPhysicalDeviceMeshShaderFeaturesEXT` with `taskShader = VK_TRUE` to request it). The graph fills
`PSODescFeatureSupport::meshShader` and `::taskShader` from the device's `IsMeshShaderEnabled()` and
`IsTaskShaderEnabled()` queries, so a mesh node on a device without the feature is rejected by name;
`AddNode()` performs the same check before creating a shader module, because `vkCreateShaderModule`
would otherwise fail in the validation layer naming neither the node nor the feature. Direct callers
pass the stage layout in the trailing `shaderStages` parameter of `BuildPSODescVulkanState` or
`CreatePipelineFromPSODesc` (empty selects the legacy vertex + fragment layout);
`PipelineStateBuilder::setShaderStages` is the stage-aware module setter.

These input rules follow from values Vulkan does not accept as-is:

- `multisampleState.sampleCount` is a sample count, not a Vulkan bit. It must be 1, 2, 4, 8, 16, 32 or
  64; the conversion maps it to the matching `VkSampleCountFlagBits` and throws `std::invalid_argument`
  for any other value. `sampleShadingEnable` is applied as given, and `minSampleShading` must be finite
  and in [0, 1]; a non-finite value or one outside that range throws `std::invalid_argument` naming the
  field and value. For a graphics node with shaders the value must also equal the sample count of every
  rendered attachment; `Build()` rejects a mismatch by name (see *Multisampling and resolves*).
- `multisampleState.alphaToCoverageEnable` is applied as given and recorded in the pipeline key. It has no
  optional device feature to check; alpha-to-coverage is core Vulkan functionality.
- `depthStencilState.depthBoundsTestEnable` requires the device's `depthBounds` feature and is rejected by
  name when the device did not enable it (`VUID-VkPipelineDepthStencilStateCreateInfo-
  depthBoundsTestEnable-00598`); both bounds must be finite and in [0, 1]
  (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-02510`) and `depthBoundsMinValue` must not exceed
  `depthBoundsMaxValue` (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-10913`). The spec relaxes the
  [0, 1] range with `VK_EXT_depth_range_unrestricted`, which M13c does not request.
- `multisampleState.sampleMask` is applied as given and recorded in the pipeline cache key, so two
  declarations that differ only in their mask get distinct cache entries.
- `multisampleState.sampleLocations` requires `VK_EXT_sample_locations` to be enabled on the device;
  the declaration (`SampleLocationsState`: `sampleLocationsEnable`, `sampleLocationsPerPixel`,
  `sampleLocationGridWidth`/`Height` and `sampleLocations`) is validated against the device's properties:
  the per-pixel sample-count bit must be in `sampleLocationSampleCounts`
  (`VUID-VkSampleLocationsInfoEXT-sampleLocationsPerPixel-01526`), `sampleLocationsPerPixel` must equal
  `multisampleState.sampleCount` (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07612`), each grid
  dimension must evenly divide the device's per-sample-count maximum grid
  (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07610`/`-07611`), `sampleLocations` must hold exactly
  `sampleLocationsPerPixel * gridWidth * gridHeight` entries
  (`VUID-VkSampleLocationsInfoEXT-sampleLocationsCount-01527`) and every coordinate must lie in the
  device's `sampleLocationCoordinateRange`.
- `blendState.attachmentCount` must equal the number of colour (and present) attachments a graphics
  node **with shaders** declares, and must not exceed `MAX_COLOR_ATTACHMENTS` (8). `Build()` names the
  node, the value and the limit when the count is too high, and names both counts when it does not
  match the node's declarations - a dynamic-rendering pipeline requires the two to agree
  (`VUID-VkGraphicsPipelineCreateInfo-renderPass-06055`). A graphics node with no shaders is a no-op: it
  builds no pipeline, so neither check applies to it. Entries of `blendState.attachments` at or beyond
  `attachmentCount` are ignored.
- The blend enums cover every core `VkBlendFactor`, `VkBlendOp` and `VkLogicOp`; a value outside its enum
  throws `std::invalid_argument` naming the type and value (prefixed with the node). The four
  `SRC1_*` (`BlendFactor::SRC1_COLOR`, `ONE_MINUS_SRC1_COLOR`, `SRC1_ALPHA`, `ONE_MINUS_SRC1_ALPHA`)
  factors require the device's `dualSrcBlend` feature; a used attachment entry that names one is rejected by
  name (`VUID-VkPipelineColorBlendAttachmentState-srcColorBlendFactor-00608` and its siblings). Entries at
  or beyond `attachmentCount` are ignored for this check too.
- `blendState.independentBlendEnable` declares that the used per-attachment states differ. When it is
  false they must be identical (`VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605`), and a
  declaration whose used entries differ is rejected at `Build()` naming the node, the differing entry and
  the VUID. When it is true the device's `independentBlend` feature is required. Entries at or beyond
  `attachmentCount` are ignored when comparing.
- `blendState.blendConstants` reach `VkPipelineColorBlendStateCreateInfo::blendConstants` (or
  `vkCmdSetBlendConstants` at `BeginRendering` when `dynamicBlendConstants` is true). A blend equation whose
  active attachment uses a `CONSTANT_*` factor needs the constant set before the draw when the dynamic state
  is enabled (`VUID-vkCmdDraw-None-07835`); the graph does that for `dynamicBlendConstants`, and a direct
  caller of `CreatePipelineFromPSODesc` must do it itself.
- `blendState.logicOpEnable` applies `blendState.logicOp` to the active colour attachments and requires the
  device's `logicOp` feature (`VUID-VkPipelineColorBlendStateCreateInfo-logicOpEnable-00606`). The
  operation must be a valid `LogicOp` (`VUID-VkPipelineColorBlendStateCreateInfo-logicOpEnable-00607`); it
  is validated and keyed even when logic operations are disabled, which Vulkan ignores it for. When logic
  operations are enabled, they replace blending for the active attachments.
- `rasterState.depthBiasConstant` is a `float`, `rasterState.depthBiasClamp` is exposed and
  `rasterState.depthBiasSlope` is applied as before. A non-zero `depthBiasClamp` requires the device's
  `depthBiasClamp` feature (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-00754`; with
  `dynamicDepthBias` the graph calls `vkCmdSetDepthBias`, where `VUID-vkCmdSetDepthBias-depthBiasClamp-00790`
  applies). The clamp is a signed bound: positive bounds positive bias, negative bounds negative bias.
  `rasterState.dynamicDepthBias` enables `VK_DYNAMIC_STATE_DEPTH_BIAS` and makes the graph set the three
  factors at `BeginRendering`; a direct caller must call `vkCmdSetDepthBias` itself before drawing
  (`VUID-vkCmdDraw-None-07834`).
- `depthStencilState.stencilEnable` applies the front and back `StencilOpState` entries, including
  their stencil operations, compare operation, `compareMask`, `writeMask` and `reference`. The
  stencil operations are validated when converted; a value that is not a `VkStencilOp` enumerator
  throws `std::invalid_argument`.
- `vertexInputMode` selects `BUILTIN` (the `vertexType` table), `CUSTOM` (the caller-supplied
  `vertexInput` bindings and attributes) or `NONE` (explicit zero-binding, zero-attribute input). A
  `CUSTOM` declaration needs at least one binding and one attribute; `BUILTIN` and `NONE` need an empty
  `vertexInput`. Bindings and attributes must have distinct binding numbers/locations, every attribute must
  reference a declared binding, strides must be non-zero and within `maxVertexInputBindingStride`, offsets
  must be within `maxVertexInputAttributeOffset` and below their binding's stride, input rates must be
  `VERTEX` or `INSTANCE`, and formats must be defined; limits default to the Vulkan minimum limits and the
  graph fills them from the physical device. `Build()` also requires one `VERTEX_BUFFER` use per binding and
  checks each attribute format for `VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT`. See *Vertex input*.
- `dynamicStates` must contain `VIEWPORT` and `SCISSOR`, must not repeat a state, and is canonicalised by
  `DynamicState` order for the pipeline and the key. `VERTEX_INPUT` requires the device's
  `vertexInputDynamicState` feature, and a mesh pipeline rejects `VERTEX_INPUT` and `PRIMITIVE_TOPOLOGY`.
  The M13a `dynamicDepthBias` and `dynamicBlendConstants` flags add `DEPTH_BIAS` and `BLEND_CONSTANTS` to the
  effective list. See *Dynamic-state ownership*.
- `rasterState.depthClamp`, `rasterState.fillMode = FillMode::WIREFRAME`,
  `multisampleState.sampleShadingEnable`, `blendState.independentBlendEnable`,
  `blendState.logicOpEnable`, a `SRC1_*` blend factor, a non-zero `rasterState.depthBiasClamp`,
  `depthStencilState.depthBoundsTestEnable` and the `VERTEX_INPUT` dynamic state require the optional
  device features `depthClamp`, `fillModeNonSolid`, `sampleRateShading`, `independentBlend`, `logicOp`,
  `dualSrcBlend`, `depthBiasClamp`, `depthBounds` and `vertexInputDynamicState` respectively.
  `VkRenderDevice::CreateDevice` enables each that the physical device reports (the extension-gated
  `vertexInputDynamicState` only when `VK_EXT_vertex_input_dynamic_state` is requested) and exposes it
  through its `Is*Enabled()` queries; `multisampleState.sampleLocations` is the extension-gated case of
  `VK_EXT_sample_locations` (no feature bit; the request itself is the enablement). On a device that did
  not enable one, `Build()` rejects a graphics node with shaders that declares it, naming the node, field
  and missing feature.
- A mesh stage layout requires `VK_EXT_mesh_shader`'s `meshShader`, and a task stage also requires
  `taskShader`. Requesting the extension enables `meshShader` with `taskShader` off by default. On a
  device that did not enable the required feature, `Build()` (through `CreatePipelineFromPSODesc` and the
  graph's `PSODescFeatureSupport`) names the node, stage and missing feature.

Ray-tracing stages are narrower: `RayTracingPipelineBuilder` gives raygen, miss and callable stages a
general group and closest-hit a triangles hit group. Every other stage, including any-hit and
intersection, is rejected with `std::runtime_error` naming it: this one-stage-per-call builder cannot
form the multi-stage hit group any-hit or intersection stages need.

### Blend state and dynamic depth bias

A graphics node declares its blend state per attachment and the shared state around it:

- `blendState.attachments[i]` carries `blendEnable`, the six blend factors/operations and `colorWriteMask`.
  Different attachments may use different states only with `independentBlendEnable = true`, which requires
  the device's `independentBlend` feature.
- `blendState.blendConstants` are the four RGBA constants used by the `CONSTANT_*` and
  `ONE_MINUS_CONSTANT_*` factors. `blendState.logicOpEnable` and `blendState.logicOp` select a logic
  operation instead of blending; the device's `logicOp` feature is required.
- `rasterState.depthBias`, `depthBiasConstant` (a float), `depthBiasClamp`, `depthBiasSlope` and
  `dynamicDepthBias` control the depth bias. A `SRC1_*` blend factor requires `dualSrcBlend`, and a non-zero
  `depthBiasClamp` requires `depthBiasClamp`.

<!-- example: blend_composite.cpp -->
```cpp
#include <vulkan/vulkan.h>
#include "RenderGraph/RenderGraphBuilder.h"

// A transparent/composite node: two colour attachments with different blend states (independent
// blending), blend constants supplied dynamically at BeginRendering, and dynamic depth bias for a
// coplanar overlay. A callback may override either dynamic state before its own draws.
Muyo::RenderGraph::RenderGraphNodeCreateInfo TransparentCompositeNode()
{
    Muyo::RenderGraph::RenderGraphNodeCreateInfo node;
    node.nodeName = "TransparentComposite";
    node.queueType = Muyo::RenderGraph::QueueType::GRAPHICS;
    node.shaderNames = {"composite.vert", "composite.frag"};

    node.psoDesc.rasterState.depthBias = true;
    node.psoDesc.rasterState.depthBiasConstant = -1.0F;
    node.psoDesc.rasterState.depthBiasClamp = -0.01F;  // bounds negative bias; 0 means no clamp
    node.psoDesc.rasterState.dynamicDepthBias = true;

    node.psoDesc.blendState.attachmentCount = 2;
    node.psoDesc.blendState.independentBlendEnable = true;
    node.psoDesc.blendState.blendConstants = {0.25F, 0.5F, 0.75F, 1.0F};
    node.psoDesc.blendState.dynamicBlendConstants = true;
    node.psoDesc.blendState.attachments[0] = Muyo::RenderGraph::ColorBlendAttachment{
        .blendEnable = true,
        .srcColor = Muyo::RenderGraph::BlendFactor::CONSTANT_ALPHA,
        .dstColor = Muyo::RenderGraph::BlendFactor::ONE_MINUS_CONSTANT_ALPHA,
        .colorOp = Muyo::RenderGraph::BlendOp::ADD,
        .srcAlpha = Muyo::RenderGraph::BlendFactor::ONE,
        .dstAlpha = Muyo::RenderGraph::BlendFactor::ONE_MINUS_SRC_ALPHA,
        .alphaOp = Muyo::RenderGraph::BlendOp::ADD};
    node.psoDesc.blendState.attachments[1] = Muyo::RenderGraph::ColorBlendAttachment{
        .blendEnable = true,
        .srcColor = Muyo::RenderGraph::BlendFactor::ONE,
        .dstColor = Muyo::RenderGraph::BlendFactor::ONE_MINUS_SRC_ALPHA,
        .colorOp = Muyo::RenderGraph::BlendOp::ADD,
        .srcAlpha = Muyo::RenderGraph::BlendFactor::ONE,
        .dstAlpha = Muyo::RenderGraph::BlendFactor::ONE_MINUS_SRC_ALPHA,
        .alphaOp = Muyo::RenderGraph::BlendOp::ADD};
    node.execute = [](Muyo::RenderGraph::RenderGraphNodeContext&) {};
    return node;
}
```

The example is declaration-only: it needs the `independentBlend` and `depthBiasClamp` features, which
`VkRenderDevice::CreateDevice` enables when the device reports them and the graph's feature check rejects by
name otherwise. The two dynamic states are set by the graph at `BeginRendering` from the values above; a
callback that wants different values per draw calls `vkCmdSetDepthBias` or `vkCmdSetBlendConstants` after
`BeginRendering` and before its draw. A logic-op node uses `logicOpEnable = true` with `logicOp` instead of
blend equations.

### Multisampling and resolves

`ImageResourceDesc::sampleCount` (default `VK_SAMPLE_COUNT_1_BIT`) is the declaration of a multisampled
image. It reaches `VkImageCreateInfo::samples`, the graph's `IGraphImage::GetImageSampleCount()` and
`ResolvedResourceUse::sampleCount`, and `TransientMemoryClass`, so two transients with different sample counts
never share an aliasing slot. A multisampled image must declare `mips = 1`
(`VUID-VkImageCreateInfo-samples-02257`); `AddResource()` rejects an invalid sample count or a multisampled
image with several mip levels by name. `Build()` queries
`vkGetPhysicalDeviceImageFormatProperties2` for every graph-owned image declaration and every attachment and
resolve use (`VkImageFormatProperties::sampleCounts`), rejecting an unsupported format/sample-count pair by
name instead of reaching `vkCreateImage`.

A node renders a multisampled target, resolves it and consumes the resolved image with ordinary uses:

<!-- example: msaa_resolve.cpp -->
```cpp
#include <vulkan/vulkan.h>
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphNodeResource.h"
#include "RenderGraph/RenderGraphResourceDesc.h"

// A 4x colour target and the 1x target it resolves into, both graph-owned.
Muyo::RenderGraph::ImageResourceDesc MSAAColourTarget()
{
    return Muyo::RenderGraph::ImageResourceDesc{
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {1920, 1080},
        .sampleCount = VK_SAMPLE_COUNT_4_BIT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .lifetime = Muyo::RenderGraph::ResourceLifetime::Persistent};
}

Muyo::RenderGraph::ImageResourceDesc MSAAResolvedTarget()
{
    return Muyo::RenderGraph::ImageResourceDesc{
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {1920, 1080},
        .sampleCount = VK_SAMPLE_COUNT_1_BIT,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .lifetime = Muyo::RenderGraph::ResourceLifetime::Transient};
}

// The node attaches the 4x target, names its resolve target and consumes the resolved image afterwards.
Muyo::RenderGraph::RenderGraphNodeCreateInfo MSAADrawNode()
{
    Muyo::RenderGraph::RenderGraphNodeCreateInfo node;
    node.nodeName = "MSAADraw";
    node.queueType = Muyo::RenderGraph::QueueType::GRAPHICS;
    node.resourceUses = {
        {.handle = "MSAAColour",
         .io = Muyo::RenderGraph::ResourceIOType::WRITE,
         .usage = Muyo::RenderGraph::ResourceUsage::COLOR_ATTACHMENT,
         .kind = Muyo::RenderGraph::ResourceKind::IMAGE},
        {.handle = "MSAAResolved",
         .io = Muyo::RenderGraph::ResourceIOType::WRITE,
         .usage = Muyo::RenderGraph::ResourceUsage::RESOLVE_ATTACHMENT,
         .kind = Muyo::RenderGraph::ResourceKind::IMAGE},
    };
    node.resolveAttachments = {
        Muyo::RenderGraph::ResolveAttachment{
            .source = "MSAAColour",
            .target = "MSAAResolved",
            .mode = Muyo::RenderGraph::ResolveMode::AVERAGE,
            .stencilMode = Muyo::RenderGraph::ResolveMode::NONE},
    };
    node.shaderNames = {"forward.vert", "forward.frag"};
    node.psoDesc.rasterState.cullMode = Muyo::RenderGraph::CullMode::NONE;
    node.psoDesc.blendState.attachmentCount = 1;
    node.psoDesc.multisampleState.sampleCount = 4;
    node.psoDesc.multisampleState.alphaToCoverageEnable = false;
    node.execute = [](Muyo::RenderGraph::RenderGraphNodeContext&) {};
    return node;
}
```

`RenderGraphNodeCreateInfo::resolveAttachments` pairs each multisampled source with a single-sampled target
and its mode(s). The source is the node's `COLOR_ATTACHMENT`, `PRESENT` or `DEPTH_STENCIL_ATTACHMENT` use; the
target is a `RESOLVE_ATTACHMENT` `WRITE` use of the node, and both are ordinary `resourceUses` entries, so
their barriers, lifetimes and queue handovers are tracked like every other resource. Every
`RESOLVE_ATTACHMENT` use must be paired, and the pairing is validated structurally at `AddNode()` (named
errors for a missing/mismatched use, duplicate source or target, an invalid mode, or a colour source with
stencil mode) and for compatibility at `Build()`/`Execute()`:

- the source is multisampled and the target is single-sampled; the two have the same format and effective
  extent, and a graph-owned target declares the colour or depth/stencil attachment usage bit its source role
  needs (`VUID-VkRenderingAttachmentInfo-imageView-06861`, `-06864`, `-06865`, and
  `VUID-VkRenderingInfo-colorAttachmentCount-09476` / `VUID-VkRenderingInfo-pDepthAttachment-09477`);
- the target obeys the same one-mip, one-layer attachment-view rules as a rendered attachment (M12a/M12b), so
  a per-use `imageRange` view works for a graph-owned multi-mip/multi-layer target and an imported target
  must be single-mip, single-layer;
- a colour source uses `AVERAGE` for a non-integer format or `SAMPLE_ZERO` for an integer one
  (`VUID-VkRenderingAttachmentInfo-imageView-06129` and `-06130`); `MIN`, `MAX` and `NONE` are rejected for
  colour;
- a depth/stencil source uses modes reported by `VkRenderDevice::GetDepthStencilResolveProperties()`
  (`VkPhysicalDeviceDepthStencilResolveProperties`): `mode` is the depth mode and `stencilMode` is the
  stencil mode, checked against `supportedDepthResolveModes` and `supportedStencilResolveModes`
  (`VUID-VkRenderingInfo-pDepthAttachment-06102`, `-06103`). A depth-only format cannot resolve stencil. For a
  combined depth/stencil attachment both `pDepthAttachment` and `pStencilAttachment` are recorded, so the
  device's `independentResolve` and `independentResolveNone` properties decide whether the two aspects may
  use different modes or leave one `NONE` (`VUID-VkRenderingInfo-pDepthAttachment-06104`, `-06105`); a device
  reporting `supportedDepthResolveModes = 0` rejects depth resolve by name.

At `Execute()`, `BeginRendering` fills the source attachment's `resolveMode`, `resolveImageView` and
`resolveImageLayout` from the pairing (the target's view is resolved like any per-use attachment view) and
records the target's write in the already-written set. Fixed-function resolve executes in
`VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT` with `VK_ACCESS_COLOR_ATTACHMENT_READ_BIT`/`WRITE_BIT` for
colour and depth/stencil attachments alike (Vulkan specification, "Render Pass Multisample Resolve
Operations"); a depth/stencil target's layout is `VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL` and a
colour target's is `VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`. A resolve target is not a colour attachment:
it consumes no `attachmentClearValues` position and no `blendState` attachment slot.

Every rendered attachment of one node must share one sample count (`VUID-VkRenderingInfo-multisampledRenderToSingleSampled-06857`).
`Build()` rejects a mixed set naming the node and both images, and rejects a graphics pipeline whose
`PSODesc::multisampleState.sampleCount` differs from those attachments naming the node, the attachment
images and the pipeline count (`VUID-vkCmdDraw-multisampledRenderToSingleSampled-07285`, `-07286`, `-07287`). A
shaderless graphics node builds no pipeline, so only the attachment agreement applies to it. A re-pointed
imported attachment is checked again at `Execute()` against the sample count `Build()` compiled for.

`PSODesc::multisampleState.alphaToCoverageEnable` applies alpha-to-coverage to the graphics pipeline and is
part of its cache key; as noted under *Pipeline state*, it has no optional Vulkan feature bit. Sample masks,
sample locations and depth bounds landed with M13c (#405): the mask is keyed, and the other two are
validated against the device's features and properties at `Build()` (see *Pipeline state*).

Because the resolve target is an ordinary `resourceUses` entry, a node on another queue family that reads it
after the resolve gets the same release/acquire handover and ownership transfer as any other image; the
colour device case samples the resolved target from the dedicated compute queue when the device has one.

## Pipeline caching

`Build()` compiles a `VkPipeline` for every graphics, compute and ray-tracing node. The cache key is the
**full pipeline state** — the shader stage layout, every active `PSODesc` field (see *Pipeline state*),
the shader SPIR-V content, the attachment formats, the specialization values and the queue type — as a
byte string, not a hash of a subset. The stage layout is part of the key so a missed stage cannot reuse a
pipeline built for a different one; a mesh pipeline leaves its unused vertex input and input assembly
fields out of the key, because it neither applies nor keys them. A vertex pipeline keys its vertex-input
mode, `vertexType`, every caller-supplied binding and attribute field, and the canonical effective
dynamic-state list (the declared `dynamicStates` plus the M13a `dynamicDepthBias`/`dynamicBlendConstants`
flags, deduplicated and ordered by `DynamicState`); a mesh pipeline still keys its dynamic-state list. The
blend state (every per-attachment factor, operation and write mask, the constants, logic-op enable/op and
`independentBlendEnable`), the depth-bias enable, float constant, clamp and slope, and the declared values of
every graph-owned dynamic field are all keyed, including a declared value whose state the declaration makes
dynamic; an attachment entry at or beyond `attachmentCount` is not. Two declarations that differ in anything
the driver reads therefore get different pipelines; nothing descriptor- or layout-related is in the key,
because the heap path passes `layout = VK_NULL_HANDLE` and binds no sets. Ray-tracing pipelines are
cached the same way (#253). What stays per node is their shader binding table: the graph retains it,
leaves it untouched when the shader group handles are unchanged, and drains an in-flight execution
before rewriting a changed handle set (#307).

Without any extra object a builder caches its own pipelines for as long as it lives, which is what the
renderer's app relies on: it keeps one builder and calls `Build()` per frame. To share pipelines
**across builders and graphs** — a second graph, or a builder recreated after a swapchain change — inject
a caller-owned `PipelineCache`:

<!-- example: pipeline_cache_shared.cpp -->
```cpp
#include "DescriptorHeapService.h"
#include "RenderGraph/PipelineCache.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "VkRenderDevice.h"

// Two builders over one device-scoped pipeline cache: a pipeline compiled by one is reused by the other.
void SharePipelineCache(Muyo::VkRenderDevice& device, Muyo::DescriptorHeapService& heap,
                        Muyo::RenderGraph::IGraphResourceAllocator& allocator)
{
    Muyo::RenderGraph::PipelineCache pipelines(&device);  // device-scoped; outlives both builders
    const Muyo::RenderGraph::RenderGraphServices services{
        .device = &device, .resourceAllocator = &allocator, .descriptorHeap = &heap, .pipelineCache = &pipelines};

    Muyo::RenderGraph::RenderGraphBuilder first(services);
    Muyo::RenderGraph::RenderGraphBuilder second(services);
}
```

The cache owns the entries and a builder only borrows them, so destroying one builder — or calling its
`ReleaseCachedDeviceObjects()` on a swapchain recreation — does not invalidate a pipeline another graph
is still recording with. Two rules follow from that ownership:

- The cache must outlive every builder that refers to it, and the device must be idle before the cache
  is destroyed or reset. Neither the builder nor the cache retains a reference count.
- A cache belongs to one `VkDevice`. A builder given a cache created on another device rejects it at
  construction rather than borrowing a handle the driver cannot use.

A builder that is given no cache keeps its existing per-builder behaviour, so a small caller or a test
pays for nothing it does not use.

### Serializing the driver cache

The pipeline cache also owns a `VkPipelineCache`, passed to every graphics, compute and ray-tracing
creation, so the driver can reuse its own compiled state across runs. A cached ray-tracing `VkPipeline` is
kept in the graph's cache like any other; only its shader binding table is per node. The graph does not
decide where those bytes live:

<!-- example: pipeline_cache_serialize.cpp -->
```cpp
#include <cstdint>
#include <vector>
#include "RenderGraph/PipelineCache.h"
#include "VkRenderDevice.h"

// After a run: the bytes the caller saves wherever it likes.
std::vector<std::uint8_t> SaveDriverCache(Muyo::RenderGraph::PipelineCache& pipelines)
{
    return pipelines.GetSerializedData();
}

// Next run: the saved bytes go into the span constructor, and the driver reuses its compiled state.
Muyo::RenderGraph::PipelineCache LoadDriverCache(Muyo::VkRenderDevice& device, const std::vector<std::uint8_t>& blob)
{
    return Muyo::RenderGraph::PipelineCache(&device, blob);
}
```

`GetSerializedData()` returns what `vkGetPipelineCacheData` produces; the span constructor hands those
bytes to `vkCreatePipelineCache`. Saving and loading the file is caller policy: the in-tree `PSOCompiler`
tool that did it was deleted with the engine (#318), because it serialised through the removed
descriptor-set path and `PipelineCache::GetSerializedData()` supersedes it. The bytes are meaningful only
on the device that produced them — Vulkan's header carries the vendor, device and pipeline-cache UUID —
and a reloaded cache starts with an empty map of `VkPipeline` handles: the driver's data is reused, the
process-local handles are not. The device must be idle while data is read, like any other host access to a
`VkPipelineCache`.

## Shader sources

A node names its shaders, and the graph loads each one during `AddNode()` and derives the graphics stage
layout from the reflected `main` entry points. With no source configured it reads
`shaders/<shaderName>.spv` from the process's working directory, which is what the renderer does.
A host that has no `.spv` files supplies a source instead, through
`RenderGraphServices::shaderSource`:

<!-- example: shader_source_in_memory.cpp -->
```cpp
#include <map>
#include <optional>
#include <string>
#include <vector>
#include "RenderGraph/ShaderSourceProvider.h"

// Words from anywhere - a compiler, an archive, a test - by implementing the interface.
class MemoryShaderSource final : public Muyo::RenderGraph::IShaderSourceProvider
{
public:
    std::optional<std::vector<uint32_t>> LoadShader(const std::string& shaderName) const override
    {
        const auto it = m_shaders.find(shaderName);
        return it == m_shaders.end() ? std::nullopt : std::optional(it->second);
    }

    std::map<std::string, std::vector<uint32_t>> m_shaders;
};
```

The same files from another directory need no class: the configured search path is all that
changes, `Muyo::RenderGraph::FileShaderSourceProvider shaderSource("build/shaders");`, handed to
`RenderGraphServices::shaderSource`.

`shaderSource` is optional; null selects the default `FileShaderSourceProvider("shaders")`, so the
renderer's files are unchanged. The provider is **borrowed**: the graph neither copies nor destroys it, so
it has to outlive every builder that refers to it. `IShaderSourceProvider::LoadShader()` returns the
words by value, so the graph owns them from the moment the call returns and a provider may reuse or
free its internal buffer afterwards.

Failure modes:

- A provider returns `std::nullopt` (or an empty vector) for a name it does not have; `AddNode()` then
  throws `` Node 'N' declares shader 'S', which could not be loaded. ``
- The **default** file provider throws `std::runtime_error("Failed to open file")` for a missing file,
  exactly as the graph did before the provider existed. A host that prefers a missing shader to be
  reported through the graph's named error returns `std::nullopt` instead.
- The words a provider returns go to SPIR-V reflection unchanged. Non-SPIR-V content fails there:
  reflection throws with its `SpvReflectResult`, or module creation makes the load return `std::nullopt`.
  The graph does not inspect the SPIR-V magic itself, so a provider is not a validator.
- The provider is consulted on every load, including a `ShaderCache` hit, because the content hash that
  keys the cache comes from its answer. A provider whose answer is expensive to produce should memoize
  inside itself.

## Shader caching

Loading a shader means asking the shader source for its words, creating a `VkShaderModule` and running
SPIR-V reflection; `Build()` needs the reflection to derive heap indices and push-constant ranges.
Without a shared cache each builder repeats that work and owns its modules. Inject a caller-owned
`ShaderCache` to share both:

<!-- example: shader_cache_shared.cpp -->
```cpp
#include "DescriptorHeapService.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/ShaderCache.h"
#include "VkRenderDevice.h"

// Two builders sharing one shader cache: the second loads no module the first already loaded.
void ShareShaderCache(Muyo::VkRenderDevice& device, Muyo::DescriptorHeapService& heap,
                      Muyo::RenderGraph::IGraphResourceAllocator& allocator)
{
    Muyo::RenderGraph::ShaderCache shaders(device.GetDevice());  // must outlive both builders
    const Muyo::RenderGraph::RenderGraphServices services{
        .device = &device, .resourceAllocator = &allocator, .descriptorHeap = &heap, .shaderCache = &shaders};

    Muyo::RenderGraph::RenderGraphBuilder first(services);
    Muyo::RenderGraph::RenderGraphBuilder second(services);
}
```

An entry is keyed by the shader **name and a hash of its SPIR-V words**, not by the name alone. A `.spv`
rebuilt while the process is running is therefore a new entry instead of a stale reflection with a new
module, and a builder that still refers to the old entry keeps it alive. A hit creates no module and runs
no reflection; `ShaderCache::GetModuleCreateCount()` is the observable reuse. The cache owns the modules
and must outlive every builder that uses it. `ShaderCache::LoadShader()` asks the shader source for the
words to identify its content, since that is the only way to know whether it changed. It also accepts an
optional `ShaderReflectionValidator`, run after reflection and before the module is created; the graph
uses it to reject a mesh or task shader on a device that did not enable the feature before
`vkCreateShaderModule` could raise a validation error instead of the graph's named error. A cache hit
returns before the validator runs, because the module already exists on that device.

Both caches are independent: a builder may inject either, both, or neither. A `PipelineCache` caches the
compiled result (keyed on shader content); a `ShaderCache` caches the loaded input.

## Descriptor binding

Every node declares the resources it uses; the graph writes their heap descriptors at `Build()` and
resolves the slot for the current execution. The node puts the slot in its own root data. Acceleration
structures are the exception (M5, #399): the graph does not acquire a heap slot for an `ACCEL_STRUCTURE`
use, and `GetHeapIndex` rejects that usage by name. The node reads the structure's device address with
`GetAccelerationStructureAddress` and puts it in its root data; the shader converts it with
`OpConvertUToAccelerationStructureKHR`. The address and the root layout are the host's:

<!-- example: node_root_data.cpp -->
```cpp
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include "RenderGraph/RenderGraphNodeContext.h"

// A node's execute callback that binds a TLAS through root data: the TLAS device address and the output
// buffer's heap index go into the node's push data, by hand.
void BindTlasInRoot(Muyo::RenderGraph::RenderGraphNodeContext& ctx)
{
    const VkDeviceAddress tlas = ctx.GetAccelerationStructureAddress("TLAS");
    const std::optional<uint32_t> output =
        ctx.GetHeapIndex("Output", Muyo::RenderGraph::ResourceUsage::STORAGE_BUFFER);
    if (!output)
    {
        return;  // this node did not declare the use; Build() already named the ones it requires
    }
    struct Push
    {
        uint32_t outputIndex;
        uint32_t padding;
        VkDeviceAddress tlasAddress;  // the shader converts it with OpConvertUToAccelerationStructureKHR
    };
    const Push push{*output, 0, tlas};
    ctx.PushData(0, std::as_bytes(std::span{&push, 1}));  // root-data offset 0
}
```

For more root data than fits in `maxPushDataSize`, allocate a root-buffer slice with `AllocateRoot`, write
the address with `WriteRootAddress`, call `FlushRoot()`, push the slice's device address, and have the
shader load it through `bufferDeviceAddress`; `RenderGraphRootSlice::deviceAddress` is the address to push.
The graph imposes no set or binding convention; the root layout is the host's. The legacy renderer's
descriptor-set names (`PER_VIEW` / `PER_OBJ` / `MATERIAL`) live in its own
`shaders/shared/RenderGraph/bindings.h`, not something the library knows about.

A heap buffer descriptor carries the buffer's **device address**, so the buffer must have been created
with `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`. `Build()` adds that bit to every graph-owned buffer a
heap node binds (`STORAGE_BUFFER`, `UNIFORM_BUFFER` or `DRAW_COMMAND_BUFFER`, transient or persistent) and
rejects an imported buffer created without it, naming the resource and the missing usage (#337). The
graph cannot change an imported resource's usage.

`Build()` also checks the descriptor capacity against the injected heap's `Config` before acquiring
anything: distinct static descriptors (cached plus new) against the region's static slots, and
per-execution ring acquisitions - one per use, not deduplicated - against `Config::ringSlots`. A graph
larger than the configured heap fails at `Build()` naming what it needs and what is configured; the
service's own exhaustion errors carry the same two counts for direct callers (#340).

The preflight sees only the descriptors the graph itself acquires: direct host `Acquire*` calls on the
same `DescriptorHeapService` are not part of that ledger (the service's own exhaustion error still names
the region, needed count and configured capacity). The ring ledger classifies each use from the resolved
resource's kind, matching `Execute()`; re-point an imported handle only to a resource of the same kind.

To bind part of a buffer rather than all of it, add a `bufferRange` to the use:

```cpp
{.handle = "Weights",
 .io = ResourceIOType::READ,
 .usage = ResourceUsage::STORAGE_BUFFER,
 .kind = ResourceKind::BUFFER,
 .bufferRange = BufferRange{.offset = 4096, .size = 1024}},   // bytes
```

That becomes the heap descriptor's `offset` and `range`, so a shader sees one tensor of a packed
weights buffer, or one row of a KV cache, as if it were the whole buffer. Three things bound the feature:

- **It is resolved at `Build()`.** The range is written into the heap descriptor once, so changing it
  means rebuilding the graph. A base that is only known per execution is a different mechanism, not a
  different value of this one — see issue #81 for the options and their costs.
- **It is checked against the buffer and the device limit.** A range with a zero size, or one that runs
  past the end of its buffer, fails at `Build()`, naming the node, resource and offending value. Its size
  is also checked against the device's
  `maxStorageBufferRange` (storage buffers, including `DRAW_COMMAND_BUFFER`) or `maxUniformBufferRange`
  (uniform buffers); the graph neither clamps nor splits a range, so an over-limit one fails naming the
  resource, its size and the limit (#339).
- **Alignment is the device's.** `offset` must be a multiple of
  `minStorageBufferOffsetAlignment` (or the uniform equivalent), which may be far larger than the four
  bytes this project's machine reports. A bad range fails at `Build()` naming the limit rather than at
  bind time.
- **It is a binding claim, not a disjointness claim.** Barriers stay per-resource and conservative, so
  two uses of different bytes of one buffer are still ordered against each other. Nothing here makes
  hazard analysis range-aware.

An image `imageRange` is different on both counts: it selects the subresource rectangle a view and a barrier
cover, and the graph *does* track hazard state per subresource. A `SAMPLED` or `STORAGE_IMAGE` use with a
partial range binds a per-use view derived from that rectangle; a node that declares two ranges of the same
image and role passes each range to `GetHeapIndex(handle, usage, imageRange)` to get its own slot. Pass the
range the use declared, or nothing for a whole-image use; a use that declared an explicit whole-image range
may be looked up with either spelling. The per-use view is part of the descriptor key, so the two ranges
cannot share a cached descriptor.

## GPU-driven rendering

A compute node can generate `VkDrawIndexedIndirectCommand`s and an atomic count that a graphics
node then consumes with `vkCmdDrawIndexedIndirectCount`. See the renderer's
`shaders/prepareDrawCmdBuffer.comp.slang` and its `[AsyncCompute]` test.

The same hand-off drives mesh-shader geometry with `VkDrawMeshTasksIndirectCommandEXT`. The culling
compute node declares the command array and the count buffer as `DRAW_COMMAND_BUFFER` with `WRITE`, which
resolves to the compute stage and a shader store and binds them through the descriptor heap. The mesh
node declares both buffers as `INDIRECT_BUFFER` with `READ`, which resolves to `DRAW_INDIRECT` and an
indirect-command read without acquiring a heap descriptor, and its callback calls
`VkExt::vkCmdDrawMeshTasksIndirectCountEXT` (or `VkExt::vkCmdDrawMeshTasksIndirectEXT`). The graph's
barrier between the two nodes orders the compute shader's store before the draw command's read, so a
count buffer written on the GPU needs no host readback. The mesh node declares no vertex or index buffer:
a mesh pipeline has no vertex input stage, and a `VERTEX_BUFFER` or `INDEX_BUFFER` use on a mesh node is
rejected by name. `RenderGraphMeshPipelineTests.cpp` in `rg_tests` exercises this path end to end,
including the task + mesh + fragment variant when `taskShader` is enabled.

## Async compute

Async execution is **opt-in per node**:

```cpp
builder.AddNode({
    .nodeName  = "CullAndBuildDraws",
    .queueType = QueueType::COMPUTE,
    .async     = true,          // may run concurrently with the graphics queue
    ...});
```

When `async` is set on a compute node, `Execute()` splits the frame into per-queue command buffers,
submits them to the compute queue (the dedicated compute family on RADV) and synchronises a handover to
another family with a semaphore plus a queue-family ownership transfer. Nodes that do not set `async`
are recorded on the graphics queue and generate no cross-queue synchronisation. A `COPY` node is a
separate case: it runs on the selected transfer queue (see below), so on RADV an async compute segment and
a COPY segment can share family 1 as different queues and are ordered by a **dependency wait** instead of
an ownership transfer.

## Transfer queue, async upload and readback

M11 (#403) adds a transfer-capable queue and the plan machinery to use it without hard-coding a topology.
`VkRenderDevice` selects the queue by flags in this order:

1. a **transfer-only** family (`VK_QUEUE_TRANSFER_BIT` with neither graphics nor compute - AMDVLK exposes
   one);
2. a second queue (index 1) on a **transfer-capable non-graphics** family - RADV family 1 on RDNA2,
   RDNA3 and RDNA4, which is compute+transfer with four queues: compute uses queue 0, transfer uses queue 1;
3. the **graphics queue** as the fallback (llvmpipe, and any device without either family above).

`GetTransferQueueMode()` reports the selected mode (`graphics-fallback`, `non-graphics-queue`,
`transfer-only-family`), `HasAsyncTransferQueue()` says whether COPY work has a queue distinct from
graphics, and `IsTransferQueueDedicated()` is true only for a transfer-only family. The device's topology
line reports **every** family (flags, queue count, timestamp bits) and the chosen transfer family/queue/mode,
and `GetQueueFamilyTopology()` exposes the same data to an application.

A `QueueType::COPY` node is scheduled on that selected queue. `GetQueueKey()` maps it to the `COPY`
segment key only when an asynchronous transfer queue exists; on the graphics fallback it keeps the old
`GRAPHICS` key and merges into the graphics segment. `GetQueueFamilyForQueueType()` resolves a `COPY` key
to the transfer family, and the plan's segment carries that family, so `GetExecutionPlan()` and a
structural trace name the queue. A COPY node that copies a depth or stencil image aspect is kept on the
graphics queue when the device did not enable `maintenance10` (a non-graphics queue cannot perform that
copy; `CreateDevice` enables `VK_KHR_maintenance10` when the device reports it).

### Same-family waits are not ownership transfers

Two queues in one family have no implicit order. RADV family 1 puts compute on queue 0 and transfer on
queue 1: a resource handed from an async compute segment to a COPY segment is still owned by family 1, so
no release/acquire barrier is needed, but the consumer must still wait for the producer's timeline value.
The plan records that separately:

| Plan entry | When | Executor effect |
| --- | --- | --- |
| `transfers[]` (`RenderGraphQueueTransfer`) | Consecutive uses of a resource in different queue families, within one execution. | Release barrier at the producer's last use, acquire at the consumer's first use, and a timeline wait on the producer segment. |
| `dependencies[]` (`RenderGraphQueueDependency`) | Consecutive uses in the **same** family on **different** queues. | A timeline wait on the producer segment; **no** release or acquire barrier. |
| `crossExecution[]` (`RenderGraphCrossExecutionTransfer`) | A resource's first use is in one family and its last use in another, so the next execution starts with the wrong owner. | A release at the last-use segment, and an acquire at the next execution's first use. |

`GetTransferCount()`, `GetDependencyCount()` and `GetCrossExecutionCount()` report each list. A trace
records a same-family dependency as a `queue-dependency` edge with the resource that forced it; a transfer
is a `transfer` edge. Consecutive segments on the same queue remain a `queue-order` edge.

### Ownership across executions

Per-execution barrier state is cleared at the start of every `Execute()`, so a resource that starts an
execution in the transfer family and ends it in the graphics family would otherwise begin the next
execution owned by the graphics family with no acquire. For every resource whose first and last families
differ, the builder records a release from the last family to the first family at the end of the last-use
segment (with the image layout it ends in) and seeds the next execution's first use with a pending acquire
from that family. An unchanged per-frame `Build()` preserves the pending state; a resource whose first
and last uses are the same family - including everything on the single-family fallback - appears in no list
and records no cross-execution barrier.

Two constraints are deliberate and documented:

- **Host-written resources are excluded from cross-execution ownership.** A host write is not a queue-family
  operation, and a cross-family acquire barrier cannot name the host stage/access; `HOST_WRITE` and CPU-node
  writes are therefore left out of `crossExecution`. Keep a host-written resource in one queue family across
  executions (or transfer its ownership explicitly) if its first and last GPU uses are in different families.
- **A `Build()` that changes a live resource's first or last family resets the stale pending seed** rather
  than guessing an acquire from a family that no longer owns it. An unchanged plan - the per-frame rebuild -
  keeps the ownership history; changing the queue route of a persistent resource across builds requires the
  caller to keep its ownership consistent.

An imported resource is assumed to be unowned, or owned by the family of its first graph use, at import;
cross-execution tracking starts from the graph's first execution. A resource whose content was written on
the graphics queue before its first graph use - including a graph-owned buffer uploaded through `SetData`,
which stages on the graphics queue - is owned by the graphics family: start its GPU uses on the graphics
family, or transfer ownership explicitly, rather than making its first use a transfer-queue write.

Cross-execution ordering is the caller's execution ordering, as for any other resource: chain executions
with `RenderGraphExecuteInfo` timelines or a fence when one execution's output feeds the next.

### Streaming upload and readback

The non-stalling upload/readback path is a COPY node plus `Execute(RenderGraphExecuteInfo)`: the graph
records the copy on the selected transfer queue with the resource's barriers and ownership, submits it
without waiting, and the caller waits on its own timeline or fence only when it needs the result. Nothing
in that path calls `vkQueueWaitIdle`. `SetData` on an `IGraphBuffer` remains the setup-time helper (it
records through `ExecuteImmediateCommand`, which waits); a per-frame or streaming caller should stage
through a COPY node instead. The renderer's streaming integration is a follow-up; the library provides the
transfer queue, its accessors and command pool, the plan/ownership/synchronisation machinery and the COPY
node path a consumer builds on.

<!-- example: transfer_upload_node.cpp -->
```cpp
#include <vulkan/vulkan.h>
#include "RenderGraph/RenderGraphBuilder.h"

// Adds a streaming upload node to a graph. The caller owns the staging buffer's host write and the
// `uploadDone` timeline; the graph places the copy on the selected transfer queue, adds the ownership and
// hazard barriers, and submits without waiting.
void AddStreamingUpload(Muyo::RenderGraph::RenderGraphBuilder& builder, VkSemaphore uploadDone)
{
    using namespace Muyo::RenderGraph;
    builder.AddResource("Staging", BufferResourceDesc{
                                       .count = 1024,
                                       .stride = 4,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                       .memoryProperties = GraphMemoryUsage::CpuToGpu,
                                       .lifetime = ResourceLifetime::Persistent});
    builder.AddResource("UploadDest", BufferResourceDesc{.count = 1024,
                                                         .stride = 4,
                                                         .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                         .memoryProperties = GraphMemoryUsage::GpuOnly,
                                                         .lifetime = ResourceLifetime::Persistent});
    builder.AddNode({.nodeName = "StreamUpload",
                     .queueType = QueueType::COPY,
                     .resourceUses = {{.handle = "Staging",
                                       .io = ResourceIOType::READ,
                                       .usage = ResourceUsage::TRANSFER_SOURCE,
                                       .kind = ResourceKind::BUFFER},
                                      {.handle = "UploadDest",
                                       .io = ResourceIOType::TRANSFER_WRITE,
                                       .usage = ResourceUsage::TRANSFER_DEST,
                                       .kind = ResourceKind::BUFFER}},
                     .execute = [](RenderGraphNodeContext& context)
                     {
                         auto* staging = context.GetResource<IGraphBuffer>("Staging");
                         auto* dest = context.GetResource<IGraphBuffer>("UploadDest");
                         VkBufferCopy copy{};
                         copy.size = 4096;
                         vkCmdCopyBuffer(context.commandBuffer, staging->buffer(), dest->buffer(), 1, &copy);
                     }});
    builder.Build();
    builder.Execute(RenderGraphExecuteInfo{.signalSemaphore = uploadDone, .signalValue = 1});
    // The host continues; wait on uploadDone at value 1 (or a fence) when the upload result is needed.
}
```

On the RADV rows a streaming upload runs on family 1 queue 1 while graphics work runs on family 0, with no
wait edge between two disjoint segments; a resource shared by graphics and the upload gets a release/acquire
handover, and a resource shared by compute and the upload in family 1 gets a same-family dependency wait.
The device tests in `RenderGraphTransferQueueTests.cpp` cover the direct-upload concurrency (a gated graphics
segment while the upload completes), the ownership hand-over, repeated executions, the same-family wait,
timing on the transfer lane, the dedicated-transfer-only and single-family-fallback rows.

## Ray tracing

A `QueueType::RAY_TRACING` node is compiled into a ray tracing pipeline with a graph-managed shader
binding table; `Execute()` issues `vkCmdTraceRaysKHR` over the extent of the node's first
`STORAGE_IMAGE`. Provide the raygen/miss/closest-hit shaders via `rtShaderNames` and declare the TLAS as
an `ACCEL_STRUCTURE` READ use; read its device address with `GetAccelerationStructureAddress` in the
callback and put it in root data. The raygen shader constructs its acceleration structure from that
address (`(RaytracingAccelerationStructure)push.tlasAddress` in Slang, lowering to
`OpConvertUToAccelerationStructureKHR`) and passes it to `TraceRay`; the miss and closest-hit stages need
no descriptor binding. The ray-tracing builder accepts raygen, miss, callable and closest-hit stages and
gives each its shader group; every other stage, including any-hit and intersection, is rejected by name
rather than silently left without a shader group.

The RT pipeline is a **runtime tier**: a `RAY_TRACING` node needs `VK_KHR_ray_tracing_pipeline` with
`rayTracingPipeline` enabled on the device (`IsRayTracingPipelineEnabled()`), and a ray-tracing shader
stage or an AS read on such a node is rejected at `AddNode()` naming the missing tier on a device that did
not enable it. The RT-pipeline `TraceRay` variant reads the TLAS from root data too, so it works on an
implementation whose acceleration-structure descriptor is 16 bytes (RADV) and does not need ray query
enabled; `RenderGraphAccelerationStructureTests.cpp` proves both variants against a CPU reference.

## Acceleration structures and root data

The AS representation is a **named decision** (M5, #399): a TLAS reaches a shader as a 64-bit **device
address in root data** (`PushData` or an `AllocateRoot` slice), converted with
`OpConvertUToAccelerationStructureKHR`. It needs only the device floor's `shaderInt64` and
`bufferDeviceAddress`, works for both compute ray queries and RT-pipeline `TraceRay`, and is independent
of the implementation's acceleration-structure descriptor width: RADV reports 16 bytes while Slang lowers
`RaytracingAccelerationStructure.Handle` to an 8-byte load, so the direct `.Handle` representation is not
used by the graph. The `VkShaderDescriptorSetAndBindingMappingInfoEXT` mapping path remains an
unimplemented fallback; a device that cannot expose the acceleration-structure or ray-query/RT-pipeline
tier is rejected by `AddNode()` naming the missing tier (M4), and no tier is silently downgraded to a
zero-hit trace.

The graph keeps every `ACCEL_STRUCTURE` use for its barriers, queue handover and lifetime, and acquires no
acceleration-structure heap slot:

- `GetAccelerationStructureAddress(handle)` resolves the imported structure, requires a declared
  `ACCEL_STRUCTURE` READ use, and validates that the handle and backing buffer are present, that the
  backing buffer carries `kAccelerationStructureBackingBufferUsage`, and that the device address is
  non-zero and a multiple of 256 (`kAccelerationStructureAlignment`). The 256-byte alignment is the
  creation bound `VkAccelerationStructureCreateInfoKHR::offset` and a heap descriptor both require; the
  device allocator's `PoolType::BVH` pool enforces it for buffers it allocates. Create the backing buffer
  with `VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR` and
  `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`, at a 256-byte-aligned offset.
- `GetHeapIndex(handle, ACCEL_STRUCTURE)` throws by name: a legacy `.Handle` shader cannot be bound on the
  graph path, and throwing turns that migration gap into a named error rather than an unallocated slot
  that reports zero hits.
- `AddNode()` requires an `ACCEL_STRUCTURE` READ use on a node whose shader declares an acceleration
  structure (`ShaderReflection::bUsesAccelerationStructure`, filled from
  `OpTypeAccelerationStructureKHR`), and requires the `accelerationStructure` tier; `Build()` and
  `Execute()` re-validate every AS use so a null handle, missing backing buffer, missing backing-buffer
  usage bit, zero address, misaligned address or identity changed since import fails naming the node and
  resource instead of reaching a barrier or shader.
- AS barrier stages stay queue- and tier-aware as described under *Ray query and feature tiers*; a
  build->read edge is the acceleration-structure build -> compute/ray-tracing shader pair, and a
  cross-queue AS handover is a buffer barrier on `GetBackingBuffer()`.

### Host-owned acceleration-structure contract (M6, #400)

Acceleration structures are **host-owned** in the phase-3 contract. The graph does not allocate, create,
build, refit, compact or destroy one, and owns none of the geometry, instance or scratch memory a build
reads. A host creates each structure and its buffers, imports the structure with `ImportResource`,
records `vkCmdBuildAccelerationStructuresKHR` (including an in-place
`VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR` refit) in a node callback, and destroys the structure
only after every execution naming it has completed. The graph supplies the import validation,
build->read barrier, queue-family handover on the backing buffer, per-execution root data and the
in-flight rebuild guard described here. Full graph-owned acceleration structures remain a P2 follow-up
(#400).

#### Import and validation

An imported structure implements `IGraphAccelerationStructure`: it reports the structure handle, its
device address, the backing buffer and that buffer's usage flags. `ImportResource(handle, &structure)`
captures those four values and rejects, by name, a structure that violates the contract:

- a null `resource` pointer, or a null `VkAccelerationStructureKHR` handle;
- a null backing buffer (the graph barriers and hands over that buffer, so a structure must be created in
  one);
- a backing buffer without `VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR` or
  `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT` (`kAccelerationStructureBackingBufferUsage`);
- a zero device address, or an address that is not a multiple of 256
  (`kAccelerationStructureAlignment`).

The same checks run again at `Build()`, before recording each node at `Execute()`, and inside
`GetAccelerationStructureAddress()`; `Build()` and `Execute()` also compare the fields with the identity
captured at import. A structure mutated in place to a different handle, address, backing buffer or
backing usage is therefore rejected until it is re-imported, while an in-place refit (which keeps all
four) is accepted. An acceleration-structure import is kind-stable: re-importing that handle with a
buffer or image is rejected, although buffer/image re-pointing remains allowed (#83). A rejected re-import
leaves the previous valid import in place.

The graph cannot see the structure's create-info offset or the geometry/instance buffers its build reads;
those remain the host's obligation:

- Create the backing buffer with `VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR` and
  `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`. Create the structure at a 256-byte-aligned offset from a
  256-byte-aligned buffer address; the device allocator's `PoolType::BVH` pool aligns allocations to
  `max(minAccelerationStructureScratchOffsetAlignment, 256)`.
- Create geometry and instance buffers with
  `VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`.
  The graph never sees these buffers, and the graph's build->read barrier is not a substitute for the
  host's own visibility barrier for its host writes to them (the test fixture records one before its
  build commands).

The `muyo-renderer` `AccelerationStructure` wrapper implements `IGraphAccelerationStructure`; it must add
`GetBackingBufferUsage()` in a renderer PR before it builds against this version.

#### Build, refit and read roles

- A node that records a build or refit declares the structure as an `ACCEL_STRUCTURE` **WRITE**. The graph
  resolves that use to `VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR` with
  `VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR` on any GPU queue, records the node's callback, and
  orders the previous access to the structure before it. A refit after a build or a read waits for both
  (the write it overwrites and the reader union), so recording an update build in a later node is safe.
- A node that queries or traces the structure declares an `ACCEL_STRUCTURE` **READ**. The graph resolves
  the read stage to the compute shader on a `COMPUTE` ray-query node, the ray-tracing shader stage on a
  `RAY_TRACING` node, or the graphics shader stages on a `GRAPHICS` node (M4's queue/tier-aware fix), and
  emits the build->read barrier: an in-family device-wide memory barrier naming the acceleration-structure
  bits, since `vkCmdPipelineBarrier2` has no acceleration-structure barrier type. The shader receives the
  structure's device address through root data and converts it with
  `OpConvertUToAccelerationStructureKHR`.
- A shader that declares an acceleration-structure type without an `ACCEL_STRUCTURE` READ use is rejected
  at `AddNode()`, and `GetAccelerationStructureAddress()` requires the declared READ use, so a node cannot
  read an address the graph did not order or keep alive. There is no graph-managed refit or compaction
  API: the host chooses build, update or compaction commands and declares the resulting WRITE.

**Refit** uses the same structure, backing buffer and device address:
`VkAccelerationStructureBuildGeometryInfoKHR::mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR` with
`srcAccelerationStructure = dstAccelerationStructure = imported handle`. No re-import and no root-data
refresh are needed; the next execution records an UPDATE build in the node callback and the query reads
the same address. The graph emits the same WRITE barrier and build->read barrier as for a full build.

**Recreation** is a new structure with a new handle and address (for example, larger geometry). Re-import
it with `ImportResource`; the per-execution root write then resolves the new address. Two mistakes are
worth stating because the graph can only catch one:

- Mutating the imported wrapper object to a new handle/address/backing buffer without re-importing is
  rejected at `Build()` or `Execute()` naming the node and structure, because the import identity changed.
- Creating a new structure and recording its build while the old import remains is invisible to the
  graph: the build callback writes the new structure, but the graph still hands the old imported address to
  the shader, so the trace reads the old structure (a stale result, not an error). Re-importing is the
  host's half of the contract; the `RenderGraphAccelerationStructureTests.cpp` case proves both the stale
  read and the re-import refresh.

#### Scratch, geometry and lifetime

The host owns every buffer a build needs:

- **Scratch** must cover the larger of `buildScratchSize` and `updateScratchSize` from
  `vkGetAccelerationStructureBuildSizesKHR` across the structures it services, aligned to at least
  `max(minAccelerationStructureScratchOffsetAlignment, kAccelerationStructureAlignment)` (the
  `PoolType::BVH` pool), and carry `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`. Keep it alive and do not
  reuse it until the execution that recorded the build or refit has completed (`WaitIdle()`, the
  execution's fence or its timeline value). With `inFlightCount > 1`, use per-in-flight-slot scratch (or
  record builds only when the previous execution has completed).
- **Geometry and instance buffers** stay alive and unchanged until the build/refit execution completes.
  Their usage bits and host visibility barriers are the host's responsibility, as above.
- **The structure and its wrapper** must outlive every builder and execution naming them; destroy the
  structure only after all executions using it have drained.

The shared test fixture `src/tests/AccelerationStructureFixture.h` is the reference host implementation:
it allocates geometry, instance, scratch (covering build and update sizes from `PoolType::BVH`) and the
TLAS/backing buffers, asserts 256-byte alignment, and exposes `RecordBuild`, `RecordRefit`,
`SetInstanceTranslationZ`, `BuildImmediately` and `TlasResource`.

#### Queue handover

A structure that crosses a queue family is handed over as a buffer barrier on `GetBackingBuffer()`: the
release half carries the producer's stages and access with both family indices, and the acquire half
carries the consumer's acceleration-structure build or read stage/access with the same indices. Build,
refit and read stages are queue/tier-aware as described under *Ray query and feature tiers*. The device
case in `RenderGraphAccelerationStructureTests.cpp` builds a TLAS on the dedicated async compute family
and ray-queries it on the graphics family; `RenderGraphBarrierTest.cpp` asserts both halves and the
in-family memory barrier device-free.

#### In-flight rules

The graph's barriers and root data are recorded per execution and do not order one execution against
another, so **one imported structure must not be written by an execution while another in-flight execution
of the same builder uses it**. Before recording an execution, `Execute()` compares the acceleration
structures it will use, identified by the handle and device address captured at record time, against the
structures still in flight in the other slots. Any overlap that involves a write throws by name, naming
the node, resource, slot and prior node; the message names the two remedies:

- **Double-buffer** with two imports (two structures), one per in-flight execution. Re-pointing an import
  between executions is supported (#83), and the identity captured per execution is what lets the same
  import name describe two different structures in two slots. `RenderGraphAccelerationStructureTests.cpp`
  builds and refits two imports while the first execution is held in flight.
- **Use `inFlightCount = 1`**, where `AcquireSlot()` waits for the previous execution before recording, so
  the same import can be rebuilt or refit every execution; the same test file runs a non-blocking
  `Execute(RenderGraphExecuteInfo)` pair on one import to prove the serialisation.

Sharing a structure **read-only** across in-flight executions is allowed and tested (each execution still
gets its own root slice and output). The guard is per builder: two builders importing the same structure
must coordinate their executions themselves, and structure identity is only what the graph can observe -
two different structures sharing one backing buffer are not detected as overlapping, so prefer one
backing buffer per structure when a handover is involved. There is no graph-managed compaction: compaction
produces a new structure and is a recreation (re-import).

#### Scope boundary: full graph-owned acceleration structures (P2)

This phase-3 contract is the library boundary; the graph does not yet own acceleration structures.
Declaring one with `AddResource()`, letting `IGraphResourceAllocator` create one (and making
`GraphBufferPool::BVH` reachable), exposing build/refit as graph nodes, sizing scratch from a declaration,
and deciding transient versus persistent ownership at `inFlightCount > 1` are the open design items in
[#400](https://github.com/v3c70r/Muyo/issues/400)'s P2 follow-up. Build sizing cannot be derived from a
resource description alone (`vkGetAccelerationStructureBuildSizesKHR` needs geometry and primitive
counts), which is why the first slice keeps the host in charge of geometry and recording.

The coverage is `RenderGraphAccelerationStructureTests.cpp` (build->ray-query and build->`TraceRay`,
in-place refit, recreation and re-import, double-buffered in-flight builds and refits, the in-flight
rebuild rejection, `inFlightCount = 1` serialisation, read-only sharing, async-compute handover, and the
named import/validation errors), `RenderGraphNodeContextTest.cpp` (root-data and backing-usage validation
device-free), `RenderGraphBarrierTest.cpp` (build->read, refit-after-read and handover barrier shapes
device-free) and `DeviceFeatureTierPolicyTests.cpp` (queue/tier stage policy).

## Ray query and feature tiers

Ray query is a runtime tier separate from the RT pipeline. A ray-query node is an ordinary
`QueueType::COMPUTE` node with a compute shader whose SPIR-V declares `RayQueryKHR`; it needs
`VK_KHR_ray_query` with `rayQuery` (and its acceleration-structure and deferred-host-operations
dependencies) but neither `VK_KHR_ray_tracing_pipeline` nor an RT pipeline. `AddNode()` checks the
shader's reflected `requiredFeatures` against the device's tier answers before `vkCreateShaderModule`, so
a ray-query shader on a device that did not enable the tier is a named graph error rather than a
validation abort. The same check covers `rayTracingPipeline`, `meshShader`, the 16-bit/F16 floor,
8-bit/dot-product and the other tiers `FeatureTierName()` names.

Acceleration-structure barriers are queue- and tier-aware. An `ACCEL_STRUCTURE` read resolves to the
compute stage on a `COMPUTE` node (ray query) and the ray-tracing shader stage on a `RAY_TRACING` node
(trace); a graphics node maps it to its shader stages. An `ACCEL_STRUCTURE` write resolves to the
acceleration-structure build stage on any GPU queue. Every AS use needs `VK_KHR_acceleration_structure`
with `accelerationStructure`; a compute read additionally needs `rayQuery`, a ray-tracing read needs
`rayTracingPipeline`. An unsupported queue or tier is rejected at `AddNode()` naming the node, resource
and missing feature; `DeriveBarrierMasks` still filters the stage mask against
`EnabledPipelineStages()`, so a stage the device did not enable cannot reach a barrier. The policy is
covered device-free in `DeviceFeatureTierPolicyTests.cpp`, and `RenderGraphRayQueryTests.cpp` runs a
compute ray-query node that builds and traces a TLAS in both the ray-query-only and RT-pipeline-present
configurations. `RenderGraphAccelerationStructureTests.cpp` adds the root-data representation cases: a
compute ray query that reads a root-buffer TLAS, an RT-pipeline `TraceRay` on a 16-byte AS implementation,
`inFlightCount = 2` with double-buffered TLAS imports, an async-compute build handing the TLAS to a
graphics-queue ray query, and the named errors above. The M6 cases in the same file cover in-place refit,
recreation and re-import, double-buffered in-flight builds and refits, the in-flight rebuild rejection,
`inFlightCount = 1` serialisation, read-only sharing and the import validation errors; see
*Host-owned acceleration-structure contract (M6, #400)*.

The device reports which optional tiers are supported and enabled (`GetFeatureTierStatus()`,
`FeatureTierName()`, `FindFeatureTier()`) and prints them in the `[device]`/`[test device]` lines. The
required heap floor stays a separate device requirement (M9); the tier model does not gate it.
Cooperative matrix stays an optional, independent tier whose property enumeration is lazy (#72).
`Device8BitDotTierTests.cpp` adds the M8 (#80) coverage for the four 8-bit/integer-dot-product tiers: an
embedded int8 storage/arithmetic kernel and a DP4a kernel are created and dispatched with CPU-checked
results when the device enables their tiers, and a `VK_LAYER_KHRONOS_profiles` profile that reports the
four false still creates a device at that lower tier while `AddNode()` rejects both shaders by name; a
second profile disabling only `shaderIntegerDotProduct` shows the four bits are independent. See
`docs/RenderDevice.md`, "Feature tiers".

## Traces and GPU timings

`RenderGraphTrace` is the record of one execution, and `RenderGraphBuilder::SetTraceSink` receives the
**structural** trace when the execution is submitted. It names every node, segment, queue, barrier, timeline
signal and wait; its GPU intervals are invalid and `capabilities.timings` is false. That path is unchanged
when timing is off, and it stays synchronous: a sink never waits for the GPU.

GPU timings are a separate, opt-in asynchronous result. `SetTimingSink` enables timestamp queries for the
executions that follow; `PollTimings()` reads back executions whose timelines completed, in submission
order, and delivers a trace with its intervals filled. `Execute()` also drains completed earlier executions
before recording, and `WaitIdle()` (and the blocking `Execute()`) drains all of them. A poll never waits for
the GPU and never records or submits work: an execution that has not completed stays pending and holds back
later deliveries, so traces cannot arrive out of order. `SetTraceSink` does not have to be installed for
timings; when both are, the structural trace still arrives at submission and the timing trace arrives after
readback. Results still pending when the builder is destroyed are dropped; poll or call `WaitIdle()` first.

<!-- example: trace_timings.cpp -->
```cpp
#include <utility>
#include <vector>
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/RenderGraphExecuteInfo.h"
#include "RenderGraph/RenderGraphTrace.h"

// Installs a timing sink, submits without blocking, and collects one execution's timings after a caller wait.
void ReadBackOneExecution(Muyo::RenderGraph::RenderGraphBuilder& builder, VkSemaphore done,
                          std::vector<Muyo::RenderGraph::RenderGraphTrace>& out)
{
    builder.SetTimingSink([&out](Muyo::RenderGraph::RenderGraphTrace trace) { out.push_back(std::move(trace)); });
    builder.Build();
    builder.Execute(Muyo::RenderGraph::RenderGraphExecuteInfo{.signalSemaphore = done, .signalValue = 1});
    // ... the application waits on its own timeline, then:
    builder.PollTimings();
}
```

The graph records timestamps around every GPU node, every segment and every whole queue. A query range is
reset at the start of its segment's command buffer, outside any render pass, after the previous execution in
that slot completed and its results were read; the `inFlightCount` slots each own their own query pools, one
per queue lane (graphics, compute and transfer). A transfer segment on RADV's family 1 records into the
transfer pool and reports its own whole-queue interval; `validBitsTransfer` carries that family's
`timestampValidBits`. A transfer-only family reports `validBitsTransfer = 0` (query-pool commands require a
graphics, compute, video or optical-flow queue), so that segment stays untimed and its intervals invalid.
Begin timestamps use `VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT` and end timestamps
`VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT`; a node's interval starts after its barrier batch and ends after the
render pass is closed and any present transition is recorded. Readback uses
`VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT` with no `WAIT_BIT`, and the steady-state
loop never calls `vkQueueWaitIdle`. The tests gate a later execution on a caller timeline and read the
earlier one while it is still in flight, which is what proves the poll does not wait on the queue. A
software driver may still serialise its own query read against pending queue work; the graph issues no
queue wait either way.

**Per-node intervals can overlap.** With `TOP_OF_PIPE`/`BOTTOM_OF_PIPE` on one queue, adjacent nodes'
`nodes[].gpu` intervals may overlap (or include barrier/present time), so they are not disjoint and must
not be summed or used as critical-path weights. `Summarise` uses each node's own interval only for that
node's per-node percentiles; `Analyse`'s occupancy and critical path are computed from segment intervals,
and long-range frame totals come from the segment/whole-queue envelope.

Each recorded barrier carries the subresource range it covers, so two barriers for different mips or layers of
one image are distinguishable: `TraceBarrier::baseMipLevel`, `levelCount`, `baseArrayLayer` and `layerCount`,
serialised as `mip_base`, `mip_count`, `layer_base` and `layer_count` (zero counts for a buffer or memory
barrier), and rendered in the text trace as `mips [a, b) layers [c, d)`. The Mermaid and DOT diagrams project
segments and dependency edges only, so they are unchanged.

`RenderGraphTrace` (schema 4) carries the temporal half as well as the barrier ranges, the transfer
family/timestamp bits and same-family `queue-dependency` edges:

| Field | Meaning |
| --- | --- |
| `nodes[].gpu` | The node's GPU interval; invalid for a CPU node, an unmeasurable lane or timing off |
| `segments[].gpu` | The segment's GPU interval, including its barrier batch and present transition where present |
| `segments[].barriers[]` | Barriers in emission order; schema 3 adds `mip_base`, `mip_count`, `layer_base`, `layer_count` |
| `segments[].depends_on[]` | Edges with their cause: `transfer`, `queue-order`, or `queue-dependency` for a same-family cross-queue wait with no hand-over (schema 4) |
| `queues[]` | Whole-queue intervals, from the queue's first segment begin to its last segment end, in first-appearance order |
| `scope.transfer_family` | Queue family COPY segments resolve to, recorded alongside the graphics and compute families (schema 4) |
| `scope.timestamps` | Queue-family `timestampValidBits` (`valid_bits_graphics`, `valid_bits_compute`, `valid_bits_transfer`), `periodNs`, `shared_domain`, `calibrated` and `known` |
| `capabilities.timings` | True only after an actual query readback measured at least one interval |

An interval is **invalid, not zero**, when timing is off, its queue family reports zero
`timestampValidBits`, a query was unavailable, or the pair is not strictly increasing. A zero-duration
interval is never claimed as measured; `valid` is what separates "took no time" from "not measured".
`begin_ns` and `end_ns` are absolute device timestamps scaled by `periodNs`, so a duration is the
difference and two intervals are comparable only when they share one lane or `shared_domain` is true.

`shared_domain` follows an explicit clock-domain policy. It is true when every measured lane is on one
queue family (including the single-family topology, where graphics, compute and transfer share a queue), or
when the device has calibrated timestamps enabled and a calibration sample succeeded for that execution. It
is **not** derived from `VkPhysicalDeviceLimits::timestampComputeAndGraphics`: that limit says graphics and
compute queues support timestamps, not that their clocks agree. On a dedicated-compute device (and on the
RADV rows, where the transfer lane shares family 1 with compute while graphics is family 0) whose device was
created without `VK_KHR_calibrated_timestamps` or `VK_EXT_calibrated_timestamps`, each lane is timed and
valid, `shared_domain` is false, and the trace presents per-queue intervals only - it never sums intervals
from different domains into a frame time. Request the extension at device creation
(`RenderDevice.md`, "Timestamp queries") to enable calibration; `VkRenderDevice::SampleCalibratedTimestamps`
is then sampled once per timed execution and the trace reports `calibrated=true`.

Timing is opt-in: with no timing sink, the graph allocates no query pools and records no timestamp
commands, and the structural trace is exactly what it was before. Calibration adds one driver call per
timed execution.

`RenderGraphTrace.h` derives three views from those intervals. `Analyse(trace)` reports per-lane
occupancy (`TraceLaneOccupancy`), the gaps between a lane's adjacent measured segments (`TraceBubble`)
with the dependency edge that blocks each one when a comparable producer's measured end falls strictly
inside the gap, and the longest measured path (`TraceCriticalPath`), available only when the clocks are
comparable, every segment is measured and the recorded edges are in execution order. Bubble attribution
is per edge: a producer in the consumer's own queue family is always comparable, a cross-family
producer only when `TraceTimestamps::bSharedDomain` says the clocks agree, and a skipped one is flagged
by `bCrossFamilySkipped`. A `Caller` wait in `waits[]` is not a dependency edge, so it never names a
blocking edge (the gap is still reported); only `dependsOn` segment edges are attributed.
`Summarise(traces)` folds repeated runs into per-node nearest-rank percentiles (p50/p95) and a
per-trace execution span; the totals are valid only under a shared clock domain. `Diff(before, after)`
reports the per-node deltas and the signed span delta, and flags a topology mismatch when the two
summaries differ in node count or node names.

`RenderGraphLaneLayout` gains the duration view: when `scope.timestamps` is known and shared-domain, a
measured block sits at its measured begin and spans its measured duration, `zoom` scales that axis, and
unmeasured blocks and host nodes trail the measured span at `minSegmentWidth`. Without comparable
timestamps the layout stays the sequence view it was, sized from node counts. **Not included here:**
the lane-view bubble overlay, the Tracy capture backend and pipeline-statistics queries remain #197
follow-ups.

## Failure index

Every declaration error is reported at the call that declared it or at `Build()`, before any GPU work, and
**each message names the graph entity** — the node, the resource, the binding — rather than a Vulkan
handle. Find the bracketed part of the message in this table to see its cause and fix.

The failure **contract** covers more than the table:

- **A declaration or configuration error throws a standard exception, in every build configuration.**
  The graph's declaration, build and service checks throw `std::runtime_error`; the public
  enum-to-Vulkan conversions throw `std::invalid_argument` for a value outside its range. The process
  stays alive and a caller can catch the error, fix the declaration and build a graph again; a failed
  `Build()` compiles nothing and leaves the device usable. It is not a promise that the *same* builder
  is reusable after a failed `Build()` - construct a new one.
- **A failed Vulkan call aborts the process.** `VK_ASSERT` reports `[FATAL]: Vulkan call failed with
  <VkResult>` and the call site, then aborts — it is not catchable. A validation-layer `ERROR` is the same
  class through `FatalAbort`, when the host has installed the callback. There is no error-code return and
  no host-installed handler; `docs/RenderGraph-Library-Design.md` §3 records why, and what would reopen
  the decision.

That split is checkable: `[ErrorReporting]` covers the thrown and aborted paths, and the declaration
failures are the `CHECK_THROWS_*` cases beside the messages below.

`Build()` validates in this order: cycle → transient lifetimes → image subresource ranges → attachment
image ranges and mips/layers → sample-count agreement and pipeline sample-count matching → resolve pairing
compatibility and device format/sample/resolve-mode support → heap buffer usage and range requirements →
per-execution ring capacity → allocation → static descriptor capacity → pipeline/descriptor compilation. A test for a later check
therefore has to satisfy the earlier ones (usually by declaring the resources `Persistent`). Shape errors
are checked earlier still, by `AddNode()` through `ValidateNodeShape()`; that function is also public, so
a host can validate a node declaration before it has a builder or device. `AddNode()` checks each image
use's `imageRange` against the declared or imported mip level and array layer counts, and checks each
rendered attachment's effective range and shape; `Build()` and `Execute()` repeat both checks so a
declaration changed after `AddNode`, or an imported image re-pointed between builds or executions, is
rejected by name rather than reaching `vkCmdBeginRendering` or emitting an invalid barrier (#404).
`AddNode()` loads the shaders, derives and validates the graphics stage layout from reflection, and
rejects a mesh or task stage or a shader feature tier the device did not enable before any module is
created; it also checks an acceleration-structure use against the node queue and the device's
ray-query/RT-pipeline/acceleration-structure tiers, and requires an `ACCEL_STRUCTURE` READ use when a
shader declares an acceleration-structure type (M5, #399). `ImportResource()` validates an acceleration
structure at the import line, and `Build()` and `Execute()` re-validate every imported AS (present
handle, backing buffer, backing-buffer usage bits, 256-byte-aligned device address and the identity
captured at import). `Build()` also checks the stage layout against `PSODescFeatureSupport` while
converting the pipeline state - including the blend, logic-op, depth-bias, vertex-input and dynamic-state
declarations M13a and M13b added; the vertex-input declaration and its `VERTEX_BUFFER` use count and attribute
format features are checked here too - and
validates the graph's MSAA declarations: rendered attachments must share one sample count, a graphics
pipeline's `sampleCount` must match them, a resolve pairing must be compatible, and the device must support
every declared/attachment/resolve format/sample-count pair.

| Message contains | Cause | Fix |
| --- | --- | --- |
| `` AddResource('X') declares a buffer with count 0 `` / `stride 0` | R1 | Give the buffer a non-zero `count` and `stride`. |
| `... declares an image with a zero extent` | R2 | Give the image a non-zero `extent`. |
| `... declares an image with VK_FORMAT_UNDEFINED` | R2 | Choose a real `format`. |
| `... declares an image with 0 mips and … layers` | R2 | `mips` and `layers` are at least 1. |
| `... declares an image with an invalid sampleCount value K` | R2 | Use `VK_SAMPLE_COUNT_1_BIT`, 2, 4, 8, 16, 32 or 64. |
| `... declares a multisampled image (...) with N mip levels` | R2 | Vulkan requires `mips == 1` when `sampleCount` is above 1 (`VUID-VkImageCreateInfo-samples-02257`). |
| `... declares usage 0` | R3 | Set the Vulkan usage flags the resource needs. |
| `... declares lifetime Imported, but AddResource …` | lifetime | Use `ImportResource` for a resource the graph does not own. |
| `` Node 'N' uses resource 'R' which is neither declared … nor imported `` | use | Declare it with `AddResource` or `ImportResource`. |
| `` Node 'N' uses resource 'R' as a buffer, but the resource is an image `` | U1 | Fix `ResourceUse::kind`. |
| `` Node 'N' uses image 'R' as STORAGE_IMAGE, but it was declared without VK_IMAGE_USAGE_STORAGE_BIT `` | U2 | Add the flag the role needs to the declaration. |
| `... which is not a buffer usage` | U2 | The role is image-only (or buffer-only); use a role that matches the kind. |
| `` ... is a CPU node and declares WRITE of buffer 'R' `` | host write | Declare `HOST_WRITE`: a CPU node writes through the host, and `WRITE` is a shader store. |
| `` ... is a CPU node and declares WRITE of image 'R' `` | host write | There is no host image write; stage it and copy with `TRANSFER_DEST`. |
| `` ... declares HOST_WRITE of image 'R' `` | host write | There is no host image write; stage it and copy with `TRANSFER_DEST`. |
| `` ... declares HOST_WRITE of buffer 'R', but its declared memory usage is not one of the graph's host-visible usages `` | host write | Declare the buffer `GraphMemoryUsage::CpuToGpu` or `GraphMemoryUsage::CpuOnly`. |
| `` Node 'N' needs the descriptor heap, but RenderGraphServices::descriptorHeap is null `` | heap | The device was created without `VK_EXT_descriptor_heap` + `VK_KHR_shader_untyped_pointers`; the builder creates its own heap service only when the device has the heap enabled. Create the device with both extensions, or remove the node's shaders. CPU, COPY and shaderless nodes need no heap ([RenderDevice.md](RenderDevice.md), "Supported devices"). |
| `` Node 'N' declares descriptor bindings; the graph path is heap-only since B1b `` | heap | Convert the shaders to a `.heap.slang` variant. |
| `` Node 'N' binds buffer 'R' to the descriptor heap, but it was created without VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT `` | heap buffer | Create an imported buffer with the bit; a graph-owned buffer gets it added at `Build()` (#337). |
| `... exceeds this device's maxStorageBufferRange of L bytes` / `maxUniformBufferRange of L bytes` | heap range | Split the range or use a device whose limit fits; the graph never clamps or splits (#339). |
| `` Node 'N' binds buffer 'R' at [...] which is outside the buffer's S bytes `` / `not a multiple of this device's` / `zero-sized range` | `bufferRange` | Fix the `BufferRange`; it is validated at `Build()`. |
| `this graph needs N static <region> descriptor slot(s) ... but DescriptorHeapService::Config::<field> is S` | heap capacity | Raise that `Config` slot count to at least N, or reduce the number of distinct descriptors (#340). |
| `this graph needs N ring descriptor slot(s) per execution in the <region> region, but DescriptorHeapService::Config::ringSlots is S` | heap ring | Raise `Config::ringSlots` to at least N, or reduce the per-execution uses; the ring is consumed per use (#340). |
| `` Node 'N' declares shader 'S', which could not be loaded `` | shader source | The provider returned no words for `S`. Check the `searchPath` of the `FileShaderSourceProvider`, or the name mapping of the host's provider. |
| `` Node 'N' reads transient resource 'R' with nothing writing it first `` | lifetime | Add the writer, or declare the resource `Persistent`. |
| `` Node 'N' … is a GPU node with no execute callback `` | shape | Give the node an `execute` callback. |
| `` Graphics node 'N' declares K shader(s) `` / `` Compute node 'N' declares K shader(s) `` | shape | A graphics node takes 2 shaders (vertex + fragment, or mesh + fragment) or 3 (task + mesh + fragment); a compute node takes exactly one. A node with no shader is allowed. |
| `` ... rtShaderNames is only for RAY_TRACING nodes `` / `` ... use rtShaderNames for ray tracing stages `` | shape | Keep `shaderNames` for graphics and compute, and `rtShaderNames` for ray tracing. |
| `` CPU node 'N' declares K shader(s) `` / `` COPY node 'N' declares K shader(s) `` | shape | A CPU or COPY node creates no pipeline; remove `shaderNames` and `rtShaderNames` (#375). |
| `` shader 'S' declares no entry point named 'main' `` | stage layout | Graph graphics pipelines use the entry point `main`; rename the shader entry point or the shader. |
| `` shader 'S' declares entry point 'main' for more than one stage `` | stage layout | Give each shader module one stage; use separate modules for task, mesh, vertex and fragment stages. |
| `` Node 'N' declares the ... shader stage more than once `` | stage layout | Declare each graphics stage once: one vertex or task, one mesh, one fragment. |
| `` Node 'N' mixes vertex and mesh shader stages `` | stage layout | Use either vertex + fragment or mesh + fragment (optionally task + mesh + fragment). |
| `` Node 'N' declares a task shader stage without a mesh stage `` | stage layout | A task stage runs before a mesh stage; add the mesh shader or remove the task shader. |
| `` Node 'N' declares no fragment shader stage `` | stage layout | A graphics pipeline needs a fragment shader stage. |
| `` Node 'N' declares shader stage ..., which a graphics pipeline cannot use `` | stage layout | Use vertex, fragment, mesh or task; compute and ray-tracing stages belong on their own queue types. |
| `` Node 'N': shader 'S' declares the mesh shader stage ... meshShader feature `` / `` ... task shader stage ... taskShader feature `` | device feature | Create the device with `VK_EXT_mesh_shader` (and request `taskShader` in `VkPhysicalDeviceMeshShaderFeaturesEXT` for a task stage), or remove the stage. |
| `` Node 'N' uses a mesh shader stage, which requires the VK_EXT_mesh_shader meshShader feature `` / `` ... task shader stage ... taskShader feature `` | device feature | Create the device with the extension and requested feature, or remove the mesh/task stage. |
| `` Node 'N': shader 'S' requires the Vulkan feature 'rayQuery (VK_KHR_ray_query)' `` / `` ... 'rayTracingPipeline (VK_KHR_ray_tracing_pipeline)' `` | device feature | Create the device with `VK_KHR_ray_query` (plus `VK_KHR_acceleration_structure` and `VK_KHR_deferred_host_operations`) or with `VK_KHR_ray_tracing_pipeline`, as the shader requires; or use a shader that does not need the tier. |
| `` Node 'N': shader 'S' requires the Vulkan feature 'shaderFloat16' `` (and the other arithmetic/atomic tiers, including `shaderInt8`, both 8-bit storage bits and `shaderIntegerDotProduct`) | device feature | Use a device that reports that tier, or remove the shader's capability. The 16-bit/F16 tiers are required by the device floor; the 8-bit/dot-product tiers are optional and enabled when supported. |
| `` Node 'N': shader 'S' declares a ray-tracing shader stage (entry point 'M'), which requires the VK_KHR_ray_tracing_pipeline rayTracingPipeline feature `` | device feature | Request the RT pipeline at device creation, or use a compute ray-query node. |
| `` Node 'N' uses acceleration structure 'R' as READ on a COMPUTE node, which requires VK_KHR_ray_query with rayQuery `` / `` ... on a GRAPHICS node ... `` | device feature | Request `VK_KHR_ray_query` (with acceleration structures and deferred host operations) at device creation, or move the read to a RT-pipeline node. |
| `` Node 'N' uses acceleration structure 'R' as READ on a RAY_TRACING node, which requires VK_KHR_ray_tracing_pipeline with rayTracingPipeline `` | device feature | Request the RT pipeline at device creation, or make the node a compute ray-query node. |
| `` Node 'N' uses acceleration structure 'R' as WRITE/READ, which requires VK_KHR_acceleration_structure with accelerationStructure `` | device feature | Request `VK_KHR_acceleration_structure` with `VK_KHR_deferred_host_operations` at device creation. |
| `` Resource 'R': ACCEL_STRUCTURE READ has no shader stage on a COPY/CPU node `` / `` ACCEL_STRUCTURE WRITE has no pipeline stage on a CPU node `` | stage policy | Read an acceleration structure in a COMPUTE (ray query), RAY_TRACING (trace) or GRAPHICS (ray query) node, and build it in a GPU node. |
| `` Node 'N': shader 'S' uses an acceleration structure (OpTypeAccelerationStructureKHR), but the node declares no ACCEL_STRUCTURE READ use `` | AS use | Declare the TLAS as an `ACCEL_STRUCTURE` READ use; without it the graph neither orders the build nor keeps the structure alive. |
| `` Node 'N': shader 'S' uses an acceleration structure (OpTypeAccelerationStructureKHR), which requires VK_KHR_acceleration_structure with accelerationStructure `` | AS tier | Request `VK_KHR_acceleration_structure` (with `VK_KHR_deferred_host_operations`) at device creation. |
| `` Node 'N': GetHeapIndex('R', ACCEL_STRUCTURE): acceleration structures are passed through root data ... `` | AS representation | Use `GetAccelerationStructureAddress` and put the address in `PushData` or an `AllocateRoot` slice; a `RaytracingAccelerationStructure.Handle` shader needs migrating (M5, #399). |
| `` Node 'N' GetAccelerationStructureAddress('R'): the node declares no ACCEL_STRUCTURE READ use ... `` / `` ... does not resolve `` / `` ... is not an acceleration structure `` / `` ... not a multiple of 256 `` / `` ... backing buffer was created without ... `` | AS root data | Declare the `ACCEL_STRUCTURE` READ use and import an acceleration structure with a non-null handle and backing buffer and a 256-byte-aligned device address, created from a buffer with `ACCELERATION_STRUCTURE_STORAGE` + `SHADER_DEVICE_ADDRESS` usage; the helper is only valid inside a node that declared the read. |
| `` Node 'N' uses acceleration structure 'R', but its device address ... is not a multiple of 256 `` / `` handle is null `` / `` no backing buffer `` / `` backing buffer was created without ... `` / `` device address is zero `` / `` changed since it was imported `` / `` does not resolve `` / `` not an acceleration structure `` | imported AS | Create the structure from a 256-byte-aligned offset in a buffer with `ACCELERATION_STRUCTURE_STORAGE` + `SHADER_DEVICE_ADDRESS` usage and import it initialized; an in-place refit keeps the handle, address and backing buffer, while a recreated structure must be re-imported with `ImportResource` before `Build()`/`Execute()`. The device allocator's `PoolType::BVH` pool meets the alignment bound. |
| `` ImportResource('R') imported an invalid acceleration structure: ... `` / `` ImportResource('R'): the resource is null `` | imported AS | Fix the structure's handle, backing buffer, backing-buffer usage bits or 256-byte-aligned address before importing it; an acceleration structure is validated at the import line (M6, #400). |
| `` ImportResource('R'): the handle was imported as ... and cannot be re-pointed to ... `` | import kind | An acceleration-structure import must stay kind `ACCELERATION_STRUCTURE`; import a different resource under a new handle rather than re-pointing an AS handle to a buffer or image. |
| `` Node 'N' writes imported acceleration structure 'R' while in-flight execution in slot S is still using the same structure `` / `` Node 'N' reads ... `` | in-flight AS | Double-buffer the structure with two imports (one per in-flight execution), or construct the builder with `inFlightCount = 1`; do not rebuild or overwrite a structure another in-flight execution still reads or writes. Read-only sharing is allowed. |
| `` Node 'N' is a mesh pipeline and declares resource 'R' as VERTEX_BUFFER `` / `` INDEX_BUFFER `` | stage layout | A mesh pipeline has no vertex input stage; read geometry through `STORAGE_BUFFER` (or buffer device addresses) and remove the vertex/index buffer use. |
| `` Node 'N' sets PSODesc::vertexInputMode = CUSTOM on a mesh pipeline `` / `` Node 'N' sets PSODesc::vertexInput bindings/attributes on a mesh pipeline `` | mesh pipeline | A mesh pipeline has no vertex input stage; remove `vertexInput` and either leave the default `VertexInputMode::BUILTIN` (ignored for a mesh pipeline) or set `VertexInputMode::NONE`. |
| `` Node 'N' lists DynamicState::VERTEX_INPUT ... for a mesh pipeline `` / `` ... DynamicState::PRIMITIVE_TOPOLOGY ... for a mesh pipeline `` | mesh pipeline | Vulkan forbids those dynamic states on a mesh pipeline (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07067`/`-07065`); mesh geometry comes from the mesh stage, so remove the state from `dynamicStates`. |
| `` Node 'N' declares K VERTEX_BUFFER use(s), but its vertex input has B binding(s) `` | vertex input | Declare one `VERTEX_BUFFER` resource use per vertex input binding so barriers and the pipeline declaration agree; a `VertexInputMode::NONE` or mesh pipeline declares none. |
| `` Node 'N' declares vertex attribute location L with format value F, for which this device does not report VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT `` | vertex input | Use a format the device supports as a vertex buffer format (`vkGetPhysicalDeviceFormatProperties(...).bufferFeatures`; `VUID-VkVertexInputAttributeDescription-format-00623`). |
| `` Node 'N' sets PSODesc::vertexInput ... with no vertex bindings `` / `` ... with no vertex attributes `` | vertex input | A `CUSTOM` layout needs at least one binding and one attribute; use `VertexInputMode::NONE` for a pipeline with no vertex input. |
| `` Node 'N' sets PSODesc::vertexInput but PSODesc::vertexInputMode is BUILTIN `` / `` ... is NONE `` | vertex input | Set `vertexInputMode = CUSTOM` to use a caller-supplied layout, or clear `vertexInput`; `BUILTIN` and `NONE` must leave it empty. |
| `` Node 'N' declares B vertex binding(s) in PSODesc::vertexInput, above this device's maxVertexInputBindings `` / `` ... A vertex attribute(s) ... above maxVertexInputAttributes `` | vertex input | Keep the layout within the device limits (`VkPhysicalDeviceLimits::maxVertexInputBindings`/`maxVertexInputAttributes`); the defaults when calling `BuildPSODescVulkanState` are the Vulkan minimum limits. |
| `` Node 'N' sets PSODesc::vertexInput.bindings[I].binding = B, which is not below maxVertexInputBindings `` / `` ... duplicates PSODesc::vertexInput.bindings[J] `` | vertex input | Give every binding a distinct number below `maxVertexInputBindings` (`VUID-VkVertexInputBindingDescription-binding-00618`, `VUID-VkPipelineVertexInputStateCreateInfo-pVertexBindingDescriptions-00616`). |
| `` Node 'N' sets PSODesc::vertexInput.bindings[I].stride = 0 `` / `` ... above this device's maxVertexInputBindingStride `` / `` ... inputRate = R `` | vertex input | Use a non-zero stride within `maxVertexInputBindingStride` and an input rate of `VK_VERTEX_INPUT_RATE_VERTEX` or `VK_VERTEX_INPUT_RATE_INSTANCE` (`VUID-VkVertexInputBindingDescription-stride-00619`). |
| `` Node 'N' sets PSODesc::vertexInput.attributes[I].location = L, which is not below maxVertexInputAttributes `` / `` ... duplicates PSODesc::vertexInput.attributes[J] `` | vertex input | Give every attribute a distinct location below `maxVertexInputAttributes` (`VUID-VkVertexInputAttributeDescription-location-00620`, `VUID-VkPipelineVertexInputStateCreateInfo-pVertexAttributeDescriptions-00617`). |
| `` Node 'N' sets PSODesc::vertexInput.attributes[I].binding = B, but no PSODesc::vertexInput.bindings entry declares that binding `` | vertex input | Bind each attribute to a declared binding (`VUID-VkPipelineVertexInputStateCreateInfo-binding-00615`). |
| `` Node 'N' sets PSODesc::vertexInput.attributes[I].format = VK_FORMAT_UNDEFINED `` | vertex input | Set a defined vertex attribute format. |
| `` Node 'N' sets PSODesc::vertexInput.attributes[I].offset = O, above this device's maxVertexInputAttributeOffset `` / `` ... which is not below the stride (S) of binding B `` | vertex input | Keep the offset within `maxVertexInputAttributeOffset` and inside the binding's stride (`VUID-VkVertexInputAttributeDescription-offset-00622`). |
| `` Node 'N' omits DynamicState::VIEWPORT `` / `` Node 'N' omits DynamicState::SCISSOR `` | dynamic state | Keep `VIEWPORT` and `SCISSOR` in the list: the graph has no static viewport/scissor state and sets both at `BeginRendering`. |
| `` Node 'N' lists DynamicState::S more than once in PSODesc::dynamicStates `` | dynamic state | List each dynamic state once; the effective list is deduplicated for the pipeline (`VUID-VkPipelineDynamicStateCreateInfo-pDynamicStates-01442`). |
| `` Node 'N' lists DynamicState::VERTEX_INPUT in PSODesc::dynamicStates, which requires VK_EXT_vertex_input_dynamic_state's vertexInputDynamicState feature `` | device feature | Request `VK_EXT_vertex_input_dynamic_state` when creating the device, or remove `VERTEX_INPUT` from `dynamicStates` and use a static vertex input layout. |
| `VertexInputMode value K is not one of its enumerators` / `DynamicState value K is not one of its enumerators` | vertex input / dynamic state | Use a declared enumerator value; the graph rejects an out-of-range value before pipeline creation. |
| `CreatePipelineFromPSODesc expects one shader module per stage` | stage layout | Pass one module per entry in `shaderStages`, or leave `shaderStages` empty for the two-module vertex + fragment call. |
| `PipelineStateBuilder::setShaderStages expects one shader module per stage` | stage layout | Pair each module with a stage bit; sizes must match. |
| `PipelineStateBuilder::Build: a pipeline with a mesh shader stage has no vertex input or input assembly` | mesh pipeline | Omit `setVertexInput`/`setVertextInfo` and `setAssembly` for a mesh pipeline. |
| `` Node 'N' attaches 'A' at WxH and 'B' at WxH `` | extent | One framebuffer needs one extent. |
| `` Node 'N' binds image 'R' with an empty imageRange: mipCount K and layerCount L `` | image range | Both counts must be at least 1. Leave `imageRange` unset to address the whole image. |
| `` Node 'N' binds image 'R' with imageRange mips [a, b) and layers [c, d), which is outside the image's M mip level(s) and L array layer(s) `` | image range | Keep `baseMip + mipCount` within the image's mip count and `baseLayer + layerCount` within its array layer count; check a changed declaration or re-pointed import. |
| `` Node 'N' sets imageRange on resource 'R', but it uses the resource as a buffer `` | image range | Only images have mip levels and array layers; remove `imageRange` from the buffer use. |
| `` Node 'N' uses imported image 'R' as USAGE over a partial imageRange, but the imported image's view is not a 2D or 2D-array view `` | image range | Per-use views are derived from a 2D or 2D-array whole-image view; use the whole image or import a 2D image. |
| `` Node 'N' attaches image 'R' as ROLE, but the image has K mip levels `` | attachment mips | For `COLOR_ATTACHMENT`, `DEPTH_STENCIL_ATTACHMENT` or `PRESENT`: without an `imageRange` the graph attaches the image's whole-image view, and dynamic rendering requires an attachment view to cover one mip level (`VUID-VkRenderingAttachmentInfo-imageView-12486`). Declare `mips = 1` for a graph-owned image, set `imageRange` to a single mip level, or import a single-mip image (#404). |
| `` Node 'N' attaches image 'R' as ROLE, but the image has K array layers `` | attachment layers | For `COLOR_ATTACHMENT`, `DEPTH_STENCIL_ATTACHMENT` or `PRESENT`: without an `imageRange` the graph attaches the image's whole-image view while `VkRenderingInfo::layerCount` is 1, so only layer 0 would render. Declare `layers = 1` for a graph-owned image, set `imageRange` to a single layer, or import a single-layer image (#404). |
| `` Node 'N' attaches image 'R' as ROLE with imageRange mips [a, b) `` / `` ... layers [c, d) `` | attachment range | A rendered attachment's effective range must cover exactly one mip level and one array layer (`VUID-VkRenderingAttachmentInfo-imageView-12486`); set `imageRange.mipCount = 1` / `layerCount = 1`, or leave it unset for a single-mip, single-layer image (#404). |
| `` Node 'N' attaches imported image 'R' as ROLE with a partial imageRange `` | attachment range | The graph attaches the caller's whole-image view for an imported image and does not create per-subresource views on caller-owned images (#404 follow-up); import one image per mip or layer, or use a single-mip, single-layer image. |
| `` Node 'N' declares depthStencilClearValue, but it has no DEPTH_STENCIL_ATTACHMENT use to clear `` | depth clear | Add a depth/stencil attachment use, or omit `depthStencilClearValue`. |
| `` Node 'N' sets depthStencilClearValue.depth = ..., which must be finite and in [0, 1] `` | depth clear | Set `depth` to a finite value in [0, 1] (for example `0.0f` for reversed-Z). |
| `` Node 'N' sets depthStencilClearValue.stencil = K, which is above 255 `` | depth clear | Use a stencil clear in [0, 255]. |
| `` Node 'N' sets depthStencilClearValue.stencil = K on depth attachment 'R' with depth-only format F `` | depth clear | Use stencil `0` on a depth-only format, or declare a depth+stencil format. |
| `` Node 'N' declares K DEPTH_STENCIL_ATTACHMENT uses; a node renders to at most one depth/stencil attachment `` | attachment | Bind one depth/stencil attachment per node. |
| `` Node 'N' declares resolveAttachments ... `` | resolve shape | A resolve pairing needs a rendered source use (`COLOR_ATTACHMENT`, `PRESENT` or `DEPTH_STENCIL_ATTACHMENT`), a `RESOLVE_ATTACHMENT` `WRITE` image use as target, distinct sources/targets and a supported `ResolveMode`; only `GRAPHICS` nodes record a rendering instance. |
| `` Node 'N' declares a RESOLVE_ATTACHMENT use of 'T' without a resolveAttachments entry naming it as a target `` | resolve shape | Pair every `RESOLVE_ATTACHMENT` target with its multisampled source in `resolveAttachments`. |
| `` Node 'N' resolves attachment 'S' into 'T' ... has sampleCount 1 ... must be multisampled `` | resolve compatibility | Declare the resolve source with `sampleCount` above 1. |
| `` ... source 'S' has sampleCount N and target 'T' has sampleCount M ... must be single-sampled `` | resolve compatibility | The resolve target must be declared with `sampleCount = VK_SAMPLE_COUNT_1_BIT`; the source is the multisampled attachment (`VUID-VkRenderingAttachmentInfo-imageView-06864`). |
| `` ... the source format (...) and target format (...) differ ... `` | resolve compatibility | Use the same `VkFormat` for the resolve source and target (`VUID-VkRenderingAttachmentInfo-imageView-06865`). |
| `` ... the resolve target must cover the same extent as its source `` | resolve compatibility | Give the target the same effective extent (and `imageRange` base mip, if any) as the source. |
| `` ... target 'T' was declared without VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT ... `` / `` ... without VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT ... `` | resolve compatibility | Declare the resolve target with the attachment bit its source role needs (`VUID-VkRenderingInfo-colorAttachmentCount-09476` / `VUID-VkRenderingInfo-pDepthAttachment-09477`). |
| `` ... has integer colour format F, whose only colour resolve mode is SAMPLE_ZERO ... `` / `` ... non-integer colour format F, whose only colour resolve mode is AVERAGE ... `` | resolve mode | Use `SAMPLE_ZERO` for integer colour formats and `AVERAGE` for non-integer ones (`VUID-VkRenderingAttachmentInfo-imageView-06130` / `-06129`); do not use `MIN`/`MAX`/`NONE` for colour. |
| `` ... a depth-only format (...) has no stencil aspect, but stencilMode is ... `` | resolve mode | Leave `stencilMode` as `NONE` for a depth-only resolve source. |
| `` ... depth resolve mode X is not one of this device's supportedDepthResolveModes ... `` / `` ... stencil resolve mode X is not one of ... supportedStencilResolveModes ... `` | resolve mode | Pick a mode from `GetDepthStencilResolveProperties()` or use a device that supports it (`VUID-VkRenderingInfo-pDepthAttachment-06102` / `-06103`); a device with `supportedDepthResolveModes = 0` reports no depth resolve. |
| `` ... this device reports independentResolveNone = false ... `` / `` ... independentResolve = false ... `` | resolve mode | For a combined depth/stencil attachment, use the same mode for both aspects (or leave both `NONE`) unless the device reports the matching independent-resolve property (`VUID-VkRenderingInfo-pDepthAttachment-06104` / `-06105`). |
| `` Node 'N' renders attachment 'A' with sampleCount N (...) and attachment 'B' with sampleCount M (...) `` | attachment samples | All colour, depth and stencil attachments of one dynamic-rendering instance must share one sample count (`VUID-VkRenderingInfo-multisampledRenderToSingleSampled-06857`); give them the same `ImageResourceDesc::sampleCount`. |
| `` Node 'N' binds a graphics pipeline with PSODesc::multisampleState.sampleCount = K, but its rendered attachment(s) ... use sampleCount N ... `` | pipeline samples | Set `PSODesc::multisampleState.sampleCount` to the attachments' sample count (`VUID-vkCmdDraw-multisampledRenderToSingleSampled-07285`/`-07286`/`-07287`). |
| `` Node 'N' was compiled for Kx attachments, but its rendered attachments now report sampleCount N ... `` | re-pointed import | A re-pointed imported attachment changed its sample count after `Build()`; re-point it before `Build()` or rebuild the graph. |
| `` Graph-owned image 'R': format F is not supported ... `` / `` ... does not support sampleCount N (...) ... `` | format/sample | The device does not support that format/usage/sample-count combination (`vkGetPhysicalDeviceImageFormatProperties2`); choose a supported format/sample count or device. |
| `` Node 'N' resolve source 'S': format F is not supported ... `` / `` ... resolve target 'T': ... `` | format/sample | The source/target format and sample count are unsupported for the attachment role on this device. |
| `` Node 'N' sets PSODesc::blendState.attachmentCount = K, above MAX_COLOR_ATTACHMENTS (8) `` | blend state | For a graphics node with shaders, set the count to the node's colour attachment count, at most 8. |
| `` Node 'N' declares K colour attachment(s), but PSODesc::blendState.attachmentCount is M `` | blend state | For a graphics node with shaders, set `attachmentCount` to the number of colour and present attachments the node declares. |
| `PSODesc::blendState.attachmentCount (...) does not match VkPipelineRenderingCreateInfo::colorAttachmentCount (...)` | blend state | When calling `CreatePipelineFromPSODesc` directly, make the blend count match `renderingInfo.colorAttachmentCount`. |
| `` Node 'N' sets PSODesc::blendState.attachments[I] differently from attachments[0], but PSODesc::blendState.independentBlendEnable is false `` | blend state | Set `independentBlendEnable = true` (requires the `independentBlend` feature) or make the used per-attachment states identical (`VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605`). |
| `LogicOp value K is not one of its enumerators` / `BlendFactor value K ...` / `BlendOp value K ...` | blend state | Use a core Vulkan enumerator; the graph rejects a value outside the enum before pipeline creation. |
| `` Node 'N' sets PSODesc::rasterState.depthClamp = true, which requires the Vulkan depthClamp feature `` | device feature | Use a device that supports `depthClamp`, or set `depthClamp` false. |
| `` Node 'N' sets PSODesc::rasterState.fillMode = FillMode::WIREFRAME, which requires the Vulkan fillModeNonSolid feature `` | device feature | Use a device that supports `fillModeNonSolid`, or use `FillMode::SOLID`. |
| `` Node 'N' sets PSODesc::multisampleState.sampleShadingEnable = true, which requires the Vulkan sampleRateShading feature `` | device feature | Use a device that supports `sampleRateShading`, or disable sample shading. |
| `` Node 'N' sets PSODesc::blendState.independentBlendEnable = true, which requires the Vulkan independentBlend feature `` | device feature | Use a device that supports `independentBlend`, make the used attachment states identical, or leave `independentBlendEnable` false. |
| `` Node 'N' sets PSODesc::blendState.logicOpEnable = true, which requires the Vulkan logicOp feature `` | device feature | Use a device that supports `logicOp`, or disable logic operations and use blending. |
| `` Node 'N' sets PSODesc::blendState.attachments[I] to a SRC1_* blend factor, which requires the Vulkan dualSrcBlend feature `` | device feature | Use a device that supports `dualSrcBlend`, or use a non-dual-source blend factor. |
| `` Node 'N' sets PSODesc::rasterState.depthBiasClamp = X, which requires the Vulkan depthBiasClamp feature `` | device feature | Use a device that supports `depthBiasClamp`, or set `depthBiasClamp` to 0. |
| `` Node 'N' sets PSODesc::depthStencilState.depthBoundsTestEnable = true, which requires the Vulkan depthBounds feature; this device did not enable it `` | device feature | Use a device that supports `depthBounds`, or leave `depthBoundsTestEnable` false (`VUID-VkPipelineDepthStencilStateCreateInfo-depthBoundsTestEnable-00598`). |
| `DepthStencilState::depthBounds values [min, max] must be finite and in [0, 1]` | depth bounds | Set both bounds to finite values in [0, 1] (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-02510`). |
| `DepthStencilState::depthBoundsMinValue X must not exceed depthBoundsMaxValue Y` | depth bounds | Keep `depthBoundsMinValue` at or below `depthBoundsMaxValue` (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-10913`). |
| `` PSODesc uses a mesh shader stage ... `` / `` PSODesc uses a task shader stage ... `` | device feature | When calling `BuildPSODescVulkanState` or `CreatePipelineFromPSODesc` directly, set `PSODescFeatureSupport::meshShader` (and `::taskShader` for a task stage) to the device's enabled state. |
| `MultisampleState::sampleCount value K is not a supported Vulkan sample count` | multisample | Use 1, 2, 4, 8, 16, 32 or 64. |
| `MultisampleState::minSampleShading value ... must be finite and in [0, 1]` | multisample | Set `minSampleShading` to a finite value in [0, 1]. |
| `` Node 'N' enables PSODesc::multisampleState.sampleLocations, which requires the VK_EXT_sample_locations extension; this device did not report its sample-locations properties. `` | device feature | Request `VK_EXT_sample_locations` at `CreateDevice`, or leave `sampleLocations.sampleLocationsEnable` false. |
| `` Node 'N' sets SampleLocationsState::sampleLocationsPerPixel to K, whose sample-count bit is not in the device's sampleLocationSampleCounts `` | sample locations | Use a sample count the device supports sample locations for (`VUID-VkSampleLocationsInfoEXT-sampleLocationsPerPixel-01526`). |
| `SampleLocationsState::sampleLocationsPerPixel (K) must equal MultisampleState::sampleCount (N)` | sample locations | Set `sampleLocationsPerPixel` to the pipeline's sample count (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07612`). |
| `` Node 'N' sets SampleLocationsState::sampleLocationGridWidth = W, which must evenly divide the device's per-sample-count maxSampleLocationGridSize.width `` / `` ...sampleLocationGridHeight = H... `` | sample locations | Pick grid dimensions that evenly divide the device's per-sample-count maximum grid (`VUID-VkGraphicsPipelineCreateInfo-pDynamicStates-07610` / `-07611`). |
| `SampleLocationsState::sampleLocations holds K entries; sampleLocationsPerPixel x gridWidth x gridHeight requires N` | sample locations | Provide exactly `sampleLocationsPerPixel * sampleLocationGridWidth * sampleLocationGridHeight` coordinates (`VUID-VkSampleLocationsInfoEXT-sampleLocationsCount-01527`). |
| `SampleLocationsState::sampleLocationsPerPixel value K is not a supported Vulkan sample count` | sample locations | Use 1, 2, 4, 8, 16, 32 or 64. |
| `SampleLocationsState grid dimensions must be at least 1x1, got WxH` | sample locations | Set both grid dimensions to at least 1. |
| `SampleLocationsState::sampleLocations entry (x, y) must be finite and inside the device's coordinate range` | sample locations | Keep every coordinate inside the device's `sampleLocationCoordinateRange`. |
| `MultisampleState::sampleMask holds K words, fewer than the N words M samples per pixel require` | multisample | Provide at least `(sampleCount + 31) / 32` mask words, or leave the mask empty. |
| `StencilOpState operation value K is not one of the VkStencilOp enumerators` | stencil | Use a `VkStencilOp` value (0 through 7). |
| `Render graph contains a cycle` | dependency | Remove the edge that closes the cycle. |

An `async` compute node on a device without a dedicated compute family is **not** an error: it still gets
its own compute segment, but on the graphics family, so it is serialised rather than concurrent. `Build()`
warns once, and `VkRenderDevice::IsComputeQueueDedicated()` is the query an app uses to choose.

## Documentation

- **API reference** — `RenderGraph-api.md` (same directory), generated from the Doxygen comments
  in the **public headers listed under Public surface above**. The same reference with navigation
  and search is published at <https://qgu.io/Muyo/>, beside the references of the other modules.
- **The standard** — [DocumentationStandard.md](https://github.com/v3c70r/Muyo/blob/master/docs/DocumentationStandard.md)
  states what "documented"
  means: every public entity described, with a summary, its parameters, its return value and its
  failure mode; the examples in this guide compiled by the build.
- **Coverage** — the `api_docs` build target (and `scripts/sanity.sh docs`, and CI) runs
  `python3 scripts/api_docs.py --check`, which fails on a public entity that breaks a rule, on a
  stale reference, or on an example that no longer compiles.
- Regenerate with `python3 scripts/api_docs.py` or `cmake --build <build-dir> --target api_docs`.
