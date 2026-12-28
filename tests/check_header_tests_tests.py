#!/usr/bin/env python3
"""Tests of tools/check_header_tests.py on trees built in a scratch directory.

Usage: python3 -I tests/check_header_tests_tests.py <repository root>

Properties:
  T1  a family whose header no test names fails (the negative control: the
      check sees a capability with no test of its own);
  T2  a family named by an include, or by a test's comment, passes, at any
      depth under tests/ or fuzz/; a name in a file that is not a source
      does not count;
  T3  detail/ headers are not families;
  T4  an allowed family passes; an allowed family that a test now names
      fails (shrink only); an allowance line for no header fails; a line
      without a reason and a family listed twice are refused;
  T5  a tree with no families or no test sources fails.
"""

import importlib.util
import io
import pathlib
import sys
import tempfile
from contextlib import redirect_stdout

failures: list[str] = []
cases: int = 0


def check(condition: bool, label: str) -> None:
    global cases
    cases = cases + 1
    if not condition:
        failures.append(label)


def load_tool(root: pathlib.Path):
    path = root / 'tools' / 'check_header_tests.py'
    spec = importlib.util.spec_from_file_location('check_header_tests', path)
    module = importlib.util.module_from_spec(spec)
    sys.modules['check_header_tests'] = module
    spec.loader.exec_module(module)
    return module


def write(path: pathlib.Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding='utf-8')


def make_tree(scratch: pathlib.Path, headers: list[str], tests: dict[str, str], allowance: str) -> pathlib.Path:
    root = scratch / f'tree{len(list(scratch.iterdir()))}'
    for header in headers:
        write(root / 'include' / 'stxlib' / header, '#pragma once\n')
    for name, text in tests.items():
        write(root / name, text)
    write(root / 'allowance.txt', allowance)
    return root


def run(tool, root: pathlib.Path) -> int:
    with redirect_stdout(io.StringIO()):
        status: int = tool.main(['--root', str(root), '--allowance', 'allowance.txt'])
    return status


def cases_on_trees(tool) -> None:
    with tempfile.TemporaryDirectory() as directory:
        scratch = pathlib.Path(directory)
        named = {'tests/a_tests.cpp': '#include "stxlib/a.hpp"\n'}
        check(run(tool, make_tree(scratch, ['a.hpp'], named, '')) == 0, 'T2 an included family passes')
        check(run(tool, make_tree(scratch, ['a.hpp', 'b.hpp'], named, '')) == 1,
              'T1 a family no test names fails')
        commented = {'tests/deep/b_tests.cpp': '// Tests of b (include/stxlib/b.hpp).\n',
                     'fuzz/a_fuzz.cpp': '#include <stxlib/a.hpp>\n'}
        check(run(tool, make_tree(scratch, ['a.hpp', 'b.hpp'], commented, '')) == 0,
              'T2 a family named in a comment, at depth, or in fuzz/ passes')
        not_source = {'tests/a_tests.cpp': '#include "stxlib/a.hpp"\n', 'tests/notes.md': 'stxlib/b.hpp\n'}
        check(run(tool, make_tree(scratch, ['a.hpp', 'b.hpp'], not_source, '')) == 1,
              'T2 a name in a file that is not a source does not count')
        check(run(tool, make_tree(scratch, ['a.hpp', 'detail/c.hpp'], named, '')) == 0,
              'T3 a detail header is no family')
        check(run(tool, make_tree(scratch, ['a.hpp', 'b.hpp'], named, 'b  no case yet\n')) == 0,
              'T4 an allowed family passes')
        check(run(tool, make_tree(scratch, ['a.hpp'], named, 'a  named already\n')) == 1,
              'T4 an allowed family a test names fails')
        check(run(tool, make_tree(scratch, ['a.hpp'], named, 'gone  no header\n')) == 1,
              'T4 an allowance line for no header fails')
        check(run(tool, make_tree(scratch, ['a.hpp', 'b.hpp'], named, 'b\n')) == 1,
              'T4 a line without a reason is refused')
        check(run(tool, make_tree(scratch, ['a.hpp', 'b.hpp'], named, 'b  one\nb  two\n')) == 1,
              'T4 a family listed twice is refused')
        check(run(tool, make_tree(scratch, [], named, '')) == 1, 'T5 no families fails')
        check(run(tool, make_tree(scratch, ['a.hpp'], {}, '')) == 1, 'T5 no test sources fails')


def main() -> int:
    if len(sys.argv) != 2:
        print('usage: check_header_tests_tests.py <repository root>')
        return 2
    root = pathlib.Path(sys.argv[1]).resolve()
    tool = load_tool(root)
    cases_on_trees(tool)
    for label in failures:
        print('FAILED: ' + label)
    print(f'check_header_tests tests: {cases - len(failures)} of {cases} passed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
