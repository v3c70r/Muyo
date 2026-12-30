# The device layer (`muyo_device`)

`muyo_device` is the bottom of the stack: the Vulkan 1.4 instance, the logical device and its queues,
memory allocation, command pools, submission, image barriers, timestamp queries, shader reflection,
the pipeline builders and the descriptor-heap service. A headless client links it without a window or
a surface, and the render graph ([RenderGraph.md](RenderGraph.md)) builds on it and links nothing else.

Two things shape everything in this layer:

- **Nothing is enabled on your behalf.** A layer, an instance extension or a device extension exists
  on the device only when you asked for it, and each request is checked before anything is created,
  so an unsupported request fails naming itself. Validation is the host's choice (#58).
- **A configuration mistake throws; a failed Vulkan call aborts.** The first leaves the process
  alive for you to report and recover. The second reports the `VkResult` and the call site and ends
  the process, because there is nothing a caller can do with a device whose creation failed.

Every public name this guide mentions is in the reference, `RenderDevice-api.md`, which is generated
from the headers and lists every member with its parameters, return value and failure mode.

## What is where

| Header | What it is for |
| --- | --- |
| `VkRenderDevice.h` | The instance, the logical device, the queues, the command pools, the submission helpers and the capability-tier queries. |
| `Debug.h` | `VK_ASSERT`, `FatalError`, `FatalAbort`; naming objects; debug labels; the validation layer and extension names. |
| `VkMemoryAllocator.h` | Buffers and images through VMA, and the aliasing blocks that let resources share memory. |
| `VkGraphResourceAllocator.h` | The graph's resource allocator, built on `VkMemoryAllocator`. |
| `DescriptorHeapService.h` | Descriptor allocation, writes and lifetime for the bindless path. |
| `ShaderReflection.h`, `ShaderReflectionFetcher.h` | What a SPIR-V module declares: bindings, push constants, entry points, specialization constants. |
| `PipelineStateBuilder.h` | Fluent builders for Vulkan pipeline state and the `VkPipeline` create calls. |
| `ResourceBarrier.h` | An image layout transition that records itself into a command buffer. |
| `QueryPool.h` | Timestamp query pools and the device's timestamp capability and calibration state. |
| `VkExtFuncsLoader.h` | The extension entry points the device resolves, for a caller that records them itself. |

## Quick start

A device comes up in a fixed order, and goes down in the reverse order. This is the sequence the
first-party consumers and the in-tree test host use:

<!-- example: headless_device.cpp -->
```cpp
#include "Debug.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

class HeadlessDevice
{
public:
    HeadlessDevice()
    {
        // Validation is this host's choice. Ask for the layer and the debug extension, then install the
        // messenger that aborts the run on a validation error. The installed package spells these
        // includes as <RenderDevice/Debug.h> and <RenderDevice/VkRenderDevice.h>; the copyable opt-in is
        // under "Validation and the debug messenger" below.
        m_device.Initialize({Muyo::GetValidationExtensionName()}, {Muyo::GetValidationLayerName()});
        m_device.InitializeDebugMessenger();
        // Ask for the descriptor heap by naming both of its extensions; a device without them fails here.
        m_device.CreateDevice({VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME},
                              {}, nullptr, {});
        m_device.CreateCommandPools();
        m_memory.Initalize(&m_device);
    }

    ~HeadlessDevice()
    {
        m_memory.Unintialize();
        m_device.DestroyCommandPools();
        m_device.DestroyDevice();
        m_device.Unintialize();
    }

private:
    Muyo::VkRenderDevice m_device;
    Muyo::VkMemoryAllocator m_memory;
};
```

Three rules make the order what it is:

1. <b>`Initialize` before `CreateDevice`, and `CreateDevice` before everything else.</b> The instance
   selects the physical device; the logical device hands out the queues the command pools submit to.
2. **Teardown is the mirror image.** The allocator allocates against the device, the command pools
   belong to the device, and the device is a child of the instance, so each is destroyed before its
   parent. `Unintialize()` refuses to run while a logical device exists, and says which call is
   missing.
3. **Initialize once.** `Initialize` on an initialized device throws instead of replacing the
   instance, because you may own children of that instance - a surface, for example - that this class
   cannot see.

A translation unit in the source tree includes the headers by bare name, as above. From an installed
package the same headers are `<RenderDevice/VkRenderDevice.h>`, `<RenderDevice/Debug.h>` and so on; the
validation example below is written in that installed form.

## Supported devices

The RenderGraph path is descriptor-heap-only (design decision D1): every graphics, compute and
ray-tracing pipeline it creates is heap-flagged with no pipeline layout, so a graph with a shader node
needs a device created with `VK_EXT_descriptor_heap` (`descriptorHeap`) and
`VK_KHR_shader_untyped_pointers` (`shaderUntypedPointers`). There is no descriptor-set fallback and no
second binding tier. The device layer can still be created without those extensions, and a graph whose
nodes declare no shaders (CPU, COPY or shaderless GPU nodes) runs without the heap; a node with a shader
on a heap-less device fails at `Build()` naming the node and the missing descriptor heap
([RenderGraph.md](RenderGraph.md), "Failure index").

