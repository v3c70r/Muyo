#!/usr/bin/env python3
"""Generate and verify the Muyo API documentation.

One registry, `MODULES` below, describes every documented component: its header directory, its
stated public and internal headers, the hand-written guide that explains it and the generated
Markdown reference. Everything else in this script reads that registry, so adding a component is
one entry rather than a second pipeline.

Modes
-----
  generate (default)   HTML + XML + one docs/<Module>-api.md per module, in place.
  --check              Fail when anything the standard says is stale or missing (see below).
  --coverage-only      Run Doxygen and the documentation-standard checker, print every gap, stop.
  --self-test          Check the checks themselves, against synthetic input and mutations of the
                       real lists they read.

What --check verifies, in the order it runs
-------------------------------------------
1. **Surfaces** (no Doxygen needed): every header under a module's directory is classified public
   or internal, the guide's checked block agrees with the registry, the CMake install list is the
   public list, and no public header of an installed module includes an internal header.
2. **Hand-written pages**: relative links resolve, and every marked documentation example is well
   formed and compiles into the `doc_examples` target (the compile itself is the build's job).
3. **Doxygen** parses the public headers and the guide pages; a warning fails the run.
4. **The standard** (`docs/check_api_coverage.py`): every public entity is described, has a
   summary, documents its parameters and return value, and states its failure mode when its
   implementation throws or aborts.
5. **Rendered sections**: the Markdown reference renders every parameter, return and exception
   section the headers document.
6. **Staleness**: each checked-in docs/<Module>-api.md is byte-identical to a fresh generation.

The rules and where each comes from are in docs/DocumentationStandard.md. `docs/README.md` says
how to obtain Doxygen.
"""

from __future__ import annotations

import argparse
import filecmp
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.parse
import xml.etree.ElementTree as ET
from dataclasses import dataclass

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import extract_doc_examples  # noqa: E402  (the path is set up just above)

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOCS_DIR = os.path.join(REPO_ROOT, "docs")
CMAKELISTS = os.path.join(REPO_ROOT, "CMakeLists.txt")
DOXYFILE_TEMPLATE = os.path.join(DOCS_DIR, "Doxyfile.api")
COVERAGE_CHECKER = os.path.join(DOCS_DIR, "check_api_coverage.py")
MD_GENERATOR = os.path.join(DOCS_DIR, "gen_api_md.py")

# The main page of the generated site and the root of the documentation map.
MAIN_PAGE = os.path.join(DOCS_DIR, "README.md")

# Hand-written pages whose relative links are checked (the guides are covered separately below).
LINKED_ROOT_PAGES = [os.path.join(REPO_ROOT, "README.md"), os.path.join(REPO_ROOT, "CHANGELOG.md")]

# Markers a guide uses to carry a checked copy of its module's surface. The block between them lists
# both sets verbatim; see RenderGraph.md, "Public surface".
PUBLIC_SURFACE_BEGIN = "<!-- public-surface:begin -->"
PUBLIC_SURFACE_END = "<!-- public-surface:end -->"

# A module's tier decides what the reference says about it and which checks apply.
#   public       - installed and exported with the CMake package: a consumer-facing guarantee.
#   development  - buildable by an in-tree (subdirectory) consumer, never installed.
TIER_PUBLIC = "public"
TIER_DEVELOPMENT = "development"


@dataclass(frozen=True)
class Module:
    """One documented component: a header directory, its stated surface and its pages."""

    key: str  # The identifier used on the command line and in `MODULES`.
    title: str  # What a reader calls it.
    cmake_target: str  # The CMake target a consumer links.
    tier: str
    header_dir: str
    public_headers: tuple[str, ...]
    internal_headers: tuple[str, ...]
    guide: str
    reference: str
    install_variable: str | None  # `set(<name> ...)` in CMakeLists.txt; None when not installed.

    def header_path(self, name: str) -> str:
        return os.path.join(self.header_dir, name)


