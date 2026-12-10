#!/usr/bin/env python3
"""Enforce the documentation standard on the stated public surface.

Reads the Doxygen XML of every documented module (scripts/api_docs.py, `MODULES`) and fails when a
public entity breaks one of the rules the standard makes mechanical. docs/DocumentationStandard.md
states each rule and where it comes from; this is the list of what is checked, with the rule's id:

  A1 documented   Every public entity has a description: class, struct, enum, enumerator, field,
                  alias, macro, function, namespace.
  A2 summary      The description opens with a sentence that says what the entity is. A `@return`
                  on its own is not a summary, because the class lists and member tables of the
                  generated site show only the first sentence.
  A3 parameters   Every named parameter of a function is documented. Special members (a destructor,
                  a copy or move operation, a comparison operator) are exempt.
  A4 returns      Every function that returns something documents what.
  A5 failure      A function whose implementation throws documents the exception, and one whose
                  implementation aborts (`VK_ASSERT`, `FatalAbort`) says so. This is a floor, not a
                  ceiling: it reads the function's own body, not what that body calls.
  A6 file         Every public header has a `@file` brief saying what it contains.
  A9 parsed       Doxygen renders each description as written: no code span is left as text, and no
                  paragraph becomes a verbatim block. The check reads the XML back for those two
                  rendering defects (a stray backtick, a `<verbatim>` block). It does NOT see the
                  abbreviation rule: a summary whose first sentence ends at `e.g.` / `i.e.` / `etc.`
                  is cut there by JAVADOC_AUTOBRIEF on every Doxygen version (measured on 1.9.8 and
                  1.18.0), but nothing here greps a brief for the abbreviations - that half of the
                  rule is review-enforced, not machine-checked. An apostrophe inside a single-backtick
                  code span broke on 1.9.8 and renders correctly on 1.18.0 (measured). It also covers
                  the guide pages.

What is deliberately *not* checked here - lifetime and ownership notes, preconditions, whether a
description is true - is review's half of the standard.

Usage
-----
    check_api_coverage.py <doxygen-xml-dir> [--module KEY]... [--header NAME.h]... [--json]
    check_api_coverage.py --self-test

Exit status 0 when every checked entity passes, 1 otherwise.
"""

from __future__ import annotations

import argparse
import copy
import json
import os
import re
import sys
import tempfile
import xml.etree.ElementTree as ET
from dataclasses import asdict, dataclass

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "scripts"))
import api_docs  # noqa: E402  (the import path is set up just above)

# Compound kinds that make up the public API surface.
API_COMPOUND_KINDS = {"class", "struct", "enum", "union", "namespace"}

# sectiondef kinds that carry public API members.
PUBLIC_SECTION_PREFIXES = ("public-",)
FREE_SECTION_KINDS = {"enumvalue", "func", "var", "typedef", "enum", "define"}

# Member kinds the rules apply to. A kind absent here is not an API entity (a friend declaration,
# a signal, a property).
RULE_KINDS = {"class", "struct", "enum", "union", "interface", "function", "variable", "typedef", "enumvalue", "define"}

# Children of a <para> that are sections rather than prose. A paragraph made only of these carries
# no summary.
_SECTION_TAGS = {
    "parameterlist", "simplesect", "itemizedlist", "orderedlist", "programlisting", "verbatim", "table",
    "xrefsect", "sect1", "sect2", "sect3", "sect4", "anchor", "hruler", "image", "dotfile", "toc",
}

RULE_HINTS = {
    "A1": "add a Doxygen description (`/// One line.` above it, `///< One line.` after a field or enumerator)",
    "A2": "open the description with a sentence that says what the entity is; a `@return` alone is not a summary",
    "A3": "document the parameter(s) with `@param <name> ...`",
    "A4": "document the return value with `@return ...`",
    "A5": "state the failure mode: `@throws std::runtime_error if ...` for a throw, "
          "`@note Aborts via \\`VK_ASSERT\\` if ...` for an abort",
    "A6": "add `/// @file` and `/// @brief <what the header contains>` at the top of the header",
    "A9": "write an apostrophe inside a code span as `` ``Node 'N' ...`` `` (double backticks); the "
          "abbreviation rule (no `e.g.` / `i.e.` / `etc.` in a summary's first sentence - use *for "
          "example*) is review-enforced, this check does not see it",
}


@dataclass(frozen=True)
class Finding:
    """One entity that breaks one rule."""

    rule: str
    entity: str
    kind: str
    header: str
    detail: str
    hint: str


# ── Doxygen XML helpers ───────────────────────────────────────────────────────


