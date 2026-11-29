#!/usr/bin/env python3
"""Tests for tools/check_casts.py (the cast zone gate, STXC B2 G1): which
text is a raw cast and which is not, the zones, and the shrink-only
allowance.

The same file is GUI.Forms' tools/test_check_casts.py; it finds the tool
beside itself or in ../tools."""
from __future__ import annotations

import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path
from types import ModuleType


def load_tool() -> ModuleType:
    here: Path = Path(__file__).resolve().parent
    for candidate in (here / "check_casts.py", here.parent / "tools" / "check_casts.py"):
        if candidate.is_file():
            specification = importlib.util.spec_from_file_location("check_casts", candidate)
            assert specification is not None and specification.loader is not None
            module: ModuleType = importlib.util.module_from_spec(specification)
            sys.modules["check_casts"] = module
            specification.loader.exec_module(module)
            return module
    raise FileNotFoundError("check_casts.py")


check_casts: ModuleType = load_tool()

RAW: str = """
const char* a = reinterpret_cast<const char*>(bytes);
std::uintptr_t b = reinterpret_cast < std::uintptr_t > (pointer);
const Pair* c = (const Pair*)context;
++(*(counts*)context).calls;
std::uintptr_t d = (uintptr_t)pointer;
unsigned char* e = (unsigned char *) &value;
if (x) return (Thing*)p;
Built* f = static_cast<Built*>(static_cast<void*>(bytes + offset));
const Pair* g = static_cast<const Pair*>(static_cast<void const*>(raw));
const Pair* h = static_cast < const Pair * > ( static_cast < const volatile void * > (raw));
"""

NOT_CASTS: str = """
// reinterpret_cast<char*>(commented)
/* (const Pair*)context */
const char* s = "reinterpret_cast<int*>(p) and (char*)q";
void declared(const char*);
void named(const char* text);
std::size_t size = sizeof(int*) * 2;
using Callback = void (*)(int*);
std::function<void(int*)> held;
void operator delete(void*) noexcept;
Thing(const Thing*) = delete;
int multiply = (a) * b;
const char raw[] = R"x((char*)p reinterpret_cast<int*>(q))x";
int separated = 1'000'000;
static_cast<void*>(pointer);
void* kept = static_cast<void*>(static_cast<void*>(pointer));
const Pair* through_variable = static_cast<const Pair*>(context);
"""


class CastTextTests(unittest.TestCase):
    def test_raw_casts_found(self) -> None:
        found = check_casts.casts_in(RAW, "a.cpp")
        lines: list[int] = sorted(cast.line for cast in found)
        self.assertEqual(lines, [2, 3, 4, 5, 6, 7, 8, 9, 10, 11])
        kinds: set[str] = {cast.kind for cast in found}
        self.assertEqual(kinds, {"reinterpret_cast", "C-style pointer cast", "C-style address cast",
                                 "static_cast through void*"})

    def test_other_text_is_not_a_cast(self) -> None:
        self.assertEqual(check_casts.casts_in(NOT_CASTS, "b.cpp"), [])

    def test_line_numbers_survive_blanking(self) -> None:
        text: str = "/* one\ntwo */\nauto p = reinterpret_cast<int*>(q);\n"
        found = check_casts.casts_in(text, "c.cpp")
        self.assertEqual([cast.line for cast in found], [3])


class ZoneTests(unittest.TestCase):
    def write(self, root: Path, relative: str, text: str) -> None:
        path: Path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def configuration(self, root: Path, allowance: str = "") -> Path:
        text: str = (
            'format = 1\nroot = "."\nscanned = ["src", "include"]\nexcluded = ["src/vendored"]\n'
            'helpers = ["include/casts.hpp"]\nhost = ["src/surface"]\nallocator = ["src/allocation"]\n'
            "[allowance]\n" + allowance)
        path: Path = root / "cast_zones.toml"
        path.write_text(text, encoding="utf-8")
        return path

    def test_zones_admit_and_the_rest_fails(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root: Path = Path(directory)
            cast: str = "auto p = reinterpret_cast<char*>(q);\n"
            self.write(root, "include/casts.hpp", cast)
            self.write(root, "src/surface/windows/host.cpp", cast)
            self.write(root, "src/allocation/heap.cpp", cast)
            self.write(root, "src/vendored/lib.cpp", cast)
            self.write(root, "src/core/plain.cpp", "int x = 0;\n")
            configuration = check_casts.load_configuration(self.configuration(root))
            self.assertEqual(check_casts.check(configuration), [])
            self.write(root, "src/core/plain.cpp", cast)
            findings: list[str] = check_casts.check(configuration)
            self.assertEqual(len(findings), 1)
            self.assertIn("src/core/plain.cpp:1", findings[0])

    def test_allowance_only_shrinks(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root: Path = Path(directory)
            two: str = "auto p = reinterpret_cast<char*>(q);\nauto r = (char*)s;\n"
            self.write(root, "src/kernel.inc", two)
            allowed = check_casts.load_configuration(self.configuration(root, '"src/kernel.inc" = 2\n'))
            self.assertEqual(check_casts.check(allowed), [])
            stale = check_casts.load_configuration(self.configuration(root, '"src/kernel.inc" = 3\n'))
            self.assertEqual(len(check_casts.check(stale)), 1)
            short = check_casts.load_configuration(self.configuration(root, '"src/kernel.inc" = 1\n'))
            self.assertEqual(len(check_casts.check(short)), 2)

    def test_zone_of(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root: Path = Path(directory)
            configuration = check_casts.load_configuration(self.configuration(root))
            self.assertEqual(check_casts.zone_of(configuration, "src/surface/x.cpp"), "host")
            self.assertEqual(check_casts.zone_of(configuration, "src/surfaces/x.cpp"), "")
            self.assertEqual(check_casts.zone_of(configuration, "include/casts.hpp"), "helpers")
            self.assertEqual(check_casts.zone_of(configuration, "src/allocation/a/b.cpp"), "allocator")


if __name__ == "__main__":
    unittest.main()