# ── The registry ──────────────────────────────────────────────────────────────
# `public_headers` is canonical for each module: the HTML/XML reference, the coverage check, the
# generated Markdown and (for a public module) the CMake install list all cover exactly it. The
# guide carries a checked copy between the surface markers. `internal_headers` is every other
# header in the directory. Keep the lists sorted; the guide block is compared as a set.
MODULES = (
    Module(
        key="RenderGraph",
        title="RenderGraph",
        cmake_target="muyo_rg",
        tier=TIER_PUBLIC,
        header_dir=os.path.join(REPO_ROOT, "src", "RenderGraph"),
        public_headers=(
            "CompiledRenderGraph.h",
            "MuyoVersion.h",
            "PipelineCache.h",
            "PSODesc.h",
            "RenderGraphBuilder.h",
            "RenderGraphExecuteInfo.h",
            "RenderGraphExecutionPlan.h",
            "RenderGraphNodeContext.h",
            "RenderGraphNodeResource.h",
            "RenderGraphResourceDesc.h",
            "RenderGraphResourceHandle.h",
            "RenderGraphResources.h",
            "RenderGraphShader.h",
            "RenderGraphTrace.h",
            "ShaderCache.h",
            "ShaderSourceProvider.h",
            "TransientMemoryPlan.h",
        ),
        # Implementation detail: not API, and not installed. Since #297 the public headers are
        # self-contained; verify_public_header_self_containment() fails when a public header
        # includes one of these. A consumer must not include or name them.
        internal_headers=(
            "DependencyGraph.h",
            "PipelineKey.h",
            "RenderGraphBarrier.h",
            "RenderGraphExecutor.h",
            "RenderGraphTiming.h",
            "RenderGraphTraceRecorder.h",
            "ResourceUseResolver.h",
            "ShaderAssetManager.h",
            "ShaderStageLayout.h",
            "TransientMemoryPlanner.h",
            "TransientResources.h",
        ),
        guide=os.path.join(DOCS_DIR, "RenderGraph.md"),
        reference=os.path.join(DOCS_DIR, "RenderGraph-api.md"),
        install_variable="MUYO_RG_PUBLIC_HEADERS",
    ),
    Module(
        key="RenderDevice",
        title="Device layer",
        cmake_target="muyo_device",
        tier=TIER_PUBLIC,
        header_dir=os.path.join(REPO_ROOT, "src", "RenderDevice"),
        # Every device header is part of the installed interface: the graph's public headers include
        # five of them directly, `RenderGraphBuilder`'s convenience constructor names VkRenderDevice.h,
        # and the first-party consumers include the rest. There is no internal split yet; when one
        # appears, the header moves to `internal_headers` and stops being installed.
        public_headers=(
            "Debug.h",
            "DescriptorHeapService.h",
            "PipelineStateBuilder.h",
            "QueryPool.h",
            "ResourceBarrier.h",
            "ShaderReflection.h",
            "ShaderReflectionFetcher.h",
            "VkExtFuncsLoader.h",
            "VkGraphResourceAllocator.h",
            "VkMemoryAllocator.h",
            "VkRenderDevice.h",
        ),
        internal_headers=(),
        guide=os.path.join(DOCS_DIR, "RenderDevice.md"),
        reference=os.path.join(DOCS_DIR, "RenderDevice-api.md"),
        install_variable="MUYO_DEVICE_PUBLIC_HEADERS",
    ),
    Module(
        key="DebugSupport",
        title="Debug support",
        cmake_target="muyo_debug",
        tier=TIER_DEVELOPMENT,
        header_dir=os.path.join(REPO_ROOT, "src", "Debug"),
        # `muyo_debug`: validation-layer policy, the capture-tool abstraction and the trace lane
        # layout. Not installed and not exported, so a package consumer never sees it; an in-tree
        # consumer links the target (muyo-llm links it for `InitializeDeviceWithValidation`).
        public_headers=(
            "CaptureTool.h",
            "RenderDoc.h",
            "RenderDocCaptureTool.h",
            "RenderGraphLaneLayout.h",
            "ScopedMarker.h",
            "Validation.h",
        ),
        internal_headers=(),
        guide=os.path.join(DOCS_DIR, "DebugSupport.md"),
        reference=os.path.join(DOCS_DIR, "DebugSupport-api.md"),
        install_variable=None,
    ),
)

# ── Names kept for callers of the former render_graph_docs.py ────────────────
# check_installed_package.py imports PUBLIC_HEADERS; the compatibility shim re-exports the rest.
RENDER_GRAPH = MODULES[0]
PUBLIC_HEADERS = list(RENDER_GRAPH.public_headers)
INTERNAL_HEADERS = list(RENDER_GRAPH.internal_headers)
PUBLIC_DOCS = [module.guide for module in MODULES]
HEADER_DIR = RENDER_GRAPH.header_dir
OVERVIEW = RENDER_GRAPH.guide
GENERATED_MD = RENDER_GRAPH.reference
DOXYGEN_OUTPUT_DIR = os.path.join(REPO_ROOT, "build", "docs", "api")

# Markdown pages that belong to the generated site: the main page, then every guide. A page in this
# set may only link to other files in the set (Doxygen fails on a link it cannot resolve), so the
# references to the generated Markdown and to the process documents are absolute URLs.
SITE_PAGES = [MAIN_PAGE] + [module.guide for module in MODULES]


def module_by_key(key: str) -> Module:
    for module in MODULES:
        if module.key == key:
            return module
    raise KeyError(f"{key!r} is not a documented module; known: {', '.join(m.key for m in MODULES)}")


def all_internal_headers() -> set[str]:
    return {name for module in MODULES for name in module.internal_headers}


def public_inputs() -> list[str]:
    """Return the Doxygen INPUT files: the public headers of every module, then the site pages."""
    headers = [module.header_path(name) for module in MODULES for name in module.public_headers]
    return headers + SITE_PAGES


