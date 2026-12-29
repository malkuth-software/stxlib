#!/usr/bin/env python3
"""Finds the macOS API names our sources use: the roots of tools/macos_api/generate.py.

Usage (on the M4, or any host with the checkouts; it reads only our sources and LLVM's):
  python3 -I tools/macos_api/scan.py [--out tools/macos_api/roots.txt]

Reads the repositories in `sources.json` at their pinned revisions (through
`git ls-tree` and `git cat-file`, never the working tree) and the plain
directories it names (the LLVM 23.1.7 source's libc++, libc++abi, libunwind
and compiler-rt builtins, whose demands on the C library are roots too). A
plain source's `sanitizer_roots` names tools/macos_runtimes/build_sanitizers.py:
the compiler-rt sources that script compiles for every architecture of
PIN.json (its own lists, read from compiler-rt's CMakeLists.txt, so the scan
and the build cannot drift) and every header of their component directories,
less another system's files (the script's NOT_FOR_MACOS, and the other
platforms below). An include of those files that resolves in the script's
include path (compiler-rt/lib, compiler-rt/include) or in a runtime's own
directory is compiler-rt's, never a system header. One that resolves nowhere
stays asked for: another system's header under an #if in a shared file, which
the SDK lacks and generated_report.txt records as not emitted.
Writes `roots.txt`: the system headers the sources include (`[headers]`)
and every identifier of a macOS-facing file (`[names]`).

A file is macOS-facing when it is Objective-C++ (`.mm`), when its path has a
`macos`, `darwin`, `apple`, `posix` or `kqueue` directory or stem suffix,
when it includes a system header (an angle-bracket `.h` include that is not
one of ours, `first_party` in sources.json), or when it belongs to a plain
directory source or to a git source marked `every_file`. Files of other platforms' directories (`windows`,
`linux`, `web`, `emscripten`, `freebsd`, `haiku`, `elf`) are not, unless
they are also macOS-facing by path. Comments and literals are removed
before identifiers are taken; preprocessor conditions are not evaluated,
so a name in an inactive branch still counts. Over-inclusion costs a
declaration; it never removes one. The generator keeps only the names the
SDK declares, so words that name nothing there fall away.

Output is deterministic: sorted, no timestamps.
"""

import argparse
import importlib.util
import json
import os
import pathlib
import re
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
EXTENSIONS = ('.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.ipp', '.inc', '.m', '.mm', '.S', '.s')
INCLUDE = re.compile(r'^\s*#\s*(?:include|import|include_next)\s*<([A-Za-z0-9_./+-]+)>', re.MULTILINE)
IDENTIFIER = re.compile(r'[A-Za-z_][A-Za-z0-9_]*')
MACOS_DIRECTORIES = ('macos', 'darwin', 'apple', 'posix', 'kqueue', 'cocoa')
OTHER_PLATFORMS = ('windows', 'win32', 'linux', 'web', 'emscripten', 'freebsd', 'haiku', 'elf', 'wasm',
                   'windows_msvc_startup', 'msvc_runtime', 'x11', 'netbsd', 'openbsd', 'solaris', 'fuchsia',
                   'android', 'aix', 'hurd', 'hexagon', 'ppc', 'riscv', 'loongarch', 've', 'avr', 'mips',
                   'sparc', 's390x', 'csky', 'm68k')
# An include directive names a file, not an identifier (`#include <__fwd/complex.h>` names no `complex`).
INCLUDE_LINE = re.compile(r'^[ \t]*#[ \t]*(?:include|import|include_next)\b[^\n]*$', re.MULTILINE)


def strip_comments_and_strings(text: str) -> str:
    """Blanks comments, string and character literals, keeping line structure. An Objective-C
    `@"..."` literal is a string too."""
    result = []
    index = 0
    length = len(text)
    while index < length:
        character = text[index]
        if text.startswith('//', index):
            end = text.find('\n', index)
            index = length if end < 0 else end
            continue
        if text.startswith('/*', index):
            end = text.find('*/', index + 2)
            index = length if end < 0 else end + 2
            result.append(' ')
            continue
        if character in '"\'':
            end = index + 1
            while end < length and text[end] != character and text[end] != '\n':
                end += 2 if text[end] == '\\' else 1
            index = end + 1
            result.append(' ')
            continue
        result.append(character)
        index += 1
    return ''.join(result)


def path_parts(path: str) -> tuple[list, str]:
    parts = path.lower().split('/')
    stem = parts[-1].rsplit('.', 1)[0]
    return parts[:-1], stem


