# Consumers

The RenderGraph is a library, and a library is only as good as the boundary its second consumer
finds. This file names the consumers, states the guarantees each one relies on, and points at the
issue that owns each gap — so "library boundary" is a checkable list rather than a slogan.

It is deliberately short. A guarantee with no consumer behind it is a guess; a consumer with no
guarantee named is a hidden dependency waiting to be broken.

This file describes **version `0.1.0`** of the library (`MUYO_RG_VERSION`; the macros are in the
generated `<muyo_rg/version.h>`, the documented constants in `RenderGraph/MuyoVersion.h`). A row is a
claim about that version and no other.

## Consumers

| Consumer | Kind | Where | What it exercises |
| --- | --- | --- | --- |
| `helloVulkan` | renderer, first consumer | `muyo-renderer` (#318) | The full graphics pipeline. `FrameSync` owns acquire/present and the `GBUFFER`, direct `LIGHTING`, `UI` and `FINAL` passes are graph nodes over graph-owned transients (#20); the legacy renderer and `src/RenderPasses/` are deleted (#51), with IBL/RSM/RT dropped rather than ported. |
| in-tree tests | test suite | `src/tests/` | Every graph guarantee, in isolation, on one device at a time. |
| **muyo-llm** | **first-party architecture validation** | <https://github.com/v3c70r/muyo-llm> | A compute-only, windowless, long-running LLM decode workload on `muyo_rg` + `muyo_device` + `VkGraphResourceAllocator`; it does not link `muyo_renderer`. |
| **muyo-renderer** | **host + render pipeline, first-party consumer** | <https://github.com/v3c70r/muyo-renderer> | The window/swapchain/present host and the GBuffer/lighting/UI/FINAL pipeline, built on the graph the way `muyo-llm` is. It owns the renderer sources and the renderer-coupled tests since #318. The engine target removed in #318 is replaced by the device allocator (`VkGraphResourceAllocator` + `ResolveResource`) for a compute-only consumer, and by `muyo_renderer` only for a consumer that used renderer types. |

### muyo-llm — first-party architecture validation

muyo-llm is a lightweight LLM inference engine built directly on `muyo_rg`. It is the
second consumer the roadmap asks for, and the first that does not look like a renderer: no window,
no swapchain, no colour attachment, no frame — just a deep chain of compute dispatches per token,
repeated for the life of the process over resources (weights, KV cache) that outlive any one
execution.

It is called *first-party* because it is owned by the same author and is intended to be a
permanent check on the library, not a one-off experiment. Its plan and findings live in its own
repository; gaps it finds are filed here as issues and linked below. The roadmap's own reasoning
for wanting this (`docs/Roadmap.md`, Risk #4) is that "a second consumer that is *not* a renderer
is the only real test of the boundary".

## Guarantees

Each row is a promise a consumer depends on. `Holds` means a test or an existing consumer proves it
today, and carries **no** tracking issue — citing an open one would say the opposite. A gap has a
tracking issue and, where it blocks a consumer, is marked.

| Guarantee | Consumer | State | Tracking |
| --- | --- | --- | --- |
| Compute-only profile: no surface, present or colour attachment required on the execution path | muyo-llm | holds | — |
| Linking `muyo_device` enables no validation layer or debug messenger and needs no engine link; diagnostics are the host's opt-in | muyo-llm, muyo-renderer | holds | — |
| Completion is expressible as a timeline value and chainable across executions | muyo-llm | holds | — |
| Long-lived *imported* resources (weights, a KV cache) survive across executions | muyo-llm | holds | — |
| An imported image's caller-stated layout is the first barrier's source, so its content is not discarded | helloVulkan | holds | — |
| A multi-mip or multi-layer image's barriers cover its declared mip and array-layer extent (or an explicit subresource range), and a graph-owned view of a multi-layer image is a valid 2D-array view | muyo-renderer | holds | — (M12a of #404) |
| A resource use can address a mip/array-layer rectangle of an image; barriers track layout and hazard state per subresource, coalesce adjacent equal states, and keep whole-image fallback for alias hand-overs, host writes and queue transfers | muyo-renderer, muyo-llm | holds | — (M12b of #404; device-free cases in `src/tests/RenderGraphBarrierTest.cpp`, RADV RDNA2 device cases in `src/tests/RenderGraphImageSubresourceTests.cpp`) |
| A sampled or storage image use binds a per-subresource view whose range is part of the descriptor key, so one mip or layer can be sampled while another is uploaded or transitioned; `GetHeapIndex` selects the range's descriptor | muyo-renderer | holds | — (M12b of #404) |
| A graph-owned multi-mip or multi-layer image can be attached to a dynamic-rendering pass through a per-use single-mip/single-layer view, and an attachment with a multi-mip or multi-layer range is rejected by name | muyo-renderer | holds (graph-owned; per-use attachment views on imported images are a #404 follow-up) | — (M12b of #404; M12a rejects an attachment without a range by name) |
| A depth/stencil attachment can be declared `READ_WRITE` (a depth test reading the stored value alongside a stencil or depth write); its barrier carries both `DEPTH_STENCIL_ATTACHMENT_READ` and `DEPTH_STENCIL_ATTACHMENT_WRITE` over both fragment-test stages, and the attachment loads rather than clears unless this is its first pure `WRITE` | muyo-renderer | holds | — (landed in #433; device-free policy case in `src/tests/RenderGraphBarrierTest.cpp`, device trace case in `src/tests/RenderGraphDepthClearTests.cpp`) |
| An image declares its sample count; a node pairs a multisampled colour or depth/stencil attachment with a single-sampled `RESOLVE_ATTACHMENT` target, the graph sets dynamic-rendering resolve state and validates format/sample/resolve-mode support at `Build()`, a pipeline whose sample count differs from its attachments is rejected by name, and alpha-to-coverage is applied through `PSODesc`; imported images answer `GetImageSampleCount()` | muyo-renderer | holds (library; the renderer's MSAA consumers and RDNA3/RDNA4 rows are handled at the stack head) | — (landed in #144 M7; device-free in `src/tests/RenderGraphMSAADescTests.cpp`, RADV RDNA2 device cases in `src/tests/RenderGraphMSAAResolveTests.cpp`; sample masks, sample locations and depth bounds remain M13c #405) |
| A transparent/composite pipeline can declare the complete blend state - every core blend factor and operation, independent per-attachment blend state, blend constants, logic-op enable/op - plus a float depth-bias constant, a depth-bias clamp and dynamic depth-bias/blend-constant ownership the graph sets at `BeginRendering`; a declaration that needs a disabled device feature fails at `Build()` naming the feature | muyo-renderer | holds (library; the renderer's transparency consumers and RDNA3/RDNA4 rows are handled at the stack head) | — (landed in #405 M13a; device-free in `src/tests/PSODescTest.cpp` and `src/tests/RenderGraphBlendDescTests.cpp`, RADV RDNA2 pixel/depth cases in `src/tests/RenderGraphBlendTests.cpp`; the configurable dynamic-state list that subsumes the two M13a flags landed in M13b, and depth bounds/sample mask/sample locations remain M13c) |
| A vertex pipeline can declare an arbitrary vertex layout (`PSODesc::vertexInputMode = CUSTOM` with caller bindings/attributes) or the explicit no-vertex-input mode (`NONE`) alongside the built-in `GENERIC`/`UI` layouts; malformed bindings/attributes, a `VERTEX_BUFFER` use count that does not match the pipeline's bindings, a non-vertex-buffer attribute format, and a dynamic vertex-input declaration without `VK_EXT_vertex_input_dynamic_state` fail by name at `Build()`; a mesh pipeline still has no vertex input and rejects a custom layout and mesh-forbidden dynamic states | muyo-renderer | holds (library; the renderer's custom-layout and RDNA3/RDNA4 rows are handled at the stack head) | — (landed in #405 M13b; device-free in `src/tests/PSODescTest.cpp` and `src/tests/RenderGraphVertexInputDescTests.cpp`, RADV RDNA2 custom-layout, dynamic-vertex-input and callback-override pixel cases in `src/tests/RenderGraphVertexInputTests.cpp`; depth bounds/sample mask/sample locations remain M13c) |
| A node declares which pipeline states stay dynamic in `PSODesc::dynamicStates` (default `VIEWPORT`/`SCISSOR`, which are required); the graph sets the graph-owned states (`VIEWPORT`, `SCISSOR`, `DEPTH_BIAS`, `BLEND_CONSTANTS`, `VERTEX_INPUT`) at `BeginRendering` and the node callback sets the callback-owned states (`LINE_WIDTH`, `CULL_MODE`, `FRONT_FACE`, `PRIMITIVE_TOPOLOGY`, `STENCIL_*`); `CreatePipelineFromPSODesc` passes the canonical effective list, and the pipeline key covers the list and every declared dynamic value; `dynamicDepthBias`/`dynamicBlendConstants` remain aliases that add their states | muyo-renderer | holds (library; the renderer's dynamic-state consumers and RDNA3/RDNA4 rows are handled at the stack head) | — (landed in #405 M13b; device-free in `src/tests/PSODescTest.cpp` and `src/tests/RenderGraphVertexInputDescTests.cpp`, RADV RDNA2 dynamic-vertex-input and callback-owned `CULL_MODE` cases in `src/tests/RenderGraphVertexInputTests.cpp`; depth bounds/sample mask/sample locations remain M13c) |
| A node can bind a byte range of a buffer, so one arena serves many tensors | muyo-llm | holds | — |
| Graph-managed transients have a defined lifetime and aliasing policy | muyo-llm | holds | — |
| COPY work runs on the device's selected transfer-capable queue (transfer-only family, then a second queue on a transfer-capable non-graphics family, then the graphics fallback); the plan and trace name the queue, the topology line reports every family and the chosen mode, same-family compute/transfer queues get an execution-order wait with no ownership transfer, and a resource transferred every frame is ownership-correct across executions; a depth/stencil-aspect COPY stays on graphics when `maintenance10` is unavailable | muyo-renderer, muyo-llm | holds | — (M11 #403; device cases in `src/tests/RenderGraphTransferQueueTests.cpp`, device-free plan cases in `src/tests/RenderGraphTransferPlanTest.cpp`; RADV RDNA2 non-graphics queue, llvmpipe single-family fallback, AMDVLK transfer-only row) |
| GPU timings are opt-in, read back asynchronously in execution order without a queue wait, and reported as per-node/segment/whole-queue intervals that stay invalid rather than zero when a lane cannot timestamp; cross-family comparison follows `shared_domain` and calibration state, not `timestampComputeAndGraphics` | muyo-renderer | holds | — (timing half landed in #197; occupancy, critical path and the Tracy backend remain follow-ups) |
| A graph-owned buffer can be uploaded to and read back from the host after `Build()` through the resolver, without a `const_cast` | muyo-llm | holds | — (landed in #341) |
| Device, allocator and descriptor allocation are injected, not global — `muyo_device` exposes no process-wide device or allocator | muyo-llm, muyo-renderer | **gap** | #383 (the first-party consumers still use the removed globals and convenience APIs; migrate them to the injected API) |
| The graph's resource dependency is a narrow interface it owns — no engine resource types, global lookups or VMA types in its public headers | muyo-renderer, muyo-llm | holds | — (landed in #272, #293; checked by `vma_free_header_probe`) |
| A stated public surface (what is API and what is detail) | all | holds | — (listed in each guide, `docs/RenderGraph.md` and `docs/RenderDevice.md`; checked by `scripts/api_docs.py`) |
| Every public entity is documented with its parameters, its return value and its failure mode, and the guides' examples compile against the public targets | all | holds | — (`docs/DocumentationStandard.md`, enforced by `scripts/api_docs.py --check` and the `doc_examples` build target) |
| Specialization constants are applied at pipeline creation | muyo-llm | holds | — |
| Cooperative matrix can be enabled at device creation | muyo-llm | holds | — |
| Cooperative matrix property sets can be read, to pick a kernel shape | muyo-llm | **gap** | #72 |
| A client can supply SPIR-V bytes / a shader search path, not only a file name | muyo-llm | holds | — (landed in #292) |
| Declaration errors fail at `Build()`, naming the graph entity | muyo-llm | holds | — |
| A CPU node cannot read a transient a GPU node wrote: CPU nodes run before any GPU segment is submitted, so `Build()` rejects the graph by name; CPU-write -> GPU-read and the `HOST_WRITE` rules are unchanged | all | holds | — (landed in #379; device-free in `src/tests/RenderGraphStandaloneTests.cpp`) |
| A graph-owned transient buffer declaring `Auto`/`AutoPreferDevice`/`AutoPreferHost` memory usage is rejected by name at `AddResource` instead of reaching VMA's aliasing allocation; a persistent buffer keeps `Auto*` through the create-info path | all | holds | — (landed in #381; device-free in `src/tests/RenderGraphMSAAResolveTests.cpp`) |
| An imported resource re-pointed to a different kind between `Build()` and `Execute()` is rejected at `Execute()` naming the resource, declared kind and current kind instead of skipping its heap descriptor | all | holds | — (landed in #382; device-free in `src/tests/RenderGraphStandaloneTests.cpp`) |
| The supported OS/driver/GPU combinations for the heap-only graph are stated in a device matrix; on a heap-less device a shader node fails at `Build()` naming the descriptor heap, while CPU and shaderless COPY graphs still run | helloVulkan, muyo-llm | holds | — (matrix in `docs/RenderDevice.md`, "Supported devices"; tests in `src/tests/RenderGraphStandaloneTests.cpp`; Linux/RADV Mesa 26.1+ on RDNA2/RDNA3/RDNA4, Windows RDNA2 pending AMD Windows driver capability, AMDVLK excluded, NVIDIA relaxed; M9 #401) |
| Mesh + fragment and task + mesh + fragment graphics nodes derive their stage layout from reflection, compile without vertex input or input assembly, and reject a missing mesh/task feature by name; a compute-written indirect command/count buffer is ordered for the mesh draw | muyo-renderer | holds | — (landed in #397; device tests in `src/tests/RenderGraphMeshPipelineTests.cpp`, device-free in `RenderGraphShaderStageTests.cpp`) |
| Ray query is a runtime tier separate from the RT pipeline: a compute ray-query node builds and traces a TLAS without `FEATURE_RAY_TRACING` or an RT pipeline, and the same graph runs with the RT pipeline present or absent | muyo-renderer | holds | — (landed in #398 M4; device tests in `src/tests/RenderGraphRayQueryTests.cpp`, device-free policy in `DeviceFeatureTierPolicyTests.cpp`; RDNA3/RDNA4 rows are handled by the lead after integration) |
| The ray-query and RT-pipeline tiers are runtime device choices, not a build flag: a consumer built without `FEATURE_RAY_TRACING` can create a ray-query device and run a compute ray query in a graph, and an unsupported device reports the tier unsupported rather than failing at compile or link time | all | holds | — (landed in #398 M4; `FEATURE_RAY_TRACING` remains a test-fixture switch only, and Debug/Release both build with and without it) |
| A device reports which optional feature tiers are supported and enabled (mesh, ray query, RT pipeline, acceleration structure, 16-bit/F16, 8-bit/dot-product, 64-bit atomics, cooperative matrix) through queries and the device line; a shader requiring a tier the device did not enable is rejected by name before module creation | all | holds | — (landed in #398 M4; `GetFeatureTierStatus`, `FeatureTierName`, `FindFeatureTier`; cooperative matrix property enumeration stays lazy, #72) |
| 8-bit storage/arithmetic and integer-dot-product shaders create and dispatch when the device enables the four M8 tiers; a device without them still creates at the lower tier and the graph rejects such a shader at `AddNode()` naming the node, shader and missing feature; cooperative matrix stays an independent optional tier | muyo-llm | holds | — (landed in #80 M8; kernels, device line and `VK_LAYER_KHRONOS_profiles` cases in `src/tests/Device8BitDotTierTests.cpp`, device-free policy in `DeviceFeatureTierPolicyTests.cpp`, tier-line assertions in `DeviceFeatureTierTests.cpp`; the profiles case skips loudly when the layer/profile is unavailable; RDNA3/RDNA4 rows are handled by the lead after integration) |
| Caller-passed feature chains are verified: extension dependencies, duplicate `sType`s, device-owned structs and fields the physical device reports false are rejected by name; caller fields the device does not model are appended unchanged as before | all | holds | — (landed in #398 M4; device cases in `DeviceFeatureTierTests.cpp`) |
| Acceleration-structure barriers are queue- and tier-aware: an AS read is compute for ray query, the ray-tracing stage for trace, or graphics stages for a graphics ray query; an AS write is the build stage; a read on a device without the required tier is rejected by name | muyo-renderer | holds | — (landed in #398 M4; device-free in `DeviceFeatureTierPolicyTests.cpp`) |
| Acceleration structures are bound through root data as 64-bit device addresses, not descriptor-heap slots: a compute ray-query node and an RT-pipeline `TraceRay` node read an imported TLAS on a 16-byte AS implementation, and the graph acquires no AS heap slot | muyo-renderer | holds (library; the renderer's RT heap shaders and skip gates migrate in a separate renderer PR) | — (landed in #399 M5; device tests in `src/tests/RenderGraphAccelerationStructureTests.cpp`; RDNA3/RDNA4 rows are handled by the lead after integration) |
| An absent, null, zero-address or misaligned (not 256-byte) acceleration structure is rejected by name at `ImportResource`/`Build()`/`Execute()` or by `GetAccelerationStructureAddress`/`GetHeapIndex`; AS uses keep the build->read barrier, queue handover on the backing buffer and per-execution lifetime (`inFlightCount > 1` with double-buffered imports, async-compute handover); a shader that declares an acceleration-structure type without an `ACCEL_STRUCTURE` READ use is rejected at `AddNode()` | all | holds | — (landed in #399 M5, import-time validation added in #400 M6; device-free in `RenderGraphNodeContextTest.cpp`; device cases in `RenderGraphAccelerationStructureTests.cpp`) |
| Acceleration structures are host-owned in the phase-3 contract: an import is validated at `ImportResource` (non-null handle and backing buffer, backing-buffer `ACCELERATION_STRUCTURE_STORAGE` + `SHADER_DEVICE_ADDRESS` usage bits, 256-byte-aligned address) and re-validated at `Build()`/`Execute()`/`GetAccelerationStructureAddress()`; an in-place refit keeps the imported address, a recreated or mutated structure is rejected until re-imported, and an `ACCEL_STRUCTURE` WRITE (build/refit) -> READ (ray query/trace) gets the queue/tier-aware barrier and backing-buffer handover; rebuilding a structure an in-flight execution of the same builder uses is rejected by name, while double-buffered imports, `inFlightCount = 1` and read-only sharing work; the graph allocates no structure, scratch or geometry | all | holds (library; the renderer's `IGraphAccelerationStructure` wrapper must add `GetBackingBufferUsage()` in its migration PR) | — (landed in #400 M6; device cases in `src/tests/RenderGraphAccelerationStructureTests.cpp`, device-free in `RenderGraphBarrierTest.cpp` and `RenderGraphNodeContextTest.cpp`; full graph-owned AS remains P2 in #400; RDNA3/RDNA4 rows are handled by the lead after integration) |
| An allocator ray-tracing pool is created only for the device tier that makes its usage legal, so a non-RT device in an RT build and a ray-query-only device initialize validation-clean; asking for an absent pool throws naming the capability | all | holds | — (#287 fixed in #398 M4; device cases in `DeviceFeatureTierTests.cpp` and the existing graph fixtures) |
| A heap-bound buffer is addressable without a consumer workaround: graph-owned buffers get `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`, imported ones must carry it, and an over-limit range or over-capacity graph fails at `Build()` naming the resource, size, device limit or needed/configured counts | muyo-llm | holds | — (tests in `src/tests/RenderGraphHeapTests.cpp`) |
| A GLSL descriptor-heap shader can dynamically index its storage-buffer array on a device exposing `shaderStorageBufferArrayNonUniformIndexing`; the heap path enables the Vulkan 1.2 array-indexing features the device reports and the device line records any it cannot | muyo-llm | holds (device-conditional: a device without the feature records it, and GLSL heap arrays then need constant indices) | — |
| Declaration and configuration errors throw a standard exception a caller can catch, and never abort; a failed Vulkan call aborts with its result and call site | muyo-llm, muyo-renderer | holds | — |

## Rules for consumers and for changes

- **A change that would break a guarantee names the guarantee and updates its row in the same PR, and is
  listed under `Breaking` in the changelog.** Naming the *guarantee* rather than every consumer is what
  keeps this file an inventory instead of a registry: it scales by promise, and a third party finds the
  change through the version and the changelog (`docs/RenderGraph-Library-Design.md`, "Versioning the
  library"). The row is the contract; leaving it stale is the drift `AGENTS.md` §5 has a rule about.
- **First-party consumers are named as well.** `muyo-llm` and the renderer's `helloVulkan` are
  how the library's coverage is measured rather than only who consumes it, so a change that breaks one
  names it and does not merge with that upgrade unplanned.
- **Rows describe the current version, `0.1.0`.** Only the current version is supported, so a first-party
  consumer that has not upgraded leaves its rows stale - and a stale row is not evidence about the library.
  The version a row is written against is read from `MUYO_RG_VERSION` (`<muyo_rg/version.h>`, or the
  constants in `RenderGraph/MuyoVersion.h`); a change that moves it updates the referent above in the same
  PR.
- **A new consumer adds its row here before it adds code.** The row states which guarantees it
  relies on, so a gap is visible while it is cheap to fix.
- **A consumer-driven change follows the normal process.** File an issue first if the roadmap does not
  already cover the gap, then a branch, then a squash PR with a test that has teeth. The issue must name
  the consumer and the use case, not "a library user". **The area is where the change is, not why it
  exists:** a gap in pipeline compilation is `Graph API` and one in the device layer is `Device`.
  `Adoption` is reserved for a rendering pipeline adopting the graph — the P2 migration — so the same
  change does not land in a different area depending on who asked for it (`docs/Roadmap.md`, "How the
  GitHub half is set up").
- **The renderer is not regressed for a consumer.** Both test configurations stay green; a change
  that only makes sense for a non-renderer belongs behind a capability or injected service, not in
  the renderer's path.