def _text(element: ET.Element | None) -> str:
    if element is None:
        return ""
    return " ".join("".join(element.itertext()).split())


def _prose_paragraphs(detailed: ET.Element | None) -> list[str]:
    """Return the prose of each top-level paragraph, with its sections removed.

    `@param`, `@return`, `@note` and the other sections are children of the `<para>` that carries
    the text they follow, so a paragraph's prose is the paragraph minus those children.
    """
    if detailed is None:
        return []
    paragraphs: list[str] = []
    for para in detailed.findall("para"):
        trimmed = copy.deepcopy(para)
        for child in list(trimmed):
            if child.tag in _SECTION_TAGS:
                trimmed.remove(child)
        text = _text(trimmed)
        if text:
            paragraphs.append(text)
    return paragraphs


def _summary(member: ET.Element) -> str:
    """Return the entity's summary: its brief, or the first sentence of its description.

    The two spellings exist because a `///` block is a brief when it is one paragraph and a
    detailed description otherwise (JAVADOC_AUTOBRIEF splits the first sentence out of a longer
    one); both are "the sentence a reader sees first".
    """
    brief = _text(member.find("briefdescription"))
    return brief or next(iter(_prose_paragraphs(member.find("detaileddescription"))), "")


def _unparsed(element: ET.Element | None) -> str:
    """Return why Doxygen left `element` unparsed, or an empty string when it rendered as written.

    Doxygen's markdown has blind spots that turn prose into visible markup instead of failing: on
    1.9.8 a code span with an apostrophe in it stayed as text with a stray backtick (1.18.0 renders
    it correctly, measured), and a paragraph can become a verbatim block. Both show on the published
    site as literal characters, so a description is read back from the XML to catch them. This does
    not catch the abbreviation rule (a summary cut at `e.g.`): that is review-enforced, see the module
    docstring.
    """
    if element is None:
        return ""
    if next(element.iter("verbatim"), None) is not None:
        return "a paragraph became a verbatim block"
    prose = copy.deepcopy(element)
    for listing in list(prose.iter("programlisting")):
        # A code listing is code: a backtick in it is a character, not markup left unparsed.
        for parent in prose.iter():
            if listing in list(parent):
                parent.remove(listing)
                break
    text = _text(prose)
    index = text.find("`")
    if index >= 0:
        return f"a code span is left as text near {text[max(0, index - 40): index + 40].strip()!r}"
    return ""


def _is_documented(member: ET.Element) -> bool:
    return bool(_text(member.find("briefdescription")) or _text(member.find("detaileddescription")))


def _public_section(kind: str) -> bool:
    return kind.startswith(PUBLIC_SECTION_PREFIXES) or kind in FREE_SECTION_KINDS


def _location(element: ET.Element) -> ET.Element | None:
    return element.find("location")


def _header_of(element: ET.Element) -> str:
    location = _location(element)
    return os.path.basename((location.get("file") if location is not None else "") or "Unknown")


def _exception_docs(detailed: ET.Element | None) -> bool:
    if detailed is None:
        return False
    return any(
        listing.get("kind") == "exception" and listing.findall("parameteritem")
        for listing in detailed.iter("parameterlist")
    )


def _has_return_doc(detailed: ET.Element | None) -> bool:
    if detailed is None:
        return False
    return any(sect.get("kind") == "return" and _text(sect) for sect in detailed.iter("simplesect"))


_COMPARISON_OPERATORS = {"operator==", "operator!=", "operator<", "operator<=", "operator>", "operator>=", "operator<=>"}


def _is_comparison(name: str) -> bool:
    """Return True for a value comparison, which the type documents once rather than per operator."""
    return name in _COMPARISON_OPERATORS


def _is_special_member(name: str, argsstring: str, class_name: str) -> bool:
    """Return True for a member whose parameters need no description of their own.

    A destructor, a defaulted or deleted copy or move operation, and an assignment operator have
    nothing to say about a parameter that the signature does not already say.
    """
    if name.startswith("~") or name == "operator=" or _is_comparison(name):
        return True
    if name == class_name:
        # Doxygen appends `= delete` / `= default` to the argument string of a special member.
        arguments = " ".join(argsstring.split()).split("=")[0].strip()
        return arguments in {"()", f"(const {class_name} &)", f"({class_name} &&)"}
    return False


# ── Function definitions in the sources (rule A5) ─────────────────────────────

_CONTROL_KEYWORDS = {"if", "for", "while", "switch", "catch", "return", "sizeof", "alignof", "decltype", "defined"}
_OPERATOR = r"operator(?:\s*(?:\(\)|\[\]|<=>|==|!=|<=|>=|\+\+|--|<<|>>|&&|\|\||[-+*/<>=!~%&|^,])|\s*\w+)"
_HEAD_WINDOW = 1500