def facing_by_path(path: str) -> bool:
    directories, stem = path_parts(path)
    if path.endswith('.mm') or path.endswith('.m'):
        return True
    for directory in directories:
        if directory in MACOS_DIRECTORIES:
            return True
    return any(stem.endswith('_' + name) for name in MACOS_DIRECTORIES)


def other_platform(path: str) -> bool:
    directories, stem = path_parts(path)
    for directory in directories:
        if directory in OTHER_PLATFORMS:
            return True
    # A platform word anywhere in the stem's parts: sanitizer_stoptheworld_linux_libcdep.
    parts = stem.split('_')
    return any(stem.endswith('_' + name) or name in parts[1:] for name in OTHER_PLATFORMS)


def identifiers(text: str) -> set:
    """The identifiers a file uses: comments, literals and include directives removed."""
    return set(IDENTIFIER.findall(INCLUDE_LINE.sub(' ', strip_comments_and_strings(text))))


def system_includes(text: str, first_party: list) -> list:
    headers = []
    for match in INCLUDE.finditer(text):
        name = match.group(1)
        if not name.endswith('.h'):
            continue
        if any(name.startswith(prefix) for prefix in first_party):
            continue
        headers.append(name)
    return headers


def git_files(repository: str, revision: str, roots: list, exclusions: list) -> dict:
    listing = subprocess.run(['git', '-C', repository, 'ls-tree', '-r', '--name-only', revision, '--'] + roots,
                             check=True, capture_output=True, text=True).stdout.splitlines()
    wanted = [path for path in listing
              if path.endswith(EXTENSIONS) and not any(path.startswith(prefix) for prefix in exclusions)]
    request = ''.join('%s:%s\n' % (revision, path) for path in wanted).encode('utf-8')
    output = subprocess.run(['git', '-C', repository, 'cat-file', '--batch'], input=request,
                            check=True, capture_output=True).stdout
    files = {}
    offset = 0
    for path in wanted:
        header_end = output.index(b'\n', offset)
        size = int(output[offset:header_end].split()[2])
        body = output[header_end + 1:header_end + 1 + size]
        offset = header_end + 1 + size + 1
        files[path] = body.decode('utf-8', errors='replace')
    return files


def directory_files(root: pathlib.Path, roots: list, exclusions: list) -> dict:
    files = {}
    for sub in roots or ['.']:
        base = root / sub
        if not base.exists():
            raise SystemExit('scan: missing %s' % base)
        for path in sorted(base.rglob('*')):
            relative = path.relative_to(root).as_posix()
            if path.is_file() and (relative.endswith(EXTENSIONS) or '/include/' in '/' + relative) and \
                    not any(relative.startswith(prefix) for prefix in exclusions):
                files[relative] = path.read_text(encoding='utf-8', errors='replace')
    return files


def load_sanitizer_lists(script: pathlib.Path):
    """tools/macos_runtimes/build_sanitizers.py as a module: RUNTIMES, NOT_FOR_MACOS and sources_of."""
    spec = importlib.util.spec_from_file_location('build_sanitizers', script)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sanitizer_include_path(root: pathlib.Path, script: pathlib.Path) -> list:
    """The directories where an include of a sanitizer file finds compiler-rt's own header: the
    build's include path, then each runtime's component directory."""
    lists = load_sanitizer_lists(script)
    directories = [root / directory for directory in lists.INCLUDE_DIRECTORIES]
    for runtime in sorted(lists.RUNTIMES):
        for directory, _, _ in lists.RUNTIMES[runtime]:
            path = root / 'compiler-rt/lib' / directory
            if path not in directories:
                directories.append(path)
    return directories


def own_header(name: str, directories: list) -> bool:
    return any((directory / name).is_file() for directory in directories)


def sanitizer_files(root: pathlib.Path, script: pathlib.Path, architectures: list) -> dict:
    """{path relative to root: text} of what build_sanitizers.py compiles and the headers beside it."""
    lists = load_sanitizer_lists(script)
    lib = root / 'compiler-rt/lib'
    if not lib.is_dir():
        raise SystemExit('scan: missing %s' % lib)
    chosen = set()
    for runtime in sorted(lists.RUNTIMES):
        for arch in architectures:
            for path, _ in lists.sources_of(lib, runtime, arch):
                chosen.add(pathlib.Path(path))
        for directory, _, _ in lists.RUNTIMES[runtime]:
            for path in sorted((lib / directory).rglob('*')):
                if path.is_file() and path.suffix in ('.h', '.inc'):
                    chosen.add(path)
    files = {}
    for path in sorted(chosen):
        relative = path.relative_to(root).as_posix()
        if lists.NOT_FOR_MACOS.search(relative) or other_platform(relative):
            continue
        files[relative] = path.read_text(encoding='utf-8', errors='replace')
    return files


