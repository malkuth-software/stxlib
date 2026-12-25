"""Tests of census.py's tree units (python3 -B -I proofs/b1/tools/test_census.py)."""

import os
import pathlib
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


if __name__ == '__main__':
    unittest.main()
