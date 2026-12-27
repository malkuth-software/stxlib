#!/usr/bin/env python3
"""The Python test weights (cmake/StxlibPythonTests.cmake): no two heavy
Python tests run at once.

ctest --parallel runs as many tests at once as the machine has processors.
A Python scan of the whole tree spends seconds of one processor, and several
side by side on a loaded runner took a test past its 60 s budget. Every
Python test is therefore registered through stxlib_python_test, which labels
it stxlib_python_heavy or stxlib_python_light; the heavy ones share one
RESOURCE_LOCK. This check reads ctest's own view of the tests
(ctest --show-only=json-v1) and finds:

  W1  a Python test with neither label: registered with add_test directly,
      so it says no weight;
  W2  a test labelled stxlib_python_heavy without the lock;
  W3  a Python test labelled stxlib_python_light whose arguments name the
      tree whole (--root, or a directory src, include or runtime): a
      whole-tree scan is heavy.

A Python test is one whose command starts with the interpreter: the path
given with --python, or any program named python, python3 or python3.N
(.exe on Windows).

Usage:
  python3 -I tools/check_test_weights.py --ctest CTEST --build DIR [--python PATH]
  python3 -I tools/check_test_weights.py --json FILE [--python PATH]

Exit status: 0 no finding; 1 findings; 2 usage errors or no tests read.
Output: `W<n> <test>: <reason>` per finding, then
`SUMMARY <tests> tests, <python> Python (<heavy> heavy): <findings> findings`.
"""
from __future__ import annotations

import argparse
import json
from pathlib import PurePath, PureWindowsPath
import re
import subprocess
import sys

HEAVY_LABEL: str = 'stxlib_python_heavy'
LIGHT_LABEL: str = 'stxlib_python_light'
HEAVY_LOCK: str = 'stxlib_python_heavy'
INTERPRETER: re.Pattern[str] = re.compile(r'python(3(\.\d+)?)?(\.exe)?', re.IGNORECASE)
TREE_DIRECTORIES: frozenset[str] = frozenset({'src', 'include', 'runtime'})


def base_name(path: str) -> str:
    """The last component of a path in either spelling."""
    result: str = PureWindowsPath(path).name if '\\' in path else PurePath(path).name
    return result


def same_path(left: str, right: str) -> bool:
    """Two spellings of one path: separators and, on Windows, case aside."""
    result: bool = left.replace('\\', '/').casefold() == right.replace('\\', '/').casefold()
    return result


def is_python(command: list[str], python: str | None) -> bool:
    """Whether the command starts with the interpreter."""
    if not command:
        return False
    if python and same_path(command[0], python):
        return True
    result: bool = INTERPRETER.fullmatch(base_name(command[0])) is not None
    return result


def properties(test: dict) -> dict:
    """{property name: value} of one test in ctest's JSON."""
    result: dict = {}
    item: dict
    for item in test.get('properties', []):
        result[item.get('name')] = item.get('value')
    return result


def as_list(value) -> list:
    """A property value as a list (ctest gives a list or a single value)."""
    if value is None:
        return []
    result: list = value if isinstance(value, list) else [value]
    return result


def reads_whole_tree(arguments: list[str]) -> bool:
    """Whether the arguments name the tree whole: --root, or a directory
    named src, include or runtime."""
    argument: str
    for argument in arguments:
        if argument == '--root' or argument.startswith('--root='):
            return True
        if not argument.startswith('-') and base_name(argument.rstrip('/\\')) in TREE_DIRECTORIES:
            return True
    return False


def findings(tests: list[dict], python: str | None) -> tuple[list[str], int, int]:
    """(findings, Python tests, heavy tests) over ctest's tests."""
    found: list[str] = []
    python_tests: int = 0
    heavy_tests: int = 0
    test: dict
    for test in tests:
        name: str = test.get('name', '?')
        command: list[str] = test.get('command') or []
        values: dict = properties(test)
        labels: list = as_list(values.get('LABELS'))
        locks: list = as_list(values.get('RESOURCE_LOCK'))
        heavy: bool = HEAVY_LABEL in labels
        if heavy:
            heavy_tests = heavy_tests + 1
            if HEAVY_LOCK not in locks:
                found.append(f'W2 {name}: labelled {HEAVY_LABEL} without RESOURCE_LOCK {HEAVY_LOCK}')
        if not is_python(command, python):
            continue
        python_tests = python_tests + 1
        if not heavy and LIGHT_LABEL not in labels:
            found.append(f'W1 {name}: a Python test registered without stxlib_python_test (no weight)')
        elif not heavy and reads_whole_tree(command[1:]):
            found.append(f'W3 {name}: reads the whole tree but is registered LIGHT')
    return found, python_tests, heavy_tests


def read_tests(arguments: argparse.Namespace) -> list[dict] | None:
    """ctest's tests, from the build tree or a saved JSON file."""
    text: str
    if arguments.json:
        with open(arguments.json, encoding='utf-8') as handle:
            text = handle.read()
    else:
        run = subprocess.run([arguments.ctest, '--show-only=json-v1', '--test-dir', arguments.build],
                             capture_output=True, text=True, check=False)
        if run.returncode != 0:
            print(run.stderr, file=sys.stderr)
            return None
        text = run.stdout
    result: list[dict] = json.loads(text).get('tests', [])
    return result


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description='Python test weights')
    parser.add_argument('--ctest')
    parser.add_argument('--build')
    parser.add_argument('--json')
    parser.add_argument('--python')
    arguments = parser.parse_args(argv)
    if not arguments.json and not (arguments.ctest and arguments.build):
        parser.print_usage(sys.stderr)
        return 2
    tests: list[dict] | None = read_tests(arguments)
    if not tests:
        print('check_test_weights: no tests read', file=sys.stderr)
        return 2
    found, python_tests, heavy_tests = findings(tests, arguments.python)
    line: str
    for line in found:
        print(line)
    print(f'SUMMARY {len(tests)} tests, {python_tests} Python ({heavy_tests} heavy): {len(found)} findings')
    return 1 if found else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