# ── 1. Surfaces ───────────────────────────────────────────────────────────────


def _documented_header_names(module: Module) -> set[str]:
    """Return the .h names listed in the checked block of `module`'s guide.

    Returns an empty set when the markers are absent; the caller reports that as a missing block
    rather than as a silently empty list.
    """
    with open(module.guide, encoding="utf-8") as handle:
        text = handle.read()
    if PUBLIC_SURFACE_BEGIN not in text or PUBLIC_SURFACE_END not in text:
        return set()
    block = text.split(PUBLIC_SURFACE_BEGIN, 1)[1].split(PUBLIC_SURFACE_END, 1)[0]
    return set(re.findall(r"`([A-Za-z0-9_.-]+\.h)`", block))


def verify_header_classification(module: Module) -> list[str]:
    """Return the reasons `module`'s header lists and its guide's block disagree.

    This is what makes the surface checkable rather than a prose claim: a header added to the
    module's directory without a decision is an error, and so is editing one list without the other.
    """
    errors: list[str] = []
    where = f"[{module.key}]"
    public, internal = module.public_headers, module.internal_headers
    if len(set(public)) != len(public):
        errors.append(f"{where} public_headers contains a duplicate")
    if len(set(internal)) != len(internal):
        errors.append(f"{where} internal_headers contains a duplicate")
    overlap = set(public) & set(internal)
    if overlap:
        errors.append(f"{where} classified as both public and internal: " + ", ".join(sorted(overlap)))

    on_disk = {name for name in os.listdir(module.header_dir) if name.endswith(".h")}
    classified = set(public) | set(internal)
    for name in sorted(on_disk - classified):
        errors.append(
            f"{where} {name} is under src/{module.key}/ but is neither public nor internal; "
            f"add it to the {module.key} module's lists in scripts/api_docs.py"
        )
    for name in sorted(classified - on_disk):
        errors.append(f"{where} {name} is listed in scripts/api_docs.py but does not exist under src/{module.key}/")

    guide = os.path.relpath(module.guide, REPO_ROOT)
    documented = _documented_header_names(module)
    if not documented:
        errors.append(f"{where} {guide} has no surface block; expected the list between "
                      f"{PUBLIC_SURFACE_BEGIN} and {PUBLIC_SURFACE_END}")
    elif documented != classified:
        if documented - classified:
            errors.append(f"{where} {guide} lists an unclassified header: " + ", ".join(sorted(documented - classified)))
        if classified - documented:
            errors.append(f"{where} {guide} omits: " + ", ".join(sorted(classified - documented)))
    return errors


def _strip_cmake_comments(text: str) -> str:
    """Return `text` with each `#` comment removed, line by line.

    CMake list entries are routinely commented one per line (`# Name.h`), and an earlier parser
    matched the `.h` name *inside* that comment. A commented-out header therefore still satisfied
    the install-set comparison while `cmake --install` omitted it - the drift check passing on a
    package that was missing a public header (#299 review P1). The block this reads holds bare file
    names, so a `#` is always a comment there; a quoted `#` would need a real CMake parser, which
    this check deliberately does not run (it has to work with no build directory and no SDK).
    """
    return "\n".join(line.split("#", 1)[0] for line in text.splitlines())


def _cmake_header_names(text: str, variable: str) -> list[str]:
    """Return the `.h` names in `set(<variable> ... )` in `text`, or an empty list.

    An absent block returns an empty list so the caller reports it as a missing install set rather
    than silently passing.
    """
    match = re.search(r"set\(\s*" + re.escape(variable) + r"\s+(.*?)\)", _strip_cmake_comments(text), re.DOTALL)
    if match is None:
        return []
    return re.findall(r"([A-Za-z0-9_.-]+\.h)", match.group(1))


def _cmake_header_list(variable: str) -> list[str]:
    """Return the `.h` names in `set(<variable> ... )` in CMakeLists.txt, or an empty list.

    Deliberately a textual read rather than a CMake configure: the check has to run on a machine with
    no build directory and no Vulkan SDK, and the parser only needs the list block the install rules
    keep one name per line.
    """
    with open(CMAKELISTS, encoding="utf-8") as handle:
        return _cmake_header_names(handle.read(), variable)


def _comment_out_first_header(text: str, variable: str) -> str | None:
    """Return `text` with the first header line in `set(<variable> ... )` commented out.

    Used by the self-test to prove the parser loses a header when it is commented out, on the real
    list block rather than only on a synthetic one. Returns None when the block has no header line
    to comment out.
    """
    match = re.search(r"set\(\s*" + re.escape(variable) + r"\s+(.*?)\)", text, re.DOTALL)
    if match is None:
        return None
    line = re.search(r"^(\s*)([A-Za-z0-9_.-]+\.h)\s*$", match.group(1), re.MULTILINE)
    if line is None:
        return None
    start = match.start(1) + line.start(2)
    end = match.start(1) + line.end(2)
    return text[:start] + "# " + text[start:end] + text[end:]


