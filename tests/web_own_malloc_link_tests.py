#!/usr/bin/env python3
"""No second heap in a web program: its link map names no libmalloc member.

Usage: python3 -I tests/web_own_malloc_link_tests.py <own.map> <dlmalloc.map>

<own.map> is wasm-ld's map (--Map) of stxlib_web_own_malloc_tests, which
links stxlib_state and so MALLOC=none (src/hosted/emscripten/
malloc_emscripten.cpp): it must name no member of Emscripten's libmalloc
(libdlmalloc*, libemmalloc*, libmimalloc*: dlmalloc.c, emmalloc.c, sbrk.c)
and must name STXlib's malloc_emscripten object. <dlmalloc.map> is the map
of stxlib_web_dlmalloc_probe, linked with the default heap: the negative
control, which the same reading must find.
"""

import pathlib
import re
import sys

OTHER_HEAP = re.compile(r'lib(?:dl|em|mi)malloc[\w.-]*\.a|\b(?:dlmalloc|emmalloc|sbrk)\.(?:c\.)?o\b')
OURS = re.compile(r'malloc_emscripten\.cpp\.o')


def other_heap_lines(text: str) -> list[str]:
    found = [line.strip() for line in text.splitlines() if OTHER_HEAP.search(line)]
    return found


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    own = pathlib.Path(sys.argv[1]).read_text(errors='replace')
    probe = pathlib.Path(sys.argv[2]).read_text(errors='replace')
    failures: list[str] = []
    stray = other_heap_lines(own)
    if stray:
        failures.append('the program links another heap: ' + '; '.join(stray[:5]))
    if not OURS.search(own):
        failures.append("the program's map names no malloc_emscripten object")
    if not other_heap_lines(probe):
        failures.append('negative control: the dlmalloc probe\'s map shows no libmalloc member, so the reading sees nothing')
    for failure in failures:
        print('FAIL', failure)
    print(f'web_own_malloc_link: {3 - len(failures)} of 3 checks passed')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
