#!/usr/bin/env python3
"""The lifetimebound gate (roadmap item 12; sanitizer audit 2026-12-10, class B).

House style section 1: "A function that returns a borrow of an argument
refuses temporaries." The audit's finding 3 was a free function whose result
held views into a temporary argument that died with the statement; the
member-view rule covers accessors without parameters only. This gate covers
the rest: every function that returns a view and takes something it could
borrow from must say what its result borrows.

A finding is a function declaration (or definition), at namespace or class
scope, whose return type is a view
  std::string_view, std::u8string_view, std::span<...>, TextView,
  View<...>, MutableView<...>, BorrowedText, BorrowedSpan<...>,
  BorrowedMutableSpan<...>
and which takes at least one parameter it could borrow from: a view by
value, or an lvalue reference to anything but a scalar. It passes when
  - a parameter is marked with the borrow annotation (STXLIB_LIFETIMEBOUND,
    GUI_FORMS_LIFETIMEBOUND, or [[clang::lifetimebound]] itself): clang's
    -Wdangling then reports a result kept past the statement that made its
    temporary argument;
  - the annotation follows the parameter list, marking the implicit
    object parameter (a member whose result borrows its object);
  - the file deletes an rvalue overload of the same name (a parameter
    `&&`, or a member's `&&` qualifier, and `= delete`), the house rule's
    older spelling; or
  - the line before the declaration (or its own line) says
    `// lifetimebound: none, <reason>`: the result borrows no argument (a
    static table's text, a member of a long-lived owner the argument only
    selects).
Out-of-line member definitions (`Owner::name(`) are skipped: the
declaration in the class is the one read. Declarations inside function
bodies are locals, not functions, and are skipped too.

A text check over sources with comments and literals masked. It sees what a
declaration spells; review still decides what a function borrows.

Usage: python3 -B tools/check_lifetimebound.py PATH...
PATH is a file or a directory (searched for .hpp, .h, .cpp, .mm, .inc).
Exit status 1 when any finding is printed, 2 on a usage error.

This file is STXlib's; GUI.Forms carries a copy (its first lines name the
STXlib commit) and runs it over its own trees.
"""
from __future__ import annotations

import re
import sys
from dataclasses import dataclass
from pathlib import Path

EXTENSIONS: tuple[str, ...] = (".hpp", ".h", ".cpp", ".mm", ".inc")
ANNOTATIONS: re.Pattern[str] = re.compile(r"\b(?:STXLIB_LIFETIMEBOUND|GUI_FORMS_LIFETIMEBOUND)\b|clang\s*::\s*lifetimebound")
EXEMPTION: re.Pattern[str] = re.compile(r"//\s*lifetimebound:\s*none\b")
ANGLED: str = r"<[^;{}()]*>"
VIEW: str = (r"(?:std\s*::\s*(?:u8)?string_view\b|std\s*::\s*span\s*" + ANGLED +
             r"|(?:[A-Za-z_]\w*\s*::\s*)*(?:TextView\b|BorrowedText\b|View\s*" + ANGLED + r"|MutableView\s*" + ANGLED +
             r"|Borrowed(?:Mutable)?Span\s*" + ANGLED + r"))")
VIEW_START: re.Pattern[str] = re.compile(r"(?:const\s+)?" + VIEW)
DECLARATION: re.Pattern[str] = re.compile(
    r"(?<![\w:.>])(?P<ret>(?:typename\s+)?" + VIEW + r")\s*(?P<name>(?:[A-Za-z_]\w*\s*::\s*)*~?[A-Za-z_]\w*)\s*\(")
SCALAR: re.Pattern[str] = re.compile(
    r"^(?:const\s+)?(?:volatile\s+)?(?:unsigned\s+|signed\s+)?"
    r"(?:bool|char|char8_t|char16_t|char32_t|wchar_t|short|int|long|long\s+long|float|double|long\s+double"
    r"|(?:std\s*::\s*)?(?:size_t|ptrdiff_t|u?int(?:8|16|32|64)_t|uintptr_t|intptr_t)"
    r"|(?:stxlib\s*::\s*)?(?:usize|uptr|[ui](?:8|16|32|64)|Byte))\s*(?:const\s*)?&$")
