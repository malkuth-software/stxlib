"""Tests of census.py's tree units (python3 -B -I proofs/b1/tools/test_census.py)."""

import argparse
import contextlib
import io
import json
import os
import pathlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import census  # noqa: E402

TREE = 'src/api/include/'


class IndirectOnlyTests(unittest.TestCase):
    """stxlib#47: an indirect-only fragment #errors when read alone; its marker names the header
    a unit reads it through, and the census compiles it there."""

    def write(self, root: pathlib.Path, files: dict) -> None:
        for relative, text in files.items():
            path = root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding='utf-8')

    def test_a_marked_file_is_read_through_its_includer(self):
        queue = ('#ifndef __DISPATCH_INDIRECT__\n#error "read only through <include/dispatch/dispatch.h>"\n#endif\n'
                 '// stxmac indirect-only: read through <stxmac/sdk/include/dispatch/dispatch.h>, which includes it as '
                 '<stxmac/sdk/include/dispatch/queue.h>\nvoid dispatch_queue(void);\n')
        dispatch = ('#define __DISPATCH_INDIRECT__\n#include <stxmac/sdk/include/dispatch/queue.h>\n'
                    'void dispatch_after_queue(void);\n')
        census.SOURCE_KEY[0] = 'stxlib'
        with tempfile.TemporaryDirectory() as folder:
            root = pathlib.Path(folder)
            self.write(root, {TREE + 'stxmac/sdk/include/dispatch/queue.h': queue,
                              TREE + 'stxmac/sdk/include/dispatch/dispatch.h': dispatch})
            text, fault = census.tree_unit_text(str(root), TREE + 'stxmac/sdk/include/dispatch/queue.h', queue)
        self.assertIsNone(fault)
        unit = census.Unit(text)
        lines = unit.text.split('\n')
        placed = {unit.original(number): line for number, line in enumerate(lines, 1) if unit.original(number)}
        queue_label = 'stxlib/' + TREE + 'stxmac/sdk/include/dispatch/queue.h'
        dispatch_label = 'stxlib/' + TREE + 'stxmac/sdk/include/dispatch/dispatch.h'
        self.assertEqual(placed[(dispatch_label, 1)], '#define __DISPATCH_INDIRECT__')
        self.assertEqual(placed[(queue_label, 1)], '#ifndef __DISPATCH_INDIRECT__')
        self.assertEqual(placed[(queue_label, 5)], 'void dispatch_queue(void);')
        self.assertEqual(placed[(dispatch_label, 3)], 'void dispatch_after_queue(void);')
        self.assertNotIn('#include <stxmac/sdk/include/dispatch/queue.h>', unit.text)
        self.assertLess(unit.text.index('#define __DISPATCH_INDIRECT__'), unit.text.index('#ifndef __DISPATCH_INDIRECT__'))

    def test_an_unmarked_file_is_read_alone_and_a_broken_marker_is_a_fault(self):
        census.SOURCE_KEY[0] = 'stxlib'
        with tempfile.TemporaryDirectory() as folder:
            root = pathlib.Path(folder)
            plain = 'void plain(void);\n'
            self.assertEqual(census.tree_unit_text(str(root), 'src/plain.h', plain),
                             ('#line 1 "stxlib/src/plain.h"\n' + plain, None))
            marked = '// stxmac indirect-only: read through <stxmac/a.h>, which includes it as <stxmac/b.h>\n'
            self.write(root, {TREE + 'stxmac/a.h': 'int a;\n'})
            _, fault = census.tree_unit_text(str(root), TREE + 'stxmac/b.h', marked)
            self.assertEqual(fault, 'indirect-only marker: %sstxmac/a.h does not include <stxmac/b.h>' % TREE)
            _, fault = census.tree_unit_text(str(root), TREE + 'stxmac/c.h', marked)
            self.assertIn('is not <stxmac/b.h>', fault)


# A stand-in for clang: prints a minimal AST and the stderr and exit status
# the test gives it, so the census's reading of a run is tested without a
# compiler.
STUB = """#!/usr/bin/env python3
import sys
sys.stdout.write('{"kind": "TranslationUnitDecl", "inner": []}')
sys.stderr.write(%r)
sys.exit(%d)
"""


class EarlyEndTests(unittest.TestCase):
    """A unit that clang stopped early is not censused: a fatal error (a header not found, too many
    errors) or a crash fails the row wherever it falls, as a plain error on a counted line does."""

    def run_unit(self, folder: str, text: str, clang: str, includes=()) -> dict:
        arguments = argparse.Namespace(out=folder, clang=clang)
        return census.census_unit('row', text, list(includes), {}, folder, arguments)

    def stub(self, folder: str, stderr: str, status: int) -> str:
        path = os.path.join(folder, 'clang-stub')
        with open(path, 'w', encoding='utf-8') as handle:
            handle.write(STUB % (stderr, status))
        os.chmod(path, os.stat(path).st_mode | stat.S_IEXEC)
        return path

    def test_fatal_diagnostics_and_crashes_fail_the_row(self):
        census.SOURCE_KEY[0] = 'stxlib'
        text = '#line 1 "stxlib/src/a.h"\n#include <stxmac/supplement.h>\n'
        cases = {
            'a header not found, in the unit': ('x/row.unit.cpp:2:10: fatal error: '
                                               "'stxmac/supplement.h' file not found\n1 error generated.\n", 1),
            'a header not found, in a header it includes': ('/r/include/b.h:3:10: fatal error: '
                                                           "'c.h' file not found\n1 error generated.\n", 1),
            'too many errors': ('fatal error: too many errors emitted, stopping now [-ferror-limit=]\n', 1),
            'a crash': ('PLEASE submit a bug report\n', -11),
        }
        with tempfile.TemporaryDirectory() as folder:
            for name, (stderr, status) in cases.items():
                with self.subTest(name):
                    result = self.run_unit(folder, text, self.stub(folder, stderr, status))
                    self.assertTrue(result['clang_errors']['fatal'], result)
                    self.assertFalse(census.censused(result))
            # The control: the same run with no diagnostic is censused, and a warning does not stop it.
            for stderr in ('', 'x/row.unit.cpp:2:1: warning: unused\n'):
                result = self.run_unit(folder, text, self.stub(folder, stderr, 0))
                self.assertEqual(result['clang_errors']['fatal'], [])
                self.assertTrue(census.censused(result))

    @unittest.skipUnless(os.environ.get('STXLIB_CENSUS_CLANG') or shutil.which('clang++-23'),
                         'needs the census clang (clang++-23, or STXLIB_CENSUS_CLANG)')
    def test_an_include_not_found_fails_the_row_with_clang(self):
        clang = os.environ.get('STXLIB_CENSUS_CLANG') or shutil.which('clang++-23')
        census.SOURCE_KEY[0] = 'stxlib'
        text = '#line 1 "stxlib/src/a.h"\n#include <census_test/present.h>\nint a = present;\n'
        with tempfile.TemporaryDirectory() as folder:
            missing = self.run_unit(folder, text, clang)
            self.assertFalse(census.censused(missing), missing)
            self.assertTrue(any('file not found' in item for item in missing['clang_errors']['fatal']), missing)
            # The control: with the header on the include path the same unit is censused.
            header = pathlib.Path(folder, 'include', 'census_test', 'present.h')
            header.parent.mkdir(parents=True)
            header.write_text('#pragma once\nconstexpr int present = 1;\n', encoding='utf-8')
            found = self.run_unit(folder, text, clang, [os.path.join(folder, 'include')])
            self.assertTrue(census.censused(found), found)