# The text between a function's name and the `{` of its body: the parameter list, then whatever a
# definition may trail - qualifiers, a trailing return type, or a constructor's initializer list.
# The pattern is matched against a window that ends at the `{`, hence the `$`.
_DEF_HEAD_RE = re.compile(
    r"(?P<scope>(?:\w+::)*)"
    rf"(?P<name>~?\w+|{_OPERATOR})"
    r"\s*\((?P<params>[^()]*(?:\([^()]*\)[^()]*)*)\)"
    r"(?P<tail>(?:\s*\b(?:const|noexcept|override|final)\b|\s*->\s*[\w:<>,\s&*]+|\s*:\s*[^{};]*)*?)"
    r"\s*$"
)
_SCOPE_RE = re.compile(r"\b(?P<kind>class|struct|namespace|enum)\s+(?P<name>\w+)\s*(?:final\s*)?(?::[^{}]*)?$")
_NAMESPACE_RE = re.compile(r"^\s*namespace\s+(?:\w+::)*(\w+)\s*\{", re.MULTILINE)
_CONTROL_HEAD_RE = re.compile(r"\b(?:if|for|while|switch|catch|else|do|try)\b")

_THROW_RE = re.compile(r"\bthrow\b")
_FATAL_THROW_RE = re.compile(r"\bFatalError\s*\(")
_ABORT_RE = re.compile(r"\b(?:VK_ASSERT|FatalAbort|abort|terminate)\s*\(")


@dataclass(frozen=True)
class Definition:
    """A function definition found in a source file."""

    file: str
    line: int
    name: str
    class_name: str  # The class it is a member of, or "" for a free function.
    arity: int  # Number of parameters; overloads are told apart by it.
    body: str  # The body with comments and string literals blanked.

    @property
    def where(self) -> str:
        return f"{os.path.basename(self.file)}:{self.line}"


_RAW_PREFIX_RE = re.compile(r"(?:^|[^A-Za-z0-9_])((?:u8|[uUL])?)R$")
_RAW_DELIM_RE = re.compile(r"([^()\\ \t\n]{0,16})\(")


def mask(text: str) -> str:
    """Return `text` with comments and string and character literals blanked, length preserved.

    A brace or the word `throw` inside a comment or a literal is not code, and counting it as code
    is how a brace matcher loses its place and a checker reports a throw nobody wrote.
    """
    out = list(text)
    count = len(text)

    def blank(start: int, end: int) -> None:
        for index in range(start, min(end, count)):
            if out[index] != "\n":
                out[index] = " "

    def word_char(at: int) -> bool:
        return at >= 0 and (text[at].isalnum() or text[at] == "_")

    index = 0
    while index < count:
        char = text[index]
        if text.startswith("//", index):
            end = text.find("\n", index)
            end = count if end < 0 else end
            blank(index, end)
            index = end
        elif text.startswith("/*", index):
            end = text.find("*/", index + 2)
            end = count if end < 0 else end + 2
            blank(index, end)
            index = end
        elif char == '"':
            # A string literal. A raw one - `R"delim( ... )delim"`, with an optional encoding
            # prefix - runs to its own delimiter, not to the next quote or newline.
            prefix = _RAW_PREFIX_RE.search(text[max(0, index - 4):index + 1])
            if prefix:
                delim = _RAW_DELIM_RE.match(text, index + 1)
                closing = ")" + (delim.group(1) if delim else "") + '"'
                end = text.find(closing, index + 1)
                end = count if end < 0 else end + len(closing)
            else:
                end = index + 1
                while end < count and text[end] != '"' and text[end] != "\n":
                    end += 2 if text[end] == "\\" else 1
                end = min(end + 1, count)
            blank(index, end)
            index = end
        elif char == "'" and not word_char(index - 1):
            # A character literal, unless the quote is a digit separator (`1'000`).
            end = index + 1
            while end < count and text[end] != "'" and text[end] != "\n":
                end += 2 if text[end] == "\\" else 1
            end = min(end + 1, count)
            blank(index, end)
            index = end
        else:
            index += 1
    return "".join(out)


def _matching_brace(masked: str, opening: int) -> int:
    """Return the index of the `}` that closes the `{` at `opening`, or the end of the text."""
    depth = 0
    for index in range(opening, len(masked)):
        if masked[index] == "{":
            depth += 1
        elif masked[index] == "}":
            depth -= 1
            if depth == 0:
                return index
    return len(masked)


