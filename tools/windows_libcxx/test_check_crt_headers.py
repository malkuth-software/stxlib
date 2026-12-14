#!/usr/bin/env python3
"""Tests for check_crt_headers.py: its definition reader, its findings, and the shipped headers
and library.

  python3 -B tools/windows_libcxx/test_check_crt_headers.py
"""

import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

import check_crt_headers  # noqa: E402


class DefinitionTests(unittest.TestCase):
    def defined(self, text: str) -> dict:
        with tempfile.TemporaryDirectory() as folder:
            path = pathlib.Path(folder) / "part.cpp"
            path.write_text(text, encoding="utf-8")
            return check_crt_headers.defined([path])

    def test_functions_and_objects(self) -> None:
        text = ("int __cdecl abs(const int value) {\n    return value;\n}\n"
                "const fenv_t _Fenv1 = {{0, 0}};\n"
                "// int __cdecl commented(void) {}\n")
        self.assertEqual(set(self.defined(text)), {"abs", "_Fenv1"})

    def test_missing_twice_and_foreign(self) -> None:
        declarations = {"abs": "stdlib.h", "labs": "stdlib.h", "memcpy": "string.h"}
        definitions = {"abs": ["a.cpp", "b.cpp"], "memcpy": ["c.cpp"]}
        problems = check_crt_headers.findings(declarations, definitions)
        self.assertEqual(len(problems), 3)
        self.assertIn("defined in a.cpp, b.cpp", problems[0])
        self.assertIn("labs is declared", problems[1])
        self.assertIn("memcpy belongs to", problems[2])

    def test_shipped_library_defines_every_declaration(self) -> None:
        declarations = check_crt_headers.declared()
        definitions = check_crt_headers.defined(sorted(check_crt_headers.LIBRARY.glob("*.cpp")))
        self.assertGreater(len(declarations), 600)
        self.assertEqual(check_crt_headers.findings(declarations, definitions), [])


if __name__ == "__main__":
    unittest.main()
