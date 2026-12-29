#!/usr/bin/env python3
"""Tests of tools/check_ci_platforms.py on trees built in a scratch directory.

Usage: python3 -I tests/check_ci_platforms_tests.py <repository root>

Properties:
  T1  a line whose job STXlib's workflows do not have fails (the negative
      control: a consumer build no STXlib job makes), and so does a job
      switched off (if: false); a job in any workflow file counts;
  T2  an option line fails when its job does not pass -DNAME=VALUE itself,
      and passes when it does;
  T3  with --downstream, a consumer's platform: value, literal runs-on:,
      "runner": value, emscripten workflow (web) and -DSTXLIB_NAME=VALUE
      that no line lists fails; listed, they pass; an option whose value is
      not literal (${...}) is not read, nor a runs-on: expression;
  T4  a malformed line, an unknown kind, a malformed option and a line
      listed twice are refused (exit 2);
  T5  an empty list, workflows with no jobs, and a consumer from which
      nothing is read fail.
"""

import importlib.util
import io
import pathlib
import sys
import tempfile
from contextlib import redirect_stdout

failures: list[str] = []
cases: int = 0

WORKFLOW = '''name: CI
on:
  push:
jobs:
  linux:
    runs-on: ubuntu-24.04
    steps:
      - run: cmake -S . -B build -DSTXLIB_STATE_SHARED=OFF
  later:
    if: false
    runs-on: ubuntu-24.04
'''
OTHER_WORKFLOW = '''name: More
jobs:
  macos:
    runs-on: macos-15
'''


def check(condition: bool, label: str) -> None:
    global cases
    cases = cases + 1
    if not condition:
        failures.append(label)


def load_tool(root: pathlib.Path):
    path = root / 'tools' / 'check_ci_platforms.py'
    spec = importlib.util.spec_from_file_location('check_ci_platforms', path)
    module = importlib.util.module_from_spec(spec)
    sys.modules['check_ci_platforms'] = module
    spec.loader.exec_module(module)
    return module


def write(path: pathlib.Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding='utf-8')


def make_tree(scratch: pathlib.Path, listing: str, workflows: dict[str, str] | None = None) -> pathlib.Path:
    root = scratch / f'tree{len(list(scratch.iterdir()))}'
    for name, text in (workflows if workflows is not None else {'ci.yml': WORKFLOW, 'more.yml': OTHER_WORKFLOW}).items():
        write(root / '.github' / 'workflows' / name, text)
    write(root / 'list.txt', listing)
    return root


def make_consumer(scratch: pathlib.Path, files: dict[str, str]) -> pathlib.Path:
    root = scratch / f'consumer{len(list(scratch.iterdir()))}'
    root.mkdir()
    for name, text in files.items():
        write(root / name, text)
    return root


def run(tool, root: pathlib.Path, downstream: dict[str, pathlib.Path] | None = None) -> int:
    arguments = ['--root', str(root), '--list', 'list.txt']
    for name, path in (downstream or {}).items():
        arguments += ['--downstream', f'{name}={path}']
    with redirect_stdout(io.StringIO()):
        status: int = tool.main(arguments)
    return status


