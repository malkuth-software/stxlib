#!/usr/bin/env python3
"""The cast smell triggers (STXC B4, smells S1-S5): casts that need a person's look.

The gates prove what can be proved mechanically: the zone gate
(check_casts.py, G1), the helpers' constraints (stxlib/casts.hpp, G2) and
the plugin's type check (tools/localizable_plugin/cast_pass.hpp, G3). What
remains are casts whose soundness depends on how they are used. Each smell
below is a text trigger meaning "look at how this is used"; a person looks
once and records a verdict in the baseline, and only a smell missing from
the baseline fails (ledger B2, "Smell triggers"):

- S1 lifetime: a cast to an object type (not a byte type, void or a
  function) with no placement new, std::launder, construct(),
  start_lifetime_as or storage_as in the lines before it or on it;
- S2 alignment: a cast to an object type wider than a byte with no
  alignment check (alignof, an is_aligned or assume_aligned call,
  storage_as) near it;
- S3 representation: a cast to an object type from an operand that does not
  read as storage (bytes, a buffer, a page, a data() pointer, an offset into
  one), so likely a cast between two distinct object types;
- S4 provenance: a pointer made from an integer (an address, a size, a
  literal), outside the allocator zone;
- S5 caller-supplied layout: a pointer to a type wider than a byte formed
  from a stride, offset, pitch or size added to a base (in a cast or a
  storage_as call), or from a cursor that the code around it advances by
  one, with no `% alignof` check in the lines before it. S5 also runs in
  the host surface, for the C ABI's record walks.

S1-S4 run outside the host surface (which the house rule exempts) and
outside the helpers; within the allocator zone and files under an allowance
of check_casts.py's configuration, raw casts remain and are what these see.
The zones and files come from the same configuration as check_casts.py
(cast_zones.toml); the baseline is beside it (cast_smells_baseline.txt),
one smell per line:

    S1<TAB>path<TAB>the cast's line, spaces collapsed<TAB>verdict

A verdict is the reviewer's note ("sound: placement-new'd in make_page");
`unreviewed` marks one recorded with the baseline and still to be looked
at. Commands: `check` (fails on a smell missing from the baseline, and on a
baseline entry no longer found, so a fixed smell leaves it), `scan` (every
smell), `baseline` (rewrites the file from the scan, keeping the verdicts
of entries still found and marking new ones unreviewed).
"""
from __future__ import annotations

import argparse
import importlib.util
import re
import sys
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
from types import ModuleType


def load_gate() -> ModuleType:
    """check_casts.py from beside this file (or ../tools, for STXlib's tests)."""
    here: Path = Path(__file__).resolve().parent
    for candidate in (here / "check_casts.py", here.parent / "tools" / "check_casts.py"):
        if candidate.is_file():
            specification = importlib.util.spec_from_file_location("check_casts", candidate)
            assert specification is not None and specification.loader is not None
            module: ModuleType = importlib.util.module_from_spec(specification)
            sys.modules.setdefault("check_casts", module)
            specification.loader.exec_module(module)
            return module
    raise FileNotFoundError("check_casts.py")


check_casts: ModuleType = load_gate()

BYTE_TYPES: frozenset[str] = frozenset({
    "void", "char", "unsigned char", "signed char", "std::byte", "byte", "Byte", "stxlib::Byte", "u8", "i8",
    "uint8_t", "std::uint8_t", "int8_t", "std::int8_t", "stxlib::u8", "uchar", "BYTE"})
STORAGE_CUE: re.Pattern[str] = re.compile(
    r"byte|char|storage|buffer|page|memory|raw|data\s*\(|block|slab|arena|region|base|\+")
LIFETIME_CUE: re.Pattern[str] = re.compile(
    r"\blaunder\b|\bnew\s*\(|\bconstruct\s*[<(]|start_lifetime_as|storage_as\b|storage_object\b|construct_at\b")
ALIGNMENT_CUE: re.Pattern[str] = re.compile(
    r"\balignof\b|is_aligned|assume_aligned|aligned_to|storage_as\b|storage_object\b|\balignas\b")
INTEGER_CUE: re.Pattern[str] = re.compile(
    r"uintptr|\buptr\b|intptr|address|\baddr\b|usize|size_t|\bword\b|\b0x[0-9a-fA-F]|^\s*\d+\s*$")
POINTER_CUE: re.Pattern[str] = re.compile(r"&|\bdata\s*\(|\bget\s*\(|->|\bthis\b|_ptr\b|pointer")
LAYOUT_CUE: re.Pattern[str] = re.compile(
    r"(\+|\[)[^;]*\b\w*(stride|offset|pitch|row_bytes|record_size|step|size)\w*\b", re.IGNORECASE)
MODULO_ALIGN: re.Pattern[str] = re.compile(r"%\s*alignof\b|is_aligned|aligned_to")
STORAGE_AS_CALL: re.Pattern[str] = re.compile(r"\bstorage_as\s*<")