def source_path(source: dict) -> str:
    variable = 'STXMAC_SOURCE_' + re.sub('[^A-Z0-9]', '_', source['name'].upper())
    return os.environ.get(variable, source['path'])


def scan(sources: dict, architectures: list | None = None) -> tuple[set, set]:
    first_party = sources.get('first_party', [])
    excluded_tokens = set(sources.get('excluded_tokens', []))
    headers, names = set(), set()
    for source in sources['sources']:
        location = os.path.expanduser(source_path(source))
        if source.get('revision'):
            files = git_files(location, source['revision'], source.get('roots', []), source.get('exclude', []))
            every_file_faces = bool(source.get('every_file'))
        else:
            files = directory_files(pathlib.Path(location), source.get('roots', []), source.get('exclude', []))
            if source.get('sanitizer_roots'):
                files.update(sanitizer_files(pathlib.Path(location), HERE.parents[1] / source['sanitizer_roots'],
                                             architectures or pin_architectures()))
            every_file_faces = True
        own_path = sanitizer_include_path(pathlib.Path(location), HERE.parents[1] / source['sanitizer_roots']) \
            if source.get('sanitizer_roots') and not source.get('revision') else []
        for path, text in sorted(files.items()):
            included = system_includes(text, first_party)
            if own_path and path.startswith('compiler-rt/lib/'):
                included = [name for name in included if not own_header(name, own_path)]
            # Another platform's file is not macOS-facing unless its path says it is, in every source
            # (a plain directory's hexagon/ or *_linux_libcdep.cpp too).
            if other_platform(path) and not facing_by_path(path):
                continue
            facing = every_file_faces or facing_by_path(path) or included
            if not facing:
                continue
            headers.update(included)
            names |= identifiers(text)
    names.update(sources.get('extra_roots', []))
    headers.update(sources.get('extra_headers', []))
    return headers, names - excluded_tokens


# A source file a CMake script names: a relative path ending in a compiled extension, its directories
# literal up to the first variable (`tests/${name}.cpp` lies in tests/).
CMAKE_SOURCE = re.compile(r'(?<![\w/{}$.-])([A-Za-z_][\w-]*/[\w/${}.+-]*\.(?:c|cc|cpp|cxx|m|mm|S|s))\b')


def compiled_outside_roots(scripts: list, roots: list, exclusions: list) -> list:
    """The sources CMake scripts compile that a source's roots do not reach: the class of
    a test or tool the macOS build compiles whose names were never scanned, so the
    generated declarations lack them (tests/stream_lock_tests.cpp's flockfile). An
    excluded path is excluded on purpose (another system's directory)."""
    reached = [root.rstrip('/') + '/' for root in roots] + list(exclusions)
    missed = set()
    for text in scripts:
        for line in text.splitlines():
            for match in CMAKE_SOURCE.finditer(line.split('#', 1)[0]):
                path = match.group(1)
                literal = path.split('${', 1)[0]
                if not any(literal.startswith(prefix) for prefix in reached):
                    missed.add(path)
    return sorted(missed)


def pin_architectures() -> list:
    return json.loads((HERE / 'PIN.json').read_text(encoding='utf-8'))['architectures']


def roots_text(headers: set, names: set) -> str:
    lines = ['# Written by tools/macos_api/scan.py: the system headers our sources include and the',
             '# identifiers of every macOS-facing file. Regenerate; do not edit.', '[headers]']
    lines.extend(sorted(headers))
    lines.append('[names]')
    lines.extend(sorted(names))
    return '\n'.join(lines) + '\n'


def read_roots(path: pathlib.Path) -> tuple[set, set]:
    headers, names, section = set(), set(), None
    for line in path.read_text(encoding='utf-8').splitlines():
        if not line or line.startswith('#'):
            continue
        if line in ('[headers]', '[names]'):
            section = line
            continue
        (headers if section == '[headers]' else names).add(line)
    return headers, names


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--out', default=str(HERE / 'roots.txt'))
    parser.add_argument('--sources', default=str(HERE / 'sources.json'))
    arguments = parser.parse_args()
    sources = json.loads(pathlib.Path(arguments.sources).read_text(encoding='utf-8'))
    headers, names = scan(sources)
    pathlib.Path(arguments.out).write_text(roots_text(headers, names), encoding='utf-8', newline='\n')
    print('scan: %d headers, %d names -> %s' % (len(headers), len(names), arguments.out))
    return 0


if __name__ == '__main__':
    sys.exit(main())