def verify_install_lists(module: Module) -> list[str]:
    """Return the reasons the CMake install set differs from `module`'s stated surface (#73).

    The package installs a stated set, not a directory. Keeping that set in CMakeLists.txt is
    necessary - CMake cannot import a Python list without a dependency the package should not have -
    so the comparison lives here, where the canonical list already is. A public header classified
    here but not installed fails, and so does an install entry the surface has never heard of.
    Internal headers are not installed (#297), so there is no internal list to compare.
    """
    if module.install_variable is None:
        return []
    errors: list[str] = []
    variable = module.install_variable
    installed = _cmake_header_list(variable)
    if not installed:
        errors.append(
            f"[{module.key}] CMakeLists.txt has no `{variable}` list; the install set has to be "
            "stated (#73, Package the library for external consumption)"
        )
        return errors
    missing = sorted(set(module.public_headers) - set(installed))
    extra = sorted(set(installed) - set(module.public_headers))
    if missing:
        errors.append(f"[{module.key}] {variable} omits: " + ", ".join(missing))
    if extra:
        errors.append(f"[{module.key}] {variable} installs unclassified headers: " + ", ".join(extra))
    if len(set(installed)) != len(installed):
        errors.append(f"[{module.key}] {variable} contains a duplicate")
    return errors


def verify_public_header_self_containment(module: Module) -> list[str]:
    """Return the reasons a public header of `module` needs an internal header (#297).

    A public module installs its `public_headers` and no module's internal headers, so a public
    header that includes an internal one - its own module's or another's - produces an installed
    surface that does not compile. The include spelling is compared by basename because the build
    and install layouts differ (`"DependencyGraph.h"` is beside the public header in the source tree
    and absent from the prefix).
    """
    if module.tier != TIER_PUBLIC:
        return []
    errors: list[str] = []
    include_pattern = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]', re.MULTILINE)
    internal = all_internal_headers()
    for name in module.public_headers:
        with open(module.header_path(name), encoding="utf-8") as handle:
            text = handle.read()
        for included in include_pattern.findall(text):
            if os.path.basename(included) in internal:
                errors.append(
                    f"[{module.key}] {name} includes internal header {included!r}; the installed public "
                    "surface has to compile without it (#297)"
                )
    return errors


def self_test() -> int:
    """Check every checker against input whose answer is known.

    The install-list parser is checked here, against the synthetic list and a mutation of each real
    list block. The comment checker and the example extractor have a `--self-test` of their own,
    which this runs as well: one command, `api_docs.py --self-test`, is what CI and `sanity.sh docs`
    run, and a checker without a self-test would be a check nobody had proved.
    """
    failures: list[str] = []

    sample = (
        "set(MUYO_RG_PUBLIC_HEADERS\n"
        "    Kept.h\n"
        "    # Commented.h\n"
        "    Inline.h # a comment after a real entry\n"
        "    )\n"
    )
    sample_names = _cmake_header_names(sample, "MUYO_RG_PUBLIC_HEADERS")
    if sample_names != ["Kept.h", "Inline.h"]:
        failures.append(f"synthetic list parsed as {sample_names}, expected ['Kept.h', 'Inline.h']")

    with open(CMAKELISTS, encoding="utf-8") as handle:
        real = handle.read()
    for module in MODULES:
        if module.install_variable is None:
            continue
        variable = module.install_variable
        real_names = _cmake_header_names(real, variable)
        if not real_names:
            failures.append(f"CMakeLists.txt has no parsable {variable} list")
            continue
        mutation = _comment_out_first_header(real, variable)
        if mutation is None:
            failures.append(f"could not comment out a header in {variable}")
            continue
        mutated_names = _cmake_header_names(mutation, variable)
        lost = [name for name in real_names if name not in mutated_names]
        if lost != [real_names[0]]:
            failures.append(
                f"commenting out {real_names[0]} in {variable} changed the parsed set by {lost}; "
                "the parser is still reading names inside comments"
            )

    if failures:
        for failure in failures:
            print(f"api_docs: self-test: {failure}")
        return 1
    print("api_docs: install-list parser self-test OK (comments are not install entries)")

    status = 0
    for script, label in ((COVERAGE_CHECKER, "comment checker"), (os.path.join(REPO_ROOT, "scripts", "extract_doc_examples.py"), "example extractor")):
        print(f"api_docs: self-test of the {label}, {os.path.relpath(script, REPO_ROOT)}:", flush=True)
        if run([sys.executable, script, "--self-test"]) != 0:
            status = 1
    return status


# ── 2. Hand-written pages ─────────────────────────────────────────────────────