LOOK_BEFORE: int = 40
LOOK_AFTER: int = 3


@dataclass(frozen=True)
class Smell:
    smell: str
    path: str
    line: int
    snippet: str

    def key(self) -> tuple[str, str, str]:
        return (self.smell, self.path, self.snippet)


def _balanced(text: str, start: int, opening: str, closing: str) -> int:
    """The offset just past the bracket closing the one at `start`, or -1."""
    depth: int = 0
    index: int = start
    while index < len(text):
        character: str = text[index]
        if character == opening:
            depth += 1
        elif character == closing:
            depth -= 1
            if depth == 0:
                return index + 1
        elif character == ";" and opening == "(":
            return -1
        index += 1
    return -1


def _normalised(line: str) -> str:
    return " ".join(line.split())


def pointee(target: str) -> str:
    """The type a cast's target points at or refers to, with cv dropped; ''
    for a non-pointer, non-reference target; '(*)' for a function pointer."""
    text: str = " ".join(target.split())
    if "(*)" in text or "(&)" in text:
        return "(*)"
    if not (text.endswith("*") or text.endswith("&")):
        return ""
    text = text.rstrip("*& ").strip()
    words: list[str] = [word for word in text.replace("*", " * ").split() if word not in ("const", "volatile")]
    return " ".join(words)


def _window(lines: list[str], line: int, before: int, after: int) -> str:
    first: int = max(0, line - 1 - before)
    last: int = min(len(lines), line + after)
    return "\n".join(lines[first:last])


@dataclass(frozen=True)
class CastSite:
    line: int
    target: str
    operand: str


def cast_sites(clean: str) -> list[CastSite]:
    """The casts in blanked text with their target types and operands:
    reinterpret_casts, C-style pointer casts, and storage_as calls."""
    sites: list[CastSite] = []
    for pattern in (check_casts.REINTERPRET, STORAGE_AS_CALL):
        for match in pattern.finditer(clean):
            angle: int = match.end() - 1
            after_angle: int = _balanced(clean, angle, "<", ">")
            if after_angle < 0:
                continue
            target: str = clean[angle + 1:after_angle - 1]
            paren: int = after_angle
            while paren < len(clean) and clean[paren].isspace():
                paren += 1
            if paren >= len(clean) or clean[paren] != "(":
                continue
            after_paren: int = _balanced(clean, paren, "(", ")")
            operand: str = clean[paren + 1:after_paren - 1] if after_paren > 0 else clean[paren + 1:paren + 120]
            if pattern is STORAGE_AS_CALL:
                target = target.split(",")[0] + "*"
            sites.append(CastSite(check_casts._line_of(clean, match.start()), target, operand))
    for match in check_casts.POINTER_TYPE.finditer(clean):
        if not check_casts._is_c_style_pointer_cast(clean, match):
            continue
        target = match.group(0).strip()[1:-1]
        end_of_line: int = clean.find("\n", match.end())
        operand = clean[match.end():end_of_line if end_of_line >= 0 else len(clean)]
        operand = re.split(r"[;,]", operand)[0]
        sites.append(CastSite(check_casts._line_of(clean, match.start()), target, operand))
    return sites


def caller_layout(operand: str, around: str) -> bool:
    """Whether `operand` adds a stride, offset or size to a base, or is a
    cursor that `around` advances by one."""
    if LAYOUT_CUE.search(operand):
        return True
    cursor: re.Match[str] | None = re.fullmatch(r"\s*([A-Za-z_]\w*)\s*", operand)
    if cursor is None:
        return False
    advance: re.Pattern[str] = re.compile(
        r"\b" + re.escape(cursor.group(1)) + r"\s*(\+=|=\s*" + re.escape(cursor.group(1)) + r"\s*\+)[^;]*"
        r"(stride|offset|pitch|row_bytes|size|step)", re.IGNORECASE)
    return advance.search(around) is not None


def smells_in(text: str, relative: str, zone: str) -> list[Smell]:
    """The smells of one file in `zone` ('', 'allocator' or 'host')."""
    clean: str = check_casts.blank_comments_and_literals(text)
    lines: list[str] = clean.splitlines()
    original: list[str] = text.splitlines()
    found: list[Smell] = []
    for site in cast_sites(clean):
        snippet: str = _normalised(original[site.line - 1])
        before: str = _window(lines, site.line, LOOK_BEFORE, LOOK_AFTER)
        near: str = _window(lines, site.line, 20, LOOK_AFTER)
        storage_call: bool = "storage_as" in lines[site.line - 1] and "reinterpret_cast" not in lines[site.line - 1]
        kind: str = pointee(site.target)
        if kind not in BYTE_TYPES and kind not in ("", "(*)") and not MODULO_ALIGN.search(before) \
                and caller_layout(site.operand, _window(lines, site.line, LOOK_BEFORE, LOOK_BEFORE)):
            found.append(Smell("S5", relative, site.line, snippet))
        if zone == "host" or storage_call:
            continue
        if kind == "":
            continue
        if kind != "(*)" and INTEGER_CUE.search(site.operand) and not POINTER_CUE.search(site.operand) \
                and zone != "allocator":
            found.append(Smell("S4", relative, site.line, snippet))
        if kind == "(*)" or kind in BYTE_TYPES:
            continue
        if not LIFETIME_CUE.search(before):
            found.append(Smell("S1", relative, site.line, snippet))
        if not ALIGNMENT_CUE.search(near):
            found.append(Smell("S2", relative, site.line, snippet))
        if not STORAGE_CUE.search(site.operand):
            found.append(Smell("S3", relative, site.line, snippet))
    return found


