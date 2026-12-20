# 無用 — the Muyo libraries

This repository builds **`muyo_rg`** (the RenderGraph) and **`muyo_device`** (the Vulkan 1.4 device
layer), plus a test-only `muyo_debug`. It is a library, not a renderer: the render pipeline, the
window/present host, the apps, the shaders and the sample assets live in
**[muyo-renderer](https://github.com/v3c70r/muyo-renderer)**, which consumes these libraries as a
submodule. The split landed in #318 (2026-11-25).

`muyo_rg` is a render graph: declarative resources and nodes, derived synchronization (Vulkan
`synchronization2` + timeline semaphores), a descriptor-heap bindless path (`VK_EXT_descriptor_heap`,
no descriptor sets or pipeline layouts), per-frame `Build()` with resource/pipeline/descriptor caches,
and transient memory planning. `muyo_device` owns device creation, the memory allocator and the
concrete resources; validation is the host's opt-in, never the library's.

## Building and testing

```sh
cmake -S . -B build
cmake --build build --target tests rg_tests
./build/tests && ./build/rg_tests        # run on a GPU; rg_tests prints [test device]
```

The Vulkan SDK must be on the environment (headers, loader, validation layer). No shader compilers are
needed: this repository ships no shaders. Two test binaries: `tests` is device-free, `rg_tests` creates
a device. Both configurations (default and `-DFEATURE_RAY_TRACING=ON`) must pass; see
[`AGENTS.md`](AGENTS.md) for the full process and verification contract. Since M4, device capabilities are
runtime queries and `FEATURE_RAY_TRACING` only tells the pre-M4 test fixtures whether to request the RT
pipeline; ray query, the RT pipeline, optional arithmetic tiers and the allocator's RT pools are runtime
choices in both configurations.

Device support is stated up front: the descriptor-heap-only graph runs on Linux/RADV (Mesa 26.1+) on
RDNA2/RDNA3/RDNA4; Windows RDNA2 is pending AMD Windows driver capability, AMDVLK is excluded by the
heap floor, NVIDIA is relaxed and non-heap/llvmpipe is correctness/validation only. See the supported
device matrix in [`docs/RenderDevice.md`](docs/RenderDevice.md), "Supported devices".

## Consuming the library

- **Submodule + `add_subdirectory`** — the way `muyo-renderer` and `muyo-llm` consume it.
- **CMake package** — `cmake --install` writes `Muyo::muyo_rg` and `Muyo::muyo_device`; a consumer can
  `find_package(muyo_rg 0.1 REQUIRED)` and link `Muyo::muyo_rg` without the source tree.

The public surface of each library is stated and standard-enforced: the module guides list it,
`scripts/api_docs.py --check` verifies it and everything [`docs/DocumentationStandard.md`](docs/DocumentationStandard.md)
requires, and the generated API reference of every module is published at <https://qgu.io/Muyo/> on
every push to `master`. The map of guides and references is [`docs/README.md`](docs/README.md).

## Key documents

| Document | Contents |
| --- | --- |
| [`AGENTS.md`](AGENTS.md) | Working agreement: branches, testing, review (including the second-machine rule). |
| [`docs/Roadmap.md`](docs/Roadmap.md) | The plan: goal, phases, gates, debt policy, risks. |
| [`docs/Muyo-Requirements.md`](docs/Muyo-Requirements.md) | Requirements and AAA gaps (M1–M13, G1–G3) Muyo must close to enable the GPU-driven renderer, with priorities and tracking issues. |
| [`docs/Muyo-Requirements-Feasibility.md`](docs/Muyo-Requirements-Feasibility.md) | Feasibility of those requirements: measured RADV RDNA2–RDNA4 rows, per-requirement verdicts and effort, decisions, evidence index. |
| [`docs/GPU-Driven-Renderer-Plan.md`](docs/GPU-Driven-Renderer-Plan.md) | Companion GPU-driven renderer plan: target hardware, phases, hardware/test matrix and gates (the consumer context for the Muyo requirements). |
| [`docs/README.md`](docs/README.md) | The documentation map: guides, API references, how to generate and check them. |
| [`docs/RenderGraph.md`](docs/RenderGraph.md) | RenderGraph concept, quick start, public surface. |
| [`docs/RenderDevice.md`](docs/RenderDevice.md) | The device layer: bring-up, memory, pipelines, the descriptor heap. |
| [`docs/DebugSupport.md`](docs/DebugSupport.md) | The development-only support target: validation, capture tools, trace view. |
| [`docs/DocumentationStandard.md`](docs/DocumentationStandard.md) | The documentation standard and how it is enforced. |
| [`docs/RenderGraph-Library-Design.md`](docs/RenderGraph-Library-Design.md) | Target architecture and recorded decisions. |
| [`docs/Consumers.md`](docs/Consumers.md) | Who consumes the library and the guarantees each relies on. |
| [`CHANGELOG.md`](CHANGELOG.md) | Consumer-visible changes, breaking entries marked. |

The GPU-driven renderer plan lives here as the companion to the Muyo requirements; the renderer's other documents (capture recipes, coding conventions) live in `muyo-renderer`.
