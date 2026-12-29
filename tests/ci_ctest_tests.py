#!/usr/bin/env python3
"""Tests of tools/ci_ctest.py (the CI ctest runner and its watchdog).

Usage: python3 -I tests/ci_ctest_tests.py <repository root>

The tool is loaded as a module; nothing runs ctest. Properties:
  C1  the default timeout is 60 s times the tree's multiplier, 60 for the
      plain and Debug trees, larger for the sanitizer trees;
  C2  the command passes the timeout, the parallelism, the log and the extra
      arguments to ctest;
  C3  the slow-test reader names exactly the tests over 60 s, slowest first,
      with their status, from ctest's own lines (passed, failed, timeout);
  C4  an unknown kind is refused with status 2.
"""

import importlib.util
import pathlib
import sys

failures: list[str] = []
cases: int = 0


def check(condition: bool, label: str) -> None:
    global cases
    cases = cases + 1
    if not condition:
        failures.append(label)


def load_tool(root: pathlib.Path):
    path = root / 'tools' / 'ci_ctest.py'
    spec = importlib.util.spec_from_file_location('ci_ctest', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def timeouts(tool) -> None:
    check(tool.timeout_for('plain') == 60, 'C1 plain')
    check(tool.timeout_for('debug') == 60, 'C1 debug')
    check(tool.timeout_for('asan') > 60, 'C1 asan')
    check(tool.timeout_for('tsan') >= tool.timeout_for('asan'), 'C1 tsan')
    check(tool.timeout_for('msan') > 60, 'C1 msan')
    check(tool.timeout_for('web') > 60, 'C1 web')
    check(set(tool.MULTIPLIERS) == {'plain', 'debug', 'asan', 'tsan', 'msan', 'web'}, 'C1 kinds')


def commands(tool) -> None:
    line = tool.command('build-debug', 'tsan', ['-I', '1,,2'], 4, 'build-debug/ctest-ci.log')
    check(line[0] == 'ctest', 'C2 ctest')
    check(line[line.index('--timeout') + 1] == str(tool.timeout_for('tsan')), 'C2 timeout')
    check(line[line.index('--parallel') + 1] == '4', 'C2 parallel')
    check(line[line.index('--test-dir') + 1] == 'build-debug', 'C2 tree')
    check(line[line.index('--output-log') + 1] == 'build-debug/ctest-ci.log', 'C2 log')
    check(line[-2:] == ['-I', '1,,2'], 'C2 extra arguments last')


LOG = """Test project /home/runner/work/stxlib/stxlib/build-debug
      Start  1: stxlib_vocabulary_tests
  1/177 Test   #1: stxlib_vocabulary_tests ......................   Passed    0.01 sec
 12/177 Test  #12: stxlib_conv_axis_canon .......................   Passed   75.10 sec
 13/177 Test  #13: stxlib_path_names_exhaustive_0 ...............   Passed   60.00 sec
 14/177 Test  #14: stxlib_textlayout_bidi_brackets_3 ............***Timeout  60.02 sec
 15/177 Test  #15: stxlib_math_tests ............................***Failed  130.20 sec
 16/177 Test  #16: stxlib_math_tests_avx2_fma ...................   Skipped    0.02 sec
Total Test time (real) = 2769.80 sec
"""


def slow(tool) -> None:
    rows = tool.slow_tests(LOG.splitlines())
    names = [row[0] for row in rows]
    check(names == ['stxlib_math_tests', 'stxlib_conv_axis_canon', 'stxlib_textlayout_bidi_brackets_3'], 'C3 names ' + repr(names))
    check(rows[0][2] == 'Failed', 'C3 failed status ' + repr(rows[0]))
    check(rows[1][2] == 'Passed' and abs(rows[1][1] - 75.10) < 1e-9, 'C3 passed row ' + repr(rows[1]))
    check(rows[2][2] == 'Timeout', 'C3 timeout status ' + repr(rows[2]))
    check(tool.slow_tests(['Total Test time (real) = 2769.80 sec']) == [], 'C3 totals are not tests')


def refusals(tool) -> None:
    check(tool.main(['build', 'valgrind']) == 2, 'C4 unknown kind')
    check(tool.main(['build']) == 2, 'C4 no kind')


def main() -> int:
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else '.').resolve()
    tool = load_tool(root)
    timeouts(tool)
    commands(tool)
    slow(tool)
    refusals(tool)
    for failure in failures:
        print('FAILED: ' + failure)
    print(f'ci_ctest tests: {cases - len(failures)} of {cases} passed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