def scan(configuration: object) -> list[Smell]:
    found: list[Smell] = []
    for path in check_casts.scanned_files(configuration):
        relative: str = path.relative_to(configuration.root).as_posix()
        zone: str = check_casts.zone_of(configuration, relative)
        if zone == "helpers":
            continue
        text: str = path.read_text(encoding="utf-8", errors="replace")
        found.extend(smells_in(text, relative, zone))
    return found


def read_baseline(path: Path) -> list[tuple[tuple[str, str, str], str]]:
    """The baseline's entries: (smell, path, snippet) and the verdict."""
    entries: list[tuple[tuple[str, str, str], str]] = []
    if not path.is_file():
        return entries
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        if not line.strip() or line.startswith("#"):
            continue
        fields: list[str] = line.split("\t")
        if len(fields) != 4:
            raise ValueError(f"{path}:{number}: expected smell, path, snippet and verdict separated by tabs")
        entries.append(((fields[0], fields[1], fields[2]), fields[3]))
    return entries


def check(found: list[Smell], baseline: list[tuple[tuple[str, str, str], str]], name: str) -> list[str]:
    """New smells (missing from the baseline) and stale baseline entries."""
    recorded: Counter[tuple[str, str, str]] = Counter(key for key, _ in baseline)
    seen: Counter[tuple[str, str, str]] = Counter(smell.key() for smell in found)
    findings: list[str] = []
    used: Counter[tuple[str, str, str]] = Counter()
    for smell in found:
        used[smell.key()] += 1
        if used[smell.key()] > recorded[smell.key()]:
            findings.append(f"{smell.path}:{smell.line}: {smell.smell} (new smell; look at how this cast is used "
                            f"and record a verdict in {name}): {smell.snippet}")
    for key, count in sorted(recorded.items()):
        if seen[key] < count:
            findings.append(f"{name}: {key[0]} {key[1]}: '{key[2]}' is no longer found: remove the entry")
    return findings


HEADER: str = (
    "# Cast smell verdicts (tools/cast_smells.py, STXC B4). One smell per line:\n"
    "# smell<TAB>path<TAB>the cast's line, spaces collapsed<TAB>verdict\n"
    "# 'unreviewed' marks a smell recorded with the baseline and still to be looked at.\n")


def write_baseline(path: Path, found: list[Smell], baseline: list[tuple[tuple[str, str, str], str]]) -> None:
    verdicts: dict[tuple[str, str, str], list[str]] = {}
    for key, verdict in baseline:
        verdicts.setdefault(key, []).append(verdict)
    lines: list[str] = []
    for smell in sorted(found, key=smell_order):
        kept: list[str] = verdicts.get(smell.key(), [])
        verdict: str = kept.pop(0) if kept else "unreviewed"
        lines.append("\t".join((smell.smell, smell.path, smell.snippet, verdict)))
    path.write_text(HEADER + "\n".join(lines) + ("\n" if lines else ""), encoding="utf-8")


def smell_order(smell: Smell) -> tuple[str, int, str]:
    return (smell.path, smell.line, smell.smell)


def main(arguments: list[str]) -> int:
    parser: argparse.ArgumentParser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", choices=("check", "scan", "baseline"))
    parser.add_argument("--config", type=Path, default=Path(__file__).resolve().parent / "cast_zones.toml")
    parser.add_argument("--baseline", type=Path, default=None)
    options: argparse.Namespace = parser.parse_args(arguments)
    configuration = check_casts.load_configuration(options.config)
    baseline_path: Path = options.baseline or options.config.parent / "cast_smells_baseline.txt"
    found: list[Smell] = scan(configuration)
    if options.command == "scan":
        for smell in sorted(found, key=smell_order):
            print(f"{smell.path}:{smell.line}: {smell.smell}: {smell.snippet}")
        return 0
    baseline: list[tuple[tuple[str, str, str], str]] = read_baseline(baseline_path)
    if options.command == "baseline":
        write_baseline(baseline_path, found, baseline)
        print(f"cast_smells: {len(found)} smells written to {baseline_path}", file=sys.stderr)
        return 0
    findings: list[str] = check(found, baseline, baseline_path.name)
    for finding in findings:
        print(finding)
    print(f"cast_smells: {len(found)} smells, {len(findings)} findings", file=sys.stderr)
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