_FENCE_LINE = re.compile(r"^\s*(`{3,}|~{3,})")
_CODE_SPAN = re.compile(r"(`+)(?!`)(.+?)\1(?!`)")
_HTML_COMMENT = re.compile(r"<!--.*?-->", re.DOTALL)
# A link destination: [text](<target> "title") or [text](target), not an image.
_INLINE_LINK = re.compile(r"(?<!!)\[(?:[^\[\]]|\[[^\]]*\])*\]\(\s*<?([^()\s<>]+)>?(?:\s+\"[^\"]*\")?\s*\)")
_DEFINITION_LINK = re.compile(r"^\s{0,3}\[[^\]]+\]:\s*<?(\S+?)>?\s*$", re.MULTILINE)


def _without_fenced_blocks(text: str) -> str:
    """Return `text` with the bodies of fenced code blocks blanked, fence lines included.

    A link inside an example is part of the example, not a link the page makes.
    """
    lines: list[str] = []
    fence: str | None = None
    for line in text.splitlines():
        opening = _FENCE_LINE.match(line)
        if fence is None:
            if opening:
                fence = opening.group(1)
                lines.append("")
            else:
                lines.append(line)
            continue
        lines.append("")
        if opening and opening.group(1)[0] == fence[0] and len(opening.group(1)) >= len(fence) and not line.strip()[len(opening.group(1)):]:
            fence = None
    return "\n".join(lines)


def _link_targets(text: str) -> list[str]:
    """Return every local link target in the prose of a Markdown page."""
    prose = _without_fenced_blocks(text)
    prose = _HTML_COMMENT.sub("", prose)
    prose = _CODE_SPAN.sub(lambda match: "`" * len(match.group(0)), prose)
    targets = _INLINE_LINK.findall(prose) + _DEFINITION_LINK.findall(prose)
    return [target for target in targets if not re.match(r"^[A-Za-z][A-Za-z0-9+.-]*:", target) and not target.startswith(("#", "/"))]


def verify_doc_links(pages: list[str]) -> list[str]:
    """Return the reasons a relative link in `pages` does not resolve to a file.

    A link to another site is the link author's claim, not this repository's; a link to a file that
    was renamed or never existed is a reader's dead end that nothing else reports. Anchors are not
    checked: a file that exists is what this can decide without rendering the page.
    """
    errors: list[str] = []
    for page in pages:
        with open(page, encoding="utf-8") as handle:
            text = handle.read()
        base = os.path.dirname(os.path.abspath(page))
        shown = os.path.relpath(page, REPO_ROOT)
        for number, target in enumerate(_link_targets(text)):
            path = urllib.parse.unquote(target.split("#", 1)[0].split("?", 1)[0])
            if not path or os.path.exists(os.path.join(base, path)):
                continue
            errors.append(f"{shown}: link to {target!r} does not resolve")
    return errors


# Doxygen 1.9.8 left `**` as text when a bold span opens with a code span - `**`x`**` rendered as
# "** x **" on the site - while GitHub renders it; 1.18.0 renders it too (measured). The standard's
# form is still `<b>`x`</b>`, the one spelling that renders on every version.
# An opening `**` sits at the start of a line or after a space; a closing one follows a character, and
# `**bold** \`code\`` is a span that ends before the code starts.
_BOLD_CODE_RE = re.compile(r"(?:^|(?<=\s))\*\*[ \t]*`", re.MULTILINE)


def verify_site_pages() -> list[str]:
    """Return the reasons a site page would show literal asterisks on the generated site."""
    errors: list[str] = []
    for page in SITE_PAGES:
        if not os.path.isfile(page):
            continue
        with open(page, encoding="utf-8") as handle:
            text = _without_fenced_blocks(handle.read())
        for number, line in enumerate(text.splitlines(), 1):
            if _BOLD_CODE_RE.search(line):
                errors.append(
                    f"{os.path.relpath(page, REPO_ROOT)}:{number}: a bold span that opens with a code span "
                    "is not the standard's form (Doxygen 1.9.8 left the `**` as text); write <b>`...`</b>"
                )
    return errors


def hand_written_pages() -> list[str]:
    """Return the Markdown pages this repository writes by hand, under docs/ and at its root."""
    pages = sorted(
        os.path.join(DOCS_DIR, name) for name in os.listdir(DOCS_DIR) if name.endswith(".md")
    )
    return pages + [page for page in LINKED_ROOT_PAGES if os.path.isfile(page)]


def verify_doc_examples() -> list[str]:
    """Return the reasons a marked documentation example is malformed.

    The marker check runs here because it needs no toolchain; that the examples *compile* is
    enforced by the build, which compiles them into `doc_examples` whenever it builds `tests`.
    """
    guides = [module.guide for module in MODULES]
    return extract_doc_examples.check(hand_written_pages(), guides)


# ── 3. Doxygen ────────────────────────────────────────────────────────────────


