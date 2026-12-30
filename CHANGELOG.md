# Changelog

All notable changes to the RenderGraph library (`muyo_rg`) are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/). The library uses semantic versioning with the
pre-1.0 caveat recorded in [`docs/RenderGraph-Library-Design.md`](docs/RenderGraph-Library-Design.md)
("Versioning the library"): until 1.0 a minor release may break source compatibility — the surface is
stated (#53) and coverage-enforced, but still moving — and each break is listed here, and a spelling
that survives is marked `[[deprecated("use X")]]` for one release before removal. A breaking entry is
prefixed **Breaking:** in the `Changed` / `Removed` list, because Keep a Changelog has no separate
`Breaking` heading and the policy's `Breaking` label is the marker a consumer greps for.

Since there are no tags yet, `0.1.0` is **unreleased**: the entries below seed the record with the
landed changes a consumer of this version can observe. From here on, a PR that changes behaviour adds
its entry as it lands. An entity's deprecation clock starts at the first tagged release, not at the
commit that deprecated it (#87).

## [0.1.0] - unreleased

### Added

- **Depth bounds, sample masks and `VK_EXT_sample_locations` sample positions in `PSODesc` (#405, M13c).**
  `PSODesc::depthStencilState` gains `depthBoundsTestEnable`, `depthBoundsMinValue` and
  `depthBoundsMaxValue`; `PSODesc::multisampleState` gains `sampleMask` (owned words, null `pSampleMask`
  when empty) and `sampleLocations` (`SampleLocationsState`: enable, per-pixel count, grid and one
  `SampleLocation` per location). `BuildPSODescVulkanState` validates the declaration by name:
  `depthBounds` feature 00598, range 02510, ordering 10913; sample-locations count bit 01526, entry count
  01527, grid divisibility 07610/07611 against the device's per-sample-count maximum, and per-pixel count
  equality 07612; `PSODescVulkanState` owns the mask words and `VkSampleLocationsInfoEXT` storage, and
  `CreatePipelineFromPSODesc` chains the sample-locations state. `PipelineStateBuilder` gains
  `MultisampleStateCIBuilder::SetSampleMask` and `DepthStencilCIBuilder::setDepthBounds`. `VkRenderDevice`
  enables and records `depthBounds`, treats `VK_EXT_sample_locations` as a properties-only extension
  (support, enablement, `VkPhysicalDeviceSampleLocationsPropertiesEXT` and the per-count maximum grid via
  `vkGetPhysicalDeviceMultisamplePropertiesEXT`) and exposes `IsDepthBoundsEnabled()`,
  `IsSampleLocationsSupported()`/`IsSampleLocationsEnabled()`, `GetSampleLocationProperties()` and
  `GetMaxSampleLocationGridSize()`; the device line reports `depthBounds` and sample locations. The graph
  fills `PSODescFeatureSupport` from the device (sample locations gated on enablement, not support) and
  keys the sample mask, depth bounds and every sample-location field. Tests: `PSODescTest.cpp`,
  `PipelineStateBuilderTest.cpp`, `RenderGraphMSAADescTests.cpp` and `DeviceFeatureTierTests.cpp`.
  Not covered: no sample-location pipeline or draw and no depth-bounds/sample-mask draw was created (the
  device-free tests cover conversion/validation/key coverage and the device tests cover capability queries).
  The Batch 4 RADV REMBRANDT RDNA2 row (Mesa 26.3.3, Debug / Release / Debug+RT / Release+RT) enables
  `depthBounds` and compares the sample-location properties and per-count grids against the physical device;
  RDNA3/RDNA4 rows remain pending (#408), and alphaToOne and dynamic sample-locations state remain follow-ups
  (#434).
- **GPU trace analysis, summaries and a duration lane view (#197, M2 analysis half).** `RenderGraphTrace.h`
  gains `Analyse(trace)`, `Summarise(traces)` and `Diff(before, after)`: per-lane occupancy and bubbles with
  the dependency edge that blocks each one (a producer ending strictly inside the gap; comparability is per
  edge, same-family always and cross-family only under a shared clock domain, with skipped cross-family
  producers flagged by `bCrossFamilySkipped`), and a critical path available when clocks are comparable,
  every segment is measured and edges run in execution order. `Summarise` matches traces by node index and
  flags topology mismatches; per-node durations are each node's own `TraceNode::gpu` interval, reduced to
  nearest-rank p50/p95, and totals are per-trace execution spans (earliest valid begin to latest valid end)
  reduced to p50/p95 only when every trace shares a clock domain. `Diff` reports per-node p50/p95 deltas and
  the signed p50 span delta. `BuildLaneLayout` gains a duration axis when `scope.timestamps` is known and
  shared-domain (measured blocks sit at their measured begin and span their duration, `zoom` scales the
  axis, unmeasured/host blocks trail at `minSegmentWidth`) and falls back to the node-count sequence view
  otherwise. The trace schema stays 4 (analysis is derived, never stored). Tests: device-free in
  `src/tests/RenderGraphTimingTest.cpp`, `src/tests/RenderGraphTraceTest.cpp` and
  `src/tests/RenderGraphLaneLayoutTest.cpp`; measured device smoke in `src/tests/RenderGraphTimingDeviceTests.cpp`.
  The lane-view bubble overlay, the Tracy capture backend and pipeline-statistics queries remain #197
  follow-ups. Per-node `nodes[].gpu` intervals may overlap under `TOP_OF_PIPE`/`BOTTOM_OF_PIPE` and are not
  summed or used as critical-path weights; the critical path and occupancy use segment intervals.
- **Depth/stencil attachments can be declared `READ_WRITE` (#433).** `K_USAGE_POLICIES` gains a
  `DEPTH_STENCIL_ATTACHMENT` + `READ_WRITE` row (EARLY/LATE_FRAGMENT_TESTS stages,
  `DEPTH_STENCIL_ATTACHMENT_READ | WRITE` access, `DEPTH_STENCIL_ATTACHMENT_OPTIMAL` layout); the existing
  "clear only a pure first `WRITE`" rule means a `READ_WRITE` attachment loads. Tests: the device-free policy
  and barrier case in `src/tests/RenderGraphBarrierTest.cpp`, and the device trace case in
  `src/tests/RenderGraphDepthClearTests.cpp` where a second graphics node declares the same D32 attachment
  `READ_WRITE` and the recorded barrier carries both depth accesses.

- **Custom-border sampler enablement state and queries (#385).** `VkRenderDevice::IsCustomBorderColorEnabled()`
  and `GetMaxCustomBorderColorSamplers()` report what `CreateDevice` enabled for `VK_EXT_custom_border_color`
  and its `customBorderColors` feature, plus the physical device's `maxCustomBorderColorSamplers`.
  `DescriptorHeapService::AcquireSampler` now guards custom-border registration on that recorded state instead
  of on loader-resolved entry points, which the descriptor-heap block resolves even when the extension is off.
  Device cases in `src/tests/DescriptorHeapServiceDeviceTests.cpp` cover both the named rejection on a
  heap-enabled device without the extension and the positive registration path on a device that enables it.
  The Batch 4 RADV REMBRANDT run (Mesa 26.3.3) passes the positive case once; a second registration with
  `requestIndex=VK_TRUE` returns `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` on that driver, so repeat
  registration is tracked in #437.

- **Transfer-capable upload/readback queue and topology (#403, M11).** `VkRenderDevice` now selects a
  transfer-capable queue **by flags, not family index** in the order transfer-only family → second queue on
  a transfer-capable non-graphics family (RADV family 1 queue 1 on RDNA2/RDNA3/RDNA4) → graphics fallback,
  and reports it through `TransferQueueMode`, `TransferQueueModeName()`, `GetTransferQueueMode()`,
  `HasAsyncTransferQueue()`, `IsTransferQueueDedicated()`, `GetTransferQueue()`,
  `GetTransferQueueFamily()`, `GetTransferQueueIndex()` and `GetQueueFamilyTopology()` (every family with
  flags, queue count and timestamp bits). It creates a transfer command pool
  (`AllocateTransferCommandBuffer()`/`FreeTransferCommandBuffer()`), records `validBitsTransfer` in
  `TimestampCapabilities`, and enables `VK_KHR_maintenance10`'s `maintenance10` feature when a non-graphics
  transfer queue needs it for depth/stencil-aspect copies (`IsMaintenance10Enabled()`); a device without it
  keeps a depth/stencil-aspect COPY node on the graphics queue. `RenderGraphQueueFamilies` gains `transfer`,
  `transferQueueIndex`, `bAsyncTransferQueue` and `bTransferQueueSupportsDepthStencilCopy`; `GetQueueKey()`
  gained a trailing `bAsyncTransferQueue` (default false, so pre-M11 callers keep the old mapping);
  `GetQueueIndexForQueueType()`, `AreQueueTypesSameQueue()` and `GetQueueIdentity()` resolve queue identity.
  `RenderGraphExecutionPlan` now carries separate `transfers` (cross-family ownership), `dependencies`
  (same-family, different-queue execution-order waits with no ownership release/acquire) and
  `crossExecution` (resources whose first and last families differ across executions, with
  `GetDependencyCount()`/`GetCrossExecutionCount()`). `COPY` nodes run as `QueueType::COPY` segments on the
  selected queue and are traced with their family; the executor creates a timeline per distinct queue and
  allocates transfer command buffers from the transfer pool. Cross-execution ownership releases at the
  last-use segment, seeds the next execution's acquire from the last-owner family (preserving image layout,
  per in-flight slot for transients), survives an unchanged per-frame `Build()`, and leaves single-family
  graphs quiet; host-written resources are excluded from cross-execution tracking and a route-changing
  rebuild drops the stale seed (documented constraints). Transient aliasing's sharing domain is the exact
  Vulkan queue, so family-1 compute and transfer transients do not share a slot.
  Async upload/readback is the COPY-node + `Execute(RenderGraphExecuteInfo)` path on the selected queue with
  ownership and timeline synchronization; it never calls `vkQueueWaitIdle` in steady state, while
  `IGraphBuffer::SetData` stays a setup-time helper. `RenderGraphTrace` schema 4 adds `queue-dependency`
  edges, `scope.transfer_family` and `scope.timestamps.valid_bits_transfer`; timings record a transfer lane
  (a transfer-only family reports `validBitsTransfer = 0` because query-pool commands cannot run there), and
  the `[test device]` topology line reports all families and the chosen transfer family/queue/mode.
  Tests: device-free plan/topology cases in `src/tests/RenderGraphTransferPlanTest.cpp`; device cases in
  `src/tests/RenderGraphTransferQueueTests.cpp` for COPY-on-transfer-queue routing and trace naming,
  graphics→transfer readback ownership, a streaming upload completing while graphics work is gated (with
  its gated-executor teeth), the same-family compute/transfer dependency wait (plan, result and a gated
  hand-built executor plan), repeated-execution ownership, transfer-lane timing, the dedicated
  transfer-only row (skipped loudly on RADV, run on AMDVLK family 2) and the single-family fallback (run
  on llvmpipe). `docs/RenderGraph.md`, `docs/RenderDevice.md`, `docs/Consumers.md`, the failure/constraint
  notes and `docs/Muyo-Requirements.md` M11 are updated; RDNA2, llvmpipe and AMDVLK topology rows are
  recorded. Known limits: renderer streaming integration, a general renderer-owned staging ring and
  per-resource cross-execution host-write ownership remain follow-ups; RDNA3/RDNA4 rows retain the
  measured family topology and were not re-run for this branch.
- **Generic vertex input and a configurable dynamic-state list (#405, M13b).** `PSODesc::vertexInputMode`
  selects `VertexInputMode::BUILTIN` (the existing `GENERIC`/`UI` layouts), `CUSTOM` (a caller-supplied
  `VertexInputLayout` of `VkVertexInputBindingDescription` bindings and `VkVertexInputAttributeDescription`
  attributes with their own strides, offsets, formats, locations, bindings and input rates), or `NONE` (the
  explicit no-vertex-input mode: zero bindings and zero attributes). `VertexInputLayout` now holds binding and
  attribute vectors, so one type describes both the built-in and arbitrary layouts; `BuildPSODescVulkanState`
  validates the declaration by name (duplicate bindings/locations, attributes referencing undeclared
  bindings, zero stride, stride/offset limits, invalid input rate, undefined format, offsets outside their
  binding's stride, binding/attribute counts above the device limits), and the graph additionally requires one
  `VERTEX_BUFFER` use per binding and checks every attribute format for
  `VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT`. Mesh pipelines remain no-vertex-input: they reject a custom layout and
  mesh-forbidden dynamic states, accept `NONE` as an explicit contract, and keep the default `BUILTIN` ignored.
  `PSODesc::dynamicStates` is the configurable list of states the pipeline leaves dynamic (default and
  required `VIEWPORT`/`SCISSOR`); a new `DynamicState` enum maps each state to `VkDynamicState` and records
  ownership - `VIEWPORT`, `SCISSOR`, `DEPTH_BIAS`, `BLEND_CONSTANTS` and `VERTEX_INPUT` are set by the graph at
  `BeginRendering`, while `LINE_WIDTH`, `CULL_MODE`, `FRONT_FACE`, `PRIMITIVE_TOPOLOGY` and the `STENCIL_*`
  states are set by the node callback. The M13a `dynamicDepthBias`/`dynamicBlendConstants` flags remain aliases
  that add their states to the effective list. `PSODescVulkanState` owns the canonical dynamic-state vector,
  `CreatePipelineFromPSODesc` passes it instead of a local `{VIEWPORT, SCISSOR}`, and `MakePipelineKey` keys the
  effective list, every vertex-input field and every declared dynamic value. `VK_EXT_vertex_input_dynamic_state`
  is an optional extension tier (`FeatureTier::VertexInputDynamicState`, `IsVertexInputDynamicStateSupported()`
  / `IsVertexInputDynamicStateEnabled()`, `VkExt::vkCmdSetVertexInputEXT`,
  `PSODescFeatureSupport::vertexInputDynamicState`), requested and verified at device creation and rejected by
  name when not enabled; `CompiledRenderGraphNode` carries the dynamic vertex-input layout the graph sets.
  Device-free coverage is in `src/tests/PSODescTest.cpp` and `src/tests/RenderGraphVertexInputDescTests.cpp`;
  RADV RDNA2 device cases in `src/tests/RenderGraphVertexInputTests.cpp` render a two-binding custom layout, the
  built-in UI layout, a graph-set dynamic vertex input, a callback-overridden dynamic vertex input and a
  callback-owned dynamic cull mode, plus feature-disabled and malformed-declaration rejections. The RenderGraph
  and RenderDevice guides, `docs/Consumers.md`, the failure indexes and the API references are updated. Depth
  bounds, sample mask and sample locations remain M13c (#405).
- **Complete blend state, logic operations and dynamic depth bias (#405, M13a).** `PSODesc` now carries the
  whole core blend state: every `VkBlendFactor` (`BlendFactor`, including the dual-source `SRC1_*` factors),
  every core `VkBlendOp` (`ADD`, `SUBTRACT`, `REVERSE_SUBTRACT`, `MIN`, `MAX`), all sixteen `VkLogicOp`
  values plus `BlendState::logicOpEnable`, four `blendConstants`, `BlendState::independentBlendEnable` for
  per-attachment state, and `RasterState::depthBiasClamp` with `depthBiasConstant` now a `float` rather than an
  integer cast. `RasterState::dynamicDepthBias` and `BlendState::dynamicBlendConstants` opt those two states
  into dynamic ownership: the pipeline enables `VK_DYNAMIC_STATE_DEPTH_BIAS` /
  `VK_DYNAMIC_STATE_BLEND_CONSTANTS`, the graph calls `vkCmdSetDepthBias` / `vkCmdSetBlendConstants` at
  `BeginRendering` from the declaration, and a node callback may override them before its draws. `VkRenderDevice`
  enables and reports `independentBlend`, `logicOp`, `dualSrcBlend` and `depthBiasClamp`
  (`IsIndependentBlendEnabled()`, `IsLogicOpEnabled()`, `IsDualSrcBlendEnabled()`,
  `IsDepthBiasClampEnabled()`), and `PSODescFeatureSupport` gains the matching fields, so a declaration needing
  a disabled feature is rejected at `Build()` naming the node, field and feature. `BuildPSODescVulkanState`
  validates and applies the new state, `CreatePipelineFromPSODesc` adds the dynamic states, `MakePipelineKey`
  records every new field (including declared values of dynamic fields), and `CompiledRenderGraphNode` carries
  the dynamic bias/blend-constant values `BeginRendering` sets. `PipelineStateBuilder` gains
  `RasterizationStateCIBuilder::SetDepthBiasClamp`, `BlendStateCIBuilder::SetLogicOpEnable`, `SetLogicOp` and
  `SetBlendConstants`. Device-free coverage is in `src/tests/PSODescTest.cpp`,
  `src/tests/PipelineStateBuilderTest.cpp` and `src/tests/RenderGraphBlendDescTests.cpp`; RADV RDNA2 device
  cases in `src/tests/RenderGraphBlendTests.cpp` render independent per-attachment blend state with blend
  constants, a logic operation and static/dynamic/callback-overridden depth bias with a clamp. The RenderGraph
  guide, `docs/RenderDevice.md`, the `docs/Consumers.md` guarantee row and the API references are updated.
  The generic vertex input and configurable dynamic-state list landed in M13b; depth bounds, sample mask and
  sample locations remain M13c (#405).
- **MSAA images, resolve pairing and alpha-to-coverage (#144, M7).** `ImageResourceDesc::sampleCount`
  (default `VK_SAMPLE_COUNT_1_BIT`) reaches `VkImageCreateInfo::samples`, `IGraphImage::GetImageSampleCount()`,
  `ResolvedResourceUse::sampleCount`, the transient aliasing class and the transient plan key, so different
  sample counts never share a slot; `AddResource()` rejects an invalid sample count and a multisampled image
  with several mip levels (`VUID-VkImageCreateInfo-samples-02257`), and `Build()` queries
  `vkGetPhysicalDeviceImageFormatProperties2` for every graph-owned image, attachment and resolve view,
  rejecting an unsupported format/sample-count pair by name. `RenderGraphNodeCreateInfo::resolveAttachments`
  takes `ResolveAttachment{source, target, mode, stencilMode}` pairs: the source is a multisampled
  `COLOR_ATTACHMENT`/`PRESENT`/`DEPTH_STENCIL_ATTACHMENT` use and the target a single-sampled
  `RESOLVE_ATTACHMENT` `WRITE` use. `AddNode()` validates the declaration shape (every `RESOLVE_ATTACHMENT`
  use must be paired; duplicate/invalid pairings are named), and `Build()`/`Execute()` validate compatibility
  and device support: source multisampled, target single-sampled, equal format and effective extent, target
  attachment usage, colour modes (`AVERAGE` non-integer / `SAMPLE_ZERO` integer, `MIN`/`MAX` rejected for
  colour), depth/stencil modes from `VkRenderDevice::GetDepthStencilResolveProperties()`
  (`supportedDepthResolveModes`, `supportedStencilResolveModes`, `independentResolve`, `independentResolveNone`),
  and the M12a/M12b one-mip/one-layer attachment rules on the resolve target. `BeginRendering()` sets
  `VkRenderingAttachmentInfo::{resolveMode, resolveImageView, resolveImageLayout}` for colour and depth/stencil
  attachments, uses the depth/stencil layout for a depth target while keeping the colour-attachment stage/access
  scope fixed-function resolve requires, tracks the target write in the first-write set, and excludes resolve
  targets from clear-value indexing and blend counts. A combined depth+stencil pipeline now also names
  `VkPipelineRenderingCreateInfo::stencilAttachmentFormat` (`VUID-vkCmdDraw-dynamicRenderingUnusedAttachments-08917`),
  fixing a latent mismatch the combined-resolve case exposed. Every rendered attachment of a node must share
  one sample count (`VUID-VkRenderingInfo-multisampledRenderToSingleSampled-06857`) and a graphics pipeline's
  `PSODesc::multisampleState.sampleCount` must match them (`VUID-vkCmdDraw-multisampledRenderToSingleSampled-07285`/`-07286`/`-07287`);
  `Build()` reports a mismatch naming the node, the attachment image(s) and the pipeline count, and `Execute()`
  rechecks a re-pointed import against the count `Build()` compiled. `PSODesc::multisampleState` gains
  `alphaToCoverageEnable` (pipeline assignment and cache key; tested with a 4x resolve where alpha 0.0 changes
  the resolved colour) and `VkRenderDevice` exposes `GetDepthStencilResolveProperties()` and reports optional
  raster features plus depth/stencil resolve modes in the `[test device]` line. Alpha-to-coverage has no
  `VkPhysicalDeviceFeatures` bit (the struct carries `alphaToOne`, not `alphaToCoverage`), so no query, enable
  or disabled-feature rejection exists; the field always reaches the pipeline. `muyo_rg` API docs, the
  RenderGraph guide (new *Multisampling and resolves* section and failure-index rows), `docs/RenderDevice.md`
  and the `docs/Consumers.md` guarantee row are updated. Tests: device-free sample-count/resolve-mode/shape
  cases (`src/tests/RenderGraphMSAADescTests.cpp`), transient sample-count aliasing cases, and RADV RDNA2
  device cases (`src/tests/RenderGraphMSAAResolveTests.cpp`) for 2x and 4x colour resolves sampled by a compute
  shader (on the dedicated compute queue when present, so the resolved target crosses a queue family) and
  read back, alpha-to-coverage, every reported depth resolve mode, combined depth/stencil resolve,
  imported resolve targets, pipeline/attachment sample-count mismatches, resolve compatibility rejections,
  queried stencil-mask rejection, invalid sample declarations, an unsupported format/sample pair derived from
  the device, and separate transient blocks. RDNA3/RDNA4 rows are handled at the stack head; sample masks,
  sample locations and depth bounds remain M13c (#405).
 **8-bit and integer-dot-product tier kernels and lower-tier coverage (#80, M8).** The four optional
  features M4 already enabled and reported - `shaderInt8`, `storageBuffer8BitAccess`,
  `uniformAndStorageBuffer8BitAccess` and `shaderIntegerDotProduct` - are now exercised end to end. Two
  embedded `glslc`-compiled SPIR-V kernels (`Storage8Words`, `DotProductWords`, both `spirv-val` clean) are
  created and dispatched through compute pipelines and checked against CPU references: an int8
  storage/uniform/arithmetic kernel (`Int8` + `StorageBuffer8BitAccess` +
  `UniformAndStorageBuffer8BitAccess`, with negative input bytes and a negative uniform bias) and a DP4a
  kernel (`dotPacked4x8EXT` lowering to `OpSDot`/`OpUDot` over packed 4x8-bit operands, signed and
  unsigned). A device that reports a kernel's tiers unsupported skips the case loudly. Device-free policy
  cases map the kernels' SPIR-V capabilities to the four independent tiers, and the device-tier case asserts
  each bit's supported/enabled state on the `[test device]` tier line; on RADV RDNA2 cooperative matrix is
  absent while the four bits are enabled, so it stays an independent optional tier (#72). A
  `VK_LAYER_KHRONOS_profiles` case uses the checked-in profiles in
  `src/tests/profiles/VP_MUYO_no_8bit_dot.json`: `VP_MUYO_no_8bit_dot` reports the four features false, the
  device still creates at that lower tier with every other tier at its native answer and remains usable,
  and `AddNode()` rejects both kernels naming the node, shader and missing feature before any module is
  created; `VP_MUYO_no_dot_product` disables only `shaderIntegerDotProduct`, keeps the three 8-bit tiers
  enabled and lets the 8-bit shader pass `AddNode()`. The profiles case skips loudly when the layer or
  profile file is unavailable, and no shader toolchain is needed at build or test time. `docs/Consumers.md`
  gains the corresponding guarantee row, so the PR carries `api-change`.
- **Supported-device matrix and heap-floor decision (#401, M9).** `docs/RenderDevice.md` gains a
  "Supported devices" section stating the OS/driver/GPU matrix for the descriptor-heap-only graph:
  **Linux/RADV Mesa 26.1+ on RDNA2, RDNA3 and RDNA4** is supported (measured on Mesa 26.3.1/26.3.2 with
  loader/validation 1.4.363; descriptor sizes `sampler/image/buffer/AS` 16/64/16/16 on RDNA2 and
  16/32/16/16 on RDNA3/RDNA4, AS=16); **Windows RDNA2 is pending AMD Windows driver capability** (not
  permanently unsupported); **AMDVLK is excluded** by the heap floor; **NVIDIA is relaxed** and outside
  current acceptance; non-heap/llvmpipe is correctness/validation only. The external AMD 25.30.17.02 and
  DXVK v3.2 claims are cited. D1 is answered: keep the heap-only floor and no second binding tier; it
  reopens only if a supported consumer device lacks `VK_EXT_descriptor_heap`, with Windows RDNA2 the
  candidate to watch. `docs/RenderGraph.md`, `docs/README.md`, `README.md`, `docs/Consumers.md` (a new
  guarantee row, so this is an `api-change`), `AGENTS.md` §3, `docs/DescriptorHeap-Bindless-Design.md` and
  the planning documents (`Muyo-Requirements.md`,
  `GPU-Driven-Renderer-Plan.md`, `Muyo-Requirements-Feasibility.md`) are aligned; current-stack RDNA2 runs
  (Debug and Release, default and RT) and an AMDVLK exclusion run are recorded, and the RDNA3/RDNA4 author
  rows of #408 are retained with their `d636ee7` provenance. A new `rg_tests` case (`RenderGraph standalone:
  a shader node on a heap-less device is rejected at Build naming the heap`) proves a `StandaloneDevice`
  (no extensions requested) still builds and executes a shaderless COPY graph while a shader node fails at
  `Build()` naming the node, the descriptor heap and the missing `VK_EXT_descriptor_heap` /
  `VK_KHR_shader_untyped_pointers` extensions; the error message now names those extensions and the failure
  index no longer suggests injecting a heap service on a heap-less device.
 **Host-owned acceleration-structure contract and in-flight guard (#400 M6).** Phase-3 minimum for M6:
  acceleration structures stay host-owned, and `docs/RenderGraph.md` states and tests the import/update
  contract. `IGraphAccelerationStructure` gains `GetBackingBufferUsage()` and
  `RenderGraph::kAccelerationStructureBackingBufferUsage` names the required backing-buffer bits
  (`VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR` |
  `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`). `ImportResource()` validates an acceleration structure at
  the import line (non-null resource/handle/backing buffer, backing-buffer bits, non-zero 256-byte-aligned
  address) and captures its identity; `Build()`, `Execute()` and `GetAccelerationStructureAddress()`
  re-validate those fields, and `Build()`/`Execute()` reject a structure mutated in place to a new
  handle/address/backing buffer until it is re-imported. AS imports are kind-stable: re-importing an AS
  handle with a buffer or image is rejected while buffer/image re-pointing remains allowed (#83).
  `Execute()` tracks each in-flight slot's imported AS reads/writes by handle and address and rejects a
  write (or a read racing a write) on a structure another in-flight execution of the same builder is
  using, naming node, resource and slot; read-only sharing, double-buffered imports and
  `inFlightCount = 1` are allowed. `AccelerationStructureFixture` gains an in-place `RecordRefit`,
  `SetInstanceTranslationZ` and `BuildImmediately` and sizes scratch for build and update. Tests cover
  build->ray-query and `TraceRay` (M5 base), in-place refit keeping the address, recreation requiring
  re-import (and the documented stale read without it), double-buffered in-flight builds/refits, the
  in-flight rejection, `inFlightCount = 1` serialisation, read-only sharing, async-compute handover, and
  the named import/validation errors; device-free cases assert the build->read, refit-after-read and
  handover barriers and the context's backing-usage check. Full graph-owned AS (resource-description
  variant, allocator creation, build/refit nodes, scratch/lifetime, BVH pool reachability) remains the P2
  follow-up in #400.
- **Root-data acceleration structures and RT-pipeline `TraceRay` (#399 M5).** The AS-representation
  decision is recorded in `docs/DescriptorHeap-Bindless-Design.md` (D15) and `docs/RenderGraph.md`: a
  TLAS reaches a shader as a 64-bit **device address in root data** (`PushData` or an `AllocateRoot`
  slice), converted with `OpConvertUToAccelerationStructureKHR`, for both compute ray queries and
  RT-pipeline `TraceRay`. It needs only the device floor's `shaderInt64` and `bufferDeviceAddress`,
  works on implementations whose AS descriptor is not 8 bytes (RADV reports 16), and acquires no AS heap
  slot. `RenderGraphNodeContext` gains `GetAccelerationStructureAddress()` (resolves and validates an
  imported structure), `WriteRootAddress()` and the `nodeName`/`hasResourceUse` metadata the builder
  fills; `RenderGraph::kAccelerationStructureAlignment` names the 256-byte address bound. `AddNode()`,
  `Build()` and `Execute()` validate every AS use (non-null handle and backing buffer, non-zero
  256-byte-aligned device address) and require an `ACCEL_STRUCTURE` READ use when a shader declares an
  acceleration-structure type; `ShaderReflection::bUsesAccelerationStructure` records that type from
  SPIR-V `OpTypeAccelerationStructureKHR`. The B1b direct-heap AS gate is gone: the graph no longer
  acquires an AS descriptor, and `GetHeapIndex(..., ACCEL_STRUCTURE)` now throws by name instead of
  silently binding a mismatched slot. `DescriptorHeapService::CanUseDirectAccelerationStructure()` and
  `AcquireAccelerationStructure()` remain for direct consumers. New embedded Slang-compiled SPIR-V
  covers a root-buffer ray-query shader and the raygen/miss/closest-hit `TraceRay` modules; the device
  tests prove hit and committed distance against a CPU reference, a no-RT-pipeline configuration, RT
  pipeline with ray query disabled on a 16-byte AS implementation, `inFlightCount = 2` with
  double-buffered TLAS imports, an async-compute TLAS handover, and the named rejection errors.
- **Runtime ray query and optional feature tiers (#398 M4, #287).** `VK_KHR_ray_query` with `rayQuery` and
  `VK_KHR_ray_tracing_pipeline` with `rayTracingPipeline` are runtime device tiers separate from each
  other and from the build configuration; `VK_KHR_acceleration_structure` with `accelerationStructure`
  and `VK_KHR_deferred_host_operations` are their checked dependencies. `VkRenderDevice` gains
  `FeatureTier`/`FeatureTierStatus`, `GetFeatureTierStatus()`, `FeatureTierName()`, `FindFeatureTier()`,
  `IsRayQuerySupported()`/`IsRayQueryEnabled()`, `IsRayTracingPipelineSupported()`/
  `IsRayTracingPipelineEnabled()` and `IsAccelerationStructureSupported()`/`IsAccelerationStructureEnabled()`;
  the tiers cover mesh/task shaders, ray query, the RT pipeline, acceleration structures, 16-bit
  storage/F16 arithmetic, `shaderInt16`, `shaderInt8`, both 8-bit storage bits, integer dot product,
  both 64-bit atomic bits and cooperative matrix, and every `CreateDevice`/`[test device]` line prints
  the supported/enabled report. The optional arithmetic and atomic tiers are enabled where the physical
  device reports them (the 16-bit/F16 tiers are the required floor); cooperative-matrix property
  enumeration stays lazy (#72).
  `CreateDevice` now verifies every caller-passed feature struct: extension dependencies are enforced
  (`VK_KHR_ray_query`/`VK_KHR_ray_tracing_pipeline` need acceleration structures and deferred host
  operations; acceleration structures need deferred host operations), request structs are read, verified
  field by field and replaced by device-owned structs, caller-owned known structs are verified against a
  physical-device query, and null entries, duplicate `sType`s, device-owned structs and
  extension-without-feature requests are rejected by name. `ShaderReflection::requiredFeatures` is now
  filled from SPIR-V `OpCapability` instructions (`rayQuery`, `rayTracingPipeline`, `meshShader`,
  `shaderFloat16`, `shaderInt8`, the 8-bit/dot-product bits...), and the graph rejects a shader whose
  required tier the device did not enable before `vkCreateShaderModule` runs. Acceleration-structure
  barriers are queue- and tier-aware: an AS read is the compute stage on a compute ray-query node, the
  ray-tracing stage on a trace node and the graphics shader stages on a graphics node, while an AS write
  is the acceleration-structure build stage; a compute/graphics read requires `rayQuery`, a trace read
  requires `rayTracingPipeline` and every AS use requires `accelerationStructure`, each rejected by name
  when the device tier or queue cannot stage it. A compute ray-query node builds and runs a TLAS without
  the RT pipeline, in both the ray-query-only and RT-pipeline-present configurations. The VMA allocator's
  SBT and BVH pools are created only when the device enabled the matching ray-tracing tier, fixing #287:
  a non-RT device in an RT build and a ray-query-only device initialize validation-clean, and asking
  for an absent `PoolType` throws naming the capability. Device-free policy tests cover tier names,
  reflection features and AS stage/tier rules; device tests cover the tier report, runtime ray query,
  dependency/duplicate/field rejections, allocator pools and the graph ray-query trace. Docs, failure
  indexes, Consumers and the API reference are updated.
- **M3 reduced: byte-exact descriptor-heap structured-buffer probe and documented NVIDIA divergence (#407).**
  `rg_tests` now reads, through actual descriptor-heap descriptors, three elements of a struct with
  scalar/vector/matrix members and array-typed members at offsets 0/16/20/24/48/60/64/320/416/432 (stride 448,
  column-major matrix bytes like glm) and compares all 183 output words with the uploaded bytes; the SPIR-V is
  embedded from `docs/DescriptorHeap-Probes/heap_structured.slang` (pinned SDK Slang 2026.17; `run.sh` pins its
  member offsets), so no shader toolchain is needed at build or test time. Measured on RADV RDNA2 (Mesa 26.3.1)
  and llvmpipe (Mesa 26.3.1): 183/183 words exact. The NVIDIA RTX 3090 divergence — array-typed struct members returning garbage on driver
  595.99.02 (#262), non-zero offsets suspected (#233), the `muyo-renderer` `7c1be21` workarounds, and the reopen
  condition — is recorded in `AGENTS.md` §8, `docs/DescriptorHeap-Bindless-Design.md` §16 and the hardware
  matrix; #233/#262 stay open and the flattening workaround remains a temporary, driver-gated restriction.
- **GPU timestamp queries and asynchronous per-node timing (#197, M2 timing half).**
  `QueryPool.h` adds `TimestampQueryPool` (create, reset, `WriteTimestamp` with
  `VK_PIPELINE_STAGE_2_*` and availability-aware `Read` using `VK_QUERY_RESULT_64_BIT |
  VK_QUERY_RESULT_WITH_AVAILABILITY_BIT` and no `WAIT_BIT`), `TimestampCapabilities`,
  `TimestampCalibration` and `TimestampQueryResult`. `VkRenderDevice::GetTimestampCapabilities()`
  reports queue-family `timestampValidBits`, `timestampPeriod`, `timestampComputeAndGraphics`,
  calibrated-timestamp support/enablement and shared-clock state; `SampleCalibratedTimestamps()`
  reads the GPU and host clocks together when the caller requested
  `VK_KHR_calibrated_timestamps` or `VK_EXT_calibrated_timestamps` (request-only, like the heap
  extensions). `RenderGraphBuilder::SetTimingSink()` / `PollTimings()` opt in to per-slot timestamp
  queries recorded around every GPU node, segment and whole queue and read back asynchronously after
  the execution's timeline completes, without `vkQueueWaitIdle`; `SetTraceSink()` keeps delivering the
  synchronous structural trace. `RenderGraphTrace` schema 2 adds `nodes[].gpu` and whole-queue
  `queues` intervals, and `capabilities.timings` is true only after actual readback. An interval on an
  unmeasurable lane or with unavailable/zero-duration data stays `valid=false` rather than zero, and
  `shared_domain` follows one queue family or a successful calibrated sample rather than
  `timestampComputeAndGraphics`. `RenderGraph.md`, `RenderDevice.md`, `Consumers.md` and the API
  references are updated; occupancy, bubbles, critical path, duration timeline and the Tracy backend
  remain #197 follow-ups.
- **Mesh-shader graphics pipelines through the graph (#397, M1).**
  `VkRenderDevice::CreateDevice` requests and verifies `VK_EXT_mesh_shader`: requesting the extension
  enables `meshShader` and queries the mesh limits, while the optional `taskShader` is off by default and
  is requested with a caller-supplied `VkPhysicalDeviceMeshShaderFeaturesEXT` (the device owns and
  verifies the struct it chains). `IsMeshShaderSupported()`, `IsMeshShaderEnabled()`,
  `IsTaskShaderSupported()`, `IsTaskShaderEnabled()` and `GetMeshShaderProperties()` expose the answer,
  and the device line records it. `VkExt` loads and exposes `vkCmdDrawMeshTasksIndirectEXT` and
  `vkCmdDrawMeshTasksIndirectCountEXT` beside `vkCmdDrawMeshTasksEXT`. Graphics nodes derive their stage
  layout from shader reflection in `AddNode()` - vertex + fragment, mesh + fragment, or task + mesh +
  fragment - and reject malformed sets (duplicates, mixed vertex + mesh, a missing fragment, a task
  stage without a mesh, a non-graphics stage) and a mesh/task stage whose feature the device did not
  enable by name, before a shader module is created; `ValidateNodeShape()` stays device-free and accepts
  two or three graphics shader names, while queue-specific shader lists (`rtShaderNames` only on ray
  tracing) are enforced. Mesh pipelines are created without vertex input or input assembly;
  `PSODesc::vertexType` and `PSODesc::inputAssembly` are ignored and unkeyed for them, and a mesh node
  rejects `VERTEX_BUFFER`/`INDEX_BUFFER` uses. `BuildPSODescVulkanState` and `CreatePipelineFromPSODesc`
  gain a trailing `shaderStages` span (`PSODescFeatureSupport` gains `meshShader` and `taskShader`), and
  `PipelineStateBuilder::setShaderStages` pairs modules with explicit stage bits. `MakePipelineKey`
  includes the stage layout. `ShaderCache::LoadShader` accepts an optional `ShaderReflectionValidator`
  run after reflection and before module creation, which the graph uses for the named feature errors.
  A compute node writing `DRAW_COMMAND_BUFFER` command/count buffers and a mesh node reading them as
  `INDIRECT_BUFFER` are ordered by the existing compute-write to draw-indirect barrier; docs, the failure
  index and the API reference are updated. Device-free stage-selection, malformed-set, PSODesc,
  pipeline-key and barrier cases cover the rules; RADV RDNA2 device cases run a trivial mesh + fragment
  (and task + mesh + fragment) descriptor-heap pipeline with no vertex buffer, consume a GPU-written
  indirect count through `vkCmdDrawMeshTasksIndirectCountEXT`, and reuse the pipeline across `Build()`.
- **Image subresource ranges, per-use views and per-subresource barrier tracking (#404, M12b).**
  `ResourceUse::imageRange` (an optional `ImageSubresourceRange` of `baseMip`/`mipCount`/`baseLayer`/`layerCount`)
  and `ResolvedResourceUse::imageRange` let a use address part of an image; absent addresses the whole image.
  `ValidateImageSubresourceRange()` is the public, device-free bounds check, and `AddNode()`/`Build()`/`Execute()`
  validate ranges against declared or imported mip/layer counts by name. Sampled and storage heap descriptors bind
  a per-use view derived from the range (`2D` for one layer, `2D_ARRAY` for more); the view create info is part of
  `DescriptorKey`, the whole-image view path is unchanged, and `RenderGraphNodeContext::GetHeapIndex` accepts an
  optional image range (the use key gains a range suffix) so a node can bind two ranges of one image. Rendered
  attachments can now select one mip and one layer on a graph-owned image through a graph-created, cached per-use
  `VkImageView`; an attachment without a range still requires a single-mip/single-layer image, and per-use
  attachment views on imported images remain rejected by name. Barrier derivation tracks layout, history and
  hazard state per subresource as disjoint rectangular partitions, splits at use boundaries, coalesces adjacent
  equal barrier masks into one range, and emits one barrier per distinct state group for a whole-image use;
  whole-image fallback applies to aliasing hand-overs, host writes and queue-family transfers (documented in
  `RenderGraph.md`, "Image subresource ranges"), while an imported image's stated layout seeds per-subresource
  tracking. `RenderGraphTrace` schema 3 adds each image barrier's subresource range to the struct, JSON and text
  trace. A 4-mip, 2-layer RADV RDNA2 device case samples mip 1 layer 0/1 through distinct per-range descriptors
  while mip 0 is sampled, attachment cases cover persistent and transient graph-owned images, and cases for a
  ranged queue-family hand-over and ranged aliased transients assert whole-image barriers; device-free cases
  cover disjoint tracking, mip/layer coalescing, fallbacks, validation and present ranges. Failure index,
  `Consumers.md` and the generated API reference are updated. Per-subresource attachment views for imported
  images remain a follow-up.
- **`ImageViewTypeForArrayLayers()` for graph-owned image views (#404, M12a).** The helper chooses
  `VK_IMAGE_VIEW_TYPE_2D_ARRAY` when a 2D image has more than one array layer and `VK_IMAGE_VIEW_TYPE_2D`
  for one, so a graph-owned view satisfies `VUID-VkImageViewCreateInfo-imageViewType-04973`; both
  `VkGraphImage` and `TransientImageResource` use it. A graph-owned image declared with `layers = 6` is a
  2D array rather than a cube, because graph-owned images are not created cube-compatible.
- **Per-attachment depth/stencil clear values for reversed-Z (#406, G1).**
  `RenderGraphNodeCreateInfo::depthStencilClearValue` declares the clear value used when a node's
  first use of its depth/stencil attachment is a `WRITE`; when unset the graph keeps its historical
  `{1.0f, 0}` depth clear. A reversed-Z node declares `.depth = 0.0f` with `CompareOp::GREATER`.
  `AddNode()` validates the declaration: it requires a `DEPTH_STENCIL_ATTACHMENT` use (and at most one
  depth/stencil attachment per node), a finite depth in [0, 1], a stencil in [0, 255], and a
  stencil-capable format for a non-zero stencil. `CompiledRenderGraphNode` carries the declared value to
  `vkCmdBeginRendering`; a combined depth+stencil attachment is recorded as both the depth and stencil
  attachment, so both aspects are cleared, and `attachmentClearValues` remains the colour/present list.
  Device-free node-shape cases and RADV RDNA2 device cases cover the declaration, the errors, the
  reversed-Z result and a stencil readback; docs and the failure index are updated.
- **Device-free pipeline-state conversion and state-builder setters.**
  `BuildPSODescVulkanState` fills a `PSODescVulkanState` without a device, so the `PSODesc` to Vulkan
  state mapping is testable and shared by `CreatePipelineFromPSODesc` and graph `Build()`;
  `ToVkSampleCount` and `ToVkStencilOp` map those values with checked tables.
  `PSODescFeatureSupport` carries the optional device features into the conversion, and
  `PSODescVulkanState` owns the arrays its create infos point into and is deliberately non-copyable and
  non-movable. `VkRenderDevice` gains `IsDepthClampEnabled()`, `IsFillModeNonSolidEnabled()` and
  `IsSampleRateShadingEnabled()` for the optional rasterization features it enables when supported.
  `RasterizationStateCIBuilder` gains depth-bias setters, `MultisampleStateCIBuilder` sample-count and
  sample-shading setters, `DepthStencilCIBuilder` stencil setters, and `PipelineStateBuilder` gains
  `setVertexInput` for an already-built vertex-input create info (#350, #356).
- **Windows CI with Visual Studio 2026 and lavapipe.** The Windows workflow builds both test targets
  with C4996 treated as an error, verifies lavapipe selection, and runs the test suite.
- **A published API reference.** Every push to `master` regenerates the reference's HTML with the pinned
  Doxygen and deploys it to GitHub Pages, with a landing page linking the handbooks. A checked-in
  `docs/RenderGraph-api.md` that does not match the generator fails the deploy rather than publishing a
  site that disagrees with the tree (`.github/workflows/docs.yml`).
- **Compile-time version.** `project(Muyo VERSION 0.1.0)` generates `<muyo_rg/version.h>`, which exposes
  `MUYO_RG_VERSION_MAJOR` / `_MINOR` / `_PATCH`, a Vulkan-style combined `MUYO_RG_VERSION` that can be
  compared in `#if`, `MUYO_RG_MAKE_VERSION`, and `MUYO_RG_VERSION_STRING`. `RenderGraph/MuyoVersion.h`
  re-exports the same values as documented constants for the API reference (#87).
- **This changelog and the in-tree deprecation gate.** The project's own targets compile with
  `-Werror=deprecated-declarations`, so the library cannot keep using a spelling it has deprecated
  (#87).
- **In-tree coverage of the no-renderer path.** A `COMPUTE`-only hand-built plan — no attachment, no
  graphics-family assumption — chained across two executions through a caller-owned timeline, in
  `rg_tests` (#54, #288).
- **Test coverage for a client-owned device.** Device debug markers and `CreateShaderModule` are
  exercised on a `VkRenderDevice` the test constructs itself, with the process-wide singleton left
  uninitialised (#274, #276, #291).
- **Library-side coverage restored for the six library-subject tests that moved in #318.** The
  `DescriptorHeapServiceTests`, `DeviceCapabilityTests`, `DebugCallbackTests`, `RenderGraphHeapTests`,
  `RenderGraphPipelineCacheTests` and `RenderGraphShaderCacheTests` cases run again in `tests` and
  `rg_tests` without renderer types (#321): device-free capability lookups, cache constructor
  contracts and `PushData` errors in `tests`; descriptor-heap service and graph-binding coverage
  (descriptor content cache, rotating imports, per-execution re-pointing, root data and push coverage),
  device capability/aliasing/marker/`CreateShaderModule` cases, the validation-abort fork test and the
  shared pipeline/shader caches in `rg_tests`. Device cases use library-only fixtures and embedded
  SPIR-V words, and heap cases skip with a named reason when the descriptor-heap extensions/features
  (or the ray-tracing features in an RT build) are absent.
- **An installable CMake package.** `cmake --install` writes `Muyo::muyo_rg` and `Muyo::muyo_device`
  (plus the VMA and SPIRV-Reflect targets they use) to `<prefix>/lib/cmake/muyo_rg/`, so a consumer can
  `find_package(muyo_rg 0.1 REQUIRED)` and link `Muyo::muyo_rg` without the source tree. The installed
  include set is exactly the stated public surface under `include/RenderGraph/`; the internal graph
  headers are not installed. `muyo_rgConfig.cmake` looks up Vulkan with `find_dependency(Vulkan)`, so a
  missing SDK fails at the consumer's configure step naming Vulkan, and the version file uses
  `SameMinorVersion` while the major is 0, so `find_package(muyo_rg 0.1)` rejects a 0.2 package. The
  Vulkan include directory that lookup resolves is a PUBLIC usage requirement of `Muyo::muyo_device`, so
  a consumer names no Vulkan include path (#73, #338).
- **A host-supplied shader source.** `RenderGraphServices::shaderSource` takes an
  `IShaderSourceProvider`, so a consumer can return a shader's SPIR-V words from memory (a compiler, an
  archive, a test) instead of the graph reading `shaders/<name>.spv`. `FileShaderSourceProvider` is the
  public default with a configurable search path; leaving the service null keeps the current
  `shaders/<name>.spv` behaviour, so the renderer's files are unchanged. The provider is borrowed and
  must outlive the builder; `ShaderCache::LoadShader()` gained an overload that takes one, and the
  one-argument overload keeps using the default file source. This closes the `docs/Consumers.md`
  guarantee "A client can supply SPIR-V bytes / a shader search path, not only a file name" (#292).

- **A documentation standard, enforced over every module.** `docs/DocumentationStandard.md` states
  what "documented" means - derived from Diátaxis, the Google developer documentation style guide,
  the Rust API Guidelines and the .NET and Corrade/Magnum Doxygen conventions - and
  `python3 scripts/api_docs.py --check` enforces its mechanical half: a stated surface per module,
  every public entity described with a summary, its parameters, its return value and its failure mode
  (a throw or an abort its own implementation contains), a `@file` brief per header, each page's links,
  and each reference current. The audit before the reconciliation found **477 gaps across 34 files**:
  475 in the 32 headers this branch reconciles - 125 of them in the 17 public RenderGraph headers that
  had passed the old coverage check - and 2 on the guide pages. The figure is reproducible with the
  shipped checker (`python3 scripts/api_docs.py --coverage-only` at the branch base `1ca5dd3`, with
  this branch's tooling).
- **The device layer and the debug support target are documented.** `RenderDevice-api.md` and
  `DebugSupport-api.md` are generated beside `RenderGraph-api.md`. The device layer has a stated
  public surface and a guide, `docs/RenderDevice.md`, with compile-checked examples for bring-up,
  command buffers, memory and aliasing, barriers, reflection, pipelines and the descriptor heap;
  `docs/DebugSupport.md` covers the validation opt-in, the capture tools and the trace view.
- **Documentation examples are compiled.** A guide's complete usage examples carry a marker;
  `scripts/extract_doc_examples.py` turns each into a translation unit, and the `doc_examples` target
  - which `tests` depends on - compiles and links them in every configuration the tests build in.
- **The site has a front page.** `docs/README.md` is the documentation map and Doxygen's main page:
  <https://qgu.io/Muyo/> now lists every module, guide and reference.
- **The heap service reports its configuration.** `DescriptorHeapService::GetConfig()` returns the
  capacities and in-flight count the last `Initialize` succeeded with, so a host or the graph can compare
  a requirement against the configured heap (#340).
- **Declaration-only node-shape validation.** `ValidateNodeShape()` checks a `RenderGraphNodeCreateInfo`'s
  queue/shader shape without constructing a builder or device; `AddNode()` runs the same function (#375).

### Changed

- **Breaking: `VertexInputLayout` is binding/attribute vectors, generic vertex input and the dynamic-state list
  are declared on `PSODesc`, and vertex pipelines must declare one `VERTEX_BUFFER` use per binding (#405,
  M13b).** `VertexInputLayout::binding` (the single built-in binding) became `VertexInputLayout::bindings` (a
  vector), and `PSODescVulkanState::vertexInputLayout` holds that vector-based type; code that read `.binding`
  directly must move. `PSODesc` gains `vertexInputMode`, `vertexInput` and `dynamicStates`; `PSODescFeatureSupport`
  gains `vertexInputDynamicState` and the four vertex-input limits. A graphics node with shaders must now
  declare exactly as many `VERTEX_BUFFER` resource uses as its pipeline has vertex input bindings (one per
  binding; zero for `VertexInputMode::NONE` or a mesh pipeline): a node that bound a vertex buffer without
  declaring the role, or a default-`GENERIC` node that declared no vertex buffer at all, must add the use or set
  `VertexInputMode::NONE`. A `VERTEX_BUFFER` count mismatch, a malformed custom layout, an attribute format the
  device does not support as a vertex-buffer format, and mesh-forbidden dynamic states are named `Build()`
  errors. `DynamicState::VERTEX_INPUT` requires `VK_EXT_vertex_input_dynamic_state` to be requested at device
  creation, so a declaration that needs it is rejected by name on a device that did not enable it.
  `VERTEX_INPUT` is graph-owned (`BeginRendering` calls `vkCmdSetVertexInputEXT`); a direct caller of
  `CreatePipelineFromPSODesc` must issue that call itself. First-party consumers:
  `muyo-renderer` graphics nodes with default `GENERIC`/`UI` layouts must declare one `VERTEX_BUFFER` use per
  binding (or set `VertexInputMode::NONE`), and nodes using dynamic vertex input must request the extension;
  `muyo-llm` is compute-only. `docs/Consumers.md` gains the matching guarantee rows.
- **Breaking: `RasterState::depthBiasConstant` is a `float`, and blend/logic-op declarations can now require
  features or be rejected (#405, M13a).** `PSODesc::rasterState.depthBiasConstant` changed from `int32_t` (cast
  to float on conversion) to `float`; integer literals and values still convert on assignment, but code that
  reads the field as an integer or takes its address at `int32_t*` must move. A declaration whose used
  `blendState.attachments` entries differ must now set `independentBlendEnable = true` (and the device must
  enable `independentBlend`); before, the differing entries reached Vulkan and violated
  `VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605` on a device without the feature. `SRC1_*`
  blend factors require `dualSrcBlend`, `logicOpEnable` requires `logicOp`, and a non-zero `depthBiasClamp`
  requires `depthBiasClamp`; each declaration that needs a feature the device did not enable is a named
  `std::runtime_error` at `Build()` (and from `BuildPSODescVulkanState`/`CreatePipelineFromPSODesc`). A
  `BlendFactor`, `BlendOp` or `LogicOp` value outside its enum throws `std::invalid_argument` naming the node,
  type and value. First-party consumers: `muyo-llm` is compute-only; `muyo-renderer`'s graphics nodes must
  keep their used per-attachment states identical unless they set `independentBlendEnable = true` (and run
  on a device that enables `independentBlend`), and must satisfy the new `SRC1_*`/`logicOp`/`depthBiasClamp`
  feature requirements. `docs/Consumers.md` gains the matching guarantee row.
- **Breaking: `IGraphImage` gains `GetImageSampleCount()`, and `RESOLVE_ATTACHMENT` uses must be paired
  (#144 M7).** Adding the pure virtual method makes every external `IGraphImage` implementer add it; the
  graph allocator's `VkGraphImage` and `TransientImageResource` implement it, and imported images must report
  the sample count they were created with. A `RESOLVE_ATTACHMENT` use - previously accepted as a barrier-only
  role and skipped by `BeginRendering` - is now a real resolve target: it must be a `WRITE` image use named in
  `RenderGraphNodeCreateInfo::resolveAttachments` (a dangling use is rejected at `AddNode()`), and its source,
  format, extent and sample count are validated at `Build()`/`Execute()`. `Build()` now also rejects a
  graphics node whose `PSODesc::multisampleState.sampleCount` differs from its rendered attachments, a node
  whose attachments disagree on sample count, and a graph declaring a format/sample-count pair the device does
  not support. A combined depth+stencil pipeline now names `stencilAttachmentFormat` in
  `VkPipelineRenderingCreateInfo`, fixing a latent draw-time format mismatch. `docs/Consumers.md` gains the
  matching guarantee row.
- **Breaking: acceleration structures are validated at import, and `IGraphAccelerationStructure` gains
  `GetBackingBufferUsage()` (#400 M6).** Adding the pure virtual method makes every external
  `IGraphAccelerationStructure` implementer add it; the `muyo-renderer` `AccelerationStructure` wrapper
  must migrate in a renderer PR. `ImportResource()` now rejects a null resource, an acceleration
  structure with a null handle or backing buffer, missing backing-buffer usage bits, or a zero or
  misaligned address at the import line instead of deferring to `Build()`/`Execute()`; it also rejects
  re-importing an acceleration-structure handle with another resource kind, and a structure mutated in
  place to a different handle, address, backing buffer or usage is rejected until it is re-imported.
  In-place refits keep all four and need no re-import. `Execute()` rejects rebuilding or overwriting a
  structure an in-flight execution of the same builder is using, naming node, resource and slot; the
  alternatives are two imports (double buffering) or `inFlightCount = 1`. The `muyo-renderer` RT heap
  shaders and four skipped graph cases still migrate in a separate renderer PR (M5); #223/#238/renderer#18
  stay open NVIDIA rows outside current acceptance.
- **Breaking: acceleration structures are bound through root data, not descriptor-heap slots (#399 M5).**
  The graph no longer acquires an acceleration-structure descriptor for an `ACCEL_STRUCTURE` use, and
  `RenderGraphNodeContext::GetHeapIndex(handle, ACCEL_STRUCTURE)` now throws a named error pointing at
  `GetAccelerationStructureAddress()`; a shader that still uses
  `RaytracingAccelerationStructure.Handle` cannot be bound on the graph path. `DescriptorHeapService`'s
  direct AS path (`AcquireAccelerationStructure`, `CanUseDirectAccelerationStructure`) remains for direct
  consumers only, and `Config::accelerationSlots` no longer counts against a graph's Build preflight. The
  B1b `Build()` rejection of RT-pipeline nodes when the implementation's AS descriptor was not 8 bytes is
  removed: RT nodes now run with a root-data TLAS on 16-byte AS implementations (RADV RDNA2 proven). A
  node whose shader declares `OpTypeAccelerationStructureKHR` must declare an `ACCEL_STRUCTURE` READ use,
  and an imported structure with a null handle, no backing buffer, or a zero or non-256-byte-aligned
  device address fails by name at `Build()`/`Execute()`/`GetAccelerationStructureAddress()`. The
  `muyo-renderer` RT heap shaders and their four skipped graph cases must migrate to the address
  constructor and `GetAccelerationStructureAddress` in a separate renderer PR; `docs/Consumers.md`
  records the guarantee. The `VkShaderDescriptorSetAndBindingMappingInfoEXT` mapping path is still not
  implemented.
- **Breaking: `IsRayTracingSupported()` is a runtime device query, and `FEATURE_RAY_TRACING` no longer
  changes the library (#398 M4).** The predicate used to be a `constexpr` answer to "was this build
  compiled with `FEATURE_RAY_TRACING`"; it now reports whether the selected physical device supports the
  ray-tracing pipeline tier (and returns `false` before `CreateDevice`). The build option remains only for
  the pre-M4 test fixtures, which still request the RT pipeline in an RT build; no library translation unit
  sees the definition. Consumers that used the predicate to gate ray queries should use
  `IsRayQuerySupported()`/`IsRayQueryEnabled()`; consumers gating an RT pipeline should use
  `IsRayTracingPipelineSupported()`/`IsRayTracingPipelineEnabled()`. A caller-supplied
  `VkPhysicalDeviceRayQueryFeaturesKHR`, `VkPhysicalDeviceRayTracingPipelineFeaturesKHR` or
  `VkPhysicalDeviceAccelerationStructureFeaturesKHR` is now a request the device verifies and replaces
  with its own struct; a duplicate `sType`, a device-owned struct or a field the device reports false is
  rejected by name. `VkMemoryAllocator::AllocateBuffer` now throws when asked for a ray-tracing `PoolType`
  the device did not enable, instead of silently using VMA's default path.
- **`GetHeapIndex` and `RenderGraphNodeContext::getHeapIndex` carry an optional image range (#404, M12b).**
  `RenderGraphNodeContext::GetHeapIndex` gains a defaulted third `std::optional<ImageSubresourceRange>`
  parameter, so existing calls keep compiling; the `getHeapIndex` callback field's type gains the same
  parameter, so a host that assigns its own callback must update its signature. `ResourceUse` and
  `ResolvedResourceUse` gain an `imageRange` field (defaults to empty, i.e. the whole image).
  `RenderGraphTrace` schema 3 adds image barriers' subresource ranges to `TraceBarrier` and its JSON and
  text forms. A graph-owned rendered attachment with a single-mip/single-layer `imageRange` now attaches a
  per-use view instead of being rejected; an attachment without a range keeps the M12a rejection.
- **Mesh feature ownership and stricter node shader lists (#397).** `CreateDevice` now owns the
  `VkPhysicalDeviceMeshShaderFeaturesEXT` it chains when `VK_EXT_mesh_shader` is requested: a
  caller-supplied struct is read for `taskShader` and replaced (two copies, a struct without the
  extension, or unsupported mesh fields are rejected by name), and requesting the extension alone
  enables `meshShader`. A `RenderGraphNodeCreateInfo` no longer accepts `rtShaderNames` on graphics or
  compute nodes or `shaderNames` on a ray-tracing node; those were ignored before and are now named
  shape errors. A graphics node with three shaders is accepted by `ValidateNodeShape()` (the stage set
  is derived from reflection). These changes are source-compatible for existing callers; the API
  additions above are documented in the reference.
- **Breaking: `IGraphResourceAllocator::FreeBuffer` now leaves `buffer` null as well as `memory`.**
  This is a contract tightening, not only an implementation fix: the interface's `buffer` postcondition
  itself changed from "left as a destroyed handle on return" to "left null on return". The old wording
  promised only a destroyed handle, and the implementation left both it and `memory` stale; the new
  postcondition makes both outputs null, so a caller can test them rather than receive destroyed
  values. `VkGraphResourceAllocator` now leaves both arguments null on return; `VkMemoryAllocator`'s
  own stale-handle contract is deliberately unchanged here, with the remaining `Free*` sites tracked
  in #361. No first-party consumer relied on the destroyed-but-non-null `buffer` (#346).
- **Breaking: every `Free*` leaves its caller-owned handles null.** This extends the `FreeBuffer`
  postcondition change from #346 to every remaining `Free*` in `muyo_device` and the graph allocator:
  `VkMemoryAllocator::FreeBuffer` and `FreeImage` now reset `buffer`/`image` and `allocation` instead of
  leaving them stale; `VkRenderDevice::Free*CommandBuffer` now resets the command buffer and ignores a
  null handle (its documentation promised a released handle while the implementation left it
  unchanged); and
  `RenderGraph::IGraphResourceAllocator::FreeAliasingBlock` takes `GraphMemoryBlock&` instead of
  `GraphMemoryBlock`, so it can null the caller's block like `FreeBuffer` does. `VkGraphResourceAllocator`
  implements the new signature; a custom `IGraphResourceAllocator` implementation must update its
  `FreeAliasingBlock` override (#361).
- **Breaking: `PSODesc` declarations that need an optional feature or an exact blend attachment count
  are rejected at `Build()`.** A `blendState.attachmentCount` above `MAX_COLOR_ATTACHMENTS` or different
  from the colour/present attachments a graphics node with shaders declares used to be accepted - the
  first read past the attachments array, the second failed pipeline creation - and is now a named
  `std::runtime_error`. On a device that did not enable `depthClamp`, `fillModeNonSolid` or
  `sampleRateShading`, `rasterState.depthClamp = true`, `rasterState.fillMode = FillMode::WIREFRAME` and
  `multisampleState.sampleShadingEnable = true` are now rejected at `Build()` instead of reaching a
  pipeline-creation VUID, and `multisampleState.minSampleShading` outside [0, 1] or non-finite throws
  `std::invalid_argument`. Checked the first-party consumers before claiming no move: `muyo-renderer`'s
  shader-bearing graphics nodes set `blendState.attachmentCount` equal to their colour/present
  attachments (GBUFFER 4, LIGHTING/UI/FINAL 1; its shaderless `Present` node builds no pipeline), and
  `muyo-llm` is compute-only, so no first-party consumer has to move (#357, #371 review C1/C2/A3).
- **Breaking: `ResolveResource` returns a mutable `IGraphResource*`, and `ImportResource` takes
  `IGraphResource*`.** `RenderGraphBuilder::ResolveResource` now returns the resource as a mutable
  pointer: a graph-owned buffer's host interface (`IGraphBuffer::Map`, `Unmap`, `SetData`) is non-const,
  so uploading to or reading back a graph-owned resource after `Build()` no longer needs a `const_cast`
  (#341). Because the resolver returns every resource it resolves as mutable, `ImportResource` takes
  `IGraphResource*` rather than `const IGraphResource*`; the graph itself still only reads an imported
  resource. `RenderGraphNodeContext::resolveResource` returns the same mutable pointer and
  `GetResource<T>` no longer casts constness away. A read of a resolved resource still compiles unchanged
  (a mutable pointer converts to `const IGraphResource*`). First-party consumers move in follow-up
  commits: `muyo-llm` can drop the `const_cast` in its `src/GraphBuffers.h` `ResolveBuffer` helper (or
  delete the helper and downcast the resolver result directly) at its 48 call sites. `muyo-renderer`
  must also drop `const` from the `ImportResource` arguments in `src/app/RenderPipeline.cpp` (six
  locals and the two `RenderPipelineFrameResources` members in `src/app/RenderPipeline.h`), which
  extends to their sources: `pFrameEnvMap` in `src/app/helloVulkan.cpp` and `GetPerObjResource()`'s
  const return in `src/PerObjResourceManager.h`; one test site, `src/tests/RenderGraphBuilderTest.cpp`,
  needs the same change. Its `ResolveResource`/`GetResource` reads compile unchanged without casts. A
  caller that passed a `const IGraphResource*` to `ImportResource` passes the mutable object it owns
  instead.
- **Breaking: the graph's public interface no longer names VMA.** `BufferResourceDesc::memoryProperties`,
  `IGraphBuffer::GetMemoryUsage`, `IGraphResourceAllocator` (`CreateBuffer`, `CreateImage`,
  `AllocateAliasingBlock` and `AllocateBuffer`) and `TransientMemoryClass::memoryUsage` take and return
  the graph-owned `RenderGraph::GraphMemoryUsage`, whose values map one-to-one to `VmaMemoryUsage` in
  `VkGraphResourceAllocator`; the table is in `docs/RenderGraph.md` ("Memory usage"). A graph declaration
  that spells `VMA_MEMORY_USAGE_*` switches to the matching `GraphMemoryUsage` value; a custom allocator
  no longer includes `vk_mem_alloc.h`, and the graph's public headers compile without it. `VkGraphBuffer`
  and `VkGraphImage` take the same graph-owned enum in `muyo_device`. The first-party consumers
  `muyo-llm` and `muyo-renderer` (`helloVulkan`) have to move when they adopt this revision; the
  narrow-interface guarantee row in `docs/Consumers.md` now names the VMA-free graph surface (#293). The
  graph's host-visible promise stays the two-value set `CpuToGpu`/`CpuOnly`: `GpuToCpu` and `CpuCopy` map
  one-to-one to VMA modes but are not accepted for `HOST_WRITE` or transient uploads, even though VMA's
  `GPU_TO_CPU` guarantees `HOST_VISIBLE`.
- **The API reference is generated with Doxygen 1.18.0.** The pin moves from the Ubuntu 24.04 package
  (1.9.8) to the official 1.18.0 Linux binary, fixed by URL and sha256 in both workflows. Symbol names
  in prose become links; no documented text changes. Reference anchors are normalised to a flat
  lowercase id so they are identical across the Windows and Linux Doxygen builds (which emit different
  refid schemes for the same release); a consumer that deep-links into a generated reference by anchor
  follows the new names (`docs/README.md`, "Doxygen version").
- **The device layer's install list is stated.** `cmake --install` installs exactly the ten
  `MUYO_DEVICE_PUBLIC_HEADERS` instead of every header under `src/RenderDevice/` - the same ten
  files, now compared with `scripts/api_docs.py`. `scripts/check_installed_package.py` checks the
  installed tree of both libraries and refuses an installed `libmuyo_debug.a`.
- **`scripts/api_docs.py` replaces `scripts/render_graph_docs.py`** as the documentation pipeline, for
  every module; the old name still runs it. The CMake target is `api_docs` (`render_graph_docs` still
  builds it), and the CTest tests are `ApiDocs` and `ApiDocsSelfTest`.
- **The public graph headers are self-contained, so the package installs no detail headers.**
  `RenderGraphBuilder`'s private state is an out-of-line `Impl` held by `std::unique_ptr`, so
  `RenderGraphBuilder.h` includes only public and device headers and `include/Muyo/detail/RenderGraph/`
  is gone from the installed prefix. The builder stays non-copyable and non-movable, as it already was.
  A consumer that included an internal graph header (never API) must stop; the stated public surface is
  unchanged. `render_graph_docs.py --check` now rejects a public header that includes an internal one
  (#297, Part of #73).
- **Breaking: validation is the host's choice, not the device's.** `muyo_device` appends neither the
  validation layer nor a debug messenger; hosts opt in explicitly in every configuration (the
  development-only `muyo_debug` target wraps the same calls as `InitializeDeviceWithValidation` for
  submodule hosts, and the in-tree test host calls them directly). A consumer that relied on linking the
  library to get validation must now ask for it (#58, #277). The installed package has no helper target;
  the copyable `Initialize` + `InitializeDebugMessenger` lines are in `docs/RenderDevice.md` (#343).
- **Breaking: the graph depends on the device, not the renderer.** `muyo_rg` links `muyo_device` and
  declares no engine dependency; resources arrive through the graph-owned
  `RenderGraph::IGraphResourceAllocator` interface, and graph transients are no longer engine
  `BufferResource` / `ImageResource` subclasses. The transitional `RenderGraphServices::resourceManager`
  and the `GetMemoryAllocator()` lookup are gone (#272, #285).
- **Breaking: `CreateShaderModule` and the debug-marker helpers take the owning `VkDevice`.** Call sites
  pass the device they already use. The convenience `setDebugUtilsObjectName(objectHandle, ...)` overload
  was documented as singleton-only and is removed with the process-wide device in #324 (#274, #276,
  #291).
- **The legacy renderer path is gone.** `helloVulkan`'s frame is graph nodes, and `RenderPassManager`, the
  recorded-only legacy passes and `src/RenderPasses/` are deleted (#20, #51, #257–#264).
- **The public surface and the error-reporting contract are stated.** Seventeen headers under
  `src/RenderGraph/` are API; `RenderGraphExecuteInfo.h` and `TransientMemoryPlan.h` are public so the
  value passed to `Execute()` and the plan returned by `GetTransientMemoryPlan()` stay documented, while
  the executor, planner, trace recorder, barrier derivation and shader manager are internal detail and
  leave the reference. `render_graph_docs.py --check` fails on an unclassified header or a stale list.
  Declaration and configuration errors throw a standard exception; failed Vulkan calls abort with their
  result and call site; no host error handler is installed (#53).

### Deprecated

- Nothing is deprecated in `0.1.0`. The mechanism is enforced by the build, so the first
  `[[deprecated("use X")]]` lands together with proof that the library itself no longer uses the old
  spelling.

### Removed

- **Two dead build options: `FEATURE_SYNCHRONIZATION2` and `FEATURE_USE_SDL`.** Neither had a use site under
  `src/`: `FEATURE_SYNCHRONIZATION2` only defined itself (with a copied ray-tracing description in
  `CMakeLists.txt`) and `FEATURE_USE_SDL` had no reader at all. Device features are runtime-queried and the
  descriptor-heap path is always on, so removing them changes no target. The untracked-by-process root
  `todo.md` was also removed; deferred work lives in issues.

- **Breaking: the unused pipeline builders from `PipelineStateBuilder.h`.** `ComputePipelineBuilder`,
  `ViewportBuilder` and `RenderPassBeginInfoBuilder` had no in-tree or first-party caller, and the
  `VertexBuffer` forward declaration named no declared type; all four leave the installed header.
  `IBuilder<T>` and `InfoBuilder<T>` stay because the active state builders derive from them, as do
  `PipelineStateBuilder`, `RayTracingPipelineBuilder` and the `*CIBuilder` state builders. No call
  site in `muyo-renderer` or `muyo-llm` named the removed types (#353).
- **Breaking: the process-wide device and allocator globals, and the convenience APIs built on them.**
  `muyo_device` no longer has a process-wide `VkRenderDevice` or `VkMemoryAllocator`: `GetRenderDevice()`
  and `GetMemoryAllocator()` are removed, along with the singleton-only
  `setDebugUtilsObjectName(uint64_t, VkObjectType, const std::string&)` overload,
  `CreateVkGraphResourceAllocator(VkRenderDevice*)`, and `RenderGraphBuilder(VkRenderDevice*, uint32_t)`.
  A caller constructs and owns its device and `VkMemoryAllocator`, passes both to
  `VkGraphResourceAllocator(device, allocator)`, uses
  `RenderGraphBuilder(const RenderGraphServices&, uint32_t)`, and names objects through
  `setDebugUtilsObjectName(device, instance, handle, type, name)`. The device/allocator injection
  guarantee is unchanged; `muyo-llm` and `muyo-renderer` still use the removed spellings, so their
  migration is the consumer follow-up #383 and the `docs/Consumers.md` row is a gap until then
  (#324).
- **Breaking: the engine resource model from the graph's public surface.** `muyo_rg` no longer subclasses
  `BufferResource` / `ImageResource`, `dynamic_cast`s to them, or reaches `GetMemoryAllocator()` and
  `GetRenderResourceManager()`. See the `Changed` entry (#272, #285).
- **Breaking: the engine target, its third-party stack and the applications.** The `muyo` STATIC
  library, its GLFW / GLM / Dear ImGui / ImGuizmo / imnodes / tinyobjloader / tinygltf / stb /
  meshoptimizer declarations, their vendored checkouts and submodule entries, and the `helloVulkan`,
  `helloVulkanRG` and `PSOCompiler` executables are deleted. This repository now builds `muyo_rg`,
  `muyo_device` and a test-only `muyo_debug`. The render
  pipeline, the host, and the fifteen test files (plus `GraphicsTestEnv.h`) that exercised it live in
  [muyo-renderer](https://github.com/v3c70r/muyo-renderer), which owns them from here; the suite kept
  here covers `muyo_rg` and `muyo_device` and references no renderer type (#318). A first-party consumer
  that linked `muyo` (`muyo-llm`) takes the device allocator instead: `muyo_rg` + `muyo_device` +
  `VkGraphResourceAllocator` + `ResolveResource` cover allocation, host upload/readback and the resource
  vocabulary. The removed engine target is replaced by `muyo_renderer` only for a consumer that used
  renderer types.
- **Breaking: the shaders, `assets/` and the `Shaders` build target.** The shader corpus (59 files,
  including the shader-side shared headers) and the sample assets (165 files) move to
  [muyo-renderer](https://github.com/v3c70r/muyo-renderer) with the pipeline that reads them (#318).
  This project defines no `Shaders` target, ships no shader or asset files, and no longer requires
  `slangc` or `glslangValidator` at configure time, so an embed's configure evaluates no shader globs
  and carries no target it did not ask for. `muyo_rg`'s loading contract is unchanged: with no
  `RenderGraphServices::shaderSource`
  the graph still reads `shaders/<name>.spv` from the working directory, and a host supplies its own
  corpus. A consumer that copied `.spv` files or `assets/` from this checkout takes them from
  `muyo-renderer` instead.
- **Breaking: the legacy render-pass path.** `RenderPassManager` and `src/RenderPasses/` are deleted; the
  `helloVulkan` frame runs through the graph (#51, #264).

### Fixed

- **A custom-border sampler write dropped the caller's custom-border create info (#385).**
  `DescriptorHeapService::AcquireSampler` set `effective.pNext` to the registered-index struct alone, so
  `VkSamplerCustomBorderColorCreateInfoEXT` left the chain; the layer requires both for
  `VK_BORDER_COLOR_FLOAT_CUSTOM_EXT` (`VUID-VkSamplerCreateInfo-borderColor-04011`) and the write aborted
  under validation. The index struct now chains the caller's color info behind it. Found by the new positive
  device case (a concrete format is required unless `customBorderColorWithoutFormat` is enabled); teeth: the
  case aborts with 04011 without the chain fix.
- **The pin-fallback warning named the first fallback device instead of the device the process started on
  (#386).** `PickPhysicalDevice` re-pins `m_pinnedPhysicalDeviceName` to each fallback device, and the warning
  read that member. The first pick is now kept separately (`m_initialPhysicalDeviceName`) and the warning
  names it; pin matching, re-pinning and `GetPhysicalDeviceName()` are unchanged. No test: the path needs the
  pinned device to disappear between instance recreations, which a single-device fixture cannot arrange.
- **A CPU node reading a transient a GPU node wrote is rejected at `Build()` (#379).** CPU nodes run host-side
  before any GPU segment is submitted, so such a read observed stale/zero memory while the graph built and
  executed. `ValidateTransientLifetimes` now tracks GPU-written handles and throws naming the reader, the
  resource and the two remedies (read in a GPU node, or carry the value in a `Persistent` resource); CPU-write
  -> GPU-read and `HOST_WRITE` rules are unchanged. Device-free case in `src/tests/RenderGraphStandaloneTests.cpp`.
- **`Auto*` memory usage on a graph-owned transient buffer was a VMA abort instead of a named error (#381).**
  `AddResource` rejects `Auto`/`AutoPreferDevice`/`AutoPreferHost` on a transient buffer, naming the handle,
  the declared usage and the escape hatches; a persistent buffer keeps `Auto*` through the create-info path.
  `GraphMemoryUsage` and `VkGraphResourceAllocator` header comments and the guides now state which declarations
  are valid. Device-free case in `src/tests/RenderGraphMSAAResolveTests.cpp`.
- **An imported resource re-pointed to a different kind between `Build()` and `Execute()` skipped its heap
  descriptor (#382).** The Execute re-point validation now rejects the mismatch by name, naming the resource,
  the declared kind and the current kind, before attachment/shape/acceleration-structure validators resolve
  the handle by its declared kind. Device-free case in `src/tests/RenderGraphStandaloneTests.cpp`.
- **CI sanitize treated a suite with skipped cases as failed when an external leak appeared (#431).**
  `.github/workflows/ci.yml` accepted only Catch2's `All tests passed` summary as a passing suite;
  Catch2 omits that line whenever a case is skipped and prints `test cases: N | X passed | Y skipped`
  instead, so the sanitize job exited before `scripts/check_sanitizer_report.py` could classify an
  external lavapipe leak. `scripts/check_catch2_summary.py` accepts both passing forms and rejects any
  failed summary; its self-test runs in the docs + format job.
- **#287: the allocator's SBT and BVH pools were a validation failure on non-RT devices.** In an
  `FEATURE_RAY_TRACING=ON` build `VkMemoryAllocator::Initalize` created both pools unconditionally, and
  their buffer usage bits require `VK_KHR_ray_tracing_pipeline`/`VK_KHR_acceleration_structure` to be
  enabled. The pools are now created only when the logical device enabled the matching tier, so a non-RT
  device in an RT build and a ray-query-only device initialize validation-clean; `AllocateBuffer` with an
  absent `PoolType::SBT`/`PoolType::BVH` throws naming the capability (#398 M4).
- **Image barriers and views ignored an image's mip levels and array layers (#404, M12a).** Every image
  barrier used to hard-code mip 0/layer 0 (`AppendReleaseTransfer`, `AppendAcquireTransfer`,
  `DeriveUseBarriers` and the present transition), so mip 1+ and layer 1+ were never transitioned; a
  graph-owned multi-layer image also got a `2D` view with `layerCount > 1`, which violates
  `VUID-VkImageViewCreateInfo-imageViewType-04973`. Barriers now cover the image's declared extent (from
  `IGraphImage::GetImageMipCount()`/`GetImageLayerCount()` or the declaration), and graph-owned views use
  the view type the layer count requires. Attachment roles attach the whole-image view, so `AddNode()` now
  rejects a multi-mip or multi-layer attachment with a named error citing
  `VUID-VkRenderingAttachmentInfo-imageView-12486` (and rechecks at `Build()`/`Execute()` for a re-pointed
  import); per-use attachment views and ranges are M12b (#404). Device-free barrier-range cases and
  RADV RDNA2 device cases cover multi-mip/multi-layer barriers, views, invalid attachment declarations and
  a multi-mip queue handover; docs, failure index, Consumers and API reference updated.
- **The ray-tracing pipeline builder accepted stages that no shader group referenced.**
  `RayTracingPipelineBuilder::AddShaderModule` now gives callable stages a general group and rejects
  every stage it cannot group (any-hit, intersection and all non-ray-tracing stages) with a
  `std::runtime_error` naming the stage, so an accepted stage is always reachable from a group
  (#363).
- **`PipelineStateBuilder::Build` passed an empty stage list to Vulkan.** It now throws a named
  `std::runtime_error` when no shader stage was set, before any Vulkan call, and keeps the
  missing-layout/heap check for a builder that does have stages (#364).
- **`VkRenderDevice.h` relied on a transitive `<cassert>`.** The header includes `<cassert>` itself,
  so it compiles with `GetPhysicalDeviceProperties` instantiated without another header providing the
  macro, and `PipelineStateBuilder.h` drops the unused include (#362).
- **`VkRenderDevice::Free*CommandBuffer` left the freed handle unchanged.** The documentation said the
  parameter was set to a released handle on return, but `FreePrimaryCommandbuffer` passed it to
  `vkFreeCommandBuffers` without modifying it. It now leaves the handle null and ignores a null handle
  (#361).
- **An aliased transient's first use did not wait for the previous occupant of its memory slot.** The
  planner ordered each slot's members by first use, but the successor's first-use barrier sourced from
  `TOP_OF_PIPE`, whose first synchronization scope is empty, so the new use could overlap the old one.
  `Build()` now records each member's predecessor and the scope of its last use, and `Execute()` seeds the
  successor's first barrier with that source; an aliased image still transitions from its own `UNDEFINED`
  layout. A transient with a host-side use (a `CPU` node's use or a `HOST_WRITE` use) now gets a slot of its
  own instead of sharing one, because host work runs before the submission's GPU work and no barrier can
  order an earlier GPU use before a later host write. The planner verifies its slot-member hand-over order
  and exposes it for the derivation (#366).
- **`SCOPED_MARKER` only compiled inside `namespace Muyo`.** The macro expanded to an unqualified
  `ScopedMarker`; it now expands to `::Muyo::ScopedMarker`, so it works from any namespace, and the
  scoped-marker example in `docs/RenderDevice.md` uses it from outside `Muyo` (#347).
- **`PSODesc` fields were keyed but never applied to the pipeline.** Multisample state (`sampleCount`,
  `sampleShadingEnable`, `minSampleShading`), depth bias (`depthBias`, `depthBiasConstant`,
  `depthBiasSlope`) and stencil state (`stencilEnable`, front/back operations and compare) now reach
  the created pipeline. `StencilOpState` also gains `compareMask`, `writeMask` and `reference`, which
  are keyed and applied; a sample count that is not a Vulkan sample-count bit and a stencil operation
  that is not a `VkStencilOp` enumerator throw `std::invalid_argument`. `BuildPSODescVulkanState` is
  the device-free conversion the tests assert against (#350, #356).
- **`PSODesc` could reach pipeline-creation VUIDs for optional features or an invalid
  `minSampleShading`.** `VkRenderDevice::CreateDevice` enables `depthClamp`, `fillModeNonSolid` and
  `sampleRateShading` when the physical device reports them and reports the result; the graph rejects
  `rasterState.depthClamp`, `rasterState.fillMode = FillMode::WIREFRAME` and
  `multisampleState.sampleShadingEnable` at `Build()` naming the node, field and missing feature on a
  device that did not enable it. `multisampleState.minSampleShading` must be finite and in [0, 1] and
  throws `std::invalid_argument` naming the field and value otherwise (#371 review C1/C2).
- **`PSODesc::blendState.attachmentCount` could read past `attachments`.** A count above
  `MAX_COLOR_ATTACHMENTS` is now rejected at `Build()` with a `std::runtime_error` naming the node,
  the field and the limit, and a count that differs from the declared colour attachments of a graphics
  node with shaders is rejected at `Build()` naming both counts. A shaderless graphics node builds no
  pipeline, so its PSODesc is a no-op and is not checked (#357).
- **Device pipeline builders enforced caller contracts with `assert` or not at all.**
  `PipelineStateBuilder::setShaderModules` now throws `std::invalid_argument` unless exactly two
  modules are passed; `PipelineStateBuilder::Build` default-initializes its layout to
  `VK_NULL_HANDLE` and throws `std::runtime_error` when neither a layout nor the heap flag was set;
  `RayTracingPipelineBuilder::AddShaderModule` rejects any-hit and intersection stages by name, drops
  its unreachable throw, and computes each group's shader index from the stage list rather than the
  group count (#348, #349, #358).
- **A resource's barrier state remembered only its last reader, so a reader at another stage could
  see stale data and a later writer could overtake an earlier reader.** The state now keeps the pending
  write and the union of readers since it, and derives a reader's barrier source from both; a write after
  several readers waits for all of their stages and access masks (WAR), and a release barrier covers
  every access in its queue-family domain rather than the last one. A reader at a different stage is a
  barrier even without a pending write, and while a write is pending every reader gets its own barrier
  immediately before it rather than relying on one barrier's second synchronization scope reaching past
  the intervening nodes: #344's RTX 3090 trace has one all-commands barrier before the first of three
  readers, and the specification's second scope covers the later two but the run reports them stale. The
  device-free barrier-derivation cases that moved to `muyo-renderer` with the renderer split (#318) are
  restored in `src/tests`, with multi-reader cases that fail on the previous revision (#344, #359;
  hardware verification pending on the review machine).
- **A queue-family release barrier could name the HOST stage and fail validation.** A GPU node's
  `HOST_WRITE` use was accumulated into the release source scope, so with distinct queue families the
  barrier carried `HOST_BIT`/`HOST_WRITE_BIT` (`VUID-VkBufferMemoryBarrier2-srcStageMask-03851` /
  `srcAccessMask-03917`). The release source now carries only queue-family accesses: host writes are
  ordered by the in-family barrier and queue submission, and a host-only producer releases with an empty
  source scope. A cross-family acquire whose first consumer use is host-side has no valid barrier and is
  reported by name instead.
- **A failed `DescriptorHeapService::Initialize` left the service half-initialized.** The device, config and
  in-flight count were committed before the later descriptor-size and heap-maximum checks, so a throwing
  `Initialize` left `IsInitialized()` true and `GetConfig()` naming the rejected config. `Initialize` now
  rolls back to the shut-down state on any throw (no heap owned, in-flight count 0, default config), and
  `Shutdown()` resets the cached properties and strides as well (#340/#351 follow-up).
- **The graph's ring-capacity preflight could report a false exhaustion for a re-pointed import.** It
  classified each use from the declared `ResourceKind` while `Execute()` resolves the imported resource's
  kind; a re-point to another kind therefore counted a slot `Execute()` would skip. The ledger now resolves
  imported uses the same way (#340 follow-up).
- **CPU and COPY nodes accepted shader names and consumed descriptor slots.** Those queue types create no
  pipeline, but `AddNode()` accepted `shaderNames`/`rtShaderNames` on them and `CompileRenderGraphNode()`
  acquired static heap descriptors that `Execute()` never used. `ValidateNodeShape()` now rejects shader
  names on CPU and COPY nodes at `AddNode()`, naming the node and queue type; shaderless CPU/COPY nodes
  still compile and execute as before (#375).
- **GLSL descriptor-heap shaders could not dynamically index a heap buffer array.** glslang emits
  `ShaderNonUniform` + `StorageBufferArrayNonUniformIndexing` for a dynamically indexed
  `layout(descriptor_heap)` array, and module creation required
  `shaderStorageBufferArrayNonUniformIndexing`, which `CreateDevice` did not enable. The heap path now
  enables the array-indexing features the device reports, verifies them, prints a capability line, and
  records any it cannot; `IsShaderStorageBufferArrayNonUniformIndexingEnabled()` answers the same
  question to a host, and the GLSL constraint is documented in `docs/Consumers.md` (#336).
- **Heap-bound buffers were rejected for missing `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`.** `Build()`
  now adds the bit to graph-owned buffers the heap binds (transient and persistent) and rejects an
  imported buffer without it, naming the resource and the missing usage (#337).
- **Descriptor ranges over the device limit failed at heap write rather than at `Build()`.** A heap
  buffer range is now checked at `Build()` against `maxStorageBufferRange` (or
  `maxUniformBufferRange` for uniform buffers) and fails naming the resource, its size and the limit;
  the graph neither clamps nor splits. `Build()` also revalidates a `bufferRange`'s bounds, zero size and
  offset alignment (#339).
- **Descriptor-heap exhaustion named neither the count needed nor the configured capacity.** The
  service's static-region and execution-ring errors now name the region, what is needed and the
  configured capacity; `Build()` preflights the graph's static and per-execution ring requirements first
  and reports both counts, so a graph larger than the default is diagnosed before compilation. That
  preflight covers only descriptors the graph itself acquires; direct host `Acquire*` calls on the same
  service are covered by the service's own error (#340).
- **`DescriptorHeapService::IndexOf` divided by a zero region stride before `Initialize`.** It now
  throws the same `DescriptorHeapService: not initialized` as the other entry points; `Release` on a
  static slot does too (#351).
- **`DescriptorHeapService::Initialize` clamped `inFlightCount` 0 to 1 while documenting "at least 1".**
  It now rejects 0 with a named error naming the field (#352).
- **The RenderGraph guide said ray-tracing pipelines were not cached.** They are cached on the same
  full-state key as graphics and compute pipelines (#253); what stays per node is the shader binding
  table, which is retained and rewritten only for a changed handle set after draining an in-flight
  execution (#307). The guide's pipeline-caching section and its driver-cache paragraph now say so
  (#365).
- **An embedder that linked `muyo_rg` compiled against an older system `<vulkan/vulkan.h>`.** `muyo_device`
  now exports the Vulkan include directory `find_package(Vulkan)` resolved as a PUBLIC usage requirement
  (and `muyo_rg` inherits it through its PUBLIC link), so a subdirectory consumer's translation units see
  the SDK headers that define `VK_EXT_descriptor_heap` without adding a Vulkan include path; the
  installed target reaches the same headers through `Vulkan::Vulkan`. `scripts/embed-probe/` covers the
  `add_subdirectory` consumer shape and the installed probe reads a descriptor-heap value (#338).
- **The installed-package guide pointed consumers at headers the package does not install.**
  `docs/RenderDevice.md`'s quick start used `muyo_debug`'s `Debug/Validation.h`. A package consumer can
  now enable validation from the copyable lines in "Validation and the debug messenger", which use
  only installed `Debug.h` and `VkRenderDevice.h` calls (`GetValidationLayerName()`,
  `GetValidationExtensionName()`, `InitializeDebugMessenger()`) and no debug messenger of their own; the
  example is compiled by `doc_examples` and the same lines are compiled and linked against the installed
  package by `scripts/package-probe/` (#343).
- **The 0.1.0 changelog told a compute-only consumer to link `muyo_renderer`.** It now names the device
  allocator (`VkGraphResourceAllocator` + `ResolveResource`) for a compute-only consumer and reserves
  `muyo_renderer` for a consumer that used renderer types; `docs/Consumers.md` says the same, and the
  installed package probe covers the allocator route (#342).
- **The RenderGraph quick start did not compile.** It passed a `resourceManager` service that #272
  and #285 removed, and imported raw buffers through an overload that does not exist
  (`ImportResource` takes an `IGraphResource`). The guide now shows an `IGraphBuffer`, and its
  examples are compiled by the build.
- **Comments that contradicted the code.** `VkMemoryAllocator::Initalize` documented
  `std::invalid_argument` and throws `std::runtime_error`; `DescriptorHeapService::Initialize`
  documented `std::runtime_error` for a null device and throws `std::invalid_argument`;
  `AllocateImage`'s `@param` named a parameter that does not exist; `FreeBuffer` and `FreeImage`
  documented their handles as cleared on return and leave them unchanged; the `RenderGraphServices`
  comment described the convenience constructor as reading process-wide globals, which it no longer
  does.
- **Markup the published site rendered as text.** Doxygen leaves a code span that contains an
  apostrophe unparsed, which broke the failure index's messages on the site and in the reference, and
  a summary that ended at `e.g.` truncated two enumerator descriptions. Both spellings are checked
  now and fixed.
- **A per-frame `Build()` could rewrite the ray-tracing shader binding table an in-flight trace was
  reading.** The builder now tracks the group handles it wrote per node, skips the write when they are
  unchanged, and drains before rewriting a changed handle set (#307).
- **A per-frame `Build()` could destroy a ray-tracing pipeline an in-flight execution still bound.**
  Ray-tracing pipelines are now cached like graphics and compute ones: a build borrows the pipeline and
  only rebuilds the node's shader binding table, instead of freeing it while a pending command buffer
  refers to it (`VUID-vkDestroyPipeline-pipeline-00765`) (#253).
- **MSVC's deprecated `getenv` warning blocked Windows builds.** The `MUYO_RG_TRACE` lookup reads the
  environment through `_dupenv_s` on Windows, so the Windows build enforces C4996 as an error without
  suppressing the diagnostic.
- **MSVC macro-expanded `TextureResource::LoadImage` and broke the test link.** `<windows.h>` defines
  `LoadImage` as `LoadImageA`, so the declaration seen by a translation unit that includes it did not
  match the definition compiled without it (`LNK2019`). The method is now `LoadImageFile`, which no
  platform macro claims.
- **Debug markers resolved the process-wide device.** A client-constructed `VkRenderDevice` had its
  `SCOPED_MARKER` labels recorded against the singleton (or silently dropped when the singleton was
  uninitialised). The marker helpers now use the `VkDevice` passed in (#274, #291).
- **`CreateShaderModule` created the module on the process-wide device.** With the singleton
  uninitialised, the loader rejected the null handle, so a client could not create a module at all. The
  helper now takes the owning device (#276, #291).