def _scope_of(masked: str, opening: int) -> tuple[str, str] | None:
    """Return (kind, name) of the class, struct, namespace or enum whose body opens at `opening`.

    `kind` is "class" for a class, struct or enum - the scopes a member function can belong to -
    and "namespace" for a namespace, which it cannot. A free function inside `namespace Muyo {`
    must not be attributed to a class called Muyo.
    """
    start = max(masked.rfind(marker, 0, opening) for marker in ";}{") + 1
    segment = masked[start:opening]
    if _CONTROL_HEAD_RE.search(segment) and not re.search(r"\b(?:class|struct|namespace)\b", segment):
        return None
    match = _SCOPE_RE.search(segment)
    if not match:
        return None
    return ("namespace" if match.group("kind") == "namespace" else "class", match.group("name"))


def _arity(params: str) -> int:
    """Return the number of parameters in a parameter list's text."""
    depth = 0
    commas = 0
    for char in params:
        if char in "(<[":
            depth += 1
        elif char in ")>]":
            depth -= 1
        elif char == "," and depth == 0:
            commas += 1
    return commas + 1 if params.strip() else 0


def namespace_names(text: str) -> set[str]:
    """Return the names of the namespaces opened in `text`."""
    return set(_NAMESPACE_RE.findall(mask(text)))


def find_definitions(text: str, file: str, namespaces: set[str] = frozenset()) -> list[Definition]:
    """Return every function definition in `text`, with its body.

    A `{` opens a function body when the text before it reads as a signature: a name, a
    parameter list, and nothing between the `)` and the `{` that a definition cannot have there.
    Everything else it opens - a class, a namespace, a bare block, a lambda's call operator - is
    pushed as scope context so that an inline member is attributed to its class.

    `namespaces` names the namespaces of the module: a definition spelled `void Muyo::Free()` is a
    free function, and only the namespace list tells it apart from `void Class::Method()`.
    """
    masked = mask(text)
    definitions: list[Definition] = []
    scopes: list[tuple[str, str] | None] = []
    index = 0
    while index < len(masked):
        char = masked[index]
        if char == "{":
            head = masked[max(0, index - _HEAD_WINDOW):index]
            match = _DEF_HEAD_RE.search(head)
            name = match.group("name") if match else ""
            before = head[: match.start("name")] if match else ""
            if match and name not in _CONTROL_KEYWORDS and not before.endswith(("case ", "case\t")):
                end = _matching_brace(masked, index)
                explicit = [part for part in match.group("scope").split("::") if part]
                # `A::B::f()` belongs to the class B; `Ns::f()` is free, which only the namespace
                # list can tell; an inline definition belongs to the nearest enclosing class.
                if len(explicit) >= 2 or (len(explicit) == 1 and explicit[0] not in namespaces):
                    class_name = explicit[-1]
                else:
                    class_name = next((name for scope in reversed(scopes) if scope for name in [scope[1]] if scope[0] == "class"), "")
                definitions.append(
                    Definition(
                        file=file,
                        line=text.count("\n", 0, index) + 1,
                        name=name,
                        class_name=class_name,
                        arity=_arity(match.group("params")),
                        body=masked[index + 1 : end],
                    )
                )
                index = end + 1
                continue
            scopes.append(_scope_of(masked, index))
        elif char == "}":
            if scopes:
                scopes.pop()
        index += 1
    return definitions


class Definitions:
    """The function definitions of every documented module, indexed by (class, name, arity)."""

    def __init__(self, modules: list[api_docs.Module]):
        self._by_key: dict[tuple[str, str, int], list[Definition]] = {}
        for module in modules:
            sources: dict[str, str] = {}
            namespaces: set[str] = set()
            for name in sorted(os.listdir(module.header_dir)):
                if not name.endswith((".h", ".cpp")):
                    continue
                path = os.path.join(module.header_dir, name)
                with open(path, encoding="utf-8") as handle:
                    sources[path] = handle.read()
                namespaces |= namespace_names(sources[path])
            for path, text in sources.items():
                for definition in find_definitions(text, path, namespaces):
                    self._by_key.setdefault((definition.class_name, definition.name, definition.arity), []).append(definition)

    def of(self, class_name: str, name: str, arity: int) -> list[Definition]:
        return self._by_key.get((class_name, name, arity), [])


# ── The rules ─────────────────────────────────────────────────────────────────


def _member_arity(member: ET.Element) -> int:
    return sum(1 for param in member.findall("param") if param.find("declname") is not None) or len(member.findall("param"))


