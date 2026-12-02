#!/usr/bin/env python3
"""The cast zone gate (STXC B2, gate G1): no raw pointer cast outside its zones.

The rule (ledger B2, the owner's "mechanical, including the gate, not
hand-audited"): a raw `reinterpret_cast`, a C-style cast to a pointer type,
a C-style cast to an address integer (`uintptr_t`, `intptr_t`) and a
`static_cast` to an object pointer through `void*` or `const void*`
(`static_cast<T*>(static_cast<void*>(p))`, the same reinterpretation
spelled twice) appear only in three places:

- the cast helpers (STXlib's include/stxlib/casts.hpp: byte_view,
  address_value, storage_as, first_member_of, FunctionHandle), whose
  constraints make a wrong use fail to compile;
- the host surface (the platform hosts and the C ABI), which talks to
  foreign interfaces in their own types (the owner's host exemption);
- the allocator zone, whose job is carving storage and whose proof the IC
  engine carries (stx_minmallocpp, src/core/allocation/).

Everything else goes through the helpers. The check reads source text, so it
sees every platform's files, not only those one build compiles. Comments,
string and character literals are blanked first. The scanned directories and
the zones come from a TOML configuration (tools/cast_zones.toml in GUI.Forms;
STXlib carries the same script with its own):

    format = 1
    root = ".."                      # relative to the configuration file
    scanned = ["include", "src"]     # directories (or files) read
    excluded = ["src/vendored"]      # never read (vendored code)
    helpers = []                     # the helper headers
    host = ["src/surface"]           # the host surface
    allocator = ["src/core/allocation"]
    [allowance]                      # shrink-only: "path" = count
    # "src/algorithms/fft/walk_lanes.inc" = 6

An allowance entry keeps a file's casts while its own item converts them; it
only shrinks: `check` fails when a file has more casts than its entry, and
also when an entry is larger than the file's count, so a converted cast
cannot come back. Commands: `check` (the gate), `scan` (every cast found,
zone or not).
"""
from __future__ import annotations

import argparse
import re
import sys
import tomllib
from dataclasses import dataclass
from pathlib import Path

SOURCE_SUFFIXES: frozenset[str] = frozenset({".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".inc", ".ipp",
                                             ".m", ".mm"})

# `reinterpret_cast<` in any spelling of whitespace.
REINTERPRET: re.Pattern[str] = re.compile(r"\breinterpret_cast\s*<")
# static_cast<T*>(static_cast<void*>(p)), with any cv on either void, and
# T not void (a cast to void* alone reinterprets nothing).
THROUGH_VOID: re.Pattern[str] = re.compile(
    r"\bstatic_cast\s*<(?P<target>[^<>;()]*\*)\s*>\s*\(\s*static_cast\s*<\s*"
    r"(?:(?:const|volatile)\s+)*void\s*(?:(?:const|volatile)\s*)*\*\s*(?:const\s*)?>")
VOID_TARGET: re.Pattern[str] = re.compile(r"^\s*(?:(?:const|volatile)\s+)*void\s*(?:(?:const|volatile)\s*)*\*\s*$")
# A C-style cast to an address integer: (uintptr_t), (std::intptr_t) ...
ADDRESS_INTEGER: re.Pattern[str] = re.compile(r"\(\s*(?:::)?(?:std\s*::\s*)?u?intptr_t\s*\)\s*[\w(&*]")
# A parenthesised pointer type: optional cv, a (qualified, possibly
# templated) name, cv, then one or more '*'. Template arguments may nest
# one level.
POINTER_TYPE: re.Pattern[str] = re.compile(
    r"\(\s*((?:(?:const|volatile|struct|class|unsigned|signed|long|short)\s+)*"
    r"(?:::)?[A-Za-z_]\w*(?:\s*::\s*[A-Za-z_]\w*)*"
    r"(?:\s*<(?:[^<>()]|<[^<>()]*>)*>)?"
    r"(?:\s+(?:const|volatile|int|char|long|short))*"
    r"\s*\*[\s*]*(?:const\s*|volatile\s*)*)\)")
# What may follow a cast's closing parenthesis: the start of an operand.
OPERAND_START: re.Pattern[str] = re.compile(r"\s*(?:[A-Za-z_(&*~!]|\d|::)")
# Words that follow a parameter list or type, not a cast's operand.
NOT_OPERAND_WORDS: frozenset[str] = frozenset({
    "noexcept", "const", "volatile", "override", "final", "throw", "requires", "try", "mutable", "constexpr",
    "consteval", "and", "or", "__attribute__", "__declspec",
})
# Words before '(' that make the parenthesis an operator's or call's, not a cast's.
NOT_CAST_BEFORE: frozenset[str] = frozenset({
    "sizeof", "alignof", "decltype", "typeid", "noexcept", "_Alignof", "__alignof__", "static_assert",
    "operator", "return_type", "alignas",
})


@dataclass(frozen=True)
class Cast:
    path: str
    line: int
    kind: str
    text: str


