# Muyo documentation

Muyo is two libraries and a development target: <b>`muyo_device`</b>, a Vulkan 1.4 device layer;
<b>`muyo_rg`</b>, a data-driven render graph built on it; and <b>`muyo_debug`</b>, the development-only
support surface (validation opt-in, capture tools, the trace view). This page is the map.

## Start here

| If you want to… | Read |
| --- | --- |
| Understand the render graph and render a first frame | [RenderGraph.md](RenderGraph.md) |
| Bring up a device, allocate memory, build a pipeline, use the descriptor heap | [RenderDevice.md](RenderDevice.md) |
| Know which OS, driver and GPU combinations are supported, and what the heap floor excludes | [RenderDevice.md](RenderDevice.md), "Supported devices" |
| Turn validation on, capture a frame with RenderDoc, lay out a trace | [DebugSupport.md](DebugSupport.md) for the development-only helper, capture and trace; validation from the installed package is in [RenderDevice.md](RenderDevice.md), "Validation and the debug messenger" |
| Look up a class or a function: its parameters, its return value, its failure mode | the API references below |
| Install the package in another project | [RenderGraph.md](RenderGraph.md), "Installed package" |
| Know what "documented" means here, or add a page, an example or a module | the [documentation standard](https://github.com/v3c70r/Muyo/blob/master/docs/DocumentationStandard.md) |

## The API references

A reference is generated from the Doxygen comments in a module's **stated public headers**: every
class, struct, enum, macro, function and alias, with the description the headers carry. It is never
edited by hand; a mistake in it is a mistake in a comment.

| Module | Guide | Reference | CMake target |
| --- | --- | --- | --- |
| RenderGraph | [RenderGraph.md](RenderGraph.md) | [`RenderGraph-api.md`](https://github.com/v3c70r/Muyo/blob/master/docs/RenderGraph-api.md) | `muyo_rg` |
| Device layer | [RenderDevice.md](RenderDevice.md) | [`RenderDevice-api.md`](https://github.com/v3c70r/Muyo/blob/master/docs/RenderDevice-api.md) | `muyo_device` |
| Debug support (development-only, not installed) | [DebugSupport.md](DebugSupport.md) | [`DebugSupport-api.md`](https://github.com/v3c70r/Muyo/blob/master/docs/DebugSupport-api.md) | `muyo_debug` |

**Two renderings of the same reference.** This page is also the front page of the site published at
<https://qgu.io/Muyo/> on every push to `master`. There, the **Classes**, **Namespaces** and
**Files** tabs list every documented entity with its one-line summary and link to its full
description, the search box finds a symbol by name, and the three guides are under **Related
Pages**. On GitHub, the Markdown references above carry the same content, arranged by header.

## How the documentation is kept honest

The documentation standard states the rules; these are the checks that enforce them. Each runs from
one script, and CI runs all of them on every pull request.

| What is checked | Command | Fails when |
| --- | --- | --- |
| The stated surface | `python3 scripts/api_docs.py --check` | a header under a module's directory is not classified public or internal, a guide's surface block disagrees with the registry, the CMake install list is not the public list, or a public header includes an internal one |
| The hand-written pages | same | a relative link resolves to no file, or a documentation example is malformed or missing from a guide |
| The Doxygen comments | same | Doxygen warns (a `@param` that names no parameter), or a public entity breaks a rule of the standard: no description, no summary, an undocumented parameter or return value, an undocumented throw or abort, a header with no `@file` brief |
| The examples | `cmake --build build --target doc_examples` | a guide's example no longer compiles or links against the public targets; `tests` depends on this target, so every test build compiles them |
| The references | same `--check` | a checked-in reference differs from a fresh generation, or drops a `@param`, `@return` or `@throws` section the headers document |
| The checks themselves | `python3 scripts/api_docs.py --self-test`; `python3 scripts/check_catch2_summary.py --self-test` | a parser or a finder gives the wrong answer on input whose answer is known; the sanitize suite-summary classifier accepts a failed Catch2 summary or rejects the skipped-cases form |

`scripts/sanity.sh docs` runs the API-docs self-test and the check; the `docs + format` job in CI
runs the same two commands, also runs the suite-summary classifier self-test, and the build jobs
compile the examples through `tests`.

## Generating and checking

```bash
# Regenerate the HTML site and every docs/<Module>-api.md. Fails on a public entity the standard rejects.
python3 scripts/api_docs.py                # or: cmake --build build --target api_docs

# Verify only: surfaces, pages, the standard and the references. This is what CI runs.
python3 scripts/api_docs.py --check
python3 scripts/api_docs.py --self-test

# The loop for one header: every gap in it, with the rule it breaks.
DOXYGEN=$PWD/.tools/doxygen/bin/doxygen python3 scripts/api_docs.py --coverage-only \
    --output-dir /tmp/api-docs-mine --header MyHeader.h

# Do the guides' examples still compile and link?
cmake --build build --target doc_examples
```

`scripts/render_graph_docs.py` is the former name of the pipeline and still works; it runs this
script unchanged.

A run of `scripts/api_docs.py` goes through these steps:

1. **The surfaces.** Every header under a module's directory is classified in the script's `MODULES`
   registry, each guide's checked block agrees with it, each installed module's CMake install list is
   its public list, and no public header of an installed module includes an internal one (#297, #73).
2. **The pages.** Relative links resolve, and every marked example is well formed.
3. **Doxygen** parses the public headers and the guide pages into XML and HTML. A warning fails the
   run. Internal headers are deliberately not in `INPUT`.
4. **The standard.** `docs/check_api_coverage.py` reads the XML and reports each public entity that
   breaks a rule, with the rule's id. For a throw or an abort it reads the function's own body in the
   sources, so a function that throws without a `@throws` is a finding and not a matter of opinion.
5. **The references.** `docs/gen_api_md.py` regenerates one `docs/<Module>-api.md` per module, and a
   section check fails if a reference renders fewer `@param` / `@return` / `@throws` sections than
   the headers document - a generator that dropped a section would otherwise regenerate a file that
   matches itself (#161).
6. **Staleness** (`--check` only). A checked-in reference must be byte-identical to a fresh generation.

The task is registered as the CTest tests `ApiDocs` and `ApiDocsSelfTest` when Doxygen and Python
are found.

## Writing the comments

The standard's "How a comment is written" has the forms; this is the shape of most of them:

```cpp
/// Creates the logical device, its queues, and records which pipeline stages the feature chain enables.
///
/// Every requested device extension and every required core feature is verified before
/// `vkCreateDevice`, so a missing one fails here naming it.
/// @param extensions Device extensions to enable; each is checked against the physical device.
/// @throws std::runtime_error if an extension is unsupported or a required feature is absent.
/// @note Aborts via `VK_ASSERT` if `vkCreateDevice` itself returns an error.
void CreateDevice(const std::vector<const char*>& extensions, ...);

uint32_t imageSlots = 256;  ///< Static slots for images and texel buffers.
```

A summary sentence opens every description - it is the one line the class lists and member tables
show. Entities that should stay out of the reference are wrapped in `/// \cond INTERNAL` …
`/// \endcond`.

A complete usage example in a guide carries a marker - an HTML comment that names it - on the line
above its block, and the build compiles it. This one is compiled with the rest:

<!-- example: readme_device_init.cpp -->
```cpp
#include "VkRenderDevice.h"

// Creates the Vulkan 1.4 instance and selects a physical device. A layer or an extension the loader
// does not report throws, naming it.
void BringUpDevice(Muyo::VkRenderDevice& device)
{
    device.Initialize({}, {});
}
```

The marker's name is lower-case, ends in `.cpp` and is unique across every page. `#include` lines
may appear anywhere in the body; everything else is wrapped in a namespace, so an example defines a
function or a type rather than floating statements. A fragment that is deliberately incomplete stays
unmarked.

## Adding to the documentation

- **A header** goes into its module's `public_headers` or `internal_headers` in
  `scripts/api_docs.py`, and into the module guide's checked block. An unclassified header fails the
  check until it is in both.
- **A module** is one more entry in `MODULES`: its directory, its two lists, its guide and the name
  of its reference. The guide carries a surface block and at least one marked example.
- **A page** that belongs on the site goes into `MODULES` as a guide, or is linked from this page by
  an absolute URL when it is a process document: a site page may link relatively only to another
  site page, because Doxygen fails on a link it cannot resolve.

## Getting Doxygen

`scripts/api_docs.py` looks for Doxygen in `$DOXYGEN`, then on `PATH`, then in `<repo>/.tools`.
The pinned version is the official **1.18.0** Linux binary (built for Ubuntu 22.04, runs on 24.04).
Without root:

```bash
curl -fsSL -o /tmp/doxygen.tar.gz https://www.doxygen.nl/files/doxygen-1.18.0.linux.bin.tar.gz
echo "14fa81bdc34171edb5f1f02b1d60e74802f0439b77fa44e592565d517d72df90  /tmp/doxygen.tar.gz" | sha256sum -c -
mkdir -p .tools/doxygen && tar -xzf /tmp/doxygen.tar.gz -C .tools/doxygen --strip-components=1
# then either rely on the .tools lookup, or:
export DOXYGEN="$PWD/.tools/doxygen/bin/doxygen"
```

The Ubuntu 24.04 `doxygen` package is 1.9.8, which is **not** the pinned version - a reference
generated with it differs (see below). Graphviz (`dot`) is optional: class and include diagrams are
enabled only when it is on `PATH`.

## Doxygen version

The checked-in references are generated with **Doxygen 1.18.0** (the official Linux binary, pinned
by URL and sha256 in both workflows), which is also what the publish workflow installs.

One version difference is normalised by the generator: 1.9.8 renders `constexpr` inside the
`type`/`definition` text of a symbol, while 1.12.0 and later omit it. `docs/gen_api_md.py` strips it
from the rendered text and re-derives it from the `constexpr` attribute, which has been stable.

The 1.9.8 -> 1.18.0 move was measured on the current pipeline: the standard's checks pass unchanged
and no documented text is lost. What changes is rendering - symbol names in prose become links
(autolink), and one function-pointer signature renders differently (`TraceField::render`:
`std::string(* render` -> `std::string(*) render`). The truncation once attributed to 1.18.0 was
measured on the pipeline before its rewrite and does not reproduce on the current one.

**The anchor scheme is a platform build difference, not a version one.** The official Windows 1.18.0
installer emits snake_case refids (`_compiled_render_graph_8h`, `class_muyo_1_1_...`) while the
official Linux 1.18.0 tarball (and 1.9.8) emit CamelCase refids (`CompiledRenderGraph_8h`,
`classMuyo_1_1...`) for the same release. A reference regenerated on one platform therefore failed
the staleness check on the other. `docs/gen_api_md.py` now normalises every anchor and link target to
a **flat lowercase id** (underscores stripped, e.g. `compiledrendergraph8h`,
`classmuyo11icapturetool`): the two forms carry the same characters once underscores are removed, so
the flat id is idempotent, collision-free over the public surface, and identical whichever build
generated the XML. The XML file names keep Doxygen's raw refid; only the emitted Markdown anchors and
links are normalised. This was verified by regenerating on both platforms and byte-comparing the three
references (identical sha256).

`JAVADOC_AUTOBRIEF` still decides where a `///` block's brief ends and its detailed description
begins - on 1.18.0 it still cuts a summary at an abbreviation's period (`e.g.`), measured - and the
brief is a reference's summary line. So if `--check` reports a reference as out of date, read the
Doxygen version it prints first: if the only difference is a qualifier such as `constexpr`, an
anchor name, or a sentence that moved from the summary to the body, suspect the version before
assuming real drift, and regenerate with the pinned 1.18.0 for a trustworthy comparison.