def doxygen_version(doxygen: str) -> str:
    """Return the version string reported by the doxygen binary, or "unknown"."""
    try:
        result = subprocess.run([doxygen, "--version"], capture_output=True, text=True, check=False)
    except OSError:
        return "unknown"
    first_line = (result.stdout or "").strip().splitlines()
    return first_line[0] if first_line else "unknown"


def find_doxygen() -> str | None:
    candidate = os.environ.get("DOXYGEN")
    if candidate and os.path.isfile(candidate):
        return candidate
    found = shutil.which("doxygen")
    if found:
        return found
    for suffix in ("bin/doxygen", "usr/bin/doxygen"):
        candidate = os.path.join(REPO_ROOT, ".tools", "doxygen", suffix)
        if os.path.isfile(candidate):
            return candidate
    return None


def render_doxyfile(output_dir: str, warn_log: str) -> str:
    """Return the Doxyfile for this run: the template with its placeholders substituted."""
    with open(DOXYFILE_TEMPLATE, encoding="utf-8") as handle:
        config = handle.read()
    config = config.replace("@DOXYGEN_OUTPUT_DIR@", output_dir)
    config = config.replace("@API_PUBLIC_INPUTS@", " \\\n" + " " * 24 + (" \\\n" + " " * 24).join(public_inputs()))
    config = config.replace("@API_MAINPAGE@", MAIN_PAGE)
    config = config.replace("@API_REPO_ROOT@", REPO_ROOT)
    config = config.replace("@DOXYGEN_WARNLOG@", warn_log)
    # Graphviz is optional: enable graphs when `dot` is available.
    config = config.replace(
        "HAVE_DOT               = NO", f"HAVE_DOT               = {'YES' if shutil.which('dot') else 'NO'}"
    )
    return config


def run(cmd: list[str]) -> int:
    return subprocess.call(cmd, cwd=REPO_ROOT)


# ── 5. Rendered sections ──────────────────────────────────────────────────────

# Where each section is rendered. Entries get their own block; a class member's sections go into its
# table cell, so the two are counted with different markers.
_ENTRY_MARKERS = {
    "param": "| Parameter | Description |",
    "return": "**Returns**",
    "exception": "**Throws**",
}
_CELL_MARKERS = {
    "param": "Parameters: ",
    "return": "Returns: ",
    "exception": "Throws: ",
}


def _count_sections(detailed_el) -> dict[str, int]:
    """Return 1 for each section kind this description carries.

    One, not the number of items: a marker is emitted **once per entity** (`| Parameter | Description |` per
    entity with parameters, `**Throws** per entity with exceptions), so counting items would over-expect by the
    number of parameters - which is how the first raw-XML attempt asked for 55 parameter tables where 17 are
    rendered.
    """
    counts = {"param": 0, "return": 0, "exception": 0}
    if detailed_el is None:
        return counts
    for listing in detailed_el.iter("parameterlist"):
        kind = listing.get("kind")
        if kind in ("param", "templateparam") and listing.findall("parameteritem"):
            counts["param"] = 1
        elif kind == "exception" and listing.findall("parameteritem"):
            counts["exception"] = 1
    if any(sect.get("kind") == "return" for sect in detailed_el.iter("simplesect")):
        counts["return"] = 1
    return counts


def _location_dir(element) -> str | None:
    location = element.find("location")
    if location is None or not location.get("file"):
        return None
    return os.path.dirname(os.path.abspath(location.get("file")))


