# Descriptor-heap probes

Compile-only probes for the `VK_EXT_descriptor_heap` design. They are not part of the CMake shader
glob or the Doxygen API reference; B0 and the review use them as the reproducible evidence behind
[`../DescriptorHeap-Bindless-Design.md`](../DescriptorHeap-Bindless-Design.md) §16.

```bash
source <vulkansdk>/setup-env.sh
./run.sh
# descriptor-heap probes: OK
```

`run.sh` compiles each probe with Slang, validates the module for Vulkan 1.4, and checks the SPIR-V
words with `spirv_check.py`. The parser is deliberate: this SDK's `spirv-dis` does not know capability
5128 (`DescriptorHeapEXT`) and aborts on some valid modules.

## What each probe proves

| Probe | Expected |
| --- | --- |
| `heap_function_local.slang` | `SPV_EXT_descriptor_heap` + `SPV_KHR_untyped_pointers`; **no** `Binding` decorations |
| `heap_texture.slang` | image/sampler/combined access from function-local handles; no `Binding` decorations |
| `root_pointer.slang` | `PhysicalStorageBuffer` root pointer + heap buffers; no `Binding` decorations |
| `heap_structured.slang` | M3 (#407) byte-exact `StructuredBuffer` probe: scalar/vector/matrix members and array-typed members at offsets 0/16/20/24/48/60/64/320/416/432, stride 448; no `Binding` decorations; `spirv_check.py` pins every member offset |
| `heap_global_negative.slang` | module-scope `.Handle()` is an ordinary parameter: `Binding` decorations, **no** heap extension |

## H1: `.Handle()` must be function-local

A module-scope declaration such as

```slang
StructuredBuffer<float> input = StructuredBuffer<float>.Handle(push.inputIndex);
```

compiles, but Slang treats it as a shader parameter. The SPIR-V carries `DescriptorSet`/`Binding`
decorations and no heap access. On a null-layout heap pipeline that is a binding against a layout that
does not exist, or a silent route through the mapping path. The same construct inside a function emits
the heap stack (`DescriptorHeapEXT`, `ResourceHeapEXT`, `OpBufferPointerEXT`,
`OpConstantSizeOfEXT`/`ArrayStrideIdEXT`).

`heap_global_negative.slang` is the control: it must contain `Binding` decorations and must not contain
`SPV_EXT_descriptor_heap`. B0's `.heap.spv` gate is the opposite: **no** `Binding` decoration in any
positive module.

## M3: byte-exact structured-buffer probe (#407)

`heap_structured.slang` is the source of the SPIR-V embedded in `src/tests/HeapStructuredProbeShaders.h`.
`HeapTestDevice` runs it through the graph's descriptor-heap path on three `ProbeRecord` elements and writes
every read word to a heap-bound output buffer; `rg_tests` compares those words with the uploaded bytes
exactly (the `[DescriptorHeap][StructuredProbe]` case). Its member offsets are pinned above so a Slang
layout change fails `run.sh` before it can be embedded. The probe covers the shapes #262 reported as corrupt
on NVIDIA (array-typed struct members) and #233 suspected (non-zero offsets).

Measured 2026-12-19: RADV RDNA2 (`qgu-z13`, Mesa 26.3.1), RADV RDNA3 (`qgu-mini-builder`, Mesa 26.3.1), RADV
RDNA4 GPU0 (`qgu-big-brain`, Mesa 26.3.2) and llvmpipe (Mesa 26.3.1) all matched all 183 words; see
[`docs/DescriptorHeap-Bindless-Design.md`](../DescriptorHeap-Bindless-Design.md) §16 for the device
lines and the NVIDIA divergence record.

## Driver-version caveat

`VK_EXT_descriptor_heap` and `shaderUntypedPointers` depend on the Mesa build behind llvmpipe. Mesa 26.2.5
exposed both in an earlier probe; a llvmpipe built with LLVM 20.1.2 exposed neither. CI's lavapipe is a
gate only when its own Mesa exposes them; record the driver, Mesa and loader versions with the result.