@dataclass(frozen=True)
class Configuration:
    root: Path
    scanned: tuple[str, ...]
    excluded: tuple[str, ...]
    helpers: tuple[str, ...]
    host: tuple[str, ...]
    allocator: tuple[str, ...]
    allowance: dict[str, int]


def _strings(table: dict[str, object], key: str) -> tuple[str, ...]:
    value: object = table.get(key, [])
    if not isinstance(value, list) or not all(isinstance(item, str) for item in value):
        raise ValueError(f"'{key}' is not a list of strings")
    cleaned: list[str] = [str(item).strip("/") for item in value]
    return tuple(cleaned)


def load_configuration(path: Path) -> Configuration:
    table: dict[str, object] = tomllib.loads(path.read_text(encoding="utf-8"))
    if table.get("format") != 1:
        raise ValueError(f"{path}: format must be 1")
    root_text: object = table.get("root", ".")
    if not isinstance(root_text, str):
        raise ValueError(f"{path}: 'root' is not a string")
    allowance_table: object = table.get("allowance", {})
    if not isinstance(allowance_table, dict):
        raise ValueError(f"{path}: 'allowance' is not a table")
    allowance: dict[str, int] = {}
    for name, count in allowance_table.items():
        if not isinstance(count, int) or count < 1:
            raise ValueError(f"{path}: allowance for {name} is not a positive integer")
        allowance[str(name)] = count
    configuration: Configuration = Configuration(
        root=(path.parent / root_text).resolve(),
        scanned=_strings(table, "scanned"),
        excluded=_strings(table, "excluded"),
        helpers=_strings(table, "helpers"),
        host=_strings(table, "host"),
        allocator=_strings(table, "allocator"),
        allowance=allowance)
    return configuration


def under(relative: str, prefixes: tuple[str, ...]) -> bool:
    """True when the POSIX path `relative` is one of `prefixes` or lies below one."""
    for prefix in prefixes:
        if relative == prefix or relative.startswith(prefix + "/"):
            return True
    return False


def blank_comments_and_literals(text: str) -> str:
    """The text with comments and string and character literals replaced by
    spaces, newlines kept, so offsets and line numbers stay. Raw strings
    (R"delimiter( ... )delimiter") are handled."""
    output: list[str] = list(text)
    length: int = len(text)
    index: int = 0
    while index < length:
        character: str = text[index]
        following: str = text[index + 1] if index + 1 < length else ""
        if character == "/" and following == "/":
            end: int = text.find("\n", index)
            end = length if end < 0 else end
            for position in range(index, end):
                output[position] = " "
            index = end
            continue
        if character == "/" and following == "*":
            end = text.find("*/", index + 2)
            end = length if end < 0 else end + 2
            for position in range(index, end):
                if text[position] != "\n":
                    output[position] = " "
            index = end
            continue
        if character == "R" and following == '"' and (index == 0 or not (text[index - 1].isalnum()
                                                                          or text[index - 1] == "_")
                                                       or text[index - 1] in "uU8L"):
            open_paren: int = text.find("(", index + 2)
            if open_paren >= 0 and open_paren - index - 2 <= 16:
                delimiter: str = text[index + 2:open_paren]
                closing: str = ")" + delimiter + '"'
                end = text.find(closing, open_paren + 1)
                end = length if end < 0 else end + len(closing)
                for position in range(index, end):
                    if text[position] != "\n":
                        output[position] = " "
                index = end
                continue
        if character in "\"'":
            # A digit separator (1'000'000) is not a character literal.
            if character == "'" and index > 0 and text[index - 1].isalnum() and following.isalnum():
                index += 1
                continue
            end = index + 1
            while end < length and text[end] != character and text[end] != "\n":
                end += 2 if text[end] == "\\" else 1
            end = min(end + 1, length)
            for position in range(index, end):
                if text[position] != "\n":
                    output[position] = " "
            index = end
            continue
        index += 1
    return "".join(output)


