#!/usr/bin/env python3
"""Extract the compile-checked C++ examples from the documentation pages.

A guide's complete usage examples carry a marker, and the build compiles them against the public
targets (`doc_examples`, CMakeLists.txt). That is what keeps a guide honest when the API moves: the
RenderGraph quick start named a service that #272/#285 had removed, and nothing noticed until the
example was compiled.

Marker
------
    <!-- example: device_init.cpp -->
    ```cpp
    #include "VkRenderDevice.h"

    void BringUpDevice(Muyo::VkRenderDevice& device)
    {
        device.Initialize({}, {});
    }
    ```

The marker names the example - lower-case, ``.cpp``, unique across every page - and the next
fenced block is its body. The body is what a reader would type after the includes: function and
type definitions, not statements at file scope. Each example becomes one translation unit:

- ``#include`` lines are hoisted above the wrapper namespace, so a guide shows the headers a
  caller needs and the example still compiles. A conditional include (inside ``#if`` /
  ``#ifdef``) is rejected rather than silently changed.
- The rest is wrapped in ``namespace doc_examples::<name> { ... }``, so two examples may use the
  same helper names.

A marker inside a fenced block is documentation *about* the marker, not an example.

Usage
-----
    extract_doc_examples.py <page.md>... --out-dir DIR [--unity FILE]
    extract_doc_examples.py <page.md>... --check [--require-example <page.md>]...

``--check`` reports malformed markers and, for each ``--require-example`` page, a page with no
example. Exit status 0 when fine, 1 otherwise.
"""

from __future__ import annotations

import argparse
import os
import re
import sys
import tempfile
from dataclasses import dataclass

