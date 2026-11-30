#!/usr/bin/env python3
"""Tests for cast_smells.py (the cast smell triggers, STXC B4 S1-S5): which
casts each smell finds and misses, and the baseline's new and stale
entries.

The same file is GUI.Forms' tools/test_cast_smells.py; it finds the tool
beside itself or in ../tools."""
from __future__ import annotations

import importlib.util
import sys
import unittest
from pathlib import Path
from types import ModuleType


def load_tool() -> ModuleType:
    here: Path = Path(__file__).resolve().parent
    for candidate in (here / "cast_smells.py", here.parent / "tools" / "cast_smells.py"):
        if candidate.is_file():
            specification = importlib.util.spec_from_file_location("cast_smells", candidate)
            assert specification is not None and specification.loader is not None
            module: ModuleType = importlib.util.module_from_spec(specification)
            sys.modules["cast_smells"] = module
            specification.loader.exec_module(module)
            return module
    raise FileNotFoundError("cast_smells.py")


cast_smells: ModuleType = load_tool()


def smells(text: str, zone: str = "allocator") -> list[str]:
    found = cast_smells.smells_in(text, "a.cpp", zone)
    return sorted(f"{smell.smell}:{smell.line}" for smell in found)


class SmellTests(unittest.TestCase):
    def test_bare_object_cast_smells_of_lifetime_alignment(self) -> None:
        text: str = "Header* h = reinterpret_cast<Header*>(memory);\n"
        self.assertEqual(smells(text), ["S1:1", "S2:1"])

    def test_placement_new_and_alignment_check_clear_it(self) -> None:
        text: str = ("::new (static_cast<void*>(memory)) Header{};\n"
                     "static_assert(alignof(Header) <= 16);\n"
                     "Header* h = std::launder(reinterpret_cast<Header*>(memory));\n")
        self.assertEqual(smells(text), [])

    def test_byte_views_and_function_pointers_do_not_smell(self) -> None:
        text: str = ("const unsigned char* b = reinterpret_cast<const unsigned char*>(&value);\n"
                     "auto f = reinterpret_cast<void (*)(int)>(erased);\n"
                     "std::uintptr_t a = reinterpret_cast<std::uintptr_t>(pointer);\n")
        self.assertEqual(smells(text), [])

    def test_representation(self) -> None:
        text: str = "::new (p) X; alignof(double);\ndouble* d = reinterpret_cast<double*>(complex_values);\n"
        self.assertEqual(smells(text), ["S3:2"])

    def test_provenance_outside_the_allocator(self) -> None:
        text: str = "::new (p) X; alignof(T);\nT* t = reinterpret_cast<T*>(address);\n"
        self.assertEqual(smells(text, ""), ["S3:2", "S4:2"])
        self.assertEqual(smells(text, "allocator"), ["S3:2"])

    def test_caller_layout_and_its_check(self) -> None:
        walk: str = "const Record* r = reinterpret_cast<const Record*>(base + offset);\n"
        self.assertEqual(smells(walk, "host"), ["S5:1"])
        checked: str = "if (offset % alignof(Record) != 0) return;\n" + walk
        self.assertEqual(smells(checked, "host"), [])
        cursor: str = ("for (;;) {\n    const Item* i = reinterpret_cast<const Item*>(cursor);\n"
                       "    cursor += item_size;\n}\n")
        self.assertEqual(smells(cursor, "host"), ["S5:2"])

    def test_host_sees_only_caller_layout(self) -> None:
        self.assertEqual(smells("Header* h = reinterpret_cast<Header*>(memory);\n", "host"), [])


class BaselineTests(unittest.TestCase):
    def test_only_new_smells_and_stale_entries_fail(self) -> None:
        found = cast_smells.smells_in("Header* h = reinterpret_cast<Header*>(memory);\n", "a.cpp", "allocator")
        recorded = [((smell.smell, smell.path, smell.snippet), "sound") for smell in found]
        self.assertEqual(cast_smells.check(found, recorded, "baseline"), [])
        self.assertEqual(len(cast_smells.check(found, recorded[:1], "baseline")), 1)
        stale = recorded + [(("S3", "b.cpp", "gone"), "sound")]
        findings: list[str] = cast_smells.check(found, stale, "baseline")
        self.assertEqual(len(findings), 1)
        self.assertIn("no longer found", findings[0])


if __name__ == "__main__":
    unittest.main()
