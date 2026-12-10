# Documentation standard

What "documented" means in this repository, which of its rules a machine checks, and how to write
documentation that passes. It exists for the same reason `AGENTS.md` does: the work happens across
sessions that share no history, so the bar has to be written down rather than remembered.

The one principle behind every rule: **a reader should never have to read the implementation to use
the library, and a claim about the documentation should be checkable by a command.**

## 1. Where it comes from

The standard was written by reading how well-regarded projects define theirs and keeping what fits
a small C++ library with one maintainer and a few first-party consumers.

| Source | What it contributes here |
| --- | --- |
| [Diátaxis](https://diataxis.fr/) (Daniele Procida) | Four kinds of documentation - tutorial, how-to guide, reference, explanation - and one kind per page. A reference is *neutral*: accurate and complete, describing the machinery without interpretation, and organised like the thing it describes. |
| [Google developer documentation style guide](https://developers.google.com/style/highlights) and its [API reference code comments](https://developers.google.com/style/api-reference-comments) | Second person, active voice, present tense, conditions before instructions, code font for every identifier. Every class, constant, field, enum, typedef and method described; every method documents each parameter, the return value and the exceptions. The first sentence is the one that appears in the lists, so it says what the thing *is*. |
| [Rust API Guidelines, documentation](https://rust-lang.github.io/api-guidelines/documentation.html) | Every public item has an example, within reason, and the example shows *why* someone would use it. Example code is copied verbatim, so error handling in it is a deliberate choice. Function docs carry the failure modes: `# Errors`, `# Panics`, `# Safety`. Link all the things, and hide what a user cannot use. |
| [.NET `///` documentation guidance](https://learn.microsoft.com/en-us/contribute/content/dotnet/api-documentation) | The comment in the source is the source of truth. Comments are complete, correct, contextual and polished: an empty entry makes an API feel under-supported. An internal type says that it is internal. |
| [Corrade](https://doc.magnum.graphics/corrade/corrade-coding-style.html) and [Magnum](https://doc.magnum.graphics/doc/magnum/coding-style.html) coding style (Doxygen) | Every documented block opens with a brief; every header has a `@file` brief saying what it contains; a fixed order for the sections; a class that needs an extension says so once, on the class. |
| Compile-tested examples: [rustdoc documentation tests](https://doc.rust-lang.org/rustdoc/write-documentation/documentation-tests.html), [`mdbook test`](https://rust-lang.github.io/mdBook/cli/test.html), [LLVM `lit`](https://llvm.org/docs/CommandGuide/lit.html), [Sphinx doctest](https://www.sphinx-doc.org/en/master/usage/extensions/doctest.html) | An example that is never compiled is a claim about an API that may no longer exist. The build compiles the examples out of the pages. |
| [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) | Already the repository's format (`CHANGELOG.md`); a change that breaks a `docs/Consumers.md` guarantee names the guarantee. |

What was weighed and not adopted, with the reason:

- **A second generator** (Sphinx with Breathe or Exhale, or the m.css theme for Doxygen). Doxygen's
  XML is already the backbone of the coverage check, the Markdown references and the published
  site, and a second toolchain is a second set of pinned versions to keep agreeing. The m.css theme
  in particular is a drop-in change to the HTML output alone and is worth revisiting on its own.
- **An explicit `\brief` on every block.** Doxygen derives the brief from a `///` block's first
  sentence (`JAVADOC_AUTOBRIEF`), so the rule is about the sentence, not the tag.
- **An example on every entity.** The reference stays neutral; the examples live in the guides,
  compile-checked, and an entity points at the guide section that shows it in use.
- **A tutorial.** This pass has how-to guides with a quick start and no lesson-style tutorial. It is
  listed under *Deferred* below rather than implied.

## 2. The map

| Kind | Pages | Written by | Checked by |
| --- | --- | --- | --- |
| **Reference** - what exists | `RenderGraph-api.md`, `RenderDevice-api.md`, `DebugSupport-api.md`; the HTML at <https://qgu.io/Muyo/> | `scripts/api_docs.py` from the Doxygen comments | never edited; regenerated and compared |
| **How-to guide** with the explanation that makes it usable | `RenderGraph.md`, `RenderDevice.md`, `DebugSupport.md` | hand | links, examples, surface block |
| **Explanation** - design and process, kept out of the reference | `*-Design.md`, `Roadmap.md`, `Consumers.md`, `CodingConventions.md`, this file, `AGENTS.md` | hand | links where they point at files in this repository |
| Entry point | `docs/README.md` | hand | links |

A page belongs to one row. A reference page carries no advice, a guide carries no specification
table it did not read from the headers, and a design document is never in the Doxygen `INPUT`:
the reference documents what the code has, not what a design intends.

## 3. Rules for the API comments

The Doxygen comments in the public headers are the source of truth for the reference. `docs/check_api_coverage.py`
reads the Doxygen XML and fails the run on a breach of A1-A6.

| Id | Rule | Why | Exceptions |
| --- | --- | --- | --- |
| **A1 documented** | Every public entity has a description: class, struct, enum, enumerator, field, alias, macro, function, namespace. | An undocumented entity is a reader's dead end, and it makes the surface look unfinished. | None. |
| **A2 summary** | The description opens with a sentence that says what the entity is. A `@return` on its own is not a summary. | The class list, the file list and every member table of the generated site show only the first sentence. Without it those tables have a blank column. | None. |
| **A3 parameters** | Every named parameter of a function is documented with `@param`. | A parameter's meaning, unit, lifetime and valid range are the contract. | Destructors, copy and move operations, assignment and comparison operators. |
| **A4 returns** | Every function that returns something documents what, with `@return`. | "It returns a handle" is not a contract: null cases and ownership are. | Constructors, destructors, and the operators above. |
| **A5 failure** | A function whose implementation throws documents the exception with `@throws`; one whose implementation aborts (`VK_ASSERT`, `FatalAbort`) says so, with the word *aborts*. | The library's error-reporting contract is a stated consumer guarantee. A function that could throw while reading as unconditional is the defect #161 found. | None. The check reads the function's **own** body, so it is a floor: a function that only throws through what it calls is not caught. |
| **A6 file** | Every public header opens with `/// @file` and a `/// @brief` saying what it contains. | The file list is a table of contents for a module; a header with no brief is a row with no title. | None. |
| **A9 parsed** | Doxygen renders every description as written: no code span is left as text and no paragraph becomes a verbatim block. The check reads the XML back for those two rendering defects, for the headers and the guide pages alike. | A code span with an apostrophe in it was left as text by 1.9.8 and renders correctly on 1.18.0 (measured). The abbreviation rule below (a summary cut at `e.g.`) is **review-enforced**: the check does not grep a brief for abbreviations, on any Doxygen version. Both spellings below are kept. | The stray-backtick and verbatim defects: `api_docs.py --check`. The abbreviation rule: review. |
| **A8 lifetime** | A function that keeps a pointer or reference says who outlives whom: *must outlive this builder*, *borrowed*, *owned by the caller*. A precondition the function enforces is `@pre`; a result the caller may rely on is `@post`. | Most misuse of this library is a lifetime or ordering mistake, and none of it shows in a signature. | Not checked by machine: review reads for it. |

Two spellings keep A9 satisfied; the first is machine-checked, the second is review-enforced:

- **An apostrophe inside a code span** is written with double backticks: `` ``Node 'N' declares shader 'S'`` ``.
  Doxygen 1.9.8 left a single-backtick span with a `'` in it as text, where GitHub renders it; 1.18.0
  renders it correctly (measured). The double-backtick spelling is kept: it renders identically on both.
- **A summary's first sentence has no `e.g.`, `i.e.` or `etc.`** `JAVADOC_AUTOBRIEF` ends the brief at
  the first period followed by a space, so `… through a mapping, e.g. \`SetData\`.` makes the brief
  "… through a mapping, e.g." and can swallow the next paragraph. Write *for example*. This half is
  **review-enforced**: `check_api_coverage.py` reads the XML for stray backticks and verbatim blocks,
  not for abbreviations, so a brief cut at `e.g.` passes the check on every Doxygen version (measured).

A comparison operator is exempt from A1-A4 because a value type states its equality once, on the
type ("Two entries are equal when their names, stages and workgroup sizes are equal"), and
repeating it on `operator==` adds a row and no information.

## 4. How a comment is written

Each rule with the form that satisfies it. The forms are what the generator renders; another phrasing
that says the same thing is fine, a different *shape* is not, because the reference is built from
these shapes.

**Summary.** One sentence, third person, present tense, starting with a verb. It says what the entity
is, not what its name already says, and it does not start with "This function" or repeat the name.

```cpp
/// Creates the logical device, its queues, and records which pipeline stages the feature chain enables.
/// @return True when the selected physical device exposes `VK_EXT_descriptor_heap` and reports
///         `descriptorHeap`. Queried at device creation.
/// A VMA-backed image owned by the graph and implemented by the device layer.
```

A predicate begins "True when …"; where the false case is not obvious, add "; false otherwise.".

**Body.** The contract, in this order: what it does, what the caller must have done first, what it
leaves behind. A reason is worth a sentence when it changes how the caller uses the API - "a host
write is rejected on device-only memory" - and belongs in the guide or the design document when it
does not. Refer to an issue by number as a pointer, not as the explanation.

**Sections.** After the prose, in this order:

```cpp
/// @param extensions      Device extensions to enable; each is checked against the physical device.
/// @param pSurface         Optional. When null, no present-capable queue family is selected.
/// @return The created pipeline.
/// @throws std::runtime_error if an extension is unsupported or a required feature is absent.
/// @throws std::invalid_argument if `pDevice` is null.
/// @note Aborts via `VK_ASSERT` if `vkCreateDevice` itself returns an error.
/// @pre `DestroyDevice` has run: a live logical device is a child of the instance.
/// @see InitializeDebugMessenger
```

- `@param name` then a noun phrase ending in a period: "The offset in bytes.", "A device with the
  heap feature enabled." For a boolean that switches behaviour, say what true does and what false
  does: "True to allocate from the ring; false to allocate a static slot." State a default where
  there is one: "Defaults to the graphics queue."
- `@return` is brief: "The `VkDevice`, or `VK_NULL_HANDLE` before `CreateDevice`."
- `@throws <type> if <condition>`. The reference prints *Throws* in front of it, so the text does
  not repeat "throws" or "Thrown when".
- An abort is always `@note Aborts via \`VK_ASSERT\` if …` (or `FatalAbort`): the word *aborts* is
  what A5 looks for.
- `@see` names a related entity in the same header or module. An entity that a guide shows in use
  points at that section instead: `@see RenderDevice.md, "Command pools and their four lifetimes"`.

**Identifiers.** Every class, function, parameter, constant and Vulkan name is in code font, spelled
exactly as in the code. A class name is never pluralised in code font: write "`DescriptorSlot`
values", not "`DescriptorSlots`".

**Not in a comment.** "simply", "just", "easy" (they tell the reader how to feel, not what to do);
a future that does not exist yet ("will return"); a `TODO` without an issue number; a statement
about another function's behaviour that the two comments could let drift apart - link to it
instead.

**Header.** The first lines of a public header:

```cpp
/// @file
/// @brief Descriptor heap allocation, writes and lifetime (device layer).
#pragma once
```

**Not API.** An entity that is in a public header but is not for a consumer is wrapped so that it
is in neither the reference nor the checks:

```cpp
/// \cond INTERNAL
...
/// \endcond
```

## 5. Rules for the hand-written pages

| Id | Rule | Checked by |
| --- | --- | --- |
| **P1 links** | A relative link resolves to a file in the repository. | `api_docs.py --check` |
| **P2 examples** | A complete usage example carries `<!-- example: name.cpp -->` above its ```cpp block. The name is lower-case, ends in `.cpp` and is unique. | `api_docs.py --check` |
| **P3 examples compile** | Every marked example compiles and links against the public targets. The build extracts them into the `doc_examples` target, which `tests` depends on. | `cmake --build build --target tests` |
| **P4 a guide teaches** | Each component guide carries at least one compile-checked example. | `api_docs.py --check` |
| **P5 one kind** | A page is a reference, a guide, or an explanation, per the map in section 2. | Review. |
| **P6 site pages** | The pages in the Doxygen `INPUT` (`docs/README.md` and the guides) link relatively only to each other. A link to a generated reference or a process document is an absolute URL. | Doxygen fails on a link it cannot resolve. |
| **P7 bold around code** | On a site page, emphasis that opens with a code span is written `<b>\`name\`</b>`, not `**\`name\`**`: Doxygen 1.9.8 left the asterisks as text where GitHub renders them; 1.18.0 renders the `**` form too (measured), and the `<b>` form is kept as the one spelling that renders on every version. | `api_docs.py --check` |

A guide has this shape: what the component is and when to use it; a **quick start** that compiles;
one section per task the reader arrives with; a **failure index** that maps each message to its
cause and fix; the **public surface** block, which `api_docs.py --check` compares with the registry.

Prose follows the Google style guide: second person, active voice, present tense, a condition
before the instruction that depends on it, sentence-case headings ("Declare a transfer", not
"Declare A Transfer"), code font for code, and link text that says where the link goes.

**An example is what a reader types.** It names the headers to include, defines something (a
function or a type) rather than floating statements, handles a failure the way real code must - the
library throws on a declaration error and aborts on a Vulkan failure - and stays under about forty
lines. An include inside an `#if` is not supported in an example, because the extractor hoists
includes above the wrapper namespace. A fragment that is deliberately incomplete stays unmarked.

## 6. Rules for what is generated

| Id | Rule | Checked by |
| --- | --- | --- |
| **G1 one registry** | `MODULES` in `scripts/api_docs.py` names every module, its public and internal headers, its guide and its reference. A new header is classified there before anything else. | `api_docs.py --check` fails on an unclassified header. |
| **G2 reference is the installed surface** | For an installed module, the CMake install list is the public list, and no public header includes an internal one. | `--check`; `scripts/check_installed_package.py` checks the installed tree. |
| **G3 a warning is a failure** | Doxygen runs with `WARN_AS_ERROR`: a `@param` that names no parameter is an error. | Every run. |
| **G4 rendered in full** | The Markdown reference renders every `@param`, `@return` and `@throws` section the headers document. | `--check` counts the sections in the XML and in the reference. |
| **G5 never stale** | A checked-in reference is byte-identical to a fresh generation, with the pinned Doxygen (`docs/README.md`). | `--check`; the publish workflow refuses to deploy a stale one. |
| **G6 the checks check themselves** | Each checker has a `--self-test` against input whose answer is known, including a mutation of the real tree it reads. | `api_docs.py --self-test`, run in CI. |

The references are never edited by hand: fix the comment and regenerate (`python3 scripts/api_docs.py`).

## 7. The author's loop

```bash
# Every gap in your header, with the rule it breaks:
DOXYGEN=$PWD/.tools/doxygen/usr/bin/doxygen python3 scripts/api_docs.py --coverage-only \
    --output-dir /tmp/api-docs-mine --header MyHeader.h

# Do the guide's examples still compile and link?
cmake --build build --target doc_examples

# Regenerate, then prove the tree is consistent:
python3 scripts/api_docs.py
python3 scripts/api_docs.py --check
```

`--check` is what CI runs (the `docs + format` job) and what `scripts/sanity.sh docs` runs.

## 8. Exceptions

An exemption is a change to the checker with its reason beside it, never a silenced finding. There
is no allowlist today, and one should stay rare enough that each entry is an argument. A rule that
produces a false positive is a bug in the rule: fix the rule, and add the case to its self-test.

## 9. Deferred

- A lesson-style **tutorial**: a from-zero path to a first frame, for a reader who has never used a
  render graph.
- `@tparam` for every template parameter, which A3 does not cover yet.
- **Transitive** failure analysis for A5: a function whose callees throw or abort.
- Checking that a link's **anchor** exists, not only its file.
- The unused builders in `PipelineStateBuilder.h` (`ComputePipelineBuilder`, `ViewportBuilder`,
  `RenderPassBeginInfoBuilder`, the `IBuilder` / `InfoBuilder` pair and the `VertexBuffer` forward
  declaration): no in-tree or first-party caller. Removing them is an API change and belongs in its
  own pull request; until then they are documented like any other public entity.
