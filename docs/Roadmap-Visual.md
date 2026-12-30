# Roadmap: a visualized snapshot

**Snapshot:** 2026-12-30 on the Batch 4 stack (based on master `277064a`), whose pull requests
land #433/#379/#381/#382/#385/#386, M13c of #405, #197's analysis half, #392's docs move and the
roadmap/cleanup items; the stack awaits review and merge. **Adoption is complete and the library is
extracted:** this repository builds `muyo_rg`, `muyo_device` and a test-only `muyo_debug`; the
renderer (host, apps, pipeline, renderer-coupled tests, shaders, assets) lives in
[muyo-renderer](https://github.com/v3c70r/muyo-renderer). P0, P2 and P3 are closed milestones; P1, L
and Backlog remain open with **42 open Muyo issues** (P1 13, L 4, Backlog 17, and **8 carrying no
milestone** — the 2026-11-26 claim that every open Muyo issue carries a milestone no longer holds).
The board also carries **27 open muyo-renderer issues** of the 32 open in that repository — five
(#37, #51–#54) are off-board. December landed the capability batches M4–M13a/b (#398, #399, #404,
#406, #397, #144, #403, #405), and Batch 4 adds #433/#379/#381/#382/#385/#386, M13c of #405, #197's
#analysis half and #392, and files follow-ups #434/#435/#437. The B track is complete through B2.

**Authority:** phase membership is the six GitHub milestones; an issue's state is its `Status`,
`Critical path`, `Depends on` and `Debt` fields on the [project board](https://github.com/users/v3c70r/projects/3);
the reasoning is [`Roadmap.md`](Roadmap.md), and the consumer contract is [`Consumers.md`](Consumers.md).
This file holds none of that. It is a **view** plus the record of the reconciliation that produced it.
When the board moves, regenerate it - do not treat a diagram here as a commitment.

It is a separate file because `Roadmap.md` deliberately does not list phase members (its "Where the plan
lives" section); a diagram that listed them inside that document would recreate the duplication it warns
about. The view lives here so the contract there stays true.

---

## 1. Phases and gates

```mermaid
flowchart LR
    P0["P0 Frame synchronization<br/>closed · 10 done<br/>executor + timeline values"]
    P1["P1 Graph parity<br/>open · 13<br/>cost + RT + device/heap"]
    B["B descriptor heap<br/>B0–B2 ✅ · B3/B4 future<br/>inside P1"]
    P2["P2 App adoption<br/>closed · 5 done<br/>helloVulkan fully on the graph"]
    P3["P3 Deprecation<br/>closed · 1 done<br/>RenderPassManager deleted"]
    L["L Library extraction<br/>open · 4<br/>extraction done · gate #72 + #383"]
    BL["Backlog (after P3)<br/>open · 17<br/>tooling + deferred capabilities"]
    P0 --> P1 --> B --> P2 --> P3
    L -. constrains .-> P1
    P3 -. after it .-> BL
```

| Phase | Gate (from the milestone description) | State |
| --- | --- | --- |
| **P0** | Executor runs N in-flight executions; completion is per-queue timeline values; no frame boundary on the execution path. | **Met, closed.** 10 done, 0 open. |
| **P1** | The graph renders the scene validation-clean with the capabilities (transfer/clear, transients, descriptors, pipeline caching). RT is a separate gate. The cost half is #59. | **Open, 13.** Adoption is complete; the app is fully graph-driven in muyo-renderer. Remaining: #59 cost (must choose a new reference because the legacy path is gone) with its timing/analysis source #197 (In Progress; the Tracy backend and pipeline statistics remain), the RT cluster #19/#223/#238, device/heap follow-ups #222/#233/#234/#262, #376, #400, #408 (hardware rows) and #435 (depth clear/load bookkeeping follow-up). |
| **P2** | `helloVulkan` renders through the graph; `RenderPassManager` is referenced only by its own files. Capability, not completeness. | **Met, closed.** 5 done, 0 open; the manager was deleted with #51. |
| **P3** | `grep -rn "RenderPassManager" src/` is empty and `src/RenderPasses/` is gone; the diff is almost entirely deletions. | **Met, closed.** 1 done, 0 open (#51). |
| **L** | A non-renderer consumer runs against the public surface only, with no `gap` row blocking it. | **Open, 4.** The extraction itself is done (#318). Consumers.md now carries **two** `gap` rows — **#383** (migrate off the retired device globals and convenience APIs of #324) and **#72** (the cooperative-matrix property fetch that crashes on NVIDIA + VVL 1.4.363) — so the gate does not close. Since the last snapshot #80, #293, #321 and #324 closed; the milestone description still cites closed #80 (stale, R47). Remaining: #72, #283, #325, #383. |
| **Backlog** | Work the roadmap places after the first consumer adoption (complete) and P3. | **Open, 17.** None on the parity path. |

### B track inside P1

| Slice | Scope | State |
| --- | --- | --- |
| B0 (#213) | Device features, heap properties, function pointers, standalone probe, AS/RT decision | **Landed.** Same `.heap.spv` on RADV, RTX 3090 and qualifying llvmpipe; RTX 3090 RT gaps are #223/#238. The probe now lives in muyo-renderer's suite (#318). |
| B1a (#215) | `DescriptorHeapService`, typed regions, static + per-execution rings, sampler lifecycle | **Landed.** Descriptors read through push data with no descriptor set/layout/pipeline layout. |
| B1b (#216) | Graph bind: `PushData`, heap index resolver, null-layout pipelines, remove descriptor-set code | **Landed.** Graph suite green; no descriptor-set/pipeline-layout calls in `src/RenderGraph/`. |
| B2 (#217) | Per-frame build, descriptor/root rings, in-flight above 1, #17/#209/#40/#83 | **Landed** (#254). #20/#51 followed; #59 is the remaining cost item. |
| B3/B4 | Unified layouts deferred; GPU-written root optional | Deferred/optional, no work now. |

## 2. Critical path

The field has **8 open items**: P1's cost pair — #59 (Todo) and #197 (In Progress) — plus six
muyo-renderer issues (#2, #29–#32, #34) that carry `Critical path: Yes`. The renderer marks are
outside this project's scoping rule ("whose slippage moves *Muyo's* end date"); they are recorded as
a deviation in R47, not resolved here. Five closed M-batch items (#397, #398, #399, #404, #406) also
still carry the mark against the closed-clears rule (R47).

```mermaid
flowchart LR
    C59["#59 cost criterion<br/>Todo · CP Yes"]
    C197["#197 trace timings<br/>In Progress · CP Yes"]
    C197 -. data source .-> C59
    REN["renderer #2 · #29–#32 · #34<br/>CP Yes · off-scope (R47)"]
    LIB["library chain #11→#53→#58→#272→#54→#318<br/>complete ✅"]
    ADP["adoption chain #18→#57→B0–B2→#20→#51<br/>complete ✅"]
```

- **P1 closure** — `#197` is In Progress: its
  timing half (#415: timestamp query pool, per-node/segment/queue intervals, async readback)
  and analysis half (Summarise/Diff/Analyse, duration lane layout) have landed; the Tracy backend
  remains open. `#59` owns the method and still owes its harness, the dual-machine measurement and the
  tolerance. It must name a reference now that the legacy path is deleted: a frozen `e584d45` worktree
  (with the IBL/RSM confound stated) or a hand-written same-four-passes harness.
- **Renderer CP marks** — six renderer issues carry the field; the scoping rule in `Roadmap.md`
  limits the field to Muyo's end date. Recorded in R47; the board is not edited by this task.
- Everything else (RT, heap follow-ups, L track, Backlog) is `Critical path: No` or unset by the
  project's scoping rule.

## 3. Where the next work is

1. **Close P1's cost (#59).** #197's timing half (#415: timestamp query pool, per-node/segment/queue
   intervals, async readback) and analysis half (Summarise/Diff/Analyse, duration lane layout) have
   landed; the Tracy backend is the remaining follow-up. #59 still owes the harness, the dual-machine
   measurement and the tolerance; it must choose the post-adoption reference and can start against
   wall clock.
2. **The L gate (#72 and #383).** Consumers.md carries two `gap` rows: #383 (migrate off the retired
   device globals and convenience APIs of #324) and #72 (the cooperative-matrix property fetch that
   crashes on NVIDIA + VVL 1.4.363). The extraction itself is done; these are what keep L open.
3. **Library surface.** #325 (de-duplicate `src/Debug` between muyo_debug and muyo-renderer) and
   #283 (muyo-llm migrates to the graph-owned allocator of #272; the consumer still builds against
   the pre-#272 field).
4. **Rows filed since the last snapshot.** #376 (reject heap shader modules declaring an
   array-indexing capability the device did not enable), #400 (acceleration-structure ownership and
   build integration), #408 (RDNA3/RDNA4 RADV rows and RDNA4 host setup) and #434 (M13c follow-up:
   alphaToOne, dynamic sample locations and hardware rows).
5. **RT and heap follow-ups.** #19 hardening, #223 (RTX 3090 device loss), #238 (zero hits +
   teardown hang); #222 (custom-border sampler indices), #233 (NVIDIA member offsets), #234 (lazy
   builder-owned heap), #262 (NVIDIA array-member reads). These block a graph RT rebuild, not the
   deleted legacy path. muyo-renderer#18 is the Windows/RTX 3060 sibling of #223's shape;
   muyo-renderer#39 removes the NVIDIA workarounds once #262/#233 land.
6. **The In Progress set.** #197 remains In Progress for its Tracy backend, pipeline statistics and
   lane bubble overlay; #405 remains open for M13c hardware validation rows (with #434: alphaToOne,
   positive sample-location device coverage and hardware rows) and #408 (RDNA3/RDNA4 host setup).
7. **Single-item follow-ups.** #412 (move GPU-Driven-Renderer-Plan.md to muyo-renderer/docs and
   leave a pointer — the pending doc move), #402 (parallel command recording and thread-safe graph
   state), #408 (hardware rows) and #435 (depth attachment clear/load bookkeeping and its device
   coverage).
8. **Backlog and renderer.** Muyo: the 17 Backlog rows in §4 — tooling (#25/#183/#303/#314/#322/
   #332/#360/#373), device correctness (#281/#284/#290/#380), Graph API (#188, #402), and the M13c
   follow-up (#434). muyo-renderer: 32 open issues, five of them off-board (#37, #51–#54); CI (#4), asset
   migrations (#2/#33), app defects (#26/#29), textures (#30), meshlets (#31/#51/#52), benchmark
   mode (#32), GPU-driven phase 1 (#34), M-batch follow-ups (#44/#45/#46), root-data TLAS migration
   (#40), GetBackingBufferUsage (#41), capture (#15), build hygiene (#13/#22), device-line fallback
   (#5), Windows RT device loss (#18), docs (#54).

## 4. Open issues, by milestone

Muyo — 42 open. Status is the board's `Status` field; CP is `Critical path`; a dash in Milestone
means the issue carries no milestone (8 of them).

| Milestone | # | Title | Area | CP | Status |
| --- | --- | --- | --- | --- | --- |
| P1 | #19 | A7: Ray tracing hardening | Ray tracing | No | Todo |
| P1 | #59 | P1's cost criterion: measure graph overhead against a stated reference, and set a tolerance | Performance | **Yes** | Todo |
| P1 | #197 | 56 phase 2: trace timings, occupancy/bubbles, critical path, and the Tracy backend | Performance | **Yes** | In Progress |
| P1 | #222 | B1a/B1b: ring custom-border samplers must reuse a registered index or reject | Descriptors | No | Todo |
| P1 | #223 | RT descriptor-heap trace loses the RTX 3090 device at base and B1a head | Ray tracing | No | Todo |
| P1 | #233 | NVIDIA descriptor-heap Slang member reads drop non-zero struct offsets | Descriptors | No | Todo |
| P1 | #234 | B1b: create the builder-owned DescriptorHeapService lazily | Descriptors | No | Todo |
| P1 | #238 | B1b: heap RT on RTX 3090 produces no hits and hangs teardown | Ray tracing | No | Todo |
| P1 | #262 | Heap StructuredBuffer reads of array-typed struct members return garbage on NVIDIA | Descriptors | No | Todo |
| P1 | #376 | Descriptors: reject heap shader modules declaring an array-indexing capability the device did not enable, naming the feature | - | — | Todo |
| P1 | #400 | RenderGraph: acceleration-structure ownership and build integration | Ray tracing | No | Todo |
| P1 | #408 | Hardware: RDNA3/RDNA4 RADV rows and RDNA4 host setup (Mesa 26.3 + Vulkan SDK 1.4.363) | Tooling | No | Todo |
| P1 | #435 | Depth attachment clear/load bookkeeping and device coverage for READ_WRITE | Synchronization | — | Todo |
| L | #72 | vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR crashes through a NULL chassis dispatch (NVIDIA + VVL 1.4.363) | Device | No | Todo |
| L | #283 | muyo-llm: migrate to the graph-owned resource allocator (#272) | Adoption | — | Todo |
| L | #325 | debug: de-duplicate the src/Debug surface between muyo_debug and muyo-renderer | Tooling | — | Todo |
| L | #383 | muyo-llm and muyo-renderer: migrate off the retired device globals and convenience APIs (#324) | Adoption | — | Todo |
| Backlog | #25 | Tooling: -Wconversion and scan-build baselines (the -Wextra arc has landed) | Tooling | No | Todo |
| Backlog | #183 | Tooling: enforce the ThreadSanitizer report count in sanity.sh thread | Tooling | No | Todo |
| Backlog | #188 | Graph API: a plan-diagram granularity option, so a node view can show topology and its queue | Graph API | No | Todo |
| Backlog | #281 | VkMemoryAllocator::Unintialize leaves a dangling allocator despite documenting itself safe when uninitialised | Device | — | Todo |
| Backlog | #284 | VkRenderDevice capability flags keep the previous device's answers after a #157 device fallback | Device | — | Todo |
| Backlog | #290 | device: give the queue debug-marker path runtime coverage | Device | — | Todo |
| Backlog | #303 | Tooling: RenderDoc capture of the graph apps waits on VK_EXT_descriptor_heap support | Tooling | No | Todo |
| Backlog | #314 | docs workflow: deploy-pages sees 0 artifacts because build and deploy run in the same job | Tooling | — | Todo |
| Backlog | #322 | build: give each configuration its own archive output directory | Tooling | — | Todo |
| Backlog | #332 | AGENTS.md: the device-candidate query keys on a bare model number and gains a candidate with every review that names the author's machines | Tooling | — | Todo |
| Backlog | #360 | Tooling: build the first-party consumers against master continuously | - | — | Todo |
| Backlog | #373 | Tooling: docs generator orders shared-namespace members by source line | - | — | Todo |
| Backlog | #380 | device: Destroy* handle helpers still take handles by value, unlike the Free* rule | - | — | Todo |
| Backlog | #402 | RenderGraph: parallel command recording and thread-safe graph state | Graph API | No | Todo |
| Backlog | #405 | RenderGraph: complete dynamic pipeline state and generic vertex input | Graph API | No | In Progress |
| Backlog | #434 | M13c follow-up: alphaToOne, dynamic sample locations and hardware rows | Graph API | — | Todo |
| — | #334 | Graph API: post-split wording sweep — public headers still say 'engine' where the consumer is meant | Graph API | No | Todo |
| — | #354 | docs: the deferred items of the documentation standard | Tooling | — | Todo |
| — | #411 | docs: #409 review follow-ups — position_fetch KHR naming and evidence-index trim | - | — | Todo |
| — | #412 | docs: move GPU-Driven-Renderer-Plan.md to muyo-renderer/docs and leave a pointer (#409 N3) | - | — | Todo |
| — | #417 | M12b follow-up: imported per-subresource attachment views, queue/alias subresource transfers, layered rendering | - | — | Todo |
| — | #423 | M4 follow-up: derivatives/image-int64 tiers, unknown caller feature structs, profiles-driven unsupported-tier coverage | - | — | Todo |
| — | #426 | M11 follow-up: host-written cross-execution ownership, route-change handover and imported-resource ownership | - | — | Todo |
| — | #430 | M7 follow-up: per-mode resolve arithmetic coverage and case comments | - | — | Todo |

### muyo-renderer issues (no milestones; state is the Status field)

27 of the repository's 32 open issues are on the board; five (#37, #51–#54) are off-board and their
board fields are unknown.

| # | Title | CP | Board | Origin |
| --- | --- | --- | --- | --- |
| #2 | Migrate texture loading to KTX2 via libktx; convert assets with toktx (deferred from #318) | **Yes** | board | filed in renderer; deferred from #318 |
| #4 | Set up CI for muyo-renderer | — | board | filed in renderer |
| #5 | [test device] line describes only the first device creation; a mid-run physical-device fallback makes it contradict the run | — | board | filed in renderer; complements Muyo#157 |
| #13 | CMake: GLM include directory on the link line warns at every configure | — | board | filed from #10 review |
| #14 | Camera::Resize discards the new projection, so resizing never updates the aspect ratio | No | board | transferred from Muyo#186 |
| #15 | Tooling: RenderDoc capture is impossible on the Wayland GLFW build — the capture layer stops advertising VK_KHR_wayland_surface | No | board | transferred from Muyo#220 |
| #16 | helloVulkan: closing the window crashes with an Xlib BadWindow instead of exiting | No | board | transferred from Muyo#260 |
| #17 | Scene import: map the glTF KHR_lights_punctual range onto the light's attenuation range | No | board | transferred from Muyo#279 |
| #18 | Windows: the Debug+RT suite loses the device in the RT graph path on an RTX 3060 | — | board | transferred from Muyo#309; sibling of Muyo#223 |
| #19 | Camera drags ignore ImGui's mouse capture | — | board | transferred from Muyo#312 |
| #20 | App screenshots must be captured DPI-aware, or they show two thirds of the frame | — | board | transferred from Muyo#316 |
| #21 | build: unpin tinyobjloader once upstream fast_float compiles at C++20 | — | board | transferred from Muyo#323; sibling of #1 |
| #22 | build: give each configuration its own output directory (sibling of Muyo#322) | — | board | filed in renderer; sibling of Muyo#322 |
| #26 | Material::FillPbrTextureIndices(uint32_t*) copies the wrong way and writes through const | No | board | filed in renderer |
| #29 | Scene import: alpha-mask (MASK), doubleSided, TANGENT/COLOR_0, byteStride and GLB | **Yes** | board | filed in renderer |
| #30 | Textures: full mip chain, lazy upload and VRAM budgeting | **Yes** | board | filed in renderer |
| #31 | Offline meshlet compiler and package format | **Yes** | board | filed in renderer |
| #32 | Benchmark mode: camera paths, pass timings, counters and fingerprint | **Yes** | board | filed in renderer |
| #33 | Scene assets: fetch manifest for Sponza add-ons, Candles, Knight/Jungle and material lab | No | board | filed in renderer |
| #34 | Phase 1: GPU-driven geometry (culling, two-phase Hi-Z, mesh visibility buffer, debug resolve) | **Yes** | board | filed in renderer |
| #37 | Mesh package loader: hash-valid structural rejection tests (PR #36 review N1) | — | off-board | filed in renderer; PR #36 review N1 |
| #38 | tests: cover hash-valid structural rejections in the .muyomesh loader (#36 N1) | — | board | filed in renderer; PR #36 review N1 |
| #39 | Remove the flattened GBUFFER / PerViewData heap-read workarounds once NVIDIA structured-buffer reads are fixed | — | board | filed in renderer; removes the NVIDIA workarounds once #262/#233 land |
| #40 | RenderGraph RT: migrate heap AS shaders to root-data TLAS addresses and unskip RT heap cases | — | board | filed in renderer; root-data TLAS migration after #399 |
| #41 | RenderGraph AS: add GetBackingBufferUsage to AccelerationStructure wrapper (M6) | — | board | filed in renderer; M6 |
| #44 | RenderGraph M7: implement IGraphImage::GetImageSampleCount and adopt MSAA/resolve path | — | board | filed in renderer; M7 follow-up (#144 closed) |
| #45 | RenderGraph M11: async upload/readback on the transfer queue and renderer streaming ring | — | board | filed in renderer; M11 follow-up (#403 closed) |
| #46 | RenderGraph M13a/M13b: adopt complete blend/dynamic state and generic vertex input | — | board | filed in renderer; M13a/b follow-up (#405) |
| #51 | MeshletVisibility: give the dynamic-meshlet cone skip discriminating teeth | — | off-board | filed in renderer; meshlet tests |
| #52 | MeshletVisibility: test the cut-out draw-count reset across executions of one builder | — | off-board | filed in renderer; meshlet tests |
| #53 | Cut-out: per-material alpha masks, glTF MASK cutoff mapping and nearest sampling | — | off-board | filed in renderer; cut-out materials |
| #54 | docs: record the synchronization-validation recipe used by the #50 review | — | off-board | filed in renderer; docs |

## 5. Dependencies

- `#197 → #59`: #59 consumes the timings, but can start against wall clock and switch one function.
  #197's timing (#415) and analysis halves have landed and the Tracy backend remains, so what #59
  still owes is the harness, the dual-machine measurement and the tolerance.
- `#19 / #223 / #238`: the RT cluster; all block a graph RT rebuild, none blocks the raster frame.
  muyo-renderer#18 is the same device-lost shape on Windows/RTX 3060. #321 (library-side coverage
  for the six moved tests) is closed, so a library-side repro exists again; muyo-renderer#39
  removes the NVIDIA workarounds once #262/#233 land.
- `#283 ↔ #383`: both are post-#324 consumer migrations — #283 moves muyo-llm to the graph-owned
  allocator, #383 moves both consumers off the retired device globals and convenience APIs. #324
  (retire the device globals) is closed; the migrations are the remaining work.
- `#157 ↔ muyo-renderer#5`: the library pin-and-warn root cause (#157, closed) vs the renderer
  fixture's device line (#5, open); complementary, not duplicates.
- `#322 ↔ muyo-renderer#22`: the same shared-output-dir pattern in each repository's CMakeLists.
- `#412`: the pending doc move — GPU-Driven-Renderer-Plan.md to muyo-renderer/docs with a pointer;
  #411 is the #409 review follow-up on the same document trail.
- `#405`: M13a/b and M13c landed in Batch 4; the RADV RDNA2 row ran the full suite (Mesa 26.3.3), while
  the remaining follow-up is #434 (alphaToOne, dynamic sample locations, RDNA3/RDNA4 rows and positive
  device draws); muyo-renderer#46 adopts the M13a/b/M13c state.
- `#40 / #41 / #44 / #45 / #46`: renderer follow-ups whose library-side batches are closed
  (#399 root-data TLAS, M6, #144 M7, #403 M11, #405 M13a/b/M13c); #400 (AS ownership and build
  integration) sits with #399 and muyo-renderer#40.
- **Batch 4 (this stack)** closes #433, #379, #381, #382, #385, #386 and #392 on merge; #405 stays open
  for the M13c hardware rows, and its review follow-ups #434 (M13c) and #435 (depth clear/load bookkeeping
  and #433 device coverage) are filed and on the board; the RADV RDNA2 run filed #437 (repeated
  custom-border registration).
- `#402`: parallel command recording depends on thread-safe graph state — a library-side design,

## 6. Reconciliation findings (2026-11-26 post-split sync; R47–R48 from the 2026-12-30 refresh)

R37–R46 are the 2026-11-26 post-split sync pass; R47 records the deviations found when this view
was refreshed on 2026-12-30 for the Batch 4 stack, and R48 records the Batch 4 landing.

| # | Finding | Evidence | Action |
| --- | --- | --- | --- |
| R37 | The snapshot was pre-split: 26 open issues, CP 6, L described as in progress. | Milestone query: P1 9, L 2→7, Backlog 10→13; #53/#54/#58/#272/#73/#87 closed. | Regenerated: 29 open, all milestoned; CP 2; library chain marked complete. |
| R38 | Eight renderer-subject issues were filed in Muyo. | Subject code verified in muyo-renderer (Camera.h, SceneImporter.cpp, helloVulkan.cpp, WindowGLFW.h, the renderer suite, the pinned submodules). | Transferred to muyo-renderer#14–#21 with per-issue evidence comments; cross-references cleaned (warning-baseline, AGENTS §5, `TODO(#279)`→#17, renderer README, Capture.md). |
| R39 | #289 (CI runs rg_tests) and #317 (tidy project/vendored split) were already satisfied on master. | ci.yml:220/264/341; sanity.sh:176-182. | Verified mechanically and closed. |
| R40 | Four closed library-chain issues still carried `Critical path: Yes` (#53, #54, #58, #272). | Board query. | Cleared per the closed-clears rule; the field now has 2 open items. |
| R41 | 18 open issues had no milestone. | Issue list. | Assigned: L 5 (#283/#293/#321/#324/#325), Backlog 7 (#281/#284/#287/#290/#314/#322/#332); 4 transferred, 2 closed. |
| R42 | Repo description ("A Toy Vulkan Renderer"), project README ("zero production adoption") and shortDescription were pre-split. | gh repo/project view. | Rewritten: library identity, current state, CP 2. |
| R43 | L milestone description cited closed gap rows (#53) and "muyo_rg cannot link standalone"; P1 description listed closed #253/#265. | Milestone descriptions vs Consumers.md. | Rewritten; gates unchanged (L still open over #72). |
| R44 | muyo-renderer had no ruleset and qgu-reviewer no write access — approvals could not count. | rulesets/collaborators API. | Mirrored Muyo's ruleset (main: PR + review, squash only, id 28191638); invited qgu-reviewer with write (pending acceptance); tracked as renderer#12. |
| R45 | The renderer's CMakeLists repeats #322's shared-output-dir pattern, untracked; #322's shaders/CWD clause is stale for Muyo. | renderer CMakeLists:25-29; measured LNK2038 during #10 verification. | Filed muyo-renderer#22; cross-linked both. |
| R46 | Muyo README still said "useless renderer"; warning-baseline carried the departed `src/Camera.h`. | README.md; warning-baseline.txt:16. | README rewritten as the library's; baseline emptied with the history recorded. |
| R47 | 2026-12-30 refresh deviations: counts moved (46 open — P1 14 / L 4 / Backlog 18 / none 10; the "every open issue milestoned" claim retired); **8** open CP items, six of them renderer (#2, #29–#32, #34) against the Muyo-scoping rule; five closed M-batch items (#397/#398/#399/#404/#406) still carry CP marks; five renderer issues off-board (#37, #51–#54); the L milestone description still cites closed #80; Consumers.md carries two gap rows (#383, #72); #405's open remainder is M13c only (Batch 4 carries it pending merge); #197's timing (#415) and analysis halves have landed, Tracy remains open; #412 is the pending doc move; "Eight saved views" in `Roadmap.md` is unverified here. | Board and issue queries on 2026-12-30. | Recorded here; no GitHub writes in this task — board and milestone corrections are left to the owning sessions. |
| R48 | Batch 4 (as a stack of pull requests) lands #433/#379/#381/#382/#385/#386, M13c of #405, #197's analysis half and #392, closing seven issues on merge; #405 stays open for the M13c hardware validation rows (with #434), and review filed #434 (alphaToOne/dynamic sample locations/hardware rows) and #435 (depth clear/load bookkeeping and #433 device coverage); the RADV RDNA2 run added #437 (repeated custom-border registration). Open Muyo issues 49→42 (P1 13, L 4, Backlog 17, none 8); `src/RenderGraph/` 18,139 lines / 36 files; #197 stays open for the Tracy backend, pipeline statistics and the lane bubble overlay; #59 is unchanged; CP is still 8 open items (2 Muyo + 6 renderer) and the five closed M-batch CP marks are unchanged. | `gh issue list`, board query and `wc -l` on the Batch 4 stack, 2026-12-30. | Snapshot updated; closed issues will clear/close on merge; #405 stays In Progress for hardware validation; #434/#435/#437 are Todo on the board. |

## 7. Refreshing this view

```bash
# phase counts and open issues
gh api 'repos/v3c70r/Muyo/milestones?state=all&per_page=100' \
  --jq '.[] | "\(.title) state=\(.state) open=\(.open_issues) closed=\(.closed_issues)"'

gh issue list --state open --limit 100 --json number,title,milestone \
  --jq '.[] | "#\(.number) \(.milestone.title // "-") \(.title)"'

# critical-path count: expect 8 at this snapshot (2 Muyo + 6 renderer; R47).
# Board reads need the read:project scope (`gh auth refresh -s read:project`); without it this call
# fails with "Could not resolve to a node..." — that is a missing scope, not an empty board.
gh api graphql -f query='query($p:ID!,$q:String){ node(id:$p){ ... on ProjectV2 {
  items(first:100,query:$q){ totalCount } } } }' \
  -f p=PVT_kwHOACw01s4BmAfF -f q='critical-path:Yes' --jq '.data.node.items.totalCount'

# source measurements at this snapshot
cat $(find src/RenderGraph -name '*.cpp' -o -name '*.h') | wc -l   # 18,139
grep -rnE 'GetRenderDevice\(\)|GetRenderResourceManager\(\)|GetDescriptorManager\(\)' \
  --include=*.cpp src/RenderGraph/ | wc -l                          # 0 since #272/#318

# External includes from src/RenderGraph/*.h|cpp; expect 10 files, every header under src/RenderDevice/.
python3 - <<'PY'
import os, glob, re
d = 'src/RenderGraph'
local = set(os.listdir(d))
for f in sorted(glob.glob(d + '/*.h') + glob.glob(d + '/*.cpp')):
    inc = [m.split('/')[-1] for m in re.findall(r'^\s*#include\s+"([^"]+)"', open(f, encoding='utf-8').read(), re.M)]
    ext = [h for h in inc if h not in local and not h.startswith('vulkan')]
    if ext:
        print(f, '->', ' '.join(sorted(set(ext))))
PY
```

The singleton-site command is in `Roadmap.md`; the external-include scan is above. A copied command is a second place to rot, so the measurement lives where the claim is made.

A number in this file is a measurement with a date. If it is wrong, the fix is the command, not the
sentence.