def check_rendered_sections(xml_dir: str, md_path: str, module: Module) -> int:
    """Fail when `module`'s reference omits a section the headers document.

    The expectations come from the **raw Doxygen XML**, not from `gen_api_md.collect`. That is deliberate: the
    first version of this check counted the generator's own parse result, so a parser that dropped a kind dropped
    it from both sides and the check went green - the same self-cancelling failure the staleness comparison has,
    one layer up (#161 review A1).

    Three wrinkles, all load-bearing:

    - Doxygen repeats every member in its `file` compound as well as its namespace/class compound, so the walk is
      restricted to the four API compound kinds and deduplicated by memberdef id.
    - A namespace member renders as its own entry block; a class member renders inside its table cell. The
      expected counts are split the same way, or a correct reference would look short.
    - Only entities declared in `module`'s headers are expected: one Doxygen run covers every module, and each
      reference renders its own.
    """
    entry_counts = {"param": 0, "return": 0, "exception": 0}
    cell_counts = {"param": 0, "return": 0, "exception": 0}
    seen: set[str] = set()
    header_dir = os.path.abspath(module.header_dir)

    if not os.path.isfile(md_path):
        print(f"api_docs: [{module.key}] no reference at {md_path!r} to check.")
        return 1
    index_path = os.path.join(xml_dir, "index.xml")
    if not os.path.isfile(index_path):
        print(f"api_docs: no Doxygen index.xml in {xml_dir!r}.")
        return 1
    index = ET.parse(index_path).getroot()

    # Iterate the compounds the index lists rather than every file in the directory: the index is what the
    # generator reads, and a leftover XML file is not an entity of this build.
    for compound in index.findall("compound"):
        refid = compound.get("refid") or ""
        path = os.path.join(xml_dir, f"{refid}.xml")
        if not os.path.isfile(path):
            continue
        root = ET.parse(path).getroot()
        compounddef = root.find("compounddef")
        if compounddef is None:
            continue
        compound_kind = compounddef.get("kind")
        # A `file` compound is walked for the functions and variables outside every namespace, which the
        # generator files under their header like any other free entity.
        if compound_kind not in ("namespace", "class", "struct", "enum", "file"):
            continue
        # A non-public compound never becomes an entry, so counting its sections would over-expect and red a
        # consistent tree. `RenderGraphBuilder::RenderGraphNode` and friends are exactly this case today.
        if compounddef.get("prot") not in (None, "public"):
            continue
        if _location_dir(compounddef) != header_dir:
            continue

        # The compound's own description renders as an entry block - but only for a class/struct/enum. The
        # generator emits no entry for a namespace itself, so counting a namespace's own description would
        # over-expect the same way.
        if compound_kind in ("class", "struct", "enum") and _location_dir(compounddef) == header_dir:
            for key, value in _count_sections(compounddef.find("detaileddescription")).items():
                entry_counts[key] += value

        # The API surface is the public members of public sections - the same selection the generator makes, so
        # the two agree on *which* entities exist. What this check does not share is the section *parsing*.
        # A namespace's or a file's member renders as an entry block; a class member inside its table cell.
        free_scope = compound_kind in ("namespace", "file")
        for section in compounddef.iter("sectiondef"):
            section_kind = section.get("kind") or ""
            allowed = section_kind.startswith("public-") or (free_scope and section_kind in ("func", "var", "typedef", "enum", "define"))
            if not allowed:
                continue
            for member in section.findall("memberdef"):
                if member.get("prot") not in (None, "public"):
                    continue
                member_id = member.get("id") or ""
                if member_id and member_id in seen:
                    continue
                if member_id:
                    seen.add(member_id)
                target = entry_counts if free_scope else cell_counts
                for key, value in _count_sections(member.find("detaileddescription")).items():
                    target[key] += value

    with open(md_path, encoding="utf-8") as handle:
        rendered = handle.read()

    missing = []
    for scope, counts, markers in (
        ("entry", entry_counts, _ENTRY_MARKERS),
        ("member cell", cell_counts, _CELL_MARKERS),
    ):
        for section, expected in counts.items():
            marker = markers[section]
            actual = rendered.count(marker)
            if actual < expected:
                missing.append((scope, marker.strip("|* "), expected, actual))

    if not missing:
        return 0

    for scope, section, expected, actual in missing:
        print(
            f"api_docs: [{module.key}] {expected} documented '{section}' section(s) at {scope} level, "
            f"but the reference renders {actual}."
        )
    print("api_docs: the API reference is dropping documented sections (see #161).")
    return 1


# ── main ──────────────────────────────────────────────────────────────────────