def _check_member(member: ET.Element, compound_name: str, class_name: str, definitions: Definitions | None) -> list[Finding]:
    """Return every rule a public member breaks."""
    name = member.findtext("name") or ""
    kind = member.get("kind") or ""
    if not name or kind not in RULE_KINDS or _is_comparison(name):
        return []
    header = _header_of(member)
    entity = f"{compound_name}::{name}" if compound_name else name
    brief = member.find("briefdescription")
    detailed = member.find("detaileddescription")
    findings: list[Finding] = []

    def add(rule: str, detail: str) -> None:
        findings.append(Finding(rule, entity, kind, header, detail, RULE_HINTS[rule]))

    if not _is_documented(member):
        add("A1", "no description")
        return findings
    for element in (brief, detailed):
        reason = _unparsed(element)
        if reason:
            add("A9", reason)
    if not _summary(member):
        add("A2", "no summary")

    if kind == "function":
        argsstring = member.findtext("argsstring") or ""
        special = _is_special_member(name, argsstring, class_name)
        documented = {
            _text(item.find("parameternamelist/parametername"))
            for listing in (detailed.iter("parameterlist") if detailed is not None else [])
            if listing.get("kind") == "param"
            for item in listing.findall("parameteritem")
        }
        named = [param.findtext("declname") for param in member.findall("param") if param.find("declname") is not None]
        if named and not special:
            for param_name in named:
                if param_name not in documented:
                    add("A3", f"parameter `{param_name}` is not documented")

        # A `constexpr` or `explicit` constructor has no return type; Doxygen renders the qualifier in
        # the type's place, and it must not read as one.
        return_type = re.sub(r"\b(?:constexpr|explicit|inline|static|virtual|friend)\b", "", _text(member.find("type"))).strip()
        if return_type and return_type != "void" and not special and not name.startswith("operator"):
            if not _has_return_doc(detailed):
                add("A4", f"returns `{return_type}` but has no `@return`")

        # A defaulted or deleted copy or move operation shares the arity of a real constructor, and the
        # lookup below cannot tell the two apart by parameter type; it has no body to read anyway.
        if definitions is not None and not special:
            bodies = definitions.of(class_name, name, _member_arity(member))
            description = " ".join(
                part for part in (_text(brief), _text(detailed)) if part
            )
            if any(_THROW_RE.search(body.body) or _FATAL_THROW_RE.search(body.body) for body in bodies):
                if not _exception_docs(detailed):
                    add("A5", f"throws ({', '.join(sorted({body.where for body in bodies}))}) but documents no `@throws`")
            if any(_ABORT_RE.search(body.body) for body in bodies):
                if not re.search(r"\babort", description, re.IGNORECASE):
                    add("A5", f"aborts ({', '.join(sorted({body.where for body in bodies}))}) but never says so")
    return findings