LEXEMES: re.Pattern[str] = re.compile(
    r'//[^\n]*|/\*[\s\S]*?\*/|'
    r"\b[0-9][0-9A-Fa-fxXbB]*(?:'[0-9A-Fa-f]+)+(?:[uUlLfF]*)|"
    r'(?:u8|u|U|L)?R"([^\s()\\]{0,16})\([\s\S]*?\)\1"|'
    r'(?:u8|u|U|L)?"(?:\\[\s\S]|[^"\\])*"|'
    r"(?:u8|u|U|L)?'(?:\\[\s\S]|[^'\\])*'")
SCOPE_HEAD: re.Pattern[str] = re.compile(r"\b(?:namespace|class|struct|union|enum)\b|\bextern\s*$")


@dataclass(frozen=True)
class Finding:
    path: str
    line: int
    name: str
    parameter: str


def blank(match: re.Match[str]) -> str:
    result: str = re.sub(r"[^\n]", " ", match.group(0))
    return result


def mask(source: str) -> str:
    masked: str = LEXEMES.sub(blank, source)
    return masked


def body_intervals(text: str) -> list[tuple[int, int]]:
    """The [open, close) offsets of every brace block that is not a scope
    (namespace, class, struct, union, enum, extern "C"): function bodies,
    initializers and the like."""
    intervals: list[tuple[int, int]] = []
    stack: list[tuple[int, bool]] = []
    segment_start: int = 0
    index: int
    for index, character in enumerate(text):
        if character == "{":
            # A class head's own parentheses (alignas, attributes) do not
            # make it a function.
            # Preprocessor lines before it are not part of it either.
            lines: list[str] = [line for line in text[segment_start:index].split("\n")
                                if not line.lstrip().startswith("#")]
            head: str = re.sub(r"\balignas\s*\([^()]*\)|\[\[[^\]]*\]\]|__declspec\s*\([^()]*\)", " ",
                               "\n".join(lines))
            scope: bool = SCOPE_HEAD.search(head) is not None and "(" not in head and re.search(r"=\s*$", head) is None
            stack.append((index, scope))
            segment_start = index + 1
        elif character == "}":
            if stack:
                opened: tuple[int, bool] = stack.pop()
                if not opened[1]:
                    intervals.append((opened[0], index + 1))
            segment_start = index + 1
        elif character == ";":
            segment_start = index + 1
    return intervals


def inside(intervals: list[tuple[int, int]], offset: int) -> bool:
    interval: tuple[int, int]
    for interval in intervals:
        if interval[0] < offset < interval[1]:
            return True
    return False


def closing_paren(text: str, opening: int) -> int:
    depth: int = 0
    index: int
    for index in range(opening, len(text)):
        if text[index] == "(":
            depth += 1
        elif text[index] == ")":
            depth -= 1
            if depth == 0:
                return index
    return -1


def split_parameters(text: str) -> list[str]:
    parameters: list[str] = []
    depth: int = 0
    current: list[str] = []
    character: str
    for character in text:
        if character in "<([{":
            depth += 1
        elif character in ">)]}":
            depth -= 1
        if character == "," and depth == 0:
            parameters.append("".join(current).strip())
            current = []
            continue
        current.append(character)
    last: str = "".join(current).strip()
    if last:
        parameters.append(last)
    return parameters


def borrowable(parameter: str) -> bool:
    """Whether a result could borrow from this parameter: a view by value or
    an lvalue reference to anything but a scalar."""
    declared: str = parameter.split("=")[0].strip()
    declared = ANNOTATIONS.sub(" ", declared).strip()
    if "&&" in declared or declared in ("", "void", "..."):
        return False
    if VIEW_START.match(declared):
        return True
    if "&" not in declared:
        return False
    # The type: everything up to and including the last '&'.
    reference_type: str = declared[:declared.rindex("&") + 1].strip()
    if SCALAR.match(re.sub(r"\s+", " ", reference_type)):
        return False
    return True