**D1 answer (2026-12-19, #401).** Keep the heap-only floor and do not schedule a second binding tier.
D1 reopens only if a supported consumer device without the extension is found; **Windows RDNA2 is
pending AMD Windows driver capability**, not permanently excluded, and is the candidate to watch. A
second binding tier would be a 60–120+ engineer-day project.

The supported-device matrix is:

| OS / driver / GPU | Status | Evidence and caveats |
| --- | --- | --- |
| **Linux / RADV, Mesa 26.1+**: RDNA2, RDNA3, RDNA4 | **Supported** | Heap support merged in Mesa 26.1 and is enabled by default from 26.2; verified on Mesa 26.3.1 (RDNA2, RDNA3), Mesa 26.3.2 (RDNA4) and Mesa 26.3.3 (RDNA2, Batch 4) with loader and validation layer 1.4.363. Measured rows below. |
| **Windows / AMD Adrenalin**: RDNA3, RDNA4 (RX 7000/9000) | Untested; not an acceptance row | The AMD Software Adrenalin 25.30.17.02 release notes list `VK_EXT_descriptor_heap` on RX 7000/9000. No Muyo run is recorded. |
| **Windows / AMD Adrenalin**: RDNA2 (RX 6000) | **Pending AMD Windows driver capability** — not permanently unsupported | The same AMD release notes list RX 7000/9000, not RX 6000; DXVK v3.2 disabled `VK_EXT_descriptor_heap` on AMD's Windows driver "due to reported issues". Both are external claims, not Muyo measurements. Revisit when AMD's Windows driver exposes the heap on RX 6000. |
| **AMDVLK** | **Excluded** by the heap floor | AMDVLK 2025.Q2.1 lacks `VK_EXT_descriptor_heap` and `VK_KHR_shader_untyped_pointers`; with AMDVLK selected, `rg_tests` skips the heap cases loudly (at `325700f` + M9: 74 cases, 41 passed / 33 skipped, 748 assertions, `heap: descriptorHeap=unsupported`; 27 passed / 24 skipped at `d636ee7`). RADV is the AMD validation driver. |
| **Non-heap devices / llvmpipe (lavapipe)** | Correctness and validation only — not a support or heap-evidence row | llvmpipe exposes `VK_EXT_descriptor_heap` only on newer Mesa builds (Mesa 26.3.1 does; older builds do not, including the LLVM 20.1.2 review-machine build). The Linux and Windows CI runners use lavapipe; a green run there says nothing about a hardware driver's heap path. |
| **NVIDIA RTX 30/40/50** | **Relaxed / outside current acceptance** | The heap extensions enumerate, but structured-buffer heap reads diverge on the RTX 3090 (#262; #233 suspected): array-typed struct members return garbage and non-zero-offset member reads may drop the offset. Scalar/vector/matrix members, top-level runtime arrays and element-stride indexing read correctly. #223, #238, #233, #262 and [muyo-renderer #18](https://github.com/v3c70r/muyo-renderer/issues/18) stay open; NVIDIA returns to the matrix only if root-cause work is scheduled. |
| **RDNA3.5** | Not in the matrix | No hardware or driver evidence. |

**Measured RADV rows.** Descriptor sizes are `sampler / image / buffer / AS` bytes from
`vkGetPhysicalDeviceDescriptorSizeEXT`; `AS=16` on all three rows. Since M5 (#399), the graph binds acceleration
structures through root data (`GetAccelerationStructureAddress` → `OpConvertUToAccelerationStructureKHR`)
rather than a heap AS descriptor, so the AS descriptor width does not gate the graph path; Slang's 8-byte
`.Handle` remains only for direct consumers whose descriptor is 8 bytes (not the graph). The `image` size also governs the
shader-side stride of texel buffers and storage images (AGENTS.md section 8): on RDNA2,
`UNIFORM_TEXEL_BUFFER` reports 16 and `STORAGE_IMAGE` 32 while the shader indexes them at 64.
Re-verifying that stride rule on the RDNA3/RDNA4 hosts (where `imageDescriptorSize` is 32) stays in #408.

| Row | Device / host | Driver, Mesa, API | Loader / VVL | Descriptor sizes (S/I/B/AS) | Run record |
| --- | --- | --- | --- | --- | --- |
| RDNA2 | `AMD Radeon Graphics (RADV REMBRANDT)` / `qgu-z13`, Radeon 680M | RADV, Mesa 26.3.1 (M11) / 26.3.3 (Batch 4) - kisak-mesa PPA, Vulkan 1.4.363 | 1.4.363 / 1.4.363 | 16 / 64 / 16 / 16 | **Measured on Batch 4 (2026-12-30, `qgu-z13`, Mesa 26.3.3 - kisak-mesa PPA, loader/VVL 1.4.363), Debug / Release / Debug+RT / Release+RT:** `tests` 2476 assertions / 177 cases; `rg_tests` 140 cases (137 passed, 3 skipped) / 3447 assertions in all four; two deliberate `VUID-vkWaitForFences-pFences-parameter` messages; 0 `[WARNING]` messages; skips are the same three as the M11 row below. M13c evidence: the `[device]` line reports `depthBounds=on` and `sample locations: off` (the fixture does not request `VK_EXT_sample_locations`; the depth-bounds feature check and the sample-location properties and per-count grid comparisons against direct physical-device queries ran and passed); no sample-location pipeline/draw or depth-bounds/sample-mask draw was created (#434). The custom-border positive case registers once; RADV rejects a second `requestIndex=VK_TRUE` registration (#437). **Measured on the M11 stack head (M12b+M4+M5+M6+M9+M8+M7+M13a+M13b+M11, 2026-12-20), Debug / Release / Debug+RT / Release+RT:** `tests` 2213 assertions / 159 cases; `rg_tests` 133 cases (130 passed, 3 skipped) / 3374 assertions in all four; two deliberate `VUID-vkWaitForFences-pFences-parameter` messages; 0 `[WARNING]` messages. Skips: the pre-existing `maxResourceHeapSize` case plus M11's two topology rows (`dedicated transfer-only family` and `single-family fallback`, both skipped loudly on RADV). M11 topology: `non-graphics-queue`, family 1 queue 1, `maintenance10=enabled`, `validBitsTransfer=64`. The MSAA cases ran on 2x/4x RGBA8 colour resolves (resolved target sampled from the dedicated compute queue), alpha-to-coverage, every reported depth resolve mode (`supportedDepthResolveModes=0x2f`), a combined `D32_SFLOAT_S8_UINT` resolve and the queried stencil mask (`supportedStencilResolveModes=0x2d`, `independentResolve=1`, `independentResolveNone=1`); `D24_UNORM_S8_UINT` reports unsupported. Earlier: M7 stack head `tests` 1802/137, `rg_tests` 112 (111/1 skipped) / 2836; batch-2 stack head `tests` 1714/130, `rg_tests` 99 / 2234; M9 alone at `325700f` `tests` 1395/114, `rg_tests` 74 / 1413 (RT 1414). |
| RDNA3 | `AMD Radeon 740M Graphics (RADV PHOENIX2)` / `qgu-mini-builder` | RADV, Mesa 26.3.1 - kisak-mesa PPA, Vulkan 1.4.363 | 1.4.363 / 1.4.363 | 16 / 32 / 16 / 16 | **Measured on the batch-3 stack head (M8+M7+M13a+M13b+M11, `89b51ac`, 2026-12-20), headless Debug:** `tests` 2213 assertions / 159 cases; `rg_tests` 133 cases (130 passed, 3 skipped) / 3373 assertions; two deliberate `VUID-vkWaitForFences-pFences-parameter` messages; 0 `[WARNING]` messages; skips are `maxResourceHeapSize` plus M11's two topology rows; `VK_LAYER_KHRONOS_profiles` was available (M8 lower-tier cases ran); mesh, task, ray-query, RT-pipeline, AS, cooperative-matrix, independentBlend/logicOp/dualSrcBlend/depthBiasClamp and vertexInputDynamicState tiers supported. M11 topology: families 0 (graphics+compute+transfer, 1 queue), 1 (compute+transfer, 4 queues), 2 and 3 (`[none]`, 1 queue each, ts=64), 4 (sparse, 1 queue, ts=0) - `non-graphics-queue`, family 1 queue 1, `maintenance10=enabled`, `validBitsTransfer=64`. Earlier: batch-2 `c304cc3` (`tests` 1714/130; `rg_tests` 99 (98+1) / 2233), 2026-12-18 `d636ee7` (`tests` 1012/95; `rg_tests` 49+2 / 656) and `325700f` stack (1395/114; 73 cases / 1409). |
| RDNA4 | `AMD Radeon AI PRO R9700 (RADV GFX1201)` / `qgu-big-brain`, GPU0 (`0000:03:00.0`) | RADV, Mesa 26.3.2 - kisak-mesa PPA, Vulkan 1.4.363 | 1.4.363 / 1.4.363 | 16 / 32 / 16 / 16 | **Measured on the batch-3 stack head (M8+M7+M13a+M13b+M11, `89b51ac`, 2026-12-20), headless Debug, GPU0 only (`DRI_PRIME=pci-0000_03_00_0!`, GPU1 untouched):** `tests` 2213 assertions / 159 cases; `rg_tests` 133 cases (129 passed, 4 skipped) / 3320 assertions; two deliberate `VUID-vkWaitForFences-pFences-parameter` messages; 0 `[WARNING]` messages; skips are `maxResourceHeapSize`, M11's two topology rows and the M8 profiles-layer case (`VK_LAYER_KHRONOS_profiles` is not available from this host's loader/SDK, so the lower-tier profiles case self-skipped loudly and its assertions are absent: 3320 vs 3373); mesh, task, ray-query, RT-pipeline, AS, cooperative-matrix, independentBlend/logicOp/dualSrcBlend/depthBiasClamp and vertexInputDynamicState tiers supported. M11 topology: families 0 (graphics+compute+transfer, 1 queue), 1 (compute+transfer, 4 queues), 2 and 3 (`[none]`, 1 queue each, ts=64), 4 (sparse, 1 queue, ts=0) - `non-graphics-queue`, family 1 queue 1, `maintenance10=enabled`, `validBitsTransfer=64`. Earlier: batch-2 `c304cc3` (`tests` 1714/130; `rg_tests` 99 (98+1) / 2233), 2026-12-18 `d636ee7` (`tests` 1012/95; `rg_tests` 49+2 / 656) and `325700f` stack (1395/114; 73 cases / 1409). |

Batch 4 re-ran the full suite on RADV RDNA2 (`qgu-z13`, Mesa 26.3.3, 2026-12-30) in all four
configurations; the RDNA3 and RDNA4 rows above remain their last measurements on those hosts and have
not been re-run for Batch 4, which is tracked in #408.

The three RDNA2 skips are the pre-existing `Descriptor heap: a failed Initialize leaves the service shut
down` case (the device's `maxResourceHeapSize` is too large to exceed with a `uint32_t` `ringSlots`) and
M11's two topology rows: `RenderGraph transfer queue: a dedicated transfer-only family row skips loudly
when absent` (RADV has no transfer-only family) and `RenderGraph transfer queue: single-family fallback
runs COPY on the graphics queue` (RADV has an asynchronous transfer queue). The earlier RT-only
`DescriptorHeapService: AS direct decision follows the queried descriptor size` skip was removed by M4's
runtime tiers and M5's root-data representation. The two `VUID-vkWaitForFences-pFences-parameter`
messages are deliberate: one provoked validation error from the `Debug callback: a validation error aborts
in every build configuration` case, printed once as `[ERROR]` and once in the `[FATAL]` abort report.

**M11 topology rows (2026-12-20).** The full device case only needs the shaderless COPY/graphics path, so it
was also run under the other two ICDs on this host to exercise the two modes RADV does not provide, with
`Device topology` + `RenderGraph transfer queue` as the filter:

- **llvmpipe** (`LLVM 21.1.8, 256 bits`, Mesa 26.3.1): 10 cases (7 passed, 3 skipped) / 109 assertions;
  one family `0[graphics+compute+transfer+sparse]x2(ts=64)`, transfer `0/queue0 mode=graphics-fallback`
  (COPY on the graphics queue). The single-family fallback case ran and passed here; the same-family and
  dedicated-transfer-only rows skipped loudly.
- **AMDVLK** (`AMD open-source driver 2025.Q2.1 (LLPC)`, API 1.4.313): 10 cases (7 passed, 3 skipped) / 149
  assertions; families 0 (8 queues), 1 compute+transfer (8), 2 transfer-only (1); transfer
  `2/queue0 mode=transfer-only-family`. The dedicated-transfer-only row ran and passed; the depth-aspect
  COPY case fell back to the graphics queue because AMDVLK exposes no `maintenance10`; the same-family and
  transfer-timing rows skipped loudly (`validBitsTransfer=0`, because query-pool commands cannot run on a
  transfer-only family). AMDVLK remains excluded from the heap support matrix; this is topology evidence for
  the transfer selection only.

On RDNA2, RDNA3 and RDNA4 the measured family 1 is compute+transfer with four queues, so all three take
`NonGraphicsQueue` (queue 1); none exposes a transfer-only family.

The RDNA2 device lines recorded on the M11 stack head (Debug, 2026-12-20); the main line reports every
family, the compute selection, the transfer family/queue/mode and `maintenance10`; M4 adds a `feature tiers:`
line to every `[test device]` record, M7 adds the depth/stencil resolve fields to it and the
optional-raster/depth-resolve `[device]` line, M13b adds `vertexInputDynamicState` to the feature tiers
and to the `[heap test device]` capability line, and M13c (#405) adds `depthBounds=` to the `[device]`
optional-raster line and `; sample locations: on/off` to its tail:

```text
[test device] AMD Radeon Graphics (RADV REMBRANDT) (Vulkan 1.4.363, driver=radv Mesa 26.3.1 - kisak-mesa PPA, loader=1.4.363) - validation: layer=enabled, messenger=installed, heap: descriptorHeap=supported (not enabled), shaderStorageBufferArrayNonUniformIndexing=not enabled, optional-raster: depthClamp=on, fillModeNonSolid=on, sampleRateShading=on, independentBlend=on, logicOp=on, dualSrcBlend=on, depthBiasClamp=on, depthResolveModes=0x2f, stencilResolveModes=0x2d, independentResolve=1, independentResolveNone=1, maintenance10=enabled, mesh: meshShader=supported (not enabled), taskShader=supported (not enabled), timestamps: validBits gfx=64 compute=64 transfer=64, period=10 ns, calibrated=supported/not-requested, shared-clock=no, graphics-family=0, families: 0[graphics+compute+transfer+sparse]x1(ts=64); 1[compute+transfer+sparse]x4(ts=64); 2[sparse]x1(ts=0); compute=1 (dedicated compute family, COMPUTE segments run on it); transfer=1/queue1 mode=non-graphics-queue (async transfer queue, COPY runs on it)
[test device] AMD Radeon Graphics (RADV REMBRANDT) feature tiers: meshShader=supported/not-enabled, taskShader=supported/not-enabled, accelerationStructure=supported/not-enabled, rayQuery=supported/not-enabled, rayTracingPipeline=supported/not-enabled, storageBuffer16BitAccess=supported+enabled, uniformAndStorageBuffer16BitAccess=supported+enabled, shaderFloat16=supported+enabled, shaderInt16=supported+enabled, shaderInt8=supported+enabled, storageBuffer8BitAccess=supported+enabled, uniformAndStorageBuffer8BitAccess=supported+enabled, shaderIntegerDotProduct=supported+enabled, shaderBufferInt64Atomics=supported+enabled, shaderSharedInt64Atomics=supported+enabled, cooperativeMatrix=unsupported, vertexInputDynamicState=supported/not-enabled
[device] AMD Radeon Graphics (RADV REMBRANDT): optional raster: depthClamp=on, fillModeNonSolid=on, sampleRateShading=on, independentBlend=on, logicOp=on, dualSrcBlend=on, depthBiasClamp=on; depth/stencil resolve: depthModes=0x2f stencilModes=0x2d independentResolve=1 independentResolveNone=1
[heap test device] AMD Radeon Graphics (RADV REMBRANDT) (Vulkan 1.4.363, driver=radv Mesa 26.3.1 - kisak-mesa PPA) - validation: layer enabled, messenger=installed; heap: descriptorHeap=supported (enabled), shaderStorageBufferArrayNonUniformIndexing=supported (enabled); mesh: VK_EXT_mesh_shader=supported (enabled), taskShader=supported (not enabled), vertexInputDynamicState=supported (enabled), maxMeshOutputVertices=256, maxMeshOutputPrimitives=256; limits: maxStorageBufferRange=4294967295, maxUniformBufferRange=4294967295, maxPushDataSize=256; maintenance10=enabled; families: 0[graphics+compute+transfer+sparse]x1(ts=64); 1[compute+transfer+sparse]x4(ts=64); 2[sparse]x1(ts=0); compute=1 (dedicated compute family, COMPUTE segments run on it); transfer=1/queue1 mode=non-graphics-queue (async transfer queue, COPY runs on it)
[heap test device] AMD Radeon Graphics (RADV REMBRANDT) feature tiers: meshShader=supported+enabled, taskShader=supported/not-enabled, accelerationStructure=supported/not-enabled, rayQuery=supported/not-enabled, rayTracingPipeline=supported/not-enabled, storageBuffer16BitAccess=supported+enabled, uniformAndStorageBuffer16BitAccess=supported+enabled, shaderFloat16=supported+enabled, shaderInt16=supported+enabled, shaderInt8=supported+enabled, storageBuffer8BitAccess=supported+enabled, uniformAndStorageBuffer8BitAccess=supported+enabled, shaderIntegerDotProduct=supported+enabled, shaderBufferInt64Atomics=supported+enabled, shaderSharedInt64Atomics=supported+enabled, cooperativeMatrix=unsupported, vertexInputDynamicState=supported+enabled
[heap structured probe] 3 records x 61 words matched the uploaded bytes exactly (record stride 448; offsets 0/16/20/24/48/60/64/320/416/432)
```

Batch 4's RADV RDNA2 run (Mesa 26.3.3, 2026-12-30) recorded the same `[test device]`, feature-tier and
`[heap test device]` fields with `driver=radv Mesa 26.3.3 - kisak-mesa PPA`; its M13c `[device]` line
carries `optional raster: ... depthBiasClamp=on, depthBounds=on; depth/stencil resolve: depthModes=0x2f
stencilModes=0x2d independentResolve=1 independentResolveNone=1; sample locations: off`.

For RDNA3 and RDNA4 the recorded device-line fields are `AMD Radeon 740M Graphics (RADV PHOENIX2)` /
`driver=radv Mesa 26.3.1 - kisak-mesa PPA` / `loader=1.4.363` and `AMD Radeon AI PRO R9700 (RADV GFX1201)` /
`driver=radv Mesa 26.3.2 - kisak-mesa PPA` / `loader=1.4.363`, both with `heap: descriptorHeap=supported
(enabled)`; the full lines and the 2026-12-18 run logs are in
[#408](https://github.com/v3c70r/Muyo/issues/408) and
[DescriptorHeap-Bindless-Design.md](https://github.com/v3c70r/Muyo/blob/master/docs/DescriptorHeap-Bindless-Design.md).

**External references.** AMD Software Adrenalin 25.30.17.02, "Expanded Vulkan Extension Support":
<https://www.amd.com/en/resources/support-articles/release-notes/RN-RAD-WIN-25-30-17-02-EXPANDED-VLK-SUPPORT.html>
(compatibility list). DXVK v3.2 release notes: <https://github.com/doitsujin/dxvk/releases/tag/v3.2>
(the release notes state that it disabled `VK_EXT_descriptor_heap` on AMD's Windows driver due to reported
issues). Design decision D1 is in
[DescriptorHeap-Bindless-Design.md](https://github.com/v3c70r/Muyo/blob/master/docs/DescriptorHeap-Bindless-Design.md);
the hardware rows are tracked in [#408](https://github.com/v3c70r/Muyo/issues/408).

## Initialization

### Creating the instance

`Initialize(extensions, layers)` creates a Vulkan 1.4 instance and selects a physical device:

- Every layer and instance extension you name is checked against what the loader reports. An
  unsupported one throws `std::runtime_error` naming it.
- The loader must support Vulkan 1.4. An older loader throws with the version it does support.
- The **first enumerated physical device** is selected. The selection is pinned by name for the life
  of the process, so a re-created instance finds the same device again rather than silently moving to
  another one (#141). To run on a different device, change what the loader enumerates first, for
  example with `VK_DEVICE_SELECT` or `VK_DRIVER_FILES` (AGENTS.md section 8 has the recipes this
  repository uses).

Nothing is appended to your lists. In particular `Initialize` enables neither
`VK_LAYER_KHRONOS_validation` nor `VK_EXT_debug_utils`, and creates no messenger.

### Validation and the debug messenger

Validation is host policy (#58): `muyo_device` appends neither `VK_LAYER_KHRONOS_validation` nor
`VK_EXT_debug_utils` and creates no messenger. What the installed package provides is every piece an
opt-in needs - `GetValidationLayerName()` and `GetValidationExtensionName()` in `Debug.h`, and
`InitializeDebugMessenger()` on the device - so a package consumer copies the lines below and adds no
debug messenger of its own (#343). The in-tree `muyo_debug` target wraps the same calls as
`InitializeDeviceWithValidation(device, extensions)`; that target is development-only and is not
installed ([DebugSupport.md](DebugSupport.md)).

<!-- example: validation_package_opt_in.cpp -->
```cpp
#include <RenderDevice/Debug.h>
#include <RenderDevice/VkRenderDevice.h>

#include <algorithm>
#include <cstring>
#include <vector>

// The installed-package validation opt-in: what the development-only
// InitializeDeviceWithValidation wraps, written against installed headers.
void InitializeWithValidation(Muyo::VkRenderDevice& device, const std::vector<const char*>& instanceExtensions)
{
    std::vector<const char*> extensions = instanceExtensions;
    const char* validationExtension = Muyo::GetValidationExtensionName();
    const bool alreadyRequested = std::any_of(
        extensions.begin(), extensions.end(), [validationExtension](const char* requested)
        { return requested != nullptr && std::strcmp(requested, validationExtension) == 0; });
    if (!alreadyRequested)
    {
        extensions.push_back(validationExtension);
    }
    device.Initialize(extensions, {Muyo::GetValidationLayerName()});
    device.InitializeDebugMessenger();
}
```

The `InitializeDebugMessenger()` call installs the messenger whose callback aborts the run on a
validation `ERROR`, in every build configuration; the device does not infer it from the layer. Pass the
other instance extensions your host needs as `instanceExtensions`; the validation extension is added
unless you already named it. `HasDebugMessenger()` says whether a messenger is installed and
`GetEnabledInstanceLayers()` says what was actually enabled. The messenger is destroyed by
`Unintialize()`, or earlier by `DestroyDebugMessenger()`.

In the source tree the same headers are `"Debug.h"` and `"VkRenderDevice.h"`, and a host that adds this
repository as a subdirectory can link `muyo_debug`'s `InitializeDeviceWithValidation` instead (`muyo-llm`
does): it applies the same requests and also rejects a null device pointer.

### Creating the logical device

`CreateDevice(extensions, layers, surface, features)` enables the required features below and
**verifies** each before `vkCreateDevice`, so a device that lacks one fails here with its name rather
than later as a validation error or a crash. Seven optional core rasterization and blend features -
`depthClamp`, `fillModeNonSolid`, `sampleRateShading`, `independentBlend`, `logicOp`, `dualSrcBlend` and
`depthBiasClamp` (the last four added with M13a, #405) - plus the Vulkan 1.0 core `depthBounds` feature
(M13c, #405) are enabled when the physical device reports them; `PSODesc` declarations that need one the device
did not enable are rejected by the graph at `Build()` naming the feature, rather than reaching a
pipeline-creation VUID. Alpha-to-coverage is not in this list:
Vulkan has no `alphaToCoverage` feature bit (the core feature struct carries `alphaToOne`), so the graph
applies `PSODesc::multisampleState.alphaToCoverageEnable` without a device request. The core 1.2
depth/stencil resolve properties are queried whether or not a resolve is declared and exposed through
`GetDepthStencilResolveProperties()`; depth/stencil resolve also has no feature bit to enable.

`VK_EXT_vertex_input_dynamic_state` (M13b, #405) is an optional extension for dynamic vertex input state.
Requesting it verifies and enables its `vertexInputDynamicState` feature and resolves
`vkCmdSetVertexInputEXT`; the feature is queried at device creation whether or not the extension is
requested, so a capability report states the supported-but-not-enabled case. A `PSODesc` that lists
`DynamicState::VERTEX_INPUT` on a device that did not enable it is rejected at `Build()` naming the state
and the extension, and the extension is not enabled on the caller's behalf.

`VK_EXT_sample_locations` (M13c, #405) is an optional extension with no feature bit: requesting it is the
enablement and there is no feature struct to append. Its capabilities are queried whether or not it was
requested - `GetSampleLocationProperties()` returns the `VkPhysicalDeviceSampleLocationsPropertiesEXT` and
`GetMaxSampleLocationGridSize()` the per-sample-count maximum grid from
`vkGetPhysicalDeviceMultisamplePropertiesEXT` - and `IsSampleLocationsSupported()` /
`IsSampleLocationsEnabled()` report the state. A `PSODesc` that declares sample locations on a device that
did not enable the extension is rejected at `Build()` naming the extension.

| Category | What is enabled | When |
| --- | --- | --- |
| Core 1.0 features | `multiDrawIndirect`, `shaderInt64`, `shaderStorageImageReadWithoutFormat`, `shaderStorageImageWriteWithoutFormat` | always |
| Core 1.0 optional raster and blend features | `depthClamp`, `fillModeNonSolid`, `sampleRateShading`, `independentBlend`, `logicOp`, `dualSrcBlend`, `depthBiasClamp` | when the physical device reports them; the graph rejects a `PSODesc` that needs an absent one |
| Core 1.2 depth/stencil resolve | `VkPhysicalDeviceDepthStencilResolveProperties` (`supportedDepthResolveModes`, `supportedStencilResolveModes`, `independentResolve`, `independentResolveNone`) | queried always; no feature bit, the graph validates a resolve pairing's modes against it |
| Vulkan 1.0 depth bounds | `depthBounds` | when the physical device reports it; `IsDepthBoundsEnabled()` reports the result (M13c, #405) |
| Sample locations | `VK_EXT_sample_locations` (no feature bit) | when you request the extension; capabilities are always queried; the graph rejects a `PSODesc` that declares sample locations when it was not enabled |
| Vulkan 1.1 | `multiview`, `shaderDrawParameters`, `storageBuffer16BitAccess`, `uniformAndStorageBuffer16BitAccess` | always |
| Vulkan 1.2 | `bufferDeviceAddress`, `timelineSemaphore`, `separateDepthStencilLayouts`, `runtimeDescriptorArray`, `shaderSampledImageArrayNonUniformIndexing`, `drawIndirectCount`, `scalarBlockLayout`, `shaderFloat16` | always |
| Vulkan 1.3 | `synchronization2`, `dynamicRendering`, `maintenance4` | always |
| Optional arithmetic and atomics | `shaderInt16`, `shaderInt8`, `storageBuffer8BitAccess`, `uniformAndStorageBuffer8BitAccess`, `shaderIntegerDotProduct`, `shaderBufferInt64Atomics`, `shaderSharedInt64Atomics` | each when the physical device reports it; `GetFeatureTierStatus()` records supported and enabled |
| Descriptor heap | `VK_EXT_descriptor_heap` with `descriptorHeap`, `VK_KHR_shader_untyped_pointers` with `shaderUntypedPointers` | when you request **both** extensions |
| Heap array indexing | `shaderUniformBufferArrayNonUniformIndexing`, `shaderStorageBufferArrayNonUniformIndexing`, `shaderStorageImageArrayNonUniformIndexing`, `shaderUniformTexelBufferArrayNonUniformIndexing`, `shaderStorageTexelBufferArrayNonUniformIndexing` | each when you request the heap extensions **and** the device reports it where supported; the device line records any it cannot |
| Cooperative matrix | `VK_KHR_cooperative_matrix` with `cooperativeMatrix` | when you request the extension |
| Mesh shading | `VK_EXT_mesh_shader` with `meshShader`; optional `taskShader` | when you request the extension; `taskShader` only when a `VkPhysicalDeviceMeshShaderFeaturesEXT` asks for it |
| Dynamic vertex input state | `VK_EXT_vertex_input_dynamic_state` with `vertexInputDynamicState` | when you request the extension; the graph rejects a `PSODesc` that lists `DynamicState::VERTEX_INPUT` when it was not enabled |
| Acceleration structures | `VK_KHR_acceleration_structure` with `accelerationStructure` | when you request it, with `VK_KHR_deferred_host_operations` |
| Ray query | `VK_KHR_ray_query` with `rayQuery` | when you request it, with `VK_KHR_acceleration_structure` and `VK_KHR_deferred_host_operations`; does not require the RT pipeline |
| Ray-tracing pipeline | `VK_KHR_ray_tracing_pipeline` with `rayTracingPipeline` | when you request it, with `VK_KHR_acceleration_structure` and `VK_KHR_deferred_host_operations` |
| Calibrated timestamps | `VK_KHR_calibrated_timestamps`, or `VK_EXT_calibrated_timestamps` when only that is reported; the device loads the matching `vkGetCalibratedTimestamps*` entry point and queries the calibrateable time domains | when you request one of those extensions, so `SampleCalibratedTimestamps()` and the trace's calibrated state are opt-in |

The rules a caller meets:

- **Every device extension you name must be supported.** The first unsupported one is named in the
  exception.
- **The heap extensions go together.** Requesting one without the other throws: the bindless path
  needs both features, and there is no descriptor-set fallback.
- **The device owns the feature structs it chains.** That covers `VkPhysicalDeviceFeatures2`, the promoted
  1.1/1.2/1.3 structs and their standalone aliases (`VkPhysicalDevice8BitStorageFeatures`,
  `VkPhysicalDeviceShaderFloat16Int8Features` and the rest the VUIDs `pNext-02829`/`02830`/`06532` forbid
  beside the promoted structs), and the heap, untyped-pointer and cooperative-matrix structs. Passing one
  in `features` is rejected by name. A null entry, a repeated `sType` or a struct the device owns is
  likewise refused before `vkCreateDevice`.
- **Caller feature structs are verified.** The ray-query, ray-tracing-pipeline, acceleration-structure and
  mesh structs are capability requests: the device reads them, verifies every field set to `VK_TRUE`
  against a fresh physical-device query and owns the struct it chains. A custom-border-colour feature
  struct is verified field by field and appended unchanged. A struct the verifier does not name is
  appended unchanged as before; the device links caller-owned structs through their `pNext` fields, so
  those fields are overwritten and the struct must outlive the call.
- **Ray query, the RT pipeline and acceleration structures are runtime tiers.** Requesting
  `VK_KHR_ray_query` (or `VK_KHR_ray_tracing_pipeline`) requires `VK_KHR_acceleration_structure` and
  `VK_KHR_deferred_host_operations` to be requested too; the missing dependency is named. Requesting
  `VK_KHR_acceleration_structure` requires `VK_KHR_deferred_host_operations`. Requesting an extension
  enables its primary feature; a caller feature struct is optional and only adds the optional fields it
  requests. A ray-query-only device has `rayQuery` enabled and `rayTracingPipeline` disabled; it can
  create ray-query compute pipelines without `VK_KHR_ray_tracing_pipeline` or the RT shader stage.
- **Mesh shading is opt-in at the extension level, and `taskShader` is off by default.** Requesting
  `VK_EXT_mesh_shader` enables `meshShader` on the device and queries the mesh limits into
  `GetMeshShaderProperties()`; the extension and the feature are both verified, so a device that
  exposes the extension without `meshShader` fails naming it. To also enable the optional task stage,
  pass a `VkPhysicalDeviceMeshShaderFeaturesEXT` with `taskShader = VK_TRUE` in `features`; the device
  verifies `taskShader`, owns the struct it chains, and replaces any caller-supplied one so no duplicate
  `sType` reaches `vkCreateDevice`. Passing that struct without requesting the extension throws, and
  setting `multiviewMeshShader`, `primitiveFragmentShadingRateMeshShader` or `meshShaderQueries` is
  rejected by name because this device does not enable them. The extension request enables
  `meshShader` even if the struct leaves that field false.
- **Dynamic vertex input state is opt-in at the extension level.** Requesting
  `VK_EXT_vertex_input_dynamic_state` verifies and enables its single `vertexInputDynamicState` feature and
  resolves `vkCmdSetVertexInputEXT`; `IsVertexInputDynamicStateEnabled()` reports the result. The device
  verifies the extension and feature, owns the feature struct it chains, and replaces a caller-supplied
  `VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT`; supplying that struct without requesting the
  extension is rejected by name, and leaving its field false does not disable the feature the extension
  request enables. A device that exposes the extension while reporting `vertexInputDynamicState = VK_FALSE`
  cannot enable it and says so.
- **A GLSL heap client needs one array-indexing feature for a dynamic index.** glslang emits
  `ShaderNonUniform` + `StorageBufferArrayNonUniformIndexing` for a dynamically indexed
  `layout(descriptor_heap)` storage-buffer array, so `vkCreateShaderModule` requires
  `VkPhysicalDeviceVulkan12Features::shaderStorageBufferArrayNonUniformIndexing`; the consumer cannot
  enable it because the device owns the `VkPhysicalDeviceVulkan12Features` struct. `CreateDevice`
  therefore enables the heap's array-indexing features that the device reports and prints the
  `[device]` line with how many were enabled and which were unsupported. If a device lacks the
  storage-buffer feature, a GLSL heap client is limited to constant indices and a dynamic-index module
  fails in `vkCreateShaderModule`; `IsShaderStorageBufferArrayNonUniformIndexingEnabled()` answers the
  same question to a host before it loads shaders (#336).
- <b>`layers` is ignored</b>, with a warning when it is not empty: device layers were removed in Vulkan
  1.0, and validation is an instance layer.
- **Queues.** A graphics family is required: a device without one cannot run Muyo. A present queue
  exists only when you pass a `surface`. For compute, a dedicated compute-only family is preferred
  and any compute-capable family - usually the graphics one - is the fallback; `IsComputeQueueDedicated()`
  says which happened.
- **Transfer queue (M11, #403).** A transfer-capable queue is selected **by queue flags, never by family
  index**, in this order: a transfer-only family (no graphics or compute bit; AMDVLK exposes one), then a
  second queue on a transfer-capable **non-graphics** family (RADV family 1 on RDNA2/RDNA3/RDNA4: compute
  is queue 0, transfer is queue 1), then the graphics queue as the fallback. `GetTransferQueueMode()` names
  the selected mode (`graphics-fallback`, `non-graphics-queue`, `transfer-only-family`),
  `HasAsyncTransferQueue()` is true when COPY work runs on a queue other than the graphics queue, and
  `IsTransferQueueDedicated()` is true only for a transfer-only family. All three modes are reported in
  the `[test device]` topology line together with every queue family's flags, queue count and timestamp
  bits. A non-graphics transfer queue may not copy depth/stencil image aspects unless
  `VK_KHR_maintenance10`'s `maintenance10` feature is enabled; `CreateDevice` enables it when the physical
  device reports it, and the graph otherwise schedules a depth/stencil-aspect COPY node on the graphics
  queue. `IsMaintenance10Enabled()` reports what was enabled.
- **Calibrated timestamps is request-only.** The device enables no calibrated-timestamps extension on
  your behalf; when you request one it resolves the matching entry point and reports whether the device
  and a host time domain are calibrateable through `GetTimestampCapabilities()`. A dedicated-compute
  trace reports `shared_domain=false` until a calibration sample succeeds for that execution.

`vkCreateDevice` itself failing aborts through `VK_ASSERT`.

### Asking what the device can do

The queries answer from what was recorded at creation, so they are safe to call at any time and
return "unsupported" before `CreateDevice`:

| Query | True when |
| --- | --- |
| `IsDescriptorHeapEnabled()` | the heap extensions were requested and enabled |
| `IsDescriptorHeapSupported()` | the physical device exposes them, whether or not they were requested |
| `IsShaderUntypedPointersEnabled()` / `…Supported()` | the same for untyped pointers |
| `IsShaderStorageBufferArrayNonUniformIndexingEnabled()` | the heap path enabled the storage-buffer array-indexing feature GLSL dynamic heap indices need; false if the device lacks it or the heap was not requested |
| `IsDepthClampEnabled()` / `IsFillModeNonSolidEnabled()` / `IsSampleRateShadingEnabled()` / `IsIndependentBlendEnabled()` / `IsLogicOpEnabled()` / `IsDualSrcBlendEnabled()` / `IsDepthBiasClampEnabled()` | the physical device reported the optional rasterization/blend feature at creation and `CreateDevice` enabled it |
| `IsDepthBoundsEnabled()` | the physical device reported the Vulkan 1.0 core `depthBounds` feature at creation and `CreateDevice` enabled it (M13c, #405) |
| `GetDepthStencilResolveProperties()` | not a predicate: returns the queried `supportedDepthResolveModes`, `supportedStencilResolveModes`, `independentResolve` and `independentResolveNone` (zeroed before `CreateDevice`); the graph uses it to accept or reject a depth/stencil resolve mode by name |
| `IsMeshShaderSupported()` / `IsMeshShaderEnabled()` | the device exposes `VK_EXT_mesh_shader` with `meshShader` / the extension was requested and the feature enabled |
| `IsTaskShaderSupported()` / `IsTaskShaderEnabled()` | the device reports `taskShader` / a caller feature struct requested it and `CreateDevice` enabled it (off by default) |
| `IsVertexInputDynamicStateSupported()` / `IsVertexInputDynamicStateEnabled()` | the device exposes `VK_EXT_vertex_input_dynamic_state` with `vertexInputDynamicState` / the extension was requested and the feature enabled |
| `IsSampleLocationsSupported()` / `IsSampleLocationsEnabled()` | the device exposes `VK_EXT_sample_locations` / the extension was requested and enabled (M13c, #405) |
| `GetSampleLocationProperties()` / `GetMaxSampleLocationGridSize()` | not predicates: the queried `VkPhysicalDeviceSampleLocationsPropertiesEXT` / the per-sample-count maximum grid from `vkGetPhysicalDeviceMultisamplePropertiesEXT` (zeroed before `CreateDevice`) |
| `IsCustomBorderColorEnabled()` / `GetMaxCustomBorderColorSamplers()` | `CreateDevice` enabled `VK_EXT_custom_border_color`'s `customBorderColors` feature (#385) / the device's `maxCustomBorderColorSamplers` limit |
| `IsCooperativeMatrixSupported()` | the device exposes `VK_KHR_cooperative_matrix` and the feature that gates it |
| `IsRayQuerySupported()` / `IsRayQueryEnabled()` | the physical device exposes `VK_KHR_ray_query` with its acceleration-structure dependencies and reports `rayQuery` / the extension was requested and the feature enabled |
| `IsRayTracingPipelineSupported()` / `IsRayTracingPipelineEnabled()` | the physical device exposes `VK_KHR_ray_tracing_pipeline` with its dependencies and reports `rayTracingPipeline` / the extension was requested and the feature enabled |
| `IsAccelerationStructureSupported()` / `IsAccelerationStructureEnabled()` | the physical device exposes `VK_KHR_acceleration_structure` with deferred host operations and reports `accelerationStructure` / the extension was requested and the feature enabled |
| `IsRayTracingSupported()` | the runtime RT-pipeline support answer; it no longer reflects a compile-time `FEATURE_RAY_TRACING` build flag |
| `GetFeatureTierStatus(tier)` | not a predicate: returns `{bSupported, bEnabled}` for the optional feature tier |
| `IsComputeQueueDedicated()` | a compute-capable family exists and differs from the graphics family |
| `GetTransferQueueMode()` | not a predicate: returns `GraphicsFallback`, `NonGraphicsQueue` or `TransferOnlyFamily` |
| `HasAsyncTransferQueue()` | the selected transfer queue is a queue other than the graphics queue (modes 2 and 3 above) |
| `IsTransferQueueDedicated()` | the transfer queue is on a transfer-only family (mode 3); false on RADV family 1, which is compute+transfer |
| `GetQueueFamilyTopology()` | not a predicate: every queue family with index, flags, queue count and `timestampValidBits` |
| `IsMaintenance10Enabled()` | `CreateDevice` enabled `VK_KHR_maintenance10`'s `maintenance10` feature, needed for depth/stencil aspect copies on a non-graphics transfer queue |
| `GetTimestampCapabilities()` | not a predicate: returns `validBitsGraphics`, `validBitsCompute`, `periodNs`, `bTimestampComputeAndGraphics`, `bCalibratedTimestampsSupported` / `bCalibratedTimestampsEnabled` and `bSharedClockDomain` |
| `GetTimestampCapabilities()` (transfer fields) | returns `validBitsTransfer` for the selected transfer family as well as `validBitsGraphics`/`validBitsCompute`; a transfer-only family reports 0 because query-pool commands need a graphics, compute, video or optical-flow queue; `bSharedClockDomain` is true only when every lane is on one family or calibrated timestamps is enabled |

`GetDescriptorHeapProperties()` returns the heap sizes and limits, and `GetDescriptorSize(type)` the
implementation's host write size for a descriptor type.
`IsCustomBorderColorEnabled()` and `GetMaxCustomBorderColorSamplers()` report what `CreateDevice`
enabled for `VK_EXT_custom_border_color` and the device's custom-border sampler limit; the
descriptor-heap sampler path guards custom-border registration on the former, because the loader
resolves `vkRegisterCustomBorderColorEXT` once `VK_EXT_descriptor_heap` is enabled even when the
extension stays off (#385). The positive device case passes on llvmpipe and on RADV REMBRANDT
(Mesa 26.3.3); on RADV a second `vkRegisterCustomBorderColorEXT` call with `requestIndex=VK_TRUE`
returns `VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS` (-1000257000), so repeated custom-border registration
is tracked in #437. `GetCooperativeMatrixProperties()` returns
the matrix shapes the device can compute, but only when you requested the extension: enumerating them
dereferences a driver entry that some driver and validation-layer combinations leave null (#72).
`GetMeshShaderProperties()` returns the mesh-shader limits - `maxMeshOutputVertices`,
`maxMeshOutputPrimitives`, `maxMeshOutputMemorySize`, workgroup maxima and so on - or a zeroed struct
when the extension is unavailable. Read limits from there rather than assuming a profile.
`SampleCalibratedTimestamps(sample)` reads the GPU and a host clock together when calibrated timestamps
is enabled; `GetTimestampCapabilities()` and `SampleCalibratedTimestamps()` are described under
"Timestamp queries" below.

### Feature tiers

The device reports its optional features as a fixed set of tiers, independent of the build configuration.
`FeatureTier` names them and `GetFeatureTierStatus()` answers `{bSupported, bEnabled}`:

| Tier | Vulkan feature | Summary |
| --- | --- | --- |
| `MeshShader` / `TaskShader` | `meshShader` / `taskShader` | `VK_EXT_mesh_shader`; task is optional and off by default |
| `AccelerationStructure` | `accelerationStructure` | `VK_KHR_acceleration_structure`; the dependency of both ray tracing tiers |
| `RayQuery` | `rayQuery` | `VK_KHR_ray_query`; compute or graphics ray queries, independent of the RT pipeline |
| `RayTracingPipeline` | `rayTracingPipeline` | `VK_KHR_ray_tracing_pipeline`; trace pipelines and the RT shader stage |
| `StorageBuffer16BitAccess`, `UniformAndStorageBuffer16BitAccess` | same names | the required 16-bit storage floor |
| `Float16Arithmetic` | `shaderFloat16` | the required F16 arithmetic floor |
| `Int16` | `shaderInt16` | optional, enabled when supported |
| `Int8`, `StorageBuffer8BitAccess`, `UniformAndStorageBuffer8BitAccess` | same names | optional 8-bit arithmetic and storage tiers (M8) |
| `IntegerDotProduct` | `shaderIntegerDotProduct` | optional integer dot product (M8) |
| `BufferInt64Atomics`, `SharedInt64Atomics` | `shaderBufferInt64Atomics`, `shaderSharedInt64Atomics` | optional 64-bit atomics |
| `CooperativeMatrix` | `cooperativeMatrix` | `VK_KHR_cooperative_matrix`; property enumeration stays lazy (#72) |
| `VertexInputDynamicState` | `vertexInputDynamicState` | `VK_EXT_vertex_input_dynamic_state`; extension-gated, enabled only when requested (M13b) |

`FeatureTierName(tier)` returns the Vulkan feature name and `FindFeatureTier(name)` maps a name back, which is
how the graph matches a shader's reflected `requiredFeatures` to the device's answers. Every `CreateDevice`
prints a `[device] <name>: feature tiers: ...` line with all tiers, and the test fixtures print the same
report on their `[test device]`/`[heap test device]` lines. A tier whose extension or feature the physical
device does not report is `unsupported`, not an error; a device that does not enable a tier still creates
normally. `VertexInputDynamicState` is the one tier that is not a shader capability: it reports the
`PSODesc` dynamic vertex-input state's optional extension, and `FindFeatureTier("vertexInputDynamicState")`
round-trips it like the others. Compute-shader derivatives and image-int64 atomics are extension-gated and
are not part of this tier set yet; the 64-bit buffer and shared atomic bits are.

`Device8BitDotTierTests.cpp` covers the four M8 (#80) tiers end to end. Embedded `glslc`-compiled kernels
(`Storage8Words` and `DotProductWords` in `src/tests/DeviceTestShaders.h`, both `spirv-val` clean) are created
and dispatched through compute pipelines and their bytes/words checked against CPU references: an int8
storage/uniform/arithmetic kernel for `shaderInt8` + `storageBuffer8BitAccess` +
`uniformAndStorageBuffer8BitAccess`, and a DP4a (`OpSDot`/`OpUDot` packed 4x8-bit) kernel for
`shaderIntegerDotProduct`; each case skips loudly when the device reports one of its tiers unsupported. The
`VK_LAYER_KHRONOS_profiles` case uses the checked-in `src/tests/profiles/VP_MUYO_no_8bit_dot.json`:
`VP_MUYO_no_8bit_dot` reports the four features false, the device still creates and is usable with every other
tier at its native answer, and the graph rejects both kernels at `AddNode()` naming the node, shader and
missing feature; `VP_MUYO_no_dot_product` disables only `shaderIntegerDotProduct`, keeping the three 8-bit
tiers enabled. The profiles case skips loudly when the layer or profile file is unavailable, and no shader
toolchain is needed at build or test time.

Because a configuration error throws, a host can try the capable device and fall back:

<!-- example: device_create_fallback.cpp -->
```cpp
#include <iostream>
#include <stdexcept>
#include "VkRenderDevice.h"

// Returns true when the descriptor-heap path is available on this device.
bool CreateHeapOrCoreDevice(Muyo::VkRenderDevice& device)
{
    try
    {
        device.CreateDevice({VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME, VK_KHR_SHADER_UNTYPED_POINTERS_EXTENSION_NAME},
                            {}, nullptr, {});
        return true;
    }
    catch (const std::exception& error)
    {
        // A declaration or configuration error throws a standard exception; the process stays alive.
        std::cerr << "No descriptor heap on this device (" << error.what() << "); using core Vulkan 1.4.\n";
        device.CreateDevice({}, {});
        return false;
    }
}
```

### Tearing down

`DestroyDevice()` waits for the device to go idle and destroys it; the wait is best-effort, so a
lost device is destroyed too. Both it and `Unintialize()` are idempotent. Command buffers must be
freed, and the command pools destroyed, before `DestroyDevice()`; an allocator or heap service
allocated against the device must be shut down before it as well.

## Queues and command pools

`GetGraphicsQueue()` is always valid after `CreateDevice`. `GetComputeQueue()` is
`VK_NULL_HANDLE` when the device has no compute-capable family, and `GetPresentQueue()` when no
surface was supplied. `GetImmediateQueue()` is the queue one-shot work is submitted on; it is the
graphics queue. `GetTransferQueue()` is always valid after `CreateDevice`; it is the graphics queue
handle in the fallback mode and the selected transfer queue otherwise. The family indices are
`GetGraphicsQueueFamily()`, `GetComputeQueueFamily()` - the latter `UINT32_MAX` when there is none - and
`GetTransferQueueFamily()`, which is the graphics family in the fallback. `GetTransferQueueIndex()` is
the queue index inside that family: 1 for RADV family 1 (queue 0 is compute), 0 for a transfer-only family
or the fallback.

`CreateCommandPools()` creates the pools the allocation helpers use:

| Helper | Pool | Lifetime it is meant for |
| --- | --- | --- |
| `AllocateStaticPrimaryCommandbuffer()` | main | resources that live for the process |
| `AllocateReusablePrimaryCommandbuffer()` | per-frame | a frame's or a tick's work |
| `AllocateComputeCommandBuffer()` | compute (only with a compute family) | work submitted to the compute queue |
| `AllocateImmediateCommandBuffer()` | transient | the one-shot buffer `ExecuteImmediateCommand` uses |
| `AllocateTransferCommandBuffer()` | transfer | work submitted to the selected transfer queue |

Each returns a **primary** command buffer that is not yet recording, and each has a `Free…` partner
that takes the handle by reference and must be called before `DestroyCommandPools()`. Every `Free*`
in the device layer and the graph allocator follows one rule: it takes its caller-owned handles by
non-const reference and leaves them null on return. The command-buffer frees and `FreeAliasingBlock`
ignore a null handle, and `FreeBuffer`/`FreeImage` accept a null allocation for an unbound resource. A
freed handle can therefore be checked instead of reused. Allocation failure aborts through `VK_ASSERT`.

<!-- example: record_submit_free.cpp -->
```cpp
#include <vector>
#include "VkRenderDevice.h"

// Records one dispatch and waits for it to finish.
void DispatchOnce(Muyo::VkRenderDevice& device, VkPipeline computePipeline)
{
    VkCommandBuffer cmd = device.AllocateReusablePrimaryCommandbuffer();  // the Free… call takes it by reference

    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    Muyo::VK_ASSERT(vkBeginCommandBuffer(cmd, &beginInfo));
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, computePipeline);
    vkCmdDispatch(cmd, 1, 1, 1);
    Muyo::VK_ASSERT(vkEndCommandBuffer(cmd));

    std::vector<VkCommandBuffer> buffers{cmd};
    device.SubmitCommandBuffersAndWait(buffers);
    device.FreeReusablePrimaryCommandbuffer(cmd);
}
```

For setup and teardown work there is a one-call form. `ExecuteImmediateCommand` allocates a
one-shot buffer, begins it, calls you with it, ends it, submits it on the immediate queue, waits for
the queue, and frees the buffer. It blocks by design, so it is for initialisation, not for a frame:

<!-- example: immediate_layout_transition.cpp -->
```cpp
#include "VkRenderDevice.h"

// Moves a freshly created image into its transfer destination layout, and returns when that has run.
void PrepareForUpload(Muyo::VkRenderDevice& device, VkImage image)
{
    device.ExecuteImmediateCommand([&device, image](VkCommandBuffer cmd) {
        // Do not begin or end the buffer: the helper owns both.
        device.TransitImageLayout(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    });
}
```

## Submitting work

- `SubmitCommandBuffers(buffers, queue, waitSemaphores, signalSemaphores, stageFlags, fence)` is the
  general form, through `vkQueueSubmit2`. It takes **binary** semaphores; one wait stage per wait
  semaphore, falling back to `VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT`; and an optional fence. You own
  every handle.
- `SubmitCommandBuffersAndWait(buffers)` submits on the graphics queue and waits for it to go idle.
- Timeline semaphores - completion as a value on a per-queue timeline, which is what lets executions
  chain - are how the render graph synchronises. A host that wants them uses
  `RenderGraphExecuteInfo` (see [RenderGraph.md](RenderGraph.md)) or `vkQueueSubmit2` itself.

Both abort through `VK_ASSERT` if the submission fails.

## Transfer queue and async upload/readback

Vulkan exposes uploads as transfer commands on a queue, and M11 gives the device a transfer-capable queue
to put them on without hard-coding a topology. The selected mode is reported rather than implied:

| Mode | Selected by | RADV RDNA2/RDNA3/RDNA4 | llvmpipe | AMDVLK |
| --- | --- | --- | --- | --- |
| `TransferOnlyFamily` | a family with `VK_QUEUE_TRANSFER_BIT` and neither graphics nor compute | not present | not present | family 2, queue 0 |
| `NonGraphicsQueue` | a second queue (index 1) on a transfer-capable family without graphics | family 1, queue 1 (family 1 also hosts compute at queue 0) | not present | not first (transfer-only wins) |
| `GraphicsFallback` | neither of the above | not used | single family 0, queue 0 | not used |

On the RADV rows the transfer queue and the compute queue share family 1 but are two different queues,
so they have **no implicit execution order**. A resource used by an async compute segment and then by a
COPY segment stays in one family (no ownership release/acquire) but the executor emits a timeline wait on
the producer segment (`RenderGraphQueueDependency`); a resource crossing between the graphics family and
the transfer family gets the release/acquire hand-over and a timeline wait (`RenderGraphQueueTransfer`).
The two are separate entries in the plan, so a same-family wait is never mistaken for an ownership
transfer.

A transfer-only family cannot execute query-pool commands
(`VUID-vkCmdResetQueryPool-commandBuffer-cmdpool`), so `TimestampCapabilities::validBitsTransfer` is 0 there
even when the family advertises timestamp bits: the graph records no queries on that lane and its intervals
stay invalid rather than zero. Compute+transfer (RADV family 1) and graphics-fallback lanes are timed
normally and report `validBitsTransfer` alongside the graphics and compute bits.

Uploads and readbacks use the graph's COPY node path: a `QueueType::COPY` node records `vkCmdCopyBuffer`,
`vkCmdCopyImageToBuffer` or its inverse on the selected transfer queue, the graph supplies the layout,
ownership and hazard barriers, and `Execute(RenderGraphExecuteInfo)` submits without waiting so the caller
can continue and wait on its own timeline or fence. That is the non-stalling steady-state path: it never
calls `vkQueueWaitIdle`. The graph's `SetData` on an `IGraphBuffer` remains a setup-time helper (it records
a staging copy through `ExecuteImmediateCommand`, which waits), and a streaming caller should stage through
a COPY node instead. `docs/RenderGraph.md`, "Transfer queue, async upload and readback", has the graph-side
contract, including cross-execution ownership and the maintenance10 depth/stencil fallback; the renderer's
streaming integration is a follow-up.

## Memory

`VkMemoryAllocator` wraps VMA. `Initalize(device)` creates the allocator for a device and, when the
logical device enabled the matching tier, its shader-binding-table and acceleration-structure pools: the
SBT pool only when `IsRayTracingPipelineEnabled()`, because its buffer usage requires
`VK_KHR_ray_tracing_pipeline`, and the BVH pool only when `IsAccelerationStructureEnabled()`, because its
usage requires `VK_KHR_acceleration_structure`. On a non-RT device in an RT build, or a ray-query-only
device without the RT pipeline, the allocator therefore issues only always-legal allocations and is
validation-clean (#287); the build configuration no longer decides. Asking `AllocateBuffer` for a
`PoolType` whose pool was not created throws naming the pool and the capability it needs. Every allocation
aborts on failure - an out-of-memory is a hard stop rather than a null handle used a few lines later - and
the free functions return `void`. They follow the same rule as the command-buffer frees: `FreeBuffer`,
`FreeImage` and `FreeAliasingBlock` take their handles by non-const reference and leave them null on
return; a null block is ignored. The graph allocator's `FreeBuffer` and `FreeAliasingBlock` do the same.

<!-- example: staging_buffer.cpp -->
```cpp
#include <cstddef>
#include <cstring>
#include <string>
#include "VkMemoryAllocator.h"

struct StagingBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;  // Free both together with memory.FreeBuffer().
};

// Creates a host-visible buffer holding a copy of the given bytes, ready to be copied from on the GPU.
StagingBuffer CreateStagingBuffer(Muyo::VkMemoryAllocator& memory, const void* data, size_t size, const std::string& name)
{
    StagingBuffer staging;
    memory.AllocateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU, staging.buffer,
                          staging.allocation, name);

    void* mapped = nullptr;
    memory.MapBuffer(staging.allocation, &mapped);
    std::memcpy(mapped, data, size);
    memory.UnmapBuffer(staging.allocation);
    return staging;
}
```

`PoolType` selects the SBT or BVH pool for the allocations that need their alignment;
`AllocateImage` is the image counterpart of `AllocateBuffer`. The caller constructs and owns the
allocator: there is no process-wide instance. `VkMemoryAllocator` takes its device in `Initalize` and must
outlive every resource and graph allocator that uses it.

### Aliasing: several resources, one block

Two resources whose live ranges never overlap can share their bytes. VMA's usual helpers pick the
offset for you, which is exactly what aliasing cannot have, so this is the manual recipe, in this
order: **create unbound, query, plan, bind**.

<!-- example: aliasing_block.cpp -->
```cpp
#include <algorithm>
#include "VkMemoryAllocator.h"

// Binds two buffers whose uses never overlap in time to the same bytes, at the same offset.
void AliasTwoBuffers(Muyo::VkMemoryAllocator& memory, VkDeviceSize size, VkBufferUsageFlags usage)
{
    VkBuffer first = VK_NULL_HANDLE;
    VkBuffer second = VK_NULL_HANDLE;
    memory.CreateUnboundBuffer(size, usage, first);
    memory.CreateUnboundBuffer(size, usage, second);

    const VkMemoryRequirements firstRequirements = memory.QueryBufferRequirements(first);
    const VkMemoryRequirements secondRequirements = memory.QueryBufferRequirements(second);
    VkMemoryRequirements combined{};
    combined.size = std::max(firstRequirements.size, secondRequirements.size);  // both live at offset 0
    combined.alignment = std::max(firstRequirements.alignment, secondRequirements.alignment);
    combined.memoryTypeBits = firstRequirements.memoryTypeBits & secondRequirements.memoryTypeBits;

    VmaAllocation block = memory.AllocateAliasingBlock(combined, VMA_MEMORY_USAGE_GPU_ONLY);
    memory.BindBufferToBlock(first, block, 0);
    memory.BindBufferToBlock(second, block, 0);

    // ... finish every use of first before the first use of second ...

    // Every resource bound to the block is destroyed first; an unbound buffer is freed with a null
    // allocation, which destroys the buffer and frees nothing.
    VmaAllocation nullAllocation = VK_NULL_HANDLE;
    memory.FreeBuffer(first, nullAllocation);
    memory.FreeBuffer(second, nullAllocation);
    memory.FreeAliasingBlock(block);
}
```

An image follows the same steps with `CreateUnboundImage` and `BindImageToBlock`, and its **view is
created only after it is bound** - a view of an image with no memory is a validation error. The
render graph does all of this for graph-owned transients; [RenderGraph.md](RenderGraph.md),
"Declaring a transfer", explains what it decides and what it reports.

## Barriers and image layouts

`TransitImageLayout(cmd, image, oldLayout, newLayout, mips, layers)` records one layout transition
for the layout pairs it knows, with the access masks and stages derived from the pair. Pass
`VK_NULL_HANDLE` as the command buffer to submit it on the immediate queue and wait. A pair it does
not implement throws `std::invalid_argument`; `ResourceBarrier.h` has the table.

`ImageResourceBarrier` is the same transition as an object, for anything that needs to hold one:
build it and hand it to `AddResourceBarrier(cmd, barrier)`. `EnabledPipelineStages()` is the mask of
stages the device's feature chain makes legal; a barrier that names a stage whose feature is off is
a validation error, which is why the graph filters its masks through it.

## Timestamp queries

`QueryPool.h` provides the timestamp half of the query API. `TimestampQueryPool` owns one
`VkQueryPool` of `VK_QUERY_TYPE_TIMESTAMP` queries:

- `Reset(commandBuffer)` or `Reset(commandBuffer, firstQuery, queryCount)` records
  `vkCmdResetQueryPool`; it must be recorded **outside** a render pass instance and after the previous
  submission that wrote the range has completed and been read. The full-pool overload is the safe
  default; the range overload lets disjoint ranges of one pool be reset by different segments.
- `WriteTimestamp(commandBuffer, query, stage)` records `vkCmdWriteTimestamp2`. `stage` is exactly one
  `VkPipelineStageFlagBits2` bit valid for the queue family; `VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT` and
  `VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT` bracket a range. The query must be unavailable (reset since
  its previous write).
- `Read(results)` passes `VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT` and **no**
  `VK_QUERY_RESULT_WAIT_BIT`. Each `TimestampQueryResult` carries `ticks` and `bAvailable`; the call
  returns true only when every requested query was available. Queries must be reset at least once
  before a read, and the read is meant for after the submission completed. Some drivers (lavapipe, for
  example) serialise a query read with pending queue work even without `WAIT_BIT`, which is why a
  steady-state timing loop reads only after the execution's timeline completed.

`GetTimestampCapabilities()` reports what the device can do: the graphics and compute families'
`timestampValidBits` (0 means that lane cannot be timed), `timestampPeriod` as `periodNs`, the
`timestampComputeAndGraphics` limit, whether calibrated timestamps is supported and enabled, and whether
the two queue families share one clock domain. `timestampComputeAndGraphics` is recorded for information
only: it states that graphics and compute queues support timestamps, not that their values are comparable
across families. Cross-family comparability in this layer requires calibrated timestamps: the caller
requests `VK_KHR_calibrated_timestamps` or `VK_EXT_calibrated_timestamps` at `CreateDevice`, and
`SampleCalibratedTimestamps(sample)` reads `VK_TIME_DOMAIN_DEVICE_KHR` and a host time domain together.
An implementation that supports calibrated timestamps uses one time domain for all its queues, so
`bSharedClockDomain` is true when the two families are the same family or calibrated timestamps is
enabled; a dedicated-compute trace still requires a successful sample before claiming its lanes are
comparable (`RenderGraph.md`, "Traces and GPU timings").

<!-- example: timestamp_query_pool.cpp -->
```cpp
#include <vector>
#include "QueryPool.h"
#include "VkRenderDevice.h"

// Records a timestamp pair around a command buffer's work and reads it once the submission completed.
bool RecordAndReadTimestampPair(Muyo::VkRenderDevice& device, VkCommandBuffer commandBuffer)
{
    Muyo::TimestampQueryPool pool(device, 2);
    pool.Reset(commandBuffer);
    pool.WriteTimestamp(commandBuffer, 0, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    // ... record the work being timed ...
    pool.WriteTimestamp(commandBuffer, 1, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);

    // Call after the submission that names the command buffer has completed.
    std::vector<Muyo::TimestampQueryResult> results(2);
    return pool.Read(results) && results[1].ticks > results[0].ticks;
}
```

## Shader reflection

`ReadSpirvFile(path)` reads a `.spv` file into words, `FetchShaderReflection(words)` reflects one
module, and `MergeShaderReflections(reflections)` combines the stages of one pipeline:

- Bindings are merged by `(set, binding)` and their stage flags are joined. Two stages that declare
  the same binding with a different type, count or name throw.
- Push-constant ranges that overlap are joined into one range covering both.
- Entry points and specialization constants are collected.
- Required feature names are unioned: the SPIR-V `OpCapability` instructions that correspond to a device
  tier (`RayQueryKHR`, `RayTracingKHR`, `MeshShadingEXT`, `Float16`, `Int8`, `StorageBuffer8BitAccess`,
  `DotProduct*`...) become the Vulkan feature names `FeatureTierName()` uses, in first-seen order.
- `bUsesAccelerationStructure` records an `OpTypeAccelerationStructureKHR` type in any merged stage. A
  shader that reads a TLAS through a heap handle or a root-data device address declares the type; the
  graph uses the flag to require an `ACCEL_STRUCTURE` READ use and the acceleration-structure tier before
  `vkCreateShaderModule` runs (M5, #399).

A module that is not SPIR-V throws from `FetchShaderReflection`.

<!-- example: reflection_push_constants.cpp -->
```cpp
#include <algorithm>
#include <filesystem>
#include "ShaderReflectionFetcher.h"

// Returns the size in bytes of the push-constant block a vertex and a fragment stage share.
uint32_t PushConstantBlockSize(const std::filesystem::path& vertexSpirv, const std::filesystem::path& fragmentSpirv)
{
    const Muyo::ShaderReflection merged = Muyo::MergeShaderReflections(
        {Muyo::FetchShaderReflection(Muyo::ReadSpirvFile(vertexSpirv)),
         Muyo::FetchShaderReflection(Muyo::ReadSpirvFile(fragmentSpirv))});

    uint32_t end = 0;
    for (const Muyo::ShaderReflection::PushConstantRange& range : merged.pushConstantRanges)
    {
        end = std::max(end, range.offset + range.size);
    }
    return end;
}
```

`ShaderReflection` also lists the input and output variables with their locations, the entry points
with the local size of a compute shader, the specialization constants with their default bytes, and
the ray-tracing payload and attribute sizes. `requiredFeatures` is what the render graph checks against
`GetFeatureTierStatus()` before `vkCreateShaderModule`: a shader that needs `rayQuery` is rejected by
name on a device that did not enable it, rather than reaching a validation error. The graph also reads
the reflection at `Build()` to derive heap indices and push-constant ranges.

## Pipelines

`PipelineStateBuilder` is a fluent builder for a graphics `VkPipeline`: each `set…` call stores one
piece of pipeline state and returns the builder. The small state builders in the same header give
the defaults - back-face culling, a clockwise front face, depth test and write enabled, one sample
per pixel, no blending. Depth bias including the constant and clamp (`RasterizationStateCIBuilder`),
sample count and sample shading (`MultisampleStateCIBuilder`), logic operations and blend constants
(`BlendStateCIBuilder`), and stencil test state including masks and reference
(`DepthStencilCIBuilder`) have setters, so a caller can configure those states without hand-building
the create infos. `setDynamicStates` is the builder's dynamic-state list: the graph enables viewport and
scissor on every pipeline, plus `VK_DYNAMIC_STATE_DEPTH_BIAS` or `VK_DYNAMIC_STATE_BLEND_CONSTANTS` when a
`PSODesc` asks for dynamic ownership; a direct caller that enables either must issue the matching
`vkCmdSetDepthBias` or `vkCmdSetBlendConstants` before drawing.

<!-- example: graphics_pipeline.cpp -->
```cpp
#include "PipelineStateBuilder.h"
#include "VkRenderDevice.h"

// Builds a full-screen triangle pipeline for dynamic rendering, with no layout: the descriptor-heap
// path passes VK_NULL_HANDLE and binds heaps instead.
VkPipeline BuildFullscreenPipeline(Muyo::VkRenderDevice& device, VkShaderModule vertex, VkShaderModule fragment,
                                   VkFormat colorFormat)
{
    // Keep the blend state builder alive until Build(): the create info it returns points into it.
    Muyo::BlendStateCIBuilder blendState;
    const VkFormat colorFormats[] = {colorFormat};  // must outlive Build() for the same reason

    Muyo::PipelineStateBuilder builder;
    builder.SetShaderModule(vertex, VK_SHADER_STAGE_VERTEX_BIT)
        .SetShaderModule(fragment, VK_SHADER_STAGE_FRAGMENT_BIT)
        .setAssembly(Muyo::InputAssemblyStateCIBuilder().setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST).Build())
        .setViewport(VkViewport{0.0F, 0.0F, 1920.0F, 1080.0F, 0.0F, 1.0F}, VkRect2D{{0, 0}, {1920, 1080}})
        .setRasterizer(Muyo::RasterizationStateCIBuilder().SetCullMode(VK_CULL_MODE_NONE).Build())
        .setMSAA(Muyo::MultisampleStateCIBuilder().Build())
        .setColorBlending(blendState.setAttachments(1, false).Build())
        .setDepthStencil(Muyo::DepthStencilCIBuilder().setDepthTestEnabled(false).Build())
        .setRenderingCreateInfo(VkPipelineRenderingCreateInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
            .colorAttachmentCount = 1,
            .pColorAttachmentFormats = colorFormats,
        })
        .setDescriptorHeap();
    return builder.Build(device.GetDevice());
}
```

What to know before the first pipeline:

- <b>`setDescriptorHeap()` is the bindless path.</b> The pipeline is created with
  `VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT` and `layout = VK_NULL_HANDLE`. Without it, the
  pipeline needs `setPipelineLayout(layout)`. Calling neither is a `std::runtime_error` from
  `Build()`, not an indeterminate layout handed to Vulkan; the builder's layout handle is
  `VK_NULL_HANDLE` until `setPipelineLayout` sets it.
- **A create-info struct is shallow.** `setColorBlending`, `setRenderingCreateInfo` and
  `setDynamicStates` copy the struct you pass, not what it points to: the blend builder, the format
  array and the dynamic-state vector must all outlive `Build()`.
- <b>`setShaderModules` takes exactly two modules.</b> It builds the vertex and fragment stages from
  `{vertex, fragment}` and throws `std::invalid_argument` for any other count rather than indexing
  the vector. `SetShaderModule` is the general form when the stage list is built one stage at a time.
- <b>`setShaderStages` pairs modules with explicit stage bits.</b> It takes one module per stage and a
  `std::span` of `VkShaderStageFlagBits`, replacing the stage list, so a mesh + fragment or task + mesh +
  fragment pipeline can be built without a vertex stage. `setShaderModules` remains the two-module
  vertex + fragment shorthand.
- <b>A mesh pipeline has no vertex input or input assembly.</b> Leave `pVertexInputState` and
  `pInputAssemblyState` unset; `Build` rejects a pipeline with a mesh or task stage that set either
  (`VkPipelineVertexInputStateCreateInfo` or `VkPipelineInputAssemblyStateCreateInfo`) rather than
  passing a create info Vulkan ignores. Dynamic viewport and scissor state are legal for both vertex and
  mesh pipelines.
- <b>`Build` needs at least one shader stage.</b> Calling it on a builder with no `SetShaderModule` or
  `setShaderModules` call throws `std::runtime_error` naming the missing stage before any Vulkan call,
  including when `setDescriptorHeap()` was called, rather than passing `stageCount = 0` to
  `vkCreateGraphicsPipelines`. A builder with stages but neither a layout nor the heap flag throws the
  layout error described above.
- <b>`Build` creates a graphics pipeline.</b> A compute pipeline is created directly with
  `vkCreateComputePipelines` (as the graph does); a ray-tracing pipeline is created with
  `RayTracingPipelineBuilder`. `PipelineStateBuilder` has no compute path.
  `RayTracingPipelineBuilder::AddShaderModule` gives raygen, miss and callable stages a general
  group and closest-hit a triangles hit group, and rejects every other stage (including any-hit and
  intersection) with `std::runtime_error` naming it, because one call cannot form a multi-stage hit
  group.

`Build(device, cache)` takes an optional `VkPipelineCache` - `PipelineCache::GetVkPipelineCache()`
from the render graph is the one to pass when you want the driver to reuse compiled state across
runs. `CreateShaderModule(device, bytes)` creates a module from SPIR-V bytes on the device you name;
`ReadSpv` reads the bytes from a file.

## The descriptor heap service

`DescriptorHeapService` is the bindless path's allocator: one resource heap and one sampler heap,
split into typed regions - images and texel buffers in the image-sized region, buffers in the
buffer-sized region, acceleration structures in their own, samplers in the sampler heap. Each region
has a **static** free list and a **ring** per in-flight execution.

| Step | Call | What it does |
| --- | --- | --- |
| Bring up | `Initialize(device)` or `Initialize(device, config)` | Creates both heaps. The device must have the heap feature enabled; `config` sizes the regions. |
| Inspect | `GetConfig()` | The capacities and in-flight count the last `Initialize` succeeded with. |
| Register | `AcquireImage`, `AcquireTexelBuffer`, `AcquireBuffer`, `AcquireAccelerationStructure`, `AcquireSampler` | Writes a descriptor into host staging and returns its `DescriptorSlot`. |
| Hand to the shader | `IndexOf(slot)` | The shader-visible index the shader indexes the heap with. Rejects a stale slot. |
| Publish | `Upload(cmd)` | Copies staging into the device-local heaps, barriers, and binds both heaps. Once per command buffer. |
| Publish again | `Bind(cmd)` | Binds the heaps without copying, after an `Upload` on the same command buffer. |
| Recycle | `Release(slot)` or `Retire(slot, timelineValue)` | Returns a static slot to its free list: now, or once the timeline passes `timelineValue`. |

A descriptor is written once, when it is acquired: the `VkImageViewCreateInfo`, the buffer's device
address and size, or the sampler create info is baked into the heap. Changing it means acquiring a
new slot. A slot whose content an in-flight execution may still read must be `Retire`d, not
`Release`d.

The default `Config` - 256 image and 256 buffer static slots, 16 acceleration-structure slots, 64
sampler slots, 32 ring slots per execution and two in-flight executions - is sized for a frame-sized
graph. A workload with more distinct descriptors, such as a large compute graph, raises the counts;
`Initialize` throws when the request exceeds the implementation's heap maxima, and rejects
`inFlightCount` 0 with the field named rather than clamping it to 1 (#352). The graph checks its own
requirement against `GetConfig()` at `Build()` and names the needed and configured counts; a direct
caller that exhausts a region or a ring gets the same two counts from the service - the region, what
would be needed, and the configured capacity (`Config::bufferSlots`, `Config::ringSlots`, ...) (#340).
`IndexOf` on a default-constructed or shut-down service throws the same
`DescriptorHeapService: not initialized` as the other entry points instead of dividing by a zero
region stride (#351). The graph's preflight counts only the descriptors the graph itself acquires; direct
host `Acquire*` calls on the same service are not in that ledger, and the service's own exhaustion error
names the region and both counts for them. A failed `Initialize` leaves the service shut down
(`IsInitialized()` false, `GetInFlightCount()` 0, `GetConfig()` default), so it can be retried.
`Config::accelerationSlots` is for direct callers of `AcquireAccelerationStructure()`: the render graph
binds acceleration structures through root data since M5 (#399) and never consumes an AS heap slot.

<!-- example: heap_direct_use.cpp -->
```cpp
#include <vector>
#include "DescriptorHeapService.h"
#include "VkRenderDevice.h"

// Registers one sampled image and records a command buffer with both heaps bound, without the graph.
uint32_t RecordWithHeap(Muyo::VkRenderDevice& device, Muyo::DescriptorHeapService& heap,
                        const VkImageViewCreateInfo& view, Muyo::DescriptorSlot& slotOut)
{
    heap.Initialize(&device);

    const Muyo::DescriptorSlot slot = heap.AcquireImage(view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    slotOut = slot;
    const uint32_t index = heap.IndexOf(slot);  // what the shader indexes the heap with

    VkCommandBuffer cmd = device.AllocateReusablePrimaryCommandbuffer();  // the Free… call takes it by reference
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    Muyo::VK_ASSERT(vkBeginCommandBuffer(cmd, &beginInfo));
    heap.Upload(cmd);  // copy the descriptor in, then bind both heaps
    // ... dispatch or draw: the shader reads the image at index ...
    Muyo::VK_ASSERT(vkEndCommandBuffer(cmd));

    std::vector<VkCommandBuffer> buffers{cmd};
    device.SubmitCommandBuffersAndWait(buffers);
    device.FreeReusablePrimaryCommandbuffer(cmd);
    return index;
}
```

The render graph drives the service for you: a node's `ResourceUse` becomes an acquired descriptor
at `Build()` or, for an imported resource, at `Execute()`, and `RenderGraphNodeContext::GetHeapIndex`
hands the index to the node. The in-flight rings exist for that second case.

`CanUseDirectAccelerationStructure()` answers whether the implementation's acceleration-structure
descriptor has the 8-byte layout Slang's `RaytracingAccelerationStructure.Handle` expects. It is a fact
for direct `DescriptorHeapService` consumers that still write an AS descriptor (the B0 probe until it
migrates); the render graph does not use that path. Since M5 (#399) the graph passes an acceleration
structure to a shader as a 64-bit device address in root data, converted with
`OpConvertUToAccelerationStructureKHR`, so it works when the implementation reports a non-8-byte AS
descriptor (RADV reports 16) and acquires no AS heap slot. The 256-byte alignment the direct descriptor
also requires is checked on the root-data path as well (`RenderGraph::kAccelerationStructureAlignment`).

## Graph resources

The render graph does not know VMA. It allocates through `RenderGraph::IGraphResourceAllocator`
(in `RenderGraph/RenderGraphResources.h`), and `muyo_device` provides the implementation:
`VkGraphResourceAllocator`, over a `VkRenderDevice` and a `VkMemoryAllocator`.

<!-- example: graph_allocator.cpp -->
```cpp
#include <memory>
#include "RenderGraph/RenderGraphResources.h"
#include "VkGraphResourceAllocator.h"
#include "VkMemoryAllocator.h"
#include "VkRenderDevice.h"

// The allocator a RenderGraphBuilder is given through RenderGraphServices::resourceAllocator. The caller
// owns the memory; it must outlive the returned allocator, which must outlive every builder that uses it.
std::unique_ptr<Muyo::RenderGraph::IGraphResourceAllocator> MakeGraphAllocator(Muyo::VkRenderDevice& device,
                                                                              Muyo::VkMemoryAllocator& memory)
{
    return std::make_unique<Muyo::VkGraphResourceAllocator>(device, memory);
}
```

`VkGraphResourceAllocator` creates its resources on the supplied `VkRenderDevice` and allocates through
the supplied `VkMemoryAllocator`; both are borrowed and must outlive it, and the allocator must outlive
every builder that uses it. Both are device-scoped, and there is no process-wide instance or factory.
Memory usage crosses the boundary as the graph-owned `GraphMemoryUsage`; `VkGraphResourceAllocator` maps
each value one-to-one to VMA's `VmaMemoryUsage`, pinned by a compile-time `static_assert` per row in
`VkGraphResourceAllocator.cpp`:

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

The mapping is mechanical, not a widening of the graph's contract: VMA's `GPU_TO_CPU` guarantees
`HOST_VISIBLE`, yet the graph still treats only `CpuToGpu` and `CpuOnly` as host-visible
(`RenderGraph.md`, "Memory usage"). Failure modes of that mapping are VMA's: a failed allocation aborts
through `VK_ASSERT`; `GpuLazilyAllocated` fails where the device has no lazily allocated memory type; and
VMA's `Auto*` modes need the resource's create info, so `CreateBuffer`, `CreateImage` and `AllocateBuffer`
accept them while `AllocateAliasingBlock` (no create info) does not. The graph therefore rejects an `Auto*`
memory usage on a transient buffer by name at `AddResource` (#381) before any allocation is attempted. VMA
also requires host-access flags to map an `Auto*` allocation, which `VkMemoryAllocator` does not set, so
declare a buffer you intend to map as `CpuToGpu` or `CpuOnly`. A consumer with its own memory manager
implements the interface and never includes this header or `vk_mem_alloc.h`.

`CreateImageView` and `DestroyImageView` on the same interface are how the graph materialises the
per-subresource attachment views it needs for a routed `imageRange` on a graph-owned image: it creates a
view for each distinct mip/layer rectangle through the injected allocator, caches it, and destroys it when
the image is torn down or the builder is released (`RenderGraph.md`, "Image subresource ranges"). An
allocator implementation must therefore support view creation as well as resource allocation.

## Extension entry points

`VkExt` holds the extension functions the device resolves - acceleration-structure and ray-tracing
commands, the descriptor-heap commands, `vkCmdPipelineBarrier2KHR`, and the mesh-task draw commands
`vkCmdDrawMeshTasksEXT`, `vkCmdDrawMeshTasksIndirectEXT` and `vkCmdDrawMeshTasksIndirectCountEXT`. The
instance-level ones are loaded at `CreateDevice` before the device exists, the device-level ones
right after it. A pointer stays null when the extension is not supported, so a caller that records
one of these commands itself checks the feature first - `IsDescriptorHeapEnabled()` for the heap
commands, `IsMeshShaderEnabled()` for the mesh draw commands. The calibrated-timestamp entry points are
resolved by `VkRenderDevice` itself when one of those extensions is requested; they are not part of
`VkExt`.

## Diagnostics and the error contract

| Failure | Behaviour | Where it is documented |
| --- | --- | --- |
| A layer, extension, feature or configuration you asked for is unavailable | throws `std::runtime_error` or `std::invalid_argument`; the process stays alive | each function's `@throws` in the reference |
| A Vulkan call returns an error | `VK_ASSERT` reports the `VkResult` and the call site, then aborts | each function's *Aborts via `VK_ASSERT`* note |
| A validation message at `ERROR` severity | the messenger's callback aborts, when the host installed one | [DebugSupport.md](DebugSupport.md) |

`FatalError(message)` is the throwing form and `FatalAbort(message)` the aborting one, for a host's
own checks; `VK_ASSERT(result)` is the form for a `VkResult`. None of the three is removed by
`NDEBUG`.

To name a Vulkan object for the validation layer and a capture tool, call the overload that takes the
owning device: `setDebugUtilsObjectName(device, instance, handle, type, name)`. There is no
singleton-resolving overload, so a process with several devices always names the object on the device that
owns it. For a timed range in a capture, `ScopedMarker` (in `muyo_debug`) opens a debug label on a queue
or a command buffer and closes it at the end of the scope:

<!-- example: scoped_marker.cpp -->
```cpp
#include "Debug.h"
#include "Debug/ScopedMarker.h"

void RecordShadowPass(Muyo::VkRenderDevice& device, VkCommandBuffer cmd, VkBuffer vertexBuffer)
{
    Muyo::setDebugUtilsObjectName(device.GetDevice(), device.GetInstance(),
                                  reinterpret_cast<uint64_t>(vertexBuffer), VK_OBJECT_TYPE_BUFFER, "Shadow vertices");

    Muyo::ScopedMarker marker(device.GetDevice(), cmd, "Shadow pass");  // closes when the scope ends
    // ... record the pass ...
}

void RecordMeshPass(Muyo::VkRenderDevice& device, VkCommandBuffer cmd)
{
    SCOPED_MARKER(device.GetDevice(), cmd, "Mesh pass");  // one-line form, usable from any namespace
    // ... record the pass ...
}
```

`SCOPED_MARKER(device, obj, "text")` is the one-line form of the same declaration. It expands to
`::Muyo::ScopedMarker(device, obj, "text")`, so it works from any namespace.

## Failure index

A configuration error is reported at the call that found it, before any GPU work, and names what
was wrong. Find the bracketed part in this table.

| Message contains | Cause | Fix |
| --- | --- | --- |
| `requested Vulkan layer is not available` / `requested Vulkan instance extension is not available` | The loader does not report a name you passed to `Initialize`. | Install the layer or SDK, or remove the name; the validation layer is `VK_LAYER_KHRONOS_validation`. |
| `Vulkan 1.4 is required` | The loader is older than 1.4. | Update the loader (`VULKAN_SDK` and `LD_LIBRARY_PATH` on the environment). |
| `no Vulkan physical device was found` | The loader enumerates no device. | Check the installed ICDs; on Linux see whether an implicit layer filters enumeration (AGENTS.md section 8). |
| `Initialize called on an initialized device` | `Initialize` ran twice. | Call `DestroyDevice()` if needed, then `Unintialize()`, first. |
| `does not support the requested extension` | A device extension you passed to `CreateDevice` is not reported by the physical device. | Remove it, or select a device that has it. |
| `must be requested together` | One of the two heap extensions was requested without the other. | Request `VK_EXT_descriptor_heap` and `VK_KHR_shader_untyped_pointers` together. |
| `owns the descriptor-heap feature structs` | The `features` chain passed a heap or untyped-pointer feature struct. | Leave those two to the device; pass only your own feature structs. |
| `a VkPhysicalDeviceMeshShaderFeaturesEXT was supplied in features, but VK_EXT_mesh_shader was not requested` | A mesh feature struct was passed without its extension. | Request `VK_EXT_mesh_shader` in the extension list, or remove the struct. |
| `only meshShader and taskShader are supported from VkPhysicalDeviceMeshShaderFeaturesEXT` | The mesh feature struct set `multiviewMeshShader`, `primitiveFragmentShadingRateMeshShader` or `meshShaderQueries`. | Clear those fields; the device enables only `meshShader` and `taskShader`. |
| `reports meshShader = VK_FALSE` / `reports taskShader = VK_FALSE` | The device exposes `VK_EXT_mesh_shader` but lacks the requested feature. | Remove the extension or the task request, or use a device that reports the feature. |
| `a VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT was supplied in features, but VK_EXT_vertex_input_dynamic_state was not requested` | A dynamic-vertex-input feature struct was passed without its extension. | Request `VK_EXT_vertex_input_dynamic_state` in the extension list, or remove the struct. |
| `exposes VK_EXT_vertex_input_dynamic_state but reports vertexInputDynamicState = VK_FALSE` | The device exposes the extension but not the feature that gates it. | Use a device that reports the feature, or do not request the extension. |
| `contains more than one VkPhysicalDeviceMeshShaderFeaturesEXT` | `features` repeated the mesh feature struct. | Pass at most one mesh feature struct. |
| `contains more than one <feature struct>` / `vpFeatures contains a null feature struct pointer` / `feature struct with sType 0` | The caller's feature list has a duplicate `sType`, a null entry, or a struct without `sType`. | Pass each feature struct once, with its `sType` set. |
| `VkRenderDevice::CreateDevice owns <feature struct>` | The `features` chain passed a struct the device owns: the promoted 1.1/1.2/1.3 structs, one of their standalone aliases, or the heap, untyped-pointer or cooperative-matrix struct. | Leave those structs to the device; pass only caller-owned or request structs. |
| `requires VK_KHR_acceleration_structure to be requested as well` / `requires VK_KHR_deferred_host_operations to be requested as well` | `VK_KHR_ray_query` or `VK_KHR_ray_tracing_pipeline` was requested without acceleration structures, or an acceleration-structure request omitted deferred host operations. | Request `VK_KHR_deferred_host_operations`, `VK_KHR_acceleration_structure` and the ray-query or RT-pipeline extension together. |
| `a VkPhysicalDeviceRayQueryFeaturesKHR was supplied in features, but VK_KHR_ray_query was not requested` (and the RT-pipeline / acceleration-structure equivalents) | A request feature struct was passed without its extension. | Request the extension in the extension list, or remove the struct. |
| `does not report VkPhysicalDeviceAccelerationStructureFeaturesKHR::<field>` (and the ray-query / RT-pipeline equivalents) | A caller feature struct set a field the physical device reports `VK_FALSE`. | Clear that field or use a device that reports it. |
| `reports rayQuery = VK_FALSE` / `reports rayTracingPipeline = VK_FALSE` / `reports accelerationStructure = VK_FALSE` | The device exposes the extension but reports the feature false. | Request a feature the device reports, or do not request that extension. |
| `PoolType::SBT was requested, but the device did not enable VK_KHR_ray_tracing_pipeline` | `VkMemoryAllocator::AllocateBuffer` asked for the SBT pool on a device without the RT pipeline tier. | Request the RT pipeline at device creation, or allocate from `PoolType::Default`. |
| `PoolType::BVH was requested, but the device did not enable VK_KHR_acceleration_structure` | `VkMemoryAllocator::AllocateBuffer` asked for the BVH pool on a device without acceleration structures. | Request `VK_KHR_acceleration_structure` at device creation, or allocate from `PoolType::Default`. |
| `a pipeline with a mesh shader stage has no vertex input or input assembly` | `PipelineStateBuilder` was given mesh stages plus `setVertexInput`/`setVertextInfo` or `setAssembly`. | Omit both for a mesh pipeline. |
| `the descriptor-heap path requires Vulkan 1.4` | The device reports an older API version. | The heap path needs 1.4; create the device without the heap extensions. |
| `Required device feature is not supported` | The device lacks a feature `CreateDevice` always enables. | Use a device that supports the required feature set. |
| `no graphics queue family was found` | The device has no graphics-capable family. | Muyo cannot run on this device. |
| `Unintialize called while a logical device exists` | Teardown out of order. | Call `DestroyDevice()` first. |
| `DescriptorHeapService: the device was not created with the descriptor heap` | `Initialize` on a device without the heap feature. | Create the device with both heap extensions. |
| `DescriptorHeapService: static <region> descriptor region exhausted: needs N slots, configured capacity is S` | More static descriptors than `Config` allows. | Raise the region's slot count to at least N, or release slots you no longer need. |
| `DescriptorHeapService: descriptor ring for the <region> region exhausted: this execution needs at least N ring slots, configured capacity is S` | More per-execution descriptors than `Config::ringSlots` allows. | Raise `ringSlots` to at least N, or reduce the per-execution acquisitions. |
| `DescriptorHeapService: not initialized` | `IndexOf` or `Release` ran before a successful `Initialize` or after `Shutdown`. | Create the heaps first; check `IsInitialized()`. |
| `DescriptorHeapService: custom-border samplers require VK_EXT_custom_border_color` | `AcquireSampler` was given `VK_BORDER_COLOR_FLOAT_CUSTOM_EXT` on a device that did not enable the extension and `customBorderColors` (resolved entry points do not imply enablement, #385). | Create the device with `VK_EXT_custom_border_color` and request `VkPhysicalDeviceCustomBorderColorFeaturesEXT::customBorderColors`, or avoid custom border colours. |
| `config.inFlightCount must be at least 1` | `Initialize` was given `Config::inFlightCount == 0`. | Pass at least one execution slot. |
| `SPIR-V Capability StorageBufferArrayNonUniformIndexing was declared, but ... shaderStorageBufferArrayNonUniformIndexing` | A GLSL heap shader with a dynamic index was loaded on a device that did not enable the feature (the device line reports it unsupported). | Use a device that exposes it, or restrict the GLSL heap client to constant indices (#336). |
| `stale descriptor slot generation` / `slot is out of region` | `IndexOf` was given a released slot, or one from another region. | Keep the `DescriptorSlot` the acquire call returned and do not reuse it after `Release`. |
| `Failed to open file` / `SPIR-V file size is not a multiple of 4` | `ReadSpirvFile` could not read a whole module. | Check the path, and that the file is a SPIR-V module. |
| `ShaderReflection: spvReflectCreateShaderModule failed` | The words are not a valid SPIR-V module. | Recompile the shader, or check that the bytes reached `FetchShaderReflection` intact. |
| `Incompatible descriptor binding across shader stages` | Two stages declare one binding with different type, count or name. | Make the stages agree, as Vulkan requires of one pipeline layout. |
| `not one of its enumerators, so it has no Vulkan mapping` | A graph enum value outside its range reached a conversion. | Set the field to a declared enumerator; never cast an integer into one. |
| `TimestampQueryPool requires a device with a logical device` | `TimestampQueryPool` was constructed before `CreateDevice`. | Call `CreateDevice` first. |
| `TimestampQueryPool needs at least one query` | `queryCount` was 0. | Pass at least one query. |
| `TimestampQueryPool::Reset needs a non-empty query range` / `... is outside the N-query pool` | The reset range is empty or exceeds the pool. | Pass a non-empty range inside `[0, queryCount)`. |
| `TimestampQueryPool::WriteTimestamp query ... is outside` | The query index is not in the pool. | Write only an index below `GetQueryCount()`. |
| `TimestampQueryPool::WriteTimestamp stage must be exactly one` | The stage mask has zero or several bits. | Pass one stage bit, such as `VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT`. |
| `TimestampQueryPool::Read needs at least one destination entry` / `... is outside the N-query pool` | The destination span is empty or exceeds the pool. | Size the span to at most `GetQueryCount() - firstQuery`. |

## Public surface

`muyo_device` has a **stated public surface**: the headers below are API, they are what the CMake
package installs under `include/RenderDevice/`, and `python3 scripts/api_docs.py --check` fails when
the install list differs from this list. Every header under `src/RenderDevice/` is public today.
When the device layer gets an internal split, an internal header leaves the list, stops being
installed, and leaves the reference.

The list is canonical in `scripts/api_docs.py` (the `RenderDevice` module of `MODULES`) and is
reproduced in the checked block below.

<!-- public-surface:begin -->
**Public headers (API, installed under `include/RenderDevice/`):**

- `Debug.h`
- `DescriptorHeapService.h`
- `PipelineStateBuilder.h`
- `QueryPool.h`
- `ResourceBarrier.h`
- `ShaderReflection.h`
- `ShaderReflectionFetcher.h`
- `VkExtFuncsLoader.h`
- `VkGraphResourceAllocator.h`
- `VkMemoryAllocator.h`
- `VkRenderDevice.h`

**Internal headers:** none. Every header under `src/RenderDevice/` is public.
<!-- public-surface:end -->

A consumer of these headers needs Vulkan, VMA and SPIRV-Reflect: `VkMemoryAllocator` and
`VkGraphResourceAllocator` speak `VmaMemoryUsage` and `VmaAllocation`, and `ShaderReflectionFetcher` uses
SPIRV-Reflect. The package makes them reachable by shipping VMA and SPIRV-Reflect with it, and
`muyo_rgConfig.cmake` finds Vulkan and exports its include directory as a PUBLIC requirement of
`Muyo::muyo_device` - so a consumer names no Vulkan include path, but the SDK headers must define
`VK_EXT_descriptor_heap` (the pinned SDK 1.4.363 does) (#73, #338). The graph's own public headers no
longer name VMA (#293).
