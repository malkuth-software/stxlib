#!/usr/bin/env python3
"""Every public header family of STXlib is named by a test of its own.

A family is a header directly under include/stxlib/ (include/stxlib/<name>.hpp;
detail/ holds no family of its own). It is covered when a source under
tests/ or fuzz/ names its header, stxlib/<name>.hpp, in an include or in the
comment that says what the test covers ("Tests of the gates
(include/stxlib/gate.hpp)"): STXlib's tests reach most families through
stxlib/boundary.hpp, so a direct include alone would miss them. The class
this hunts: a capability that only a downstream repository exercises, so its
bugs are found after a pin (owner, 2026-12-28: "everything pinnable dictates
a cascade- if it pins, then anything upstream of it needs its own tests").

The allowance (tools/header_tests_allowance.txt) lists families no test
names yet, one per line, the family then the reason; # starts a comment. It
only shrinks: an allowed family that a test now names fails, so its line
must go, and so does a line for a header that does not exist.

Usage: python3 -I tools/check_header_tests.py --root <repository root>
       --allowance <file>
Exit status 0 when every family is named or allowed and the allowance is
exact, 1 otherwise (each finding printed as family: reason). A tree with no
families or no test sources fails, so the check cannot pass by reading
nothing.
"""

import argparse
import pathlib
import re
import sys

HEADER_NAME = re.compile(r'stxlib/([a-z0-9_]+)\.hpp')
TEST_DIRECTORIES = ('tests', 'fuzz')
TEST_SUFFIXES = frozenset({'.cpp', '.hpp', '.h', '.c', '.mm', '.inc'})


class AllowanceError(Exception):
    """The allowance file is malformed."""


def families(root: pathlib.Path) -> list[str]:
    """The public header families: the stems of include/stxlib/*.hpp."""
    directory = root / 'include' / 'stxlib'
    found: list[str] = sorted(path.stem for path in directory.glob('*.hpp') if path.is_file())
    return found


def test_sources(root: pathlib.Path) -> list[pathlib.Path]:
    """Every test and fuzz source, at any depth."""
    sources: list[pathlib.Path] = []
    for name in TEST_DIRECTORIES:
        directory = root / name
        if not directory.is_dir():
            continue
        for path in sorted(directory.rglob('*')):
            if path.is_file() and path.suffix in TEST_SUFFIXES:
                sources.append(path)
    return sources


def named_families(sources: list[pathlib.Path]) -> set[str]:
    """The families whose header some source names."""
    named: set[str] = set()
    for path in sources:
        text = path.read_text(encoding='utf-8', errors='replace')
        named.update(HEADER_NAME.findall(text))
    return named


def read_allowance(path: pathlib.Path) -> dict[str, str]:
    """The allowance's families and their reasons."""
    allowed: dict[str, str] = {}
    for number, line in enumerate(path.read_text(encoding='utf-8').splitlines(), start=1):
        text = line.split('#', 1)[0].strip()
        if not text:
            continue
        parts = text.split(None, 1)
        if len(parts) != 2:
            raise AllowanceError(f'{path}:{number}: a family and its reason')
        family, reason = parts
        if family in allowed:
            raise AllowanceError(f'{path}:{number}: {family} is listed twice')
        allowed[family] = reason
    return allowed


def findings(all_families: list[str], named: set[str], allowed: dict[str, str]) -> list[str]:
    """Each family neither named nor allowed, and each allowance line that should go."""
    found: list[str] = []
    known = set(all_families)
    for family in all_families:
        if family not in named and family not in allowed:
            found.append(f'{family}: no test under tests/ or fuzz/ names include/stxlib/{family}.hpp')
    for family in sorted(allowed):
        if family not in known:
            found.append(f'{family}: allowed, but include/stxlib/{family}.hpp does not exist; remove the line')
        elif family in named:
            found.append(f'{family}: a test names it now; remove its allowance line')
    return found


def main(arguments: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--root', required=True)
    parser.add_argument('--allowance', required=True)
    options = parser.parse_args(arguments)
    root = pathlib.Path(options.root).resolve()
    all_families = families(root)
    sources = test_sources(root)
    if not all_families or not sources:
        print('check_header_tests: no header families or no test sources under ' + str(root))
        return 1
    try:
        allowed = read_allowance(root / options.allowance)
    except (AllowanceError, OSError) as error:
        print('check_header_tests: ' + str(error))
        return 1
    problems = findings(all_families, named_families(sources), allowed)
    for problem in problems:
        print(problem)
    print(f'check_header_tests: {len(all_families)} families, {len(allowed)} allowed, {len(problems)} problem(s)')
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