MARKER_RE = re.compile(r"^<!--\s*example:\s*([A-Za-z0-9_.-]+)\s*-->\s*$")
FENCE_RE = re.compile(r"^\s*(`{3,}|~{3,})\s*([A-Za-z0-9_+-]*)\s*$")
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*[<"][^>"]+[>"]')
NAME_RE = re.compile(r"^[a-z0-9_]+\.cpp$")
CPP_LANGUAGES = {"cpp", "c++"}
CONDITIONAL_RE = re.compile(r"^\s*#\s*(if|ifdef|ifndef)\b")
END_CONDITIONAL_RE = re.compile(r"^\s*#\s*endif\b")
WRAPPER_NAMESPACE = "doc_examples"
UNITY_FILE = "all_examples.cpp"


@dataclass(frozen=True)
class Example:
    """One marked example: where it lives and what it says."""

    name: str
    page: str
    line: int  # 1-based line of the marker.
    body: list[str]


def _shown(path: str) -> str:
    """Return `path` relative to the working directory when that does not climb out of it."""
    relative = os.path.relpath(path)
    return relative if not relative.startswith("..") else path


def _fence(line: str) -> tuple[str, str] | None:
    """Return (fence characters, info string) when `line` opens or closes a fenced block."""
    match = FENCE_RE.match(line)
    return (match.group(1), match.group(2)) if match else None


def _closes(line: str, opening: str) -> bool:
    """Return True when `line` is the closing fence of a block opened with `opening`."""
    marker = _fence(line)
    return marker is not None and marker[0][0] == opening[0] and len(marker[0]) >= len(opening) and not marker[1]


def collect(pages: list[str]) -> tuple[list[Example], list[str]]:
    """Return every marked example in `pages`, and the reasons a marker is malformed.

    Both are returned together: a page with one broken marker may still have well-formed examples
    after it, and a report that stopped at the first would hide the rest.
    """
    examples: list[Example] = []
    errors: list[str] = []
    for page in pages:
        with open(page, encoding="utf-8") as handle:
            lines = handle.read().splitlines()
        shown_page = _shown(page)
        index = 0
        while index < len(lines):
            line = lines[index]
            marker = MARKER_RE.match(line)
            if marker:
                name = marker.group(1)
                where = f"{shown_page}:{index + 1}"
                if not NAME_RE.match(name):
                    errors.append(f"{where}: example name {name!r} must be lower-case and end in .cpp")
                body_line = index + 1
                while body_line < len(lines) and not lines[body_line].strip():
                    body_line += 1
                opened = _fence(lines[body_line]) if body_line < len(lines) else None
                if opened is None or opened[1] not in CPP_LANGUAGES:
                    found = f"a `{opened[1] or 'plain'}` block" if opened else "the end of the page"
                    errors.append(
                        f"{where}: example {name!r} must be followed by a ```cpp block, found {found}"
                    )
                    index += 1
                    continue
                close_line = body_line + 1
                while close_line < len(lines) and not _closes(lines[close_line], opened[0]):
                    close_line += 1
                if close_line == len(lines):
                    errors.append(f"{where}: example {name!r} is not closed")
                    index = len(lines)
                    continue
                examples.append(Example(name, page, index + 1, lines[body_line + 1 : close_line]))
                index = close_line + 1
                continue
            opened = _fence(line)
            if opened:
                # An ordinary fenced block: skip it, so a marker shown as documentation is not read
                # as an example.
                index += 1
                while index < len(lines) and not _closes(lines[index], opened[0]):
                    index += 1
            index += 1

    seen: dict[str, str] = {}
    for example in examples:
        first = seen.get(example.name)
        if first is not None:
            errors.append(
                f"{_shown(example.page)}:{example.line}: example name {example.name!r} is already "
                f"used at {first}; names are translation-unit names and must be unique"
            )
        else:
            seen[example.name] = f"{_shown(example.page)}:{example.line}"
    return examples, errors


def _split(body: list[str], where: str) -> tuple[list[str], list[str]]:
    """Return (includes, rest) for an example body, hoisting the includes.

    An include inside a conditional is an error rather than a hoist: moving it out of its ``#if``
    would compile the example the reader did not write.
    """
    includes: list[str] = []
    rest: list[str] = []
    depth = 0
    for offset, line in enumerate(body):
        if CONDITIONAL_RE.match(line):
            depth += 1
        elif END_CONDITIONAL_RE.match(line):
            depth -= 1
        if INCLUDE_RE.match(line):
            if depth > 0:
                raise ValueError(f"{where}:{offset + 1}: a conditional #include is not supported in an example")
            includes.append(line.strip())
        else:
            rest.append(line)
    return includes, rest


def _translation_unit(example: Example) -> str:
    """Return the C++ translation unit for `example`."""
    shown_page = _shown(example.page)
    where = f"{shown_page}:{example.line}"
    includes, rest = _split(example.body, where)
    stem = example.name[: -len(".cpp")]
    lines = [f'// Generated by scripts/extract_doc_examples.py from {where} (example "{example.name}"). '
             "Do not edit; edit the documentation page."]
    lines.extend(dict.fromkeys(includes))
    lines.append(f"namespace {WRAPPER_NAMESPACE}::{stem} {{")
    lines.extend(rest)
    lines.append(f"}}  // namespace {WRAPPER_NAMESPACE}::{stem}")
    return "\n".join(lines).rstrip() + "\n"


def _file_name(example: Example) -> str:
    """Return the translation-unit file name: `<page stem>__<example name>`."""
    stem = os.path.splitext(os.path.basename(example.page))[0]
    return f"{stem}__{example.name}"


def write_all(examples: list[Example], out_dir: str, unity: str | None = None) -> list[str]:
    """Write one translation unit per example into `out_dir`, and the unity file that includes them all.

    The unity file is what the build compiles: an example added to a page is picked up by the next
    build without a re-configure, because the target's source list never changes.
    """
    os.makedirs(out_dir, exist_ok=True)
    written: list[str] = []
    for example in examples:
        path = os.path.join(out_dir, _file_name(example))
        with open(path, "w", encoding="utf-8") as handle:
            handle.write(_translation_unit(example))
        written.append(path)
    unity_path = unity or os.path.join(out_dir, UNITY_FILE)
    lines = [
        "// Generated by scripts/extract_doc_examples.py: one translation unit per documentation example. "
        "Do not edit."
    ]
    lines.extend(f'#include "{_file_name(example)}"' for example in examples)
    with open(unity_path, "w", encoding="utf-8") as handle:
        handle.write("\n".join(lines) + "\n")
    return written


def check(pages: list[str], require_example: list[str]) -> list[str]:
    """Return every reason the marked examples are not well-formed."""
    examples, errors = collect(pages)
    errors = list(errors)
    for example in examples:
        try:
            _split(example.body, f"{_shown(example.page)}:{example.line}")
        except ValueError as error:
            errors.append(str(error))
        if not any(line.strip() for line in example.body):
            errors.append(f"{_shown(example.page)}:{example.line}: example {example.name!r} is empty")
    have = {example.page for example in examples}
    for page in require_example:
        if page not in have:
            errors.append(f"{_shown(page)}: has no compile-checked example; mark one with `<!-- example: name.cpp -->`")
    return errors


def self_test() -> int:
    """Check the extractor against a synthetic page and the failure shapes it claims to reject."""
    failures: list[str] = []
    page = os.path.join(tempfile.mkdtemp(prefix="docexamples-"), "Guide.md")
    with open(page, "w", encoding="utf-8") as handle:
        handle.write(
            "Intro.\n\n"
            "<!-- example: device_init.cpp -->\n"
            "```cpp\n"
            '#include "VkRenderDevice.h"\n'
            "\n"
            "void BringUpDevice(Muyo::VkRenderDevice& device)\n"
            "{\n"
            "    device.Initialize({}, {});\n"
            "}\n"
            "```\n\n"
            "The marker is written like this:\n\n"
            "```markdown\n"
            "<!-- example: not_an_example.cpp -->\n"
            "```\n\n"
            "<!-- example: shell.cpp -->\n"
            "```sh\n"
            "true\n"
            "```\n"
        )
    out_dir = tempfile.mkdtemp(prefix="docexamples-out-")

    examples, errors = collect([page])
    if [example.name for example in examples] != ["device_init.cpp"]:
        failures.append(f"collected {[e.name for e in examples]}, expected only device_init.cpp")
    if len(errors) != 1 or "must be followed by a ```cpp block" not in errors[0]:
        failures.append(f"errors {errors}, expected exactly one wrong-language report")

    written = write_all(examples, out_dir, os.path.join(out_dir, "unity.cpp"))
    with open(written[0], encoding="utf-8") as handle:
        unit = handle.read()
    lines = unit.splitlines()
    include_index = lines.index('#include "VkRenderDevice.h"')
    namespace_index = lines.index("namespace doc_examples::device_init {")
    if not include_index < namespace_index:
        failures.append("the include was not hoisted above the wrapper namespace")
    if "device.Initialize({}, {});" not in unit:
        failures.append("the example body was not preserved")
    with open(os.path.join(out_dir, "unity.cpp"), encoding="utf-8") as handle:
        unity = handle.read()
    if f'#include "{os.path.basename(written[0])}"' not in unity:
        failures.append("the unity file does not include the example")

    with open(page, "a", encoding="utf-8") as handle:
        handle.write("<!-- example: device_init.cpp -->\n```cpp\n```\n")
    second = check([page], [page])
    joined = "\n".join(second)
    if "is already used" not in joined or "is empty" not in joined:
        failures.append(f"check() did not report the duplicate name and the empty body: {second}")

    conditional = os.path.join(os.path.dirname(page), "Other.md")
    with open(conditional, "w", encoding="utf-8") as handle:
        handle.write("<!-- example: cond.cpp -->\n```cpp\n#ifdef FEATURE_RAY_TRACING\n#include <x>\n#endif\n```\n")
    third = check([conditional], [])
    if len(third) != 1 or "conditional #include" not in third[0]:
        failures.append(f"check() did not reject the conditional include: {third}")
    clean = os.path.join(os.path.dirname(page), "Clean.md")
    with open(clean, "w", encoding="utf-8") as handle:
        handle.write("<!-- example: clean.cpp -->\n```cpp\nvoid Clean() {}\n```\n")
    if check([clean], [clean]):
        failures.append(f"check() rejected a well-formed page: {check([clean], [clean])}")
    # A broken marker on one page does not hide a missing example on another.
    fifth = check([page], [page, clean])
    if not any("Clean.md" in error and "has no compile-checked example" in error for error in fifth):
        failures.append(f"check() did not report the page that lacks an example: {fifth}")

    if failures:
        for failure in failures:
            print(f"extract_doc_examples: self-test: {failure}")
        return 1
    print("extract_doc_examples: self-test OK (markers, hoisting, unity file, duplicates, empty and conditional bodies)")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("pages", nargs="*", help="Markdown pages to read")
    parser.add_argument("--out-dir", help="write one translation unit per example here, plus " + UNITY_FILE)
    parser.add_argument("--unity", help="where to write the unity file (default: <out-dir>/" + UNITY_FILE + ")")
    parser.add_argument("--check", action="store_true", help="verify the markers and stop")
    parser.add_argument(
        "--require-example", action="append", default=[], metavar="PAGE",
        help="fail when PAGE carries no example (repeatable)",
    )
    parser.add_argument("--self-test", action="store_true", help="check the extractor itself")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()

    if not args.pages:
        parser.error("name at least one Markdown page")
    pages = [os.path.abspath(page) for page in args.pages]

    if args.check:
        errors = check(pages, args.require_example)
        for error in errors:
            print(f"doc examples: {error}")
        if errors:
            print("doc examples: malformed; see docs/DocumentationStandard.md, \"Examples\".")
            return 1
        print("doc examples: markers OK")
        return 0

    if not args.out_dir:
        parser.error("--out-dir is required unless --check or --self-test is given")
    try:
        examples, errors = collect(pages)
    except ValueError as error:
        print(f"doc examples: {error}")
        return 1
    if errors:
        for error in errors:
            print(f"doc examples: {error}")
        return 1
    written = write_all(examples, args.out_dir, args.unity)
    print(f"doc examples: wrote {len(written)} translation unit(s) to {args.out_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