def run_doxygen(doxygen: str, output_dir: str) -> int:
    """Run Doxygen into `output_dir`; return its exit status. The XML lands in `output_dir`/xml."""
    os.makedirs(output_dir, exist_ok=True)
    warn_log = os.path.join(output_dir, "doxygen-warnings.log")
    doxyfile_path = os.path.join(output_dir, "Doxyfile")
    with open(doxyfile_path, "w", encoding="utf-8") as handle:
        handle.write(render_doxyfile(output_dir, warn_log))

    # Doxygen does not clean its output directory: a `class*.xml` left by an older run survives and is picked up
    # by anything that walks the XML. That is how the section check came to expect 41 member-cell returns where the
    # reference renders 35 - the six extras were members of compounds that have since moved.
    xml_dir = os.path.join(output_dir, "xml")
    if os.path.isdir(xml_dir):
        shutil.rmtree(xml_dir)

    # A warning is reported by Doxygen itself, above its exit; the caller says what it means for the run.
    return run([doxygen, doxyfile_path])


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="verify the surfaces, the standard and the references")
    parser.add_argument("--self-test", action="store_true",
                        help="check the install-list parser itself, including a commented-out header (#299 review P1)")
    parser.add_argument("--coverage-only", action="store_true",
                        help="run Doxygen and the standard's checker, print every gap, and stop")
    parser.add_argument("--header", action="append", default=[], metavar="NAME.h",
                        help="with --coverage-only: report only these headers (repeatable) - the loop a header "
                             "author iterates in")
    parser.add_argument("--module", action="append", metavar="KEY",
                        help="limit generation, the section check and the staleness check to KEY (repeatable)")
    parser.add_argument("--output-dir",
                        default=os.environ.get("MUYO_API_DOCS_DIR") or os.environ.get("RENDER_GRAPH_DOCS_DIR")
                        or DOXYGEN_OUTPUT_DIR)
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()

    # 1. The surfaces are the contract, so a stale or incomplete classification fails before Doxygen is
    #    needed: that keeps the check useful on a machine without the docs toolchain.
    surface_errors: list[str] = []
    for module in MODULES:
        surface_errors += verify_header_classification(module)
        surface_errors += verify_install_lists(module)
        surface_errors += verify_public_header_self_containment(module)
    if surface_errors:
        print("api_docs: a stated public header surface is out of date:")
        for error in surface_errors:
            print(f"  - {error}")
        print("  Update scripts/api_docs.py, the guide's surface block and the install lists in CMakeLists.txt.")
        return 1

    # 2. The hand-written pages: links and example markers. `--coverage-only` is the loop a header
    #    author iterates in, so it stops after the comment rules and skips what it would not change.
    page_errors = [] if args.coverage_only else (
        verify_doc_links(hand_written_pages()) + verify_site_pages() + verify_doc_examples()
    )
    if page_errors:
        print("api_docs: the hand-written documentation has problems:")
        for error in page_errors:
            print(f"  - {error}")
        print('  See docs/DocumentationStandard.md, "Pages" and "Examples".')
        return 1

    doxygen = find_doxygen()
    if doxygen is None:
        print("api_docs: doxygen not found (set $DOXYGEN or see docs/README.md).")
        return 3

    selected = [module_by_key(key) for key in args.module] if args.module else list(MODULES)

    tmp: str | None = None
    if args.check:
        tmp = tempfile.mkdtemp(prefix="apidocs-")
        output_dir = os.path.join(tmp, "out")
    else:
        output_dir = os.path.abspath(args.output_dir)
    status = _generate(doxygen, output_dir, selected, args.check, args.coverage_only, args.header)

    if status != 0:
        if tmp:
            print(f"api_docs: the failing run is kept in {tmp}")
        return status
    print(f"api_docs: {'checks passed' if args.check else 'generated'} for "
          f"{', '.join(module.key for module in selected)} (doxygen {doxygen_version(doxygen)}).")
    if tmp:
        shutil.rmtree(tmp, ignore_errors=True)
    return 0


def _generate(doxygen: str, output_dir: str, selected: list[Module], check: bool, coverage_only: bool,
              headers: list[str]) -> int:
    """Run Doxygen into `output_dir` and take every module in `selected` through the remaining steps."""
    if run_doxygen(doxygen, output_dir) != 0:
        # Doxygen writes its XML before it exits with the warnings that failed it, so a `--coverage-only`
        # loop still has everything the checker reads: one comment problem at a time is the loop's point.
        if not coverage_only:
            print("api_docs: doxygen reported the problems above and did not pass.")
            return 1
        print("api_docs: doxygen reported the problems above; continuing to the comment rules.")
    xml_dir = os.path.join(output_dir, "xml")

    # 3. The standard.
    coverage_cmd = [sys.executable, COVERAGE_CHECKER, xml_dir]
    for module in selected:
        coverage_cmd += ["--module", module.key]
    for header in headers:
        coverage_cmd += ["--header", header]
    coverage_status = run(coverage_cmd)
    if coverage_status != 0:
        return coverage_status
    if coverage_only:
        return 0

    for module in selected:
        # 4. One Markdown reference per module. A --check renders into the temporary directory and
        #    compares; a generate run rewrites the checked-in file.
        reference = os.path.basename(module.reference)
        target_md = os.path.join(output_dir, reference) if check else module.reference
        if run([sys.executable, MD_GENERATOR, xml_dir, target_md, "--module", module.key]) != 0:
            return 1

        # 5. The reference has to *render* what the headers document. `gen_api_md.py` once emitted the brief
        #    only, so every `@param`/`@returns`/`@throws` was dropped silently - a contract that exists only in
        #    source is one a caller cannot see (#161). The staleness check cannot catch that class, because a
        #    generator that drops a section deterministically regenerates a file that matches itself.
        if check_rendered_sections(xml_dir, target_md, module) != 0:
            return 1

        # 6. The checked-in reference is what the generator produces.
        if check and not _reference_is_current(module, target_md, doxygen):
            return 1
    return 0


def _reference_is_current(module: Module, regenerated: str, doxygen: str) -> bool:
    """Return True when the checked-in reference is byte-identical to a fresh generation."""
    checked_in = module.reference
    if not os.path.isfile(checked_in):
        print(f"api_docs: {checked_in} is missing; run without --check to create it.")
        return False
    if filecmp.cmp(checked_in, regenerated, shallow=False):
        return True
    print(f"api_docs: {os.path.relpath(checked_in, REPO_ROOT)} is out of date; regenerate it.")
    print(f"  regenerated with doxygen {doxygen_version(doxygen)} (see docs/README.md for the")
    print("  expected version). If the only difference is a qualifier such as `constexpr`,")
    print("  check the version before treating it as real drift.")
    return False


if __name__ == "__main__":
    raise SystemExit(main())