def check(xml_dir: str, modules: list[api_docs.Module], headers: set[str] | None = None) -> list[Finding]:
    """Return every finding in the public surface of `modules`, optionally restricted to `headers`."""
    index_path = os.path.join(xml_dir, "index.xml")
    if not os.path.isfile(index_path):
        raise SystemExit(f"check_api_coverage: no Doxygen index.xml in {xml_dir!r}")
    index = ET.parse(index_path).getroot()
    header_dirs = {os.path.abspath(module.header_dir) for module in modules}
    definitions = Definitions(modules)
    findings: list[Finding] = []
    seen: set[str] = set()

    for compound in index.findall("compound"):
        kind = compound.get("kind")
        refid = compound.get("refid") or ""
        path = os.path.join(xml_dir, f"{refid}.xml")
        if not os.path.isfile(path):
            continue
        compounddef = ET.parse(path).getroot().find("compounddef")
        if compounddef is None:
            continue
        location = _location(compounddef)
        if kind == "page":
            # A guide page: its body is prose a reader sees on the site, so a construct Doxygen cannot
            # parse is as visible there as in a reference.
            page_file = os.path.basename((location.get("file") if location is not None else "") or "")
            if os.path.abspath(location.get("file")) in api_docs.SITE_PAGES if location is not None and location.get("file") else False:
                for element in (compounddef.find("briefdescription"), compounddef.find("detaileddescription")):
                    reason = _unparsed(element)
                    if reason:
                        findings.append(Finding("A9", page_file, "page", page_file, reason, RULE_HINTS["A9"]))
            continue
        directory = os.path.dirname(os.path.abspath(location.get("file"))) if location is not None and location.get("file") else None
        if directory not in header_dirs:
            continue

        if kind == "file":
            header = os.path.basename(location.get("file"))
            if headers is not None and header not in headers:
                continue
            # A6: the file page of a public header says what the header contains.
            if not _text(compounddef.find("briefdescription")):
                findings.append(Finding("A6", header, "file", header, "no `@file` brief", RULE_HINTS["A6"]))
            for element in (compounddef.find("briefdescription"), compounddef.find("detaileddescription")):
                reason = _unparsed(element)
                if reason:
                    findings.append(Finding("A9", header, "file", header, reason, RULE_HINTS["A9"]))
            # A function or variable outside every namespace is filed under its header; it is as
            # public as one inside a namespace.
            for section in compounddef.iter("sectiondef"):
                if (section.get("kind") or "") not in FREE_SECTION_KINDS:
                    continue
                for member in section.findall("memberdef"):
                    if member.get("prot") not in (None, "public"):
                        continue
                    member_id = member.get("id") or ""
                    if member_id and member_id in seen:
                        continue
                    if member_id:
                        seen.add(member_id)
                    findings += _check_member(member, "", "", definitions)
            continue
        if kind not in API_COMPOUND_KINDS or compounddef.get("prot") not in (None, "public"):
            continue

        name = compounddef.findtext("compoundname") or compound.get("name") or ""
        header = _header_of(compounddef)
        # A namespace has no one header: Doxygen files it under the first that opened it, and its
        # free functions are declared in several. A header filter therefore applies to each member
        # below, not to the namespace.
        if headers is not None and header not in headers and kind != "namespace":
            continue
        class_name = name.rsplit("::", 1)[-1]

        if not _is_documented(compounddef) and kind != "namespace":
            findings.append(Finding("A1", name, kind, header, "no description", RULE_HINTS["A1"]))
        else:
            for element in (compounddef.find("briefdescription"), compounddef.find("detaileddescription")):
                reason = _unparsed(element)
                if reason:
                    findings.append(Finding("A9", name, kind, header, reason, RULE_HINTS["A9"]))
            if not _summary(compounddef):
                findings.append(Finding("A2", name, kind, header, "no summary", RULE_HINTS["A2"]))

        for section in compounddef.iter("sectiondef"):
            if not _public_section(section.get("kind") or ""):
                continue
            for member in section.findall("memberdef"):
                if member.get("prot") not in (None, "public"):
                    continue
                member_id = member.get("id") or ""
                if member_id and member_id in seen:
                    continue
                if member_id:
                    seen.add(member_id)
                member_header = _header_of(member)
                if headers is not None and member_header not in headers:
                    continue
                member_class = class_name if kind in ("class", "struct", "union", "interface") else ""
                findings += _check_member(member, name, member_class, definitions)

    return sorted(findings, key=lambda finding: (finding.header, finding.entity, finding.rule))


# ── Self-test ─────────────────────────────────────────────────────────────────


_SAMPLE = r'''
namespace Muyo {
// A comment with a brace { and the word throw must not count.
struct Outer {
    int Inline(int value) { return value; }          // inline member: attributed to Outer
    struct Nested {
        bool operator==(const Nested& other) const { return true; }
    };
    Outer() : m_masked(0) { throw std::runtime_error("ctor { throw"); }
    ~Outer() {}
};
void Outer::Defined(int a, std::pair<int, int> b) {
    if (a) { throw "x"; }
    const char* raw = R"br( { throw )br";
    (void)raw;
}
int Free() { return 1; }
static const auto init = []() { return 0; }();
int Control(int a) {
    for (int i = 0; i < a; ++i) { if (a) { switch (a) { case 1: { break; } } } }
    return a;
}
}
'''


def _self_test_finder() -> list[str]:
    """Check the definition finder on a sample with each shape it claims to tell apart."""
    failures: list[str] = []
    found = {(d.class_name, d.name, d.arity): d for d in find_definitions(_SAMPLE, "Sample.h")}
    expected = {
        ("Outer", "Inline", 1),
        ("Nested", "operator==", 1),
        ("Outer", "Outer", 0),
        ("Outer", "~Outer", 0),
        ("Outer", "Defined", 2),
        ("", "Free", 0),
        ("", "Control", 1),
    }
    missing = expected - set(found)
    if missing:
        failures.append(f"the finder missed {sorted(missing)}")
    unexpected = set(found) - expected
    if unexpected:
        failures.append(f"the finder reported non-definitions {sorted(unexpected)}")
    throwing = {key for key, d in found.items() if _THROW_RE.search(d.body)}
    if throwing != {("Outer", "Outer", 0), ("Outer", "Defined", 2)}:
        failures.append(f"throws were seen in {sorted(throwing)}, expected the constructor and Defined only")
    return failures


