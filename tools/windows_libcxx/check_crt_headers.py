#!/usr/bin/env python3
"""Check that STXlib's C library defines every function its Windows headers declare.

Every function or object a header in src/hosted/windows/crt/include declares
with _STXLIB_LIBC (a C function) or _STXLIB_LIBC_POSIX (a POSIX name such as
open) must be defined exactly once in src/hosted/windows/libc/*.cpp, as
`__cdecl NAME(` for a function or `const TYPE NAME =` at file scope for an
object. The library is static (stxlib_libc.lib), so a declaration nothing
defines is a link error only in the first image that calls it; this finds
it before any image does.

Two groups the library must not define, as their owners do:
  - the string group (memchr, memcmp, memcpy, memmove, memset, strchr,
    strrchr, strstr, wcschr, wcsrchr, wcsstr): STXlib's C++ runtime
    (src/hosted/windows/msvc_runtime/strings.cpp), linked into every image;
  - mbsnrtowcs and wcsnrtombs: libc++ defines them on Windows
    (libcxx/src/support/win32/support.cpp).

  check_crt_headers.py            check; exit 1 on any finding
"""

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
WINDOWS = ROOT / "src" / "hosted" / "windows"
INCLUDE = WINDOWS / "crt" / "include"
LIBRARY = WINDOWS / "libc"

# A declaration: the macro, then the return type and attributes, then the name directly before its
# parameter list (a function) or its semicolon (an object).
DECLARATION = re.compile(r"\b_STXLIB_LIBC(?:_POSIX)?\b[^;{(]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*[(;]", re.S)

# Functions defined elsewhere, never by the C library.
STRING_GROUP = "msvc_runtime/strings.cpp"
LIBCXX_SUPPORT = "libc++ (src/support/win32/support.cpp)"
OWNED_ELSEWHERE = {
    "memchr": STRING_GROUP, "memcmp": STRING_GROUP, "memcpy": STRING_GROUP, "memmove": STRING_GROUP,
    "memset": STRING_GROUP, "strchr": STRING_GROUP, "strrchr": STRING_GROUP, "strstr": STRING_GROUP,
    "wcschr": STRING_GROUP, "wcsrchr": STRING_GROUP, "wcsstr": STRING_GROUP,
    "mbsnrtowcs": LIBCXX_SUPPORT, "wcsnrtombs": LIBCXX_SUPPORT,
}


def without_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def declared() -> dict:
    """Name -> the header that declares it first."""
    found = {}
    for header in sorted(INCLUDE.rglob("*.h")):
        text = without_comments(header.read_text(encoding="utf-8"))
        text = re.sub(r"#\s*define\s+_STXLIB_LIBC[^\n]*", "", text)
        for match in DECLARATION.finditer(text):
            found.setdefault(match.group(1), header.relative_to(INCLUDE).as_posix())
    return found


def defined(sources: list) -> dict:
    """Name -> every libc source that defines it."""
    found = {}
    for source in sources:
        text = without_comments(source.read_text(encoding="utf-8"))
        names = set(re.findall(r"\b__cdecl\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(", text))
        names |= set(re.findall(r"^(?:extern\s+)?const\s+\w+\s+([A-Za-z_][A-Za-z0-9_]*)\s*=", text, re.M))
        for name in names:
            found.setdefault(name, []).append(source.name)
    return found


def findings(declarations: dict, definitions: dict) -> list:
    result = []
    for name, header in sorted(declarations.items()):
        if name in OWNED_ELSEWHERE:
            continue
        places = definitions.get(name, [])
        if not places:
            result.append(f"{header}: {name} is declared and libc/*.cpp does not define it")
        elif len(places) > 1:
            result.append(f"{header}: {name} is defined in {', '.join(sorted(places))}")
    for name, owner in sorted(OWNED_ELSEWHERE.items()):
        if name in definitions:
            result.append(f"libc/{definitions[name][0]}: {name} belongs to {owner}")
    return result


def main() -> int:
    declarations = declared()
    definitions = defined(sorted(LIBRARY.glob("*.cpp")))
    problems = findings(declarations, definitions)
    for problem in problems:
        print(problem)
    print(f"check_crt_headers: {len(declarations)} declarations, {len(problems)} findings")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