def cases_on_trees(tool) -> None:
    with tempfile.TemporaryDirectory() as directory:
        scratch = pathlib.Path(directory)
        base = 'app platform linux-x64 linux\napp platform macos-15 macos\n'
        check(run(tool, make_tree(scratch, base)) == 0, 'T1 listed jobs in two workflow files pass')
        check(run(tool, make_tree(scratch, base + 'app platform freebsd-x64 freebsd\n')) == 1,
              'T1 a line whose job STXlib CI lacks fails')
        check(run(tool, make_tree(scratch, base + 'app platform linux-arm64 later\n')) == 1,
              'T1 a job switched off fails')
        check(run(tool, make_tree(scratch, base + 'app option STXLIB_STATE_SHARED=OFF linux\n')) == 0,
              'T2 an option its job passes holds')
        check(run(tool, make_tree(scratch, base + 'app option STXLIB_STATE_SHARED=OFF macos\n')) == 1,
              'T2 an option its job does not pass fails')
        check(run(tool, make_tree(scratch, base + 'app option STXLIB_STATE_SHARED=ON linux\n')) == 1,
              'T2 an option with another value fails')

        matrix = ('jobs:\n  build:\n    runs-on: ${{ matrix.runner }}\n    strategy:\n      matrix:\n'
                  '        include:\n          - platform: freebsd-x64\n'
                  '    with:\n      list: \'[{"runner": "windows-2022"}]\'\n')
        consumer = make_consumer(scratch, {'.github/workflows/native.yml': matrix,
                                           'cmake/Package.cmake': 'x -DSTXLIB_STATE_SHARED=OFF -DSTXLIB_FIXED=${A}\n'})
        complete = ('app platform freebsd-x64 linux\napp platform windows-2022 linux\n'
                    'app option STXLIB_STATE_SHARED=OFF linux\n')
        check(run(tool, make_tree(scratch, complete), {'app': consumer}) == 0,
              'T3 every consumer build listed passes; a ${...} value and a runs-on expression are not read')
        check(run(tool, make_tree(scratch, complete.replace('app platform freebsd-x64 linux\n', '')),
                  {'app': consumer}) == 1, 'T3 an unlisted platform: value fails')
        check(run(tool, make_tree(scratch, complete.replace('app platform windows-2022 linux\n', '')),
                  {'app': consumer}) == 1, 'T3 an unlisted "runner": value fails')
        check(run(tool, make_tree(scratch, complete.replace('app option STXLIB_STATE_SHARED=OFF linux\n', '')),
                  {'app': consumer}) == 1, 'T3 an unlisted option fails')
        web = make_consumer(scratch, {'.github/workflows/web.yml': 'jobs:\n  web:\n    runs-on: ubuntu-24.04\n'
                                      '    steps:\n      - run: cmake -DCMAKE_TOOLCHAIN_FILE=cmake/emscripten.cmake\n'})
        check(run(tool, make_tree(scratch, 'app platform ubuntu-24.04 linux\n'), {'app': web}) == 1,
              'T3 an emscripten workflow names web, which must be listed')
        check(run(tool, make_tree(scratch, 'app platform ubuntu-24.04 linux\napp platform web linux\n'),
                  {'app': web}) == 0, 'T3 web listed passes')

        check(run(tool, make_tree(scratch, 'app platform linux-x64\n')) == 2, 'T4 a short line is refused')
        check(run(tool, make_tree(scratch, 'app target linux-x64 linux\n')) == 2, 'T4 an unknown kind is refused')
        check(run(tool, make_tree(scratch, 'app option STATE_SHARED linux\n')) == 2,
              'T4 a malformed option is refused')
        check(run(tool, make_tree(scratch, base + 'app platform linux-x64 linux\n')) == 2,
              'T4 a line listed twice is refused')

        check(run(tool, make_tree(scratch, '# nothing\n')) == 1, 'T5 an empty list fails')
        check(run(tool, make_tree(scratch, base, {'ci.yml': 'name: CI\non:\n  push:\n'})) == 1,
              'T5 workflows with no jobs fail')
        empty = make_consumer(scratch, {'README.md': 'no workflows\n'})
        check(run(tool, make_tree(scratch, base), {'app': empty}) == 1, 'T5 a consumer read as nothing fails')


def main() -> int:
    if len(sys.argv) != 2:
        print('usage: check_ci_platforms_tests.py <repository root>')
        return 2
    root = pathlib.Path(sys.argv[1]).resolve()
    tool = load_tool(root)
    cases_on_trees(tool)
    for label in failures:
        print('FAILED: ' + label)
    print(f'check_ci_platforms tests: {cases - len(failures)} of {cases} passed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