def _self_test_rules() -> list[str]:
    """Check the rules against a synthetic class whose members each break exactly one of them."""
    failures: list[str] = []
    module = api_docs.MODULES[0]
    tmp = tempfile.mkdtemp(prefix="apicoverage-")
    xml_dir = os.path.join(tmp, "xml")
    os.makedirs(xml_dir)

    def member(kind: str, name: str, type_: str, args: str, params: list[str], body: str, prot: str = "public") -> str:
        param_xml = "".join(f"<param><type>int</type><declname>{p}</declname></param>" for p in params)
        brief, detailed = (body.split("</detaileddescription>", 1)[0] + "</detaileddescription>", "") if body.startswith("<para>A summary.") else ("", body)
        if body.startswith("<para>A summary."):
            brief = body[: body.index("<detaileddescription>")]
            detailed = body[body.index("<detaileddescription>"):]
        return (
            f'<memberdef kind="{kind}" prot="{prot}" static="no"><type>{type_}</type>'
            f"<definition>Muyo::Sample::{name}</definition><argsstring>{args}</argsstring><name>{name}</name>"
            f"{param_xml}<briefdescription>{brief}</briefdescription><detaileddescription>{detailed}</detaileddescription>"
            f'<location file="{module.header_path("Sample.h")}" line="1" bodyfile="x" bodystart="1" bodyend="2"/></memberdef>'
        )

    def para(*inner: str) -> str:
        return "".join(f"<para>{text}</para>" for text in inner)

    documented_return = "<para><simplesect kind=\"return\"><para>Value.</para></simplesect></para>"
    documented_param = '<para><parameterlist kind="param"><parameteritem><parameternamelist><parametername>x</parametername>' \
                       "</parameternamelist><parameterdescription><para>X.</para></parameterdescription>" \
                       "</parameteritem></parameterlist></para>"
    members = "".join(
        [
            member("function", "Undocumented", "void", "()", [], ""),
            member("function", "Stray", "void", "()", [], para("Summarised. Then <verbatim>a swallowed paragraph</verbatim>.")),
            member("function", "Tick", "int", "()", [], "<para>A summary.</para><detaileddescription><para>See <computeroutput>x</computeroutput> y` z.</para></detaileddescription>"),
            member("function", "ReturnOnly", "int", "()", [], documented_return),
            member("function", "ParamMissing", "void", "(int x)", ["x"], para("Summarised.")),
            member("function", "ParamDocumented", "void", "(int x)", ["x"], para("Summarised." + documented_param)),
            member("function", "NoReturn", "int", "()", [], para("Summarised.")),
            member("function", "VoidOk", "void", "()", [], para("Summarised.")),
            member("function", "~Sample", "", "()", [], para("Destroys.")),
            member("function", "Private", "int", "()", [], "", prot="private"),
        ]
    )
    with open(os.path.join(xml_dir, "index.xml"), "w", encoding="utf-8") as handle:
        handle.write(
            "<doxygenindex><compound refid=\"classMuyo_1_1Sample\" kind=\"class\"><name>Muyo::Sample</name></compound>"
            f'<compound refid="sample_8h" kind="file"><name>Sample.h</name></compound></doxygenindex>'
        )
    with open(os.path.join(xml_dir, "classMuyo_1_1Sample.xml"), "w", encoding="utf-8") as handle:
        handle.write(
            "<doxygen><compounddef id=\"classMuyo_1_1Sample\" kind=\"class\" prot=\"public\">"
            "<compoundname>Muyo::Sample</compoundname>"
            "<briefdescription><para>A sample.</para></briefdescription><detaileddescription/>"
            f'<sectiondef kind="public-func">{members}</sectiondef>'
            f'<location file="{module.header_path("Sample.h")}" line="1"/>'
            "</compounddef></doxygen>"
        )
    with open(os.path.join(xml_dir, "sample_8h.xml"), "w", encoding="utf-8") as handle:
        handle.write(
            "<doxygen><compounddef id=\"sample_8h\" kind=\"file\"><compoundname>Sample.h</compoundname>"
            "<briefdescription></briefdescription><detaileddescription/>"
            f'<location file="{module.header_path("Sample.h")}" line="1"/></compounddef></doxygen>'
        )

    findings = check(xml_dir, [module], headers={"Sample.h"})
    got = sorted((finding.entity, finding.rule) for finding in findings)
    expected = sorted([
        ("Sample.h", "A6"),
        ("Muyo::Sample::NoReturn", "A4"),
        ("Muyo::Sample::ParamMissing", "A3"),
        ("Muyo::Sample::ReturnOnly", "A2"),
        ("Muyo::Sample::Stray", "A9"),
        ("Muyo::Sample::Tick", "A4"),
        ("Muyo::Sample::Tick", "A9"),
        ("Muyo::Sample::Undocumented", "A1"),
    ])
    if got != expected:
        failures.append(f"the rules reported {got}, expected {expected}")

    # The same XML with the file brief present and without the header filter must not report A6.
    with open(os.path.join(xml_dir, "sample_8h.xml"), "w", encoding="utf-8") as handle:
        handle.write(
            "<doxygen><compounddef id=\"sample_8h\" kind=\"file\"><compoundname>Sample.h</compoundname>"
            "<briefdescription><para>A sample header.</para></briefdescription><detaileddescription/>"
            f'<location file="{module.header_path("Sample.h")}" line="1"/></compounddef></doxygen>'
        )
    if any(finding.rule == "A6" for finding in check(xml_dir, [module])):
        failures.append("A6 fired on a header that has a file brief")
    return failures