class MacosConsumerTests(unittest.TestCase):
    """The macOS API tree is censused with its consumers' flags, read from the toolchain file."""

    def test_the_flags_come_from_the_toolchain_file(self):
        root = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', '..'))
        if not os.path.isfile(os.path.join(root, census.MACOS_TOOLCHAIN)):
            self.skipTest('no macOS toolchain file in this checkout')
        tree, flags = census.macos_consumer(root, '/resource')
        self.assertEqual(tree, 'src/hosted/macos/api')
        self.assertIn('-nostdinc', flags)
        directories = [flags[index + 1] for index, flag in enumerate(flags[:-1]) if flag == '-isystem']
        self.assertEqual(directories[:1], ['/resource/include'])
        self.assertIn(os.path.join(root, tree, 'include'), directories)
        self.assertEqual(flags[flags.index('-target') + 1], 'arm64-apple-macos14.0')
        self.assertNotIn('${', ' '.join(flags))
        with tempfile.TemporaryDirectory() as folder:
            self.assertIsNone(census.macos_consumer(folder, '/resource'))


# A stand-in for clang that records how it was called: answers
# -print-resource-dir, and otherwise prints a minimal AST and the given stderr.
RECORDING_STUB = """#!/usr/bin/env python3
import json, sys
with open(%r, 'a', encoding='utf-8') as log:
    log.write(json.dumps(sys.argv) + '\\n')
if '-print-resource-dir' in sys.argv:
    print('/resource')
    sys.exit(0)
sys.stdout.write('{"kind": "TranslationUnitDecl", "inner": []}')
sys.stderr.write(%r)
sys.exit(%d)
"""


def recording_stub(folder: str, stderr: str = '', status: int = 0) -> tuple:
    path = os.path.join(folder, 'clang-recording')
    log = os.path.join(folder, 'calls.jsonl')
    with open(path, 'w', encoding='utf-8') as handle:
        handle.write(RECORDING_STUB % (log, stderr, status))
    os.chmod(path, os.stat(path).st_mode | stat.S_IEXEC)
    return path, log


class FirstErrorTests(unittest.TestCase):
    """A row that is not censused says why: its first fatal error (else its first error), as
    file:line: message, on its summary line and in the log; a censused row prints nothing."""

    def test_a_failing_row_names_its_first_fatal_error(self):
        census.SOURCE_KEY[0] = 'stxlib'
        text = '#line 1 "stxlib/src/a.hpp"\n#include <c.h>\nint a;\n'
        stderr = ('x/row.unit.cpp:3:1: warning: unused\n'
                  '/elsewhere/include/b.h:3:10: error: unknown type name\n'
                  "x/row.unit.cpp:2:10: fatal error: 'c.h' file not found\n1 error generated.\n")
        with tempfile.TemporaryDirectory() as folder:
            clang, _ = recording_stub(folder, stderr, 1)
            arguments = argparse.Namespace(out=folder, clang=clang, fail_on_error=True)
            result = census.census_unit('row', text, [], {}, folder, arguments)
            result['file'] = 'src/a.hpp'
            self.assertEqual(result['first_error'], "src/a.hpp:1: fatal error: 'c.h' file not found")
            self.assertIn("  error: src/a.hpp:1: fatal error: 'c.h' file not found", census.summary_line(result))
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):
                self.assertEqual(census.finish([result], arguments), 1)
            self.assertIn("not censused: src/a.hpp: src/a.hpp:1: fatal error: 'c.h' file not found",
                          printed.getvalue())
            # Without a fatal error the first plain error is named.
            clang, _ = recording_stub(folder, '/elsewhere/include/b.h:3:10: error: unknown type name\n', 1)
            plain = census.census_unit('row', text, [], {}, folder, argparse.Namespace(out=folder, clang=clang))
            self.assertEqual(plain['first_error'], '/elsewhere/include/b.h:3: error: unknown type name')
            # The control: a censused row has no first error and finish prints nothing.
            clang, _ = recording_stub(folder, 'x/row.unit.cpp:3:1: warning: unused\n', 0)
            clean = census.census_unit('row', text, [], {}, folder, argparse.Namespace(out=folder, clang=clang))
            self.assertEqual(clean['first_error'], '')
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):
                self.assertEqual(census.finish([], arguments), 0)
            self.assertEqual(printed.getvalue(), '')


