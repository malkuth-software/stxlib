#!/usr/bin/env python3
"""Tests for check_crt_headers.py: the export list readers and the shipped list.

  python3 -B tools/windows_libcxx/test_check_crt_headers.py
"""

import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import check_crt_headers  # noqa: E402


class ReadExportsTests(unittest.TestCase):
    def read(self, text: str) -> set:
        with tempfile.TemporaryDirectory() as folder:
            path = pathlib.Path(folder) / "exports.txt"
            path.write_text(text, encoding="utf-8")
            return check_crt_headers.read_exports(path)

    def test_snapshot_form(self) -> None:
        names = self.read("# comment\n_Cbuild\nabs\n\n")
        self.assertEqual(names, {"_Cbuild", "abs"})

    def test_readobj_form(self) -> None:
        # llvm-readobj --coff-exports prints one block per export; only the Name lines count.
        text = ("File: ucrtbase.dll\nFormat: COFF-ARM64\nArch: aarch64\nAddressSize: 64bit\n"
                "Export {\n  Ordinal: 1\n  Name: _Cbuild\n  RVA: 0x1000\n}\n"
                "Export {\n  Ordinal: 2\n  Name: abs\n  RVA: 0x2000\n}\n")
        self.assertEqual(self.read(text), {"_Cbuild", "abs"})

    def test_shipped_list_matches_the_headers(self) -> None:
        exports = check_crt_headers.read_exports(check_crt_headers.EXPORTS)
        missing = [name for name in check_crt_headers.declared_imports() if name not in exports]
        self.assertEqual(missing, [])


if __name__ == "__main__":
    unittest.main()
