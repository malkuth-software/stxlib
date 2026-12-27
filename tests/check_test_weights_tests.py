#!/usr/bin/env python3
"""Tests of tools/check_test_weights.py (the Python test weights).

Usage: python3 -I tests/check_test_weights_tests.py <repository root>

The tool is loaded as a module and given ctest JSON made here; nothing runs
ctest. Properties:
  T1  tests registered as stxlib_python_test registers them pass, a compiled
      test with no label included;
  T2  a Python test with no weight label is found (W1), whatever the
      interpreter's spelling: the --python path, python3, python3.12.exe;
  T3  a heavy test without the lock is found (W2), Python or not;
  T4  a light Python test naming the tree whole (--root, src, include,
      runtime) is found (W3), and one naming the repository root to find its
      tool is not;
  T5  the command line refuses a run with nothing to read (status 2).
"""

import importlib.util
import json
import pathlib
import sys
import tempfile

failures: list[str] = []
cases: int = 0
PYTHON: str = 'C:/hostedtoolcache/windows/Python/3.12.10/x64/python.exe'


def check(condition: bool, label: str) -> None:
    global cases
    cases = cases + 1
    if not condition:
        failures.append(label)


def load_tool(root: pathlib.Path):
    path = root / 'tools' / 'check_test_weights.py'
    spec = importlib.util.spec_from_file_location('check_test_weights', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test(name: str, command: list[str], labels: list[str] | None = None, lock: str | None = None) -> dict:
    values: list[dict] = []
    if labels is not None:
        values.append({'name': 'LABELS', 'value': labels})
    if lock is not None:
        values.append({'name': 'RESOURCE_LOCK', 'value': [lock]})
    return {'name': name, 'command': command, 'properties': values}


def heavy(name: str, *arguments: str) -> dict:
    return test(name, [PYTHON, '-I', *arguments], ['stxlib_python_heavy'], 'stxlib_python_heavy')


def light(name: str, *arguments: str) -> dict:
    return test(name, [PYTHON, '-I', *arguments], ['stxlib_python_light'])


def codes(tool, tests: list[dict]) -> list[str]:
    found, _, _ = tool.findings(tests, PYTHON)
    return [line.split(' ')[0] + ' ' + line.split(' ')[1].rstrip(':') for line in found]


def registered(tool) -> None:
    tests = [heavy('scan', 'tools/check_std_rules.py', '--root', '/s', '/s/src', '/s/include'),
             light('tool', 'tests/check_std_rules_tests.py', '/s'),
             light('table', 'tools/tzvectors.py', '/s/third_party/tzdata', '/s/src/zones/zone_data.inc'),
             test('compiled', ['/b/stxlib_io_tests'])]
    found, python_tests, heavy_tests = tool.findings(tests, PYTHON)
    check(found == [], 'T1 registered tests pass ' + repr(found))
    check(python_tests == 3 and heavy_tests == 1, 'T1 counts %d %d' % (python_tests, heavy_tests))


def unweighted(tool) -> None:
    check(codes(tool, [test('a', [PYTHON, '-I', 'x.py'])]) == ['W1 a'], 'T2 the --python path')
    check(codes(tool, [test('b', ['/usr/bin/python3', 'x.py'], ['other'])]) == ['W1 b'], 'T2 python3')
    check(codes(tool, [test('c', ['C:\\Py\\Python3.12.exe', 'x.py'])]) == ['W1 c'], 'T2 python3.12.exe')
    check(codes(tool, [test('d', ['/b/pythonic_tests'])]) == [], 'T2 a program merely named like it')


def unlocked(tool) -> None:
    check(codes(tool, [test('a', [PYTHON, 'x.py'], ['stxlib_python_heavy'])]) == ['W2 a'], 'T3 Python')
    check(codes(tool, [test('b', ['/b/t'], ['stxlib_python_heavy'], 'other')]) == ['W2 b'], 'T3 not Python')


def whole_tree(tool) -> None:
    check(codes(tool, [light('a', 'x.py', '--root', '/s')]) == ['W3 a'], 'T4 --root')
    check(codes(tool, [light('b', 'x.py', '--root=/s')]) == ['W3 b'], 'T4 --root=')
    check(codes(tool, [light('c', 'x.py', '/s/include')]) == ['W3 c'], 'T4 include')
    check(codes(tool, [light('d', 'x.py', 'src', 'runtime')]) == ['W3 d'], 'T4 src runtime')
    check(codes(tool, [light('e', 'x.py', 'C:\\s\\src\\')]) == ['W3 e'], 'T4 a Windows src')
    check(codes(tool, [light('f', 'x.py', '/s', '--under', 'src/algorithms/glyphs/')]) == [], 'T4 the root alone')


def command_line(tool) -> None:
    check(tool.main([]) == 2, 'T5 nothing to read')
    with tempfile.TemporaryDirectory() as directory:
        path = pathlib.Path(directory) / 'tests.json'
        path.write_text(json.dumps({'tests': []}), encoding='utf-8')
        check(tool.main(['--json', str(path)]) == 2, 'T5 no tests')
        path.write_text(json.dumps({'tests': [light('a', 'x.py')]}), encoding='utf-8')
        check(tool.main(['--json', str(path), '--python', PYTHON]) == 0, 'T5 a clean file')
        path.write_text(json.dumps({'tests': [test('a', [PYTHON, 'x.py'])]}), encoding='utf-8')
        check(tool.main(['--json', str(path), '--python', PYTHON]) == 1, 'T5 a finding')


def main() -> int:
    root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else '.').resolve()
    tool = load_tool(root)
    registered(tool)
    unweighted(tool)
    unlocked(tool)
    whole_tree(tool)
    command_line(tool)
    for failure in failures:
        print('FAILED: ' + failure)
    print(f'check_test_weights tests: {cases - len(failures)} of {cases} passed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