def _self_test_real_tree() -> list[str]:
    """Check the finder against the real tree, on two functions whose bodies are known.

    `FatalError` throws and `VKAssertFailed` aborts (`src/RenderDevice/Debug.cpp`); that is the
    error-reporting contract the A5 rule exists to keep documented, so the finder is proved on
    exactly those two bodies. A copy with the keyword masked must lose the answer, which is what
    shows the rule reads the code and not the name.
    """
    failures: list[str] = []
    device = api_docs.module_by_key("RenderDevice")
    definitions = Definitions([device])
    fatal_error = definitions.of("", "FatalError", 2)
    abort_failed = definitions.of("", "VKAssertFailed", 2)
    if len(fatal_error) != 1 or not _THROW_RE.search(fatal_error[0].body):
        failures.append(f"FatalError was not found to throw: {[d.where for d in fatal_error]}")
    if len(abort_failed) != 1 or not _ABORT_RE.search(abort_failed[0].body):
        failures.append(f"VKAssertFailed was not found to abort: {[d.where for d in abort_failed]}")

    path = os.path.join(device.header_dir, "Debug.cpp")
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    masked_copy = text.replace("throw std::runtime_error(", "raise std::runtime_error(")
    silent = [d for d in find_definitions(masked_copy, path) if d.name == "FatalError"]
    if any(_THROW_RE.search(d.body) for d in silent):
        failures.append("FatalError still reads as throwing after its `throw` was removed")
    return failures


def self_test() -> int:
    """Check the definition finder and the rules against input whose answer is known."""
    failures = _self_test_finder() + _self_test_rules() + _self_test_real_tree()
    if failures:
        for failure in failures:
            print(f"check_api_coverage: self-test: {failure}")
        return 1
    print("check_api_coverage: self-test OK (definition finder, rules A1-A6 and A9 on a synthetic class, "
          "FatalError/VKAssertFailed on the real tree)")
    return 0


# ── Entry point ───────────────────────────────────────────────────────────────


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("xml_dir", nargs="?", help="the Doxygen XML directory")
    parser.add_argument("--module", action="append", default=[], metavar="KEY", help="restrict to a module (repeatable)")
    parser.add_argument("--header", action="append", default=[], metavar="NAME.h", help="restrict to a header (repeatable)")
    parser.add_argument("--json", action="store_true", help="print the findings as JSON")
    parser.add_argument("--self-test", action="store_true", help="check the checker itself")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()
    if not args.xml_dir:
        parser.error("name the Doxygen XML directory")
    try:
        modules = [api_docs.module_by_key(key) for key in args.module] if args.module else list(api_docs.MODULES)
    except KeyError as error:
        parser.error(str(error))

    findings = check(args.xml_dir, modules, set(args.header) or None)

    if args.json:
        print(json.dumps([asdict(finding) for finding in findings], indent=1))
        return 1 if findings else 0

    label = "Muyo API documentation standard"
    if not findings:
        print(f"{label}: OK")
        return 0

    by_header: dict[str, list[Finding]] = {}
    for finding in findings:
        by_header.setdefault(finding.header, []).append(finding)
    # The count is over files, not headers: a guide page can carry a finding too (A9), and calling it
    # a header made the audit summary read as "477 findings in 34 headers" when two of the 34 are pages.
    print(f"{label}: {len(findings)} finding(s) across {len(by_header)} file(s)")
    for header, items in by_header.items():
        print(f"\n{header} ({len(items)})")
        for finding in items:
            print(f"  [{finding.rule}] {finding.entity} - {finding.detail}")
    rules = sorted({finding.rule for finding in findings})
    print("\n" + "\n".join(f"  {rule}: {RULE_HINTS[rule]}" for rule in rules))
    return 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
