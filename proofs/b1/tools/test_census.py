"""Tests of census.py's tree units (python3 -B -I proofs/b1/tools/test_census.py)."""

import argparse
import os
import pathlib
import shutil
import stat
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


if __name__ == '__main__':
    unittest.main()