class BuildFlagsTests(unittest.TestCase):
    """Each unit is compiled as the configured build that compiles it: a source with its compile
    database entry's flags, a header with the flags of an entry that reaches it (its own .cpp's
    first), an Emscripten entry with its em++; a unit no configured build compiles is an error."""

    def tree(self, folder: str) -> tuple:
        root = pathlib.Path(folder, 'tree')
        files = {'src/a.cpp': '#include "a.hpp"\nint a() { return A; }\n', 'src/a.hpp': '#define A 1\n',
                 'src/x.cpp': '#include "a.hpp"\n#include "shared.hpp"\n', 'src/shared.hpp': 'int shared;\n',
                 'src/b.hpp': 'int b;\n', 'src/c.cpp': 'int c() { return 0; }\n'}
        for relative, text in files.items():
            (root / relative).parent.mkdir(parents=True, exist_ok=True)
            (root / relative).write_text(text, encoding='utf-8')

        def entry(name: str, compiler: str = '/usr/bin/clang++-23') -> dict:
            return {'directory': str(root), 'file': f'src/{name}',
                    'arguments': [compiler, '-DFROM_BUILD=1', '-I', str(root / 'generated'), '-Werror', '-MD', '-MF',
                                  f'{name}.d', '-o', f'{name}.o', '-c', f'src/{name}']}
        database = pathlib.Path(folder, 'compile_commands.json')
        database.write_text(json.dumps([entry('x.cpp'), entry('a.cpp')]), encoding='utf-8')
        reached = {str(root / 'src/a.cpp'): {str(root / 'src/a.hpp')},
                   str(root / 'src/x.cpp'): {str(root / 'src/a.hpp'), str(root / 'src/shared.hpp')}}
        reached = {os.path.realpath(key): {os.path.realpath(path) for path in paths} for key, paths in reached.items()}
        return root, database, lambda entry, clang: reached.get(entry.file, set())

    def test_the_plan_and_the_flags(self):
        with tempfile.TemporaryDirectory() as folder:
            root, database, reach = self.tree(folder)
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):  # the report of the absent one stays in the test
                databases = census.load_databases([f'linux-x64={database}', f'missing={folder}/absent.json'])
            self.assertEqual([label for label, _ in databases], ['linux-x64'])
            self.assertIn('absent.json (missing): that build was not configured', printed.getvalue())
            plan = census.BuildPlan(databases, 'clang++-23', reach)
            real = lambda name: os.path.realpath(root / name)  # noqa: E731
            source, why = plan.entry_for(root / 'src/a.cpp')
            self.assertIsNone(why)
            flags = source.flags(real('src/a.cpp'))
            self.assertEqual(flags[:2], ['-iquote', os.path.dirname(real('src/a.cpp'))])
            self.assertIn('-DFROM_BUILD=1', flags)
            self.assertIn(str(root / 'generated'), flags)
            for gone in ('-Werror', '-MD', '-MF', 'a.cpp.d', '-o', 'a.cpp.o', '-c', 'src/a.cpp', '/usr/bin/clang++-23'):
                self.assertNotIn(gone, flags)
            self.assertEqual(plan.entry_for(root / 'src/a.hpp')[0].file, real('src/a.cpp'))  # its own .cpp first
            self.assertEqual(plan.entry_for(root / 'src/shared.hpp')[0].file, real('src/x.cpp'))
            self.assertEqual(plan.entry_for(root / 'src/c.cpp'),
                             (None, 'no configured build compiles it (configured: linux-x64)'))
            self.assertEqual(plan.entry_for(root / 'src/b.hpp'),
                             (None, 'no configured build compiles a source that includes it (configured: linux-x64)'))
            # A header no source reaches is compiled by itself with an entry whose include path holds
            # it (a public header only a test's add_test command compiles); the control: b.hpp is
            # under src/, which no entry's include path names.
            (root / 'generated').mkdir(exist_ok=True)
            (root / 'generated/only_tests.hpp').write_text('int t;\n', encoding='utf-8')
            self.assertEqual(plan.alone_entry(root / 'generated/only_tests.hpp').label, 'linux-x64')
            self.assertIsNone(plan.alone_entry(root / 'src/b.hpp'))
            # A settings variant's database adds only the files its build's own lacks.
            variant = pathlib.Path(folder, 'variant.json')
            variant.write_text(json.dumps([{'directory': str(root), 'file': 'src/a.cpp', 'arguments':
                                            ['clang++', '-DVARIANT=1', '-c', 'src/a.cpp']},
                                           {'directory': str(root), 'file': 'src/c.cpp', 'arguments':
                                            ['clang++', '-DVARIANT=1', '-c', 'src/c.cpp']}]), encoding='utf-8')
            both = census.BuildPlan(census.load_databases([f'linux-x64={database}', f'linux-x64+settings1={variant}']),
                                    'clang++-23', reach, variants={'linux-x64+settings1'})
            self.assertEqual(both.entry_for(root / 'src/c.cpp')[0].label, 'linux-x64+settings1')
            self.assertEqual(both.entry_for(root / 'src/a.cpp')[0].label, 'linux-x64')
            self.assertEqual(both.labels, ['linux-x64'])
            web = census.Entry('web', {'directory': str(root), 'file': 'src/c.cpp',
                                       'arguments': ['/emsdk/upstream/emscripten/em++', '-c', 'src/c.cpp']})
            self.assertEqual(web.compiler('clang++-23'), '/emsdk/upstream/emscripten/em++')
            self.assertEqual(source.compiler('clang++-23'), 'clang++-23')

    def census(self, folder: str, root: pathlib.Path, commands) -> tuple:
        clang, log = recording_stub(folder)
        if os.path.exists(log):
            os.remove(log)
        arguments = argparse.Namespace(out=os.path.join(folder, 'out'), clang=clang, exclude='', define=[],
                                       compile_commands=commands)
        sources = argparse.Namespace(root=lambda key: str(root))
        results = {result['file']: result for result in census.census_tree(sources, arguments)}
        with open(log, encoding='utf-8') as handle:
            calls = [json.loads(line) for line in handle]
        return results, calls

    def test_the_tree_census_compiles_each_unit_as_its_build(self):
        census.SOURCE_KEY[0] = 'stxlib'
        with tempfile.TemporaryDirectory() as folder:
            root, database, reach = self.tree(folder)
            saved = census.dependencies
            census.dependencies = reach
            try:
                results, calls = self.census(folder, root, [f'linux-x64={database}'])
            finally:
                census.dependencies = saved
            unit_calls = {call[-1]: call for call in calls if call[-1].endswith('.unit.cpp')}
            a_call = unit_calls[os.path.join(folder, 'out', 'census', 'src__a.cpp.unit.cpp')]
            self.assertIn('-DFROM_BUILD=1', a_call)
            self.assertNotIn('-Werror', a_call)
            self.assertEqual(results['src/a.cpp']['build'], 'linux-x64')
            self.assertTrue(census.censused(results['src/a.hpp']))
            self.assertEqual(results['src/c.cpp']['error'], 'no configured build compiles it (configured: linux-x64)')
            self.assertFalse(census.censused(results['src/b.hpp']))
            # The control: with no compile database every unit is compiled with -I include -I src.
            results, calls = self.census(folder, root, None)
            self.assertTrue(census.censused(results['src/c.cpp']), results['src/c.cpp'])
            self.assertTrue(all('-DFROM_BUILD=1' not in call for call in calls))

    @unittest.skipUnless(os.environ.get('STXLIB_CENSUS_CLANG') or shutil.which('clang++-23'),
                         'needs the census clang (clang++-23, or STXLIB_CENSUS_CLANG)')
    def test_the_preprocessor_names_what_an_entry_reaches(self):
        clang = os.environ.get('STXLIB_CENSUS_CLANG') or shutil.which('clang++-23')
        with tempfile.TemporaryDirectory() as folder:
            root, database, _ = self.tree(folder)
            (root / 'src/x.cpp').write_text('#if defined(NEVER)\n#include "b.hpp"\n#endif\n#include "shared.hpp"\n',
                                            encoding='utf-8')
            plan = census.BuildPlan(census.load_databases([f'linux-x64={database}']), clang)
            self.assertEqual(plan.entry_for(root / 'src/shared.hpp')[0].file, os.path.realpath(root / 'src/x.cpp'))
            # The control: a header behind a false condition is not reached.
            self.assertIsNone(plan.entry_for(root / 'src/b.hpp')[0])
            # A tree directory added as a system one (STXlib's math.h, SYSTEM BEFORE) is reached too.
            (root / 'system').mkdir()
            (root / 'system/sys_math.h').write_text('int m;\n', encoding='utf-8')
            (root / 'src/x.cpp').write_text('#include <sys_math.h>\n', encoding='utf-8')
            entries = json.loads(database.read_text(encoding='utf-8'))
            for item in entries:
                item['arguments'][1:1] = ['-isystem', str(root / 'system')]
            database.write_text(json.dumps(entries), encoding='utf-8')
            plan = census.BuildPlan(census.load_databases([f'linux-x64={database}']), clang)
            self.assertEqual(plan.entry_for(root / 'system/sys_math.h')[0].file, os.path.realpath(root / 'src/x.cpp'))