def declaration_end(text: str, closing: int) -> str:
    """What follows the parameter list: ';', '{', '= delete', '= 0', or ''
    (an expression, not a declaration)."""
    tail: str = text[closing + 1:closing + 400]
    qualifiers: re.Match[str] | None = re.match(
        r"(?:\s|const\b|volatile\b|&&|&|noexcept\s*(?:\([^()]*\))?|override\b|final\b|"
        r"\[\[[^\]]*\]\]|[A-Z_]{4,}(?:\s*\([^()]*\))?|requires\b[^;{]*)*", tail)
    rest: str = tail[qualifiers.end() if qualifiers else 0:].lstrip()
    if rest.startswith(";"):
        return ";"
    if rest.startswith("{"):
        return "{"
    if re.match(r"=\s*delete\b", rest):
        return "= delete"
    if re.match(r"=\s*0\b", rest):
        return "= 0"
    return ""


def exempted(source_lines: list[str], line: int) -> bool:
    """Whether the declaration's own line or the line before carries the
    exemption."""
    own: str = source_lines[line - 1] if line - 1 < len(source_lines) else ""
    before: str = source_lines[line - 2] if line >= 2 else ""
    return EXEMPTION.search(own) is not None or EXEMPTION.search(before) is not None


def check_text(path: str, source: str) -> list[Finding]:
    text: str = mask(source)
    source_lines: list[str] = source.splitlines()
    intervals: list[tuple[int, int]] = body_intervals(text)
    deleted: set[str] = set()
    candidates: list[tuple[str, int, list[str]]] = []
    match: re.Match[str]
    for match in DECLARATION.finditer(text):
        opening: int = match.end() - 1
        closing: int = closing_paren(text, opening)
        if closing < 0:
            continue
        name: str = re.sub(r"\s+", "", match.group("name"))
        if name.startswith("operator") or name in ("return", "sizeof", "decltype", "static_assert", "alignof"):
            continue
        end: str = declaration_end(text, closing)
        if not end or inside(intervals, match.start()):
            continue
        parameters: list[str] = split_parameters(text[opening + 1:closing])
        # The qualifiers after the parameters: a deleted `&&` overload of a
        # member refuses a temporary object, and an annotation there marks
        # the implicit object parameter.
        qualifiers: str = re.split(r"[;{=]", text[closing + 1:closing + 400], maxsplit=1)[0]
        if end == "= delete":
            if any("&&" in parameter for parameter in parameters) or "&&" in qualifiers:
                deleted.add(name.split("::")[-1])
            continue
        if "::" in name:
            continue
        line: int = text.count("\n", 0, match.start("name")) + 1
        if ANNOTATIONS.search(qualifiers):
            parameters = parameters + ["[[clang::lifetimebound]]"]
        candidates.append((name, line, parameters))
    findings: list[Finding] = []
    candidate: tuple[str, int, list[str]]
    for candidate in candidates:
        name, line, parameters = candidate
        borrowed: list[str] = [parameter for parameter in parameters if borrowable(parameter)]
        if not borrowed:
            continue
        if any(ANNOTATIONS.search(parameter) for parameter in parameters):
            continue
        if name in deleted or exempted(source_lines, line):
            continue
        findings.append(Finding(path, line, name, re.sub(r"\s+", " ", borrowed[0])))
    return findings


def sources(arguments: list[str]) -> list[Path]:
    selected: list[Path] = []
    argument: str
    for argument in arguments:
        path: Path = Path(argument)
        if path.is_dir():
            found: Path
            for found in sorted(path.rglob("*")):
                if found.suffix in EXTENSIONS and found.is_file():
                    selected.append(found)
        elif path.is_file():
            selected.append(path)
    return selected


def main(arguments: list[str]) -> int:
    if not arguments or arguments[0] in ("-h", "--help"):
        print(__doc__)
        return 2
    findings: list[Finding] = []
    path: Path
    for path in sources(arguments):
        findings.extend(check_text(str(path), path.read_text(encoding="utf-8", errors="replace")))
    finding: Finding
    for finding in findings:
        print(f"{finding.path}:{finding.line}: lifetimebound: {finding.name}() returns a view and takes "
              f"'{finding.parameter}'; mark the parameter it borrows with the borrow annotation, delete its "
              f"rvalue overload, or say '// lifetimebound: none, <reason>'")
    print(f"lifetimebound: {len(findings)} findings.")
    status: int = 1 if findings else 0
    return status


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