def _line_of(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def _word_before(text: str, offset: int) -> str:
    position: int = offset - 1
    while position >= 0 and text[position] in " \t\n":
        position -= 1
    end: int = position + 1
    while position >= 0 and (text[position].isalnum() or text[position] == "_"):
        position -= 1
    return text[position + 1:end]


def _character_before(text: str, offset: int) -> str:
    position: int = offset - 1
    while position >= 0 and text[position] in " \t\n":
        position -= 1
    return text[position] if position >= 0 else ""


def _is_c_style_pointer_cast(text: str, match: re.Match[str]) -> bool:
    before_word: str = _word_before(text, match.start())
    if before_word in NOT_CAST_BEFORE:
        return False
    before: str = _character_before(text, match.start())
    # After a name or a closing bracket the parenthesis is a call's or a
    # declarator's parameter list, unless the name is a keyword that takes
    # an expression.
    if (before.isalnum() or before in "_)]>") and before_word not in {"return", "case", "co_return", "throw",
                                                                      "else", "do", "co_yield", "delete"}:
        return False
    rest: str = text[match.end():match.end() + 64]
    operand: re.Match[str] | None = OPERAND_START.match(rest)
    if operand is None:
        return False
    word: re.Match[str] | None = re.match(r"\s*([A-Za-z_]\w*)", rest)
    if word is not None and word.group(1) in NOT_OPERAND_WORDS:
        return False
    # (T*) followed by `*` or `&` and a space reads as a multiplication or
    # a bitwise and in a parameter list only when the cast type is a lone
    # name; a pointer cast is still a cast. Function pointer parameter lists
    # such as `void (*)(int*)` end with ')(' or ');' and are excluded above.
    return True


def cast_order(cast: Cast) -> tuple[int, str]:
    return (cast.line, cast.kind)


def casts_in(text: str, relative: str) -> list[Cast]:
    """Every raw cast the gate governs in one source text."""
    clean: str = blank_comments_and_literals(text)
    found: list[Cast] = []
    for match in REINTERPRET.finditer(clean):
        line: int = _line_of(clean, match.start())
        found.append(Cast(relative, line, "reinterpret_cast", text.splitlines()[line - 1].strip()))
    for match in THROUGH_VOID.finditer(clean):
        if VOID_TARGET.match(match.group("target")):
            continue
        line = _line_of(clean, match.start())
        found.append(Cast(relative, line, "static_cast through void*", text.splitlines()[line - 1].strip()))
    for match in ADDRESS_INTEGER.finditer(clean):
        line = _line_of(clean, match.start())
        found.append(Cast(relative, line, "C-style address cast", text.splitlines()[line - 1].strip()))
    for match in POINTER_TYPE.finditer(clean):
        if not _is_c_style_pointer_cast(clean, match):
            continue
        line = _line_of(clean, match.start())
        found.append(Cast(relative, line, "C-style pointer cast", text.splitlines()[line - 1].strip()))
    found.sort(key=cast_order)
    return found


def scanned_files(configuration: Configuration) -> list[Path]:
    files: list[Path] = []
    for top in configuration.scanned:
        base: Path = configuration.root / top
        candidates: list[Path] = [base] if base.is_file() else (sorted(base.rglob("*")) if base.is_dir() else [])
        for path in candidates:
            if not path.is_file() or path.suffix not in SOURCE_SUFFIXES:
                continue
            relative: str = path.relative_to(configuration.root).as_posix()
            if under(relative, configuration.excluded):
                continue
            files.append(path)
    unique: list[Path] = sorted(set(files))
    return unique


def zone_of(configuration: Configuration, relative: str) -> str:
    """'helpers', 'host', 'allocator', or '' outside every zone."""
    if under(relative, configuration.helpers):
        return "helpers"
    if under(relative, configuration.host):
        return "host"
    if under(relative, configuration.allocator):
        return "allocator"
    return ""


def scan(configuration: Configuration) -> list[Cast]:
    found: list[Cast] = []
    for path in scanned_files(configuration):
        relative: str = path.relative_to(configuration.root).as_posix()
        text: str = path.read_text(encoding="utf-8", errors="replace")
        found.extend(casts_in(text, relative))
    return found


def check(configuration: Configuration, configuration_name: str = "cast_zones.toml") -> list[str]:
    """The findings: each cast outside the zones beyond its file's allowance,
    and each allowance entry larger than its file's count."""
    outside: dict[str, list[Cast]] = {}
    for cast in scan(configuration):
        if zone_of(configuration, cast.path):
            continue
        outside.setdefault(cast.path, []).append(cast)
    findings: list[str] = []
    for path, casts in sorted(outside.items()):
        allowed: int = configuration.allowance.get(path, 0)
        if len(casts) <= allowed:
            continue
        for cast in casts:
            findings.append(f"{cast.path}:{cast.line}: {cast.kind} outside the cast zones (allowed {allowed}, "
                            f"found {len(casts)}); use a stxlib/casts.hpp helper: {cast.text}")
    for path, allowed in sorted(configuration.allowance.items()):
        count: int = len(outside.get(path, []))
        if count < allowed:
            findings.append(f"{configuration_name}: {path} allows {allowed}, finds {count}: lower the entry")
    return findings


def main(arguments: list[str]) -> int:
    parser: argparse.ArgumentParser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", choices=("check", "scan"))
    parser.add_argument("--config", type=Path, default=Path(__file__).resolve().parent / "cast_zones.toml")
    options: argparse.Namespace = parser.parse_args(arguments)
    configuration: Configuration = load_configuration(options.config)
    if options.command == "scan":
        for cast in scan(configuration):
            zone: str = zone_of(configuration, cast.path) or "outside"
            print(f"{cast.path}:{cast.line}: [{zone}] {cast.kind}: {cast.text}")
        return 0
    findings: list[str] = check(configuration, options.config.name)
    for finding in findings:
        print(finding)
    print(f"check_casts: {len(scanned_files(configuration))} files, {len(findings)} findings", file=sys.stderr)
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