# A stand-in for clang that fails one unit: answers -print-resource-dir, prints a minimal AST, and
# reports a fatal error for a unit whose name holds 'broken'.
FAILING_STUB = """#!/usr/bin/env python3
import sys
if '-print-resource-dir' in sys.argv:
    print('/resource')
    sys.exit(0)
sys.stdout.write('{"kind": "TranslationUnitDecl", "inner": []}')
if 'broken' in sys.argv[-1]:
    sys.stderr.write(sys.argv[-1] + ':2:10: fatal error: \\'missing.h\\' file not found\\n')
    sys.exit(1)
"""


class NotConfigurableTests(unittest.TestCase):
    """A file only builds this host cannot configure compile is listed as not configurable here,
    with the missing input, and does not fail; decided from the configure results and CMake's text.
    A file of a configured build that fails, one no build compiles though its target is configured,
    and one CMake names nowhere still fail."""

    CMAKE = """set(FREEBSD_SOURCES src/hosted/freebsd/x.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")  # FreeBSD's own
    list(APPEND sources ${FREEBSD_SOURCES})
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND sources src/a.cpp src/broken_linux.cpp src/missing_linux.cpp)
endif()
if(STXLIB_ODD)
    if(NOT WIN32 OR NOT CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        message(FATAL_ERROR "for the MSVC target only")
    endif()
    add_subdirectory(src/win)
endif()
check_cxx_compiler_flag(-fstx-trace HAVE_TRACE)
if(HAVE_TRACE)
    list(APPEND sources src/traced.cpp)
endif()
set(odd_dir "${CMAKE_CURRENT_SOURCE_DIR}/src/one")
set(odd_dir "${CMAKE_CURRENT_SOURCE_DIR}/src/two")
list(APPEND sources "${odd_dir}/twice.cpp")
"""

    def tree(self, folder: str) -> pathlib.Path:
        root = pathlib.Path(folder, 'tree')
        files = {'CMakeLists.txt': self.CMAKE,
                 'src/win/CMakeLists.txt': ('add_library(w STATIC w.cpp)\nget_filename_component(shared_dir '
                                            '"${CMAKE_CURRENT_SOURCE_DIR}/../shared" ABSOLUTE)\n'
                                            'target_sources(w PRIVATE "${shared_dir}/w_shared.cpp")\n'
                                            'target_sources(w PRIVATE "${shared_dir}/w_${W_ARCH}.cpp")\n'
                                            'target_sources(w PRIVATE "${nowhere_dir}/z_${W_ARCH}.cpp")\n'),
                 'src/shared/w_x64.cpp': 'int wx;\n', 'src/shared/w_arm64.cpp': 'int wa;\n',
                 'src/win/z_x64.cpp': 'int z;\n',
                 'src/shared/w_shared.cpp': 'int ws;\n', 'src/traced.cpp': 'int tr;\n', 'src/one/twice.cpp': 'int o;\n',
                 'src/two/twice.cpp': 'int t;\n',
                 'src/win/w.cpp': 'int w;\n', 'src/hosted/freebsd/x.cpp': '#include "x.hpp"\nint x;\n',
                 'src/hosted/freebsd/x.hpp': 'int y;\n', 'src/a.cpp': 'int a;\n', 'src/broken_linux.cpp': 'int b;\n',
                 'src/missing_linux.cpp': 'int m;\n', 'src/dead.cpp': 'int d;\n'}
        for relative, text in files.items():
            (root / relative).parent.mkdir(parents=True, exist_ok=True)
            (root / relative).write_text(text, encoding='utf-8')
        database = pathlib.Path(folder, 'linux', 'compile_commands.json')
        database.parent.mkdir()
        database.write_text(json.dumps([{'directory': str(root), 'file': f'src/{name}',
                                         'arguments': ['clang++', '-c', f'src/{name}']}
                                        for name in ('a.cpp', 'broken_linux.cpp')]), encoding='utf-8')
        builds = [{'label': 'linux-x64', 'selects': ['linux'], 'configured': True, 'database': str(database)},
                  {'label': 'freebsd-x64', 'selects': ['freebsd'], 'configured': False, 'database': None,
                   'reason': 'toolchain file template_harness/harness/cmake/llvm-freebsd-x64.cmake does not exist'},
                  {'label': 'windows-x64-msvc-own', 'selects': ['windows', 'WIN32', 'MSVC'], 'configured': False,
                   'database': None, 'reason': 'GUI_FORMS_OWN_RUNTIME_SOURCE is not set (the own runtime)'}]
        pathlib.Path(folder, 'builds.json').write_text(json.dumps(builds), encoding='utf-8')
        return root

    def census(self, folder: str, root: pathlib.Path) -> dict:
        census.SOURCE_KEY[0] = 'stxlib'
        clang = os.path.join(folder, 'clang-failing')
        with open(clang, 'w', encoding='utf-8') as handle:
            handle.write(FAILING_STUB)
        os.chmod(clang, os.stat(clang).st_mode | stat.S_IEXEC)
        arguments = argparse.Namespace(out=os.path.join(folder, 'out'), clang=clang, exclude='', define=[],
                                       compile_commands=None, builds=os.path.join(folder, 'builds.json'),
                                       fail_on_error=True)
        sources = argparse.Namespace(root=lambda key: str(root))
        saved = census.dependencies
        census.dependencies = lambda entry, clang: set()
        try:
            results = {result['file']: result for result in census.census_tree(sources, arguments)}
        finally:
            census.dependencies = saved
        return results, arguments

    def test_unconfigurable_files_are_reported_and_configurable_failures_fail(self):
        with tempfile.TemporaryDirectory() as folder:
            root = self.tree(folder)
            results, arguments = self.census(folder, root)
            for name, build, words in (('src/hosted/freebsd/x.cpp', 'freebsd-x64', 'llvm-freebsd-x64.cmake'),
                                       ('src/hosted/freebsd/x.hpp', 'freebsd-x64', 'llvm-freebsd-x64.cmake'),
                                       ('src/win/w.cpp', 'windows-x64-msvc-own', 'GUI_FORMS_OWN_RUNTIME_SOURCE'),
                                       # Named through a variable its file sets to one path.
                                       ('src/shared/w_shared.cpp', 'windows-x64-msvc-own',
                                        'GUI_FORMS_OWN_RUNTIME_SOURCE'),
                                       # A file name with a variable no file sets: each file it matches.
                                       ('src/shared/w_x64.cpp', 'windows-x64-msvc-own', 'GUI_FORMS_OWN_RUNTIME_SOURCE'),
                                       ('src/shared/w_arm64.cpp', 'windows-x64-msvc-own',
                                        'GUI_FORMS_OWN_RUNTIME_SOURCE')):
                self.assertEqual(results[name].get('builds'), [build], results[name])
                self.assertIn(words, results[name]['not_configurable'])
                self.assertIn('not configurable here: ', census.summary_line(results[name]))
            self.assertTrue(census.censused(results['src/a.cpp']))
            # The negative controls: a configured build's file that fails, one its configured target
            # names but no database compiles, and one CMake names nowhere all fail.
            self.assertFalse(census.censused(results['src/broken_linux.cpp']))
            self.assertNotIn('not_configurable', results['src/broken_linux.cpp'])
            self.assertIn('no configured build compiles it', results['src/missing_linux.cpp']['error'])
            self.assertIn('no configured build compiles it', results['src/dead.cpp']['error'])
            # Why: where CMake names it and under what, a check's own words included; or nothing.
            self.assertIn('no CMake file names it', results['src/dead.cpp']['error'])
            self.assertIn('named at CMakeLists.txt:5 under CMAKE_SYSTEM_NAME STREQUAL "Linux"',
                          results['src/missing_linux.cpp']['error'])
            self.assertIn('HAVE_TRACE: check_cxx_compiler_flag(-fstx-trace)', results['src/traced.cpp']['error'])
            # The control: a variable set to two paths names no file, and both stay unexplained.
            for name in ('src/one/twice.cpp', 'src/two/twice.cpp', 'src/win/z_x64.cpp'):
                self.assertIn('no CMake file names it', results[name]['error'])
            unconfigurable = [result for result in results.values() if 'not_configurable' in result]
            failed = [result for result in results.values()
                      if not census.censused(result) and 'not_configurable' not in result]
            self.assertEqual(sorted(result['file'] for result in failed),
                             ['src/broken_linux.cpp', 'src/dead.cpp', 'src/missing_linux.cpp', 'src/one/twice.cpp',
                              'src/traced.cpp', 'src/two/twice.cpp', 'src/win/z_x64.cpp'])
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):
                self.assertEqual(census.finish(failed, arguments, unconfigurable), 1)
                # Only unconfigurable rows: reported, and the job passes.
                self.assertEqual(census.finish([], arguments, unconfigurable), 0)
            self.assertIn('not configurable here: src/win/w.cpp: windows-x64-msvc-own: GUI_FORMS_OWN_RUNTIME_SOURCE '
                          'is not set', printed.getvalue())
            self.assertIn('not configurable here (6): ', printed.getvalue())
            # The class comes from the configure results: with the FreeBSD build configured (its
            # database compiles nothing), its file is an error again.
            builds = json.loads(pathlib.Path(folder, 'builds.json').read_text(encoding='utf-8'))
            builds[1].update(configured=True, database=builds[0]['database'])
            pathlib.Path(folder, 'builds.json').write_text(json.dumps(builds), encoding='utf-8')
            results, _ = self.census(folder, root)
            self.assertIn('no configured build compiles it', results['src/hosted/freebsd/x.cpp']['error'])

    def test_configure_records_why_a_build_did_not_configure(self):
        import census_builds
        spec = {'builds': [
            {'label': 'needs-input', 'selects': ['macos'], 'requires': ['STXMAC_RUNTIMES_PREFIX'],
             'requires_why': {'STXMAC_RUNTIMES_PREFIX': 'the macOS runtimes'}},
            {'label': 'needs-toolchain', 'selects': ['haiku'], 'toolchain': 'harness/llvm-haiku-x64.cmake'},
            {'label': 'fails', 'selects': ['web']},
            {'label': 'works', 'selects': ['linux']}]}
        with tempfile.TemporaryDirectory() as folder:
            def run(command, **_):
                directory = command[command.index('-B') + 1]
                if directory.endswith('fails'):
                    return subprocess.CompletedProcess(command, 1, 'CMake Error at CMakeLists.txt:3 (message):\n'
                                                       '  no emsdk here\n', '')
                os.makedirs(directory, exist_ok=True)
                pathlib.Path(directory, 'compile_commands.json').write_text('[]', encoding='utf-8')
                return subprocess.CompletedProcess(command, 0, '', '')
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):
                results = census_builds.configure(spec, os.path.join(folder, 'out'), folder, {}, run)
            by = {result['label']: result for result in results}
            self.assertEqual(by['needs-input']['reason'], 'STXMAC_RUNTIMES_PREFIX is not set (the macOS runtimes)')
            self.assertEqual(by['needs-toolchain']['reason'], 'toolchain file harness/llvm-haiku-x64.cmake does not exist')
            self.assertIn('CMake Error at CMakeLists.txt:3 (message): no emsdk here', by['fails']['reason'])
            self.assertTrue(by['works']['configured'])
            self.assertFalse(any(by[label]['configured'] for label in ('needs-input', 'needs-toolchain', 'fails')))
            written = json.loads(pathlib.Path(folder, 'out', 'builds.json').read_text(encoding='utf-8'))
            self.assertEqual(written, results)

    SETTINGS = """option(WITH_FEATURE "a feature's sources" OFF)
option(WITH_BROKEN "a setting that refuses this target" OFF)
option(WITH_FLAGS "flags only" OFF)
set(BACKEND native CACHE STRING "the backend")
set_property(CACHE BACKEND PROPERTY STRINGS native host other also_host)
set(sources src/a.cpp)
if(WITH_FEATURE)
    list(APPEND sources src/feature.cpp)
endif()
if(WITH_BROKEN)
    message(FATAL_ERROR "not for this target")
    list(APPEND sources src/broken.cpp)
endif()
if(WITH_FLAGS)
    add_compile_options(-DFLAGS)
endif()
if(BACKEND STREQUAL "host" OR BACKEND STREQUAL "also_host")
    list(APPEND sources src/host.cpp)
elseif(BACKEND STREQUAL "other")
    list(APPEND sources src/other.cpp)
else()
    list(APPEND sources src/native.cpp)
endif()
check_include_file_cxx("linux/fb.h" HAVE_FB)
check_include_file_cxx("sound/x.h" HAVE_SND)
if(HAVE_FB)
    list(APPEND sources src/fb.cpp)
else()
    list(APPEND sources src/fallback.cpp)
endif()
if(HAVE_SND)
    list(APPEND sources src/snd.cpp)
endif()
add_library(a ${sources})
"""

    def test_each_setting_that_selects_a_source_gets_a_configure(self):
        # The class: sources behind an option() or a cache entry's value that no configured build
        # takes (the exception and trace runtimes, wasmfs, the host allocator), read from CMake.
        import census_builds
        with tempfile.TemporaryDirectory() as folder:
            root = pathlib.Path(folder, 'tree')
            for relative in ('src/a.cpp', 'src/feature.cpp', 'src/broken.cpp', 'src/host.cpp', 'src/other.cpp',
                             'src/native.cpp', 'src/fb.cpp', 'src/fallback.cpp', 'src/snd.cpp'):
                (root / relative).parent.mkdir(parents=True, exist_ok=True)
                (root / relative).write_text('int x;\n', encoding='utf-8')
            (root / 'CMakeLists.txt').write_text(self.SETTINGS, encoding='utf-8')
            commands = []

            def run(command, **_):
                commands.append(command)
                given = dict(argument[2:].split('=', 1) for argument in command if argument.startswith('-D'))
                if given.get('WITH_BROKEN') == 'ON':
                    return subprocess.CompletedProcess(command, 1, 'CMake Error at CMakeLists.txt:11 (message):\n'
                                                       '  not for this target\n', '')
                backend = given.get('BACKEND', 'native')
                names = ['a.cpp', {'host': 'host.cpp', 'also_host': 'host.cpp', 'other': 'other.cpp'}.get(backend,
                                                                                                         'native.cpp')]
                if given.get('WITH_FEATURE') == 'ON':
                    names.append('feature.cpp')
                # This host has linux/fb.h and not sound/x.h; a -D of the check's variable stands.
                names.append('fb.cpp' if given.get('HAVE_FB', '1') == '1' else 'fallback.cpp')
                if given.get('HAVE_SND', '') not in ('', 'OFF'):
                    names.append('snd.cpp')
                directory = command[command.index('-B') + 1]
                os.makedirs(directory, exist_ok=True)
                pathlib.Path(directory, 'compile_commands.json').write_text(json.dumps(
                    [{'directory': str(root), 'file': f'src/{name}', 'arguments': ['clang++', '-c', f'src/{name}']}
                     for name in names]), encoding='utf-8')
                pathlib.Path(directory, 'CMakeCache.txt').write_text(
                    f'BACKEND:STRING={backend}\nWITH_FEATURE:BOOL={given.get("WITH_FEATURE", "OFF")}\n'
                    f'WITH_BROKEN:BOOL=OFF\nWITH_FLAGS:BOOL=OFF\nHAVE_FB:INTERNAL={given.get("HAVE_FB", "1")}\n'
                    f'HAVE_SND:INTERNAL=\n', encoding='utf-8')
                return subprocess.CompletedProcess(command, 0, '', '')
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):
                results = census_builds.configure({'builds': [{'label': 'linux-x64', 'selects': ['linux']}]},
                                                  os.path.join(folder, 'out'), str(root), {}, run)
            compiled = set()
            for result in results:
                if result['configured']:
                    compiled |= {os.path.basename(path) for path in census_builds.database_files(result['database'])}
            # Every source a setting selects is in some configured database but the refused one, whose
            # variant was split until the refusing setting stood alone.
            # The header check forced false compiles the fallback a host without the header builds.
            self.assertEqual(compiled, {'a.cpp', 'native.cpp', 'feature.cpp', 'host.cpp', 'other.cpp', 'fb.cpp',
                                        'fallback.cpp'})
            failed = [result for result in results if not result['configured']]
            self.assertTrue(failed and all(result['variant_of'] == 'linux-x64' for result in failed))
            self.assertIn({'WITH_BROKEN': 'ON'}, [result['settings'] for result in failed])
            given = [dict(argument[2:].split('=', 1) for argument in command if argument.startswith('-D'))
                     for command in commands]
            # The controls: a setting that selects no source (WITH_FLAGS), the build's own value
            # (native), and a second value selecting the same files (also_host) get no configure.
            self.assertFalse(any('WITH_FLAGS' in item for item in given))
            self.assertIn('OFF', [item.get('HAVE_FB') for item in given])
            # A check is never forced true: the host lacks sound/x.h, so snd.cpp is not compiled.
            self.assertFalse(any('HAVE_SND' in item for item in given))
            backends = sorted({item['BACKEND'] for item in given if 'BACKEND' in item})
            self.assertNotIn('native', backends)
            self.assertEqual(len(backends), 2, backends)  # host or also_host (one of the two), and other
            self.assertIn('other', backends)
            # The census reads a variant's database for the files the build's own lacks, and a
            # variant that did not configure makes nothing "not configurable here".
            classifier = census_builds.Classifier(str(root), results, [], census_builds.CMakeText(
                str(root), [str(root / 'CMakeLists.txt')]))
            self.assertEqual([build['label'] for build in classifier.failed], [])

    def test_the_windows_startup_is_configured_as_its_own_project(self):
        # windows_msvc_startup is built by src/hosted/windows/own_runtime in the toolchain's
        # bootstrap: configured from that directory with the inputs it names; the control, without
        # libc++ for the target, is not configured and says so.
        import census_builds
        spec = json.loads(pathlib.Path(os.path.dirname(os.path.abspath(__file__)), 'census_builds.json').read_text(
            encoding='utf-8'))
        windows = [build for build in spec['builds'] if 'MSVC' in build['selects']]
        self.assertEqual(len(windows), 1)
        root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
        with tempfile.TemporaryDirectory() as folder:
            commands = []

            def run(command, **_):
                commands.append(command)
                directory = command[command.index('-B') + 1]
                os.makedirs(directory, exist_ok=True)
                pathlib.Path(directory, 'compile_commands.json').write_text('[]', encoding='utf-8')
                return subprocess.CompletedProcess(command, 0, '', '')
            given = {'GUI_FORMS_OWN_RUNTIME_SOURCE': root, 'STXLIB_LLVM_LIBC_SOURCE': '/llvm/libc',
                     'GUI_FORMS_LIBCXX_PREFIX': '/libcxx/windows'}
            with contextlib.redirect_stdout(io.StringIO()):
                configured = census_builds.configure({'builds': windows}, os.path.join(folder, 'a'), root, given, run)
                without = dict(given)
                del without['GUI_FORMS_LIBCXX_PREFIX']
                missing = census_builds.configure({'builds': windows}, os.path.join(folder, 'b'), root, without, run)
            self.assertTrue(configured[0]['configured'])
            command = commands[0]
            self.assertEqual(command[command.index('-S') + 1], os.path.join(root, 'src/hosted/windows/own_runtime'))
            self.assertIn('-DGUI_FORMS_OWN_RUNTIME_SOURCE=' + root, command)
            self.assertIn('-DGUI_FORMS_LIBCXX_PREFIX=/libcxx/windows', command)
            self.assertTrue(os.path.isfile(os.path.join(root, 'src/hosted/windows/own_runtime/CMakeLists.txt')))
            self.assertEqual(len([c for c in commands if '+settings' not in c[c.index('-B') + 1]]), 1)
            self.assertFalse(missing[0]['configured'])
            self.assertIn('GUI_FORMS_LIBCXX_PREFIX is not set (libc++ for the MSVC target', missing[0]['reason'])

    def test_the_aarch64_only_files_have_a_linux_arm64_cross_configure(self):
        # The outline-atomics helpers are compiled only where CMAKE_SYSTEM_PROCESSOR is aarch64: a
        # cross configure against the aarch64-linux-gnu C library the environment names. The
        # control: without it the build says what it needs and configures nothing.
        import census_builds
        spec = json.loads(pathlib.Path(os.path.dirname(os.path.abspath(__file__)), 'census_builds.json').read_text(
            encoding='utf-8'))
        arm64 = [dict(build, variants=False) for build in spec['builds'] if 'aarch64' in build['selects']]
        self.assertEqual([build['label'] for build in arm64], ['linux-arm64'])
        root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
        with tempfile.TemporaryDirectory() as folder:
            commands = []

            def run(command, **_):
                commands.append(command)
                directory = command[command.index('-B') + 1]
                os.makedirs(directory, exist_ok=True)
                pathlib.Path(directory, 'compile_commands.json').write_text('[]', encoding='utf-8')
                return subprocess.CompletedProcess(command, 0, '', '')
            with contextlib.redirect_stdout(io.StringIO()):
                given = census_builds.configure({'builds': arm64}, os.path.join(folder, 'a'), root,
                                                {'STXLIB_LINUX_ARM64_CROSS': '/usr/aarch64-linux-gnu'}, run)
                missing = census_builds.configure({'builds': arm64}, os.path.join(folder, 'b'), root, {}, run)
        self.assertTrue(given[0]['configured'])
        for argument in ('-DCMAKE_SYSTEM_PROCESSOR=aarch64', '-DCMAKE_CXX_COMPILER_TARGET=aarch64-linux-gnu',
                         '-DCMAKE_FIND_ROOT_PATH=/usr/aarch64-linux-gnu', '-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY'):
            self.assertIn(argument, commands[0])
        self.assertEqual(len(commands), 1)
        self.assertFalse(missing[0]['configured'])
        self.assertIn('STXLIB_LINUX_ARM64_CROSS is not set', missing[0]['reason'])
        self.assertIn('libc6-dev-arm64-cross', missing[0]['reason'])
        # The condition CMake writes around the helpers selects this build by its words.
        cmake = census_builds.CMakeText(root, census_builds.cmake_files(root))
        helpers = os.path.join(root, 'src/hosted/elf/outline_atomics_aarch64.cpp')
        self.assertTrue(any(census_builds.Classifier.selects(arm64[0], words) for words in cmake.contexts(helpers)))

    def test_the_trace_runtime_needs_a_compiler_its_configure_finds_with_the_pass(self):
        # The trace runtime is compiled where check_cxx_compiler_flag(-fstx-trace) passes: a build
        # that counts as configured only when its own configure found that, never by compiler name.
        import census_builds
        spec = json.loads(pathlib.Path(os.path.dirname(os.path.abspath(__file__)), 'census_builds.json').read_text(
            encoding='utf-8'))
        traced = [build for build in spec['builds'] if build.get('requires_cache')]
        self.assertEqual([build['label'] for build in traced], ['linux-x64-traced'])
        root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
        results = {}
        with tempfile.TemporaryDirectory() as folder:
            for found in ('', '1'):
                def run(command, found=found, **_):
                    directory = command[command.index('-B') + 1]
                    os.makedirs(directory, exist_ok=True)
                    pathlib.Path(directory, 'compile_commands.json').write_text('[]', encoding='utf-8')
                    pathlib.Path(directory, 'CMakeCache.txt').write_text(
                        f'STXLIB_COMPILER_TRACES:INTERNAL={found}\n', encoding='utf-8')
                    return subprocess.CompletedProcess(command, 0, '', '')
                with contextlib.redirect_stdout(io.StringIO()):
                    results[found] = census_builds.configure({'builds': traced}, os.path.join(folder, found or 'no'),
                                                             root, {}, run)
        # The stock compiler: not configured, and the reason names the patched one.
        self.assertFalse(results[''][0]['configured'])
        self.assertIn('STXLIB_COMPILER_TRACES is false in this configure', results[''][0]['reason'])
        self.assertIn('gf2', results[''][0]['reason'])
        self.assertEqual(len(results['']), 1)  # no settings variants
        # The control: a compiler with the pass configures it.
        self.assertTrue(results['1'][0]['configured'])
        # CMake's conditions around the engine select this build and not linux-x64.
        cmake = census_builds.CMakeText(root, census_builds.cmake_files(root))
        linux = next(build for build in spec['builds'] if build['label'] == 'linux-x64')
        for name in ('src/hosted/trace/engine.cpp', 'src/hosted/trace/modules.cpp', 'src/hosted/trace/module.cpp'):
            contexts = cmake.contexts(os.path.join(root, name))
            self.assertTrue(any(census_builds.Classifier.selects(traced[0], words) for words in contexts), name)
            self.assertFalse(any(census_builds.Classifier.selects(linux, words) for words in contexts), name)

    def test_every_backend_the_audio_stream_names_is_in_its_familys_build(self):
        # src/audio/stream.cpp makes each host's backend under its host macro; the file defining it
        # must be in that family's sources (audio_haiku.cpp was in none, so a Haiku link lacked it).
        import census_builds
        root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
        families = {'__HAIKU__': 'haiku', '__FreeBSD__': 'freebsd', '__APPLE__': 'macos', '__linux__': 'glibc',
                    '_WIN32': 'windows', '__EMSCRIPTEN__': 'emscripten'}
        stream = pathlib.Path(root, 'src/audio/stream.cpp').read_text(encoding='utf-8')
        made = {}
        for macro, body in re.findall(r'#if defined\((\w+)\)[^\n]*\n(.*?)#endif', stream, re.DOTALL):
            for function in re.findall(r'return (make_\w+_backend)\(\)', body):
                made[function] = families[macro]
        self.assertIn('make_haiku_backend', made)
        cmake = census_builds.CMakeText(root, census_builds.cmake_files(root))

        def named_for(function, family, text):
            definers = [path for path in pathlib.Path(root, 'src').rglob('*.cpp')
                        if re.search(r'\b%s\(\) noexcept \{' % function, path.read_text(encoding='utf-8',
                                                                                         errors='replace'))]
            return bool(definers) and all(any(family in {word.lower() for word in words}
                                              for words in text.contexts(str(path))) for path in definers)
        for function, family in sorted(made.items()):
            self.assertTrue(named_for(function, family, cmake), function)
        # The control: with the Haiku branch gone from the CMake text, its backend is named for no family.
        top = pathlib.Path(root, 'CMakeLists.txt').read_text(encoding='utf-8')
        cut = top.replace('    list(APPEND STXLIB_AUDIO_SOURCES src/hosted/haiku/audio_haiku.cpp)\n', '')
        self.assertNotEqual(cut, top)
        with tempfile.TemporaryDirectory() as folder:
            pathlib.Path(folder, 'CMakeLists.txt').write_text(cut, encoding='utf-8')
            without = census_builds.CMakeText(root, [os.path.join(folder, 'CMakeLists.txt')])
            without.root = os.path.realpath(root)
            self.assertFalse(named_for('make_haiku_backend', 'haiku', without))

    def test_freebsd_and_haiku_say_what_their_toolchains_need(self):
        # Their toolchain files are template_harness's (at the commit harness.lock pins); what a
        # host may lack is the sysroot, which the reason names with the triple. The control: with the
        # configure succeeding (a sysroot present) there is no reason.
        import census_builds
        spec = json.loads(pathlib.Path(os.path.dirname(os.path.abspath(__file__)), 'census_builds.json').read_text(
            encoding='utf-8'))
        builds = {build['label']: build for build in spec['builds']}
        expected = {'freebsd-x64': ('llvm-freebsd-x64.cmake', 'x86_64-unknown-freebsd15.2', 'HARNESS_FREEBSD_SYSROOT'),
                    'haiku-x64': ('llvm-haiku-x64.cmake', 'x86_64-unknown-haiku', 'HARNESS_HAIKU_SYSROOT')}
        for label, (toolchain, triple, sysroot) in expected.items():
            build = builds[label]
            self.assertEqual(build['toolchain'], 'template_harness/harness/cmake/' + toolchain)
            with tempfile.TemporaryDirectory() as folder:
                root = pathlib.Path(folder, 'root')
                (root / 'template_harness/harness/cmake').mkdir(parents=True)
                (root / build['toolchain']).write_text('# stand-in\n', encoding='utf-8')

                def failing(command, **_):
                    return subprocess.CompletedProcess(command, 1, 'CMake Error at llvm-target.cmake:70 (message):\n'
                                                       '  No sysroot\n', '')

                def working(command, **_):
                    directory = command[command.index('-B') + 1]
                    os.makedirs(directory, exist_ok=True)
                    pathlib.Path(directory, 'compile_commands.json').write_text('[]', encoding='utf-8')
                    return subprocess.CompletedProcess(command, 0, '', '')
                with contextlib.redirect_stdout(io.StringIO()):
                    failed = census_builds.configure({'builds': [build]}, os.path.join(folder, 'a'), str(root), {},
                                                     failing)[0]
                    absent = census_builds.configure({'builds': [build]}, os.path.join(folder, 'b'), folder, {},
                                                     working)[0]
                    configured = census_builds.configure({'builds': [build]}, os.path.join(folder, 'c'), str(root),
                                                         {}, working)[0]
                for reason in (failed['reason'], absent['reason']):
                    self.assertIn(triple, reason)
                    self.assertIn(sysroot, reason)
                self.assertIn('No sysroot', failed['reason'])
                self.assertIn('does not exist', absent['reason'])
                self.assertTrue(configured['configured'])
                self.assertEqual(configured['reason'], '')

    def test_a_builds_inputs_reach_its_configure(self):
        # The macOS build names STXMAC_RUNTIMES_PREFIX in its arguments: the value is the one the
        # configure is given, not this process's (the control: unset, the build is not configured).
        import census_builds
        spec = json.loads(pathlib.Path(os.path.dirname(os.path.abspath(__file__)), 'census_builds.json').read_text(
            encoding='utf-8'))
        macos = [build for build in spec['builds'] if build['label'] == 'macos-arm64']
        self.assertEqual(len(macos), 1)
        with tempfile.TemporaryDirectory() as folder:
            commands = []

            def run(command, **_):
                commands.append(command)
                directory = command[command.index('-B') + 1]
                os.makedirs(directory, exist_ok=True)
                pathlib.Path(directory, 'compile_commands.json').write_text('[]', encoding='utf-8')
                return subprocess.CompletedProcess(command, 0, '', '')
            root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
            with contextlib.redirect_stdout(io.StringIO()):
                given = census_builds.configure({'builds': macos}, os.path.join(folder, 'out'), root,
                                                {'STXMAC_RUNTIMES_PREFIX': '/runtimes/macos'}, run)
                missing = census_builds.configure({'builds': macos}, os.path.join(folder, 'out2'), root, {}, run)
            self.assertTrue(given[0]['configured'], given)
            self.assertIn('-DSTXMAC_RUNTIMES_PREFIX=/runtimes/macos', commands[0])
            self.assertTrue(any(argument.endswith('cmake/macos-from-linux.cmake') for argument in commands[0]))
            self.assertEqual(len([c for c in commands if '+settings' not in c[c.index('-B') + 1]]), 1)
            self.assertFalse(missing[0]['configured'])
            self.assertIn('STXMAC_RUNTIMES_PREFIX is not set', missing[0]['reason'])


if __name__ == '__main__':
    unittest.main()
