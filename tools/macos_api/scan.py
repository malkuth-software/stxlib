#!/usr/bin/env python3
"""Finds the macOS API names our sources use: the roots of tools/macos_api/generate.py.

Usage (on the M4, or any host with the checkouts; it reads only our sources and LLVM's):
  python3 -I tools/macos_api/scan.py [--out tools/macos_api/roots.txt]

Reads the repositories in `sources.json` at their pinned revisions (through
`git ls-tree` and `git cat-file`, never the working tree) and the plain
directories it names (the LLVM 23.1.7 source's libc++, libc++abi, libunwind
and compiler-rt builtins, whose demands on the C library are roots too).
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
                   'windows_msvc_startup', 'msvc_runtime', 'x11')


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
    return any(stem.endswith('_' + name) for name in OTHER_PLATFORMS)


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


def source_path(source: dict) -> str:
    variable = 'STXMAC_SOURCE_' + re.sub('[^A-Z0-9]', '_', source['name'].upper())
    return os.environ.get(variable, source['path'])


def scan(sources: dict) -> tuple[set, set]:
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
            every_file_faces = True
        for path, text in sorted(files.items()):
            included = system_includes(text, first_party)
            facing = every_file_faces or facing_by_path(path) or (included and not other_platform(path))
            if not facing:
                continue
            headers.update(included)
            for match in IDENTIFIER.finditer(strip_comments_and_strings(text)):
                names.add(match.group(0))
    names.update(sources.get('extra_roots', []))
    headers.update(sources.get('extra_headers', []))
    return headers, names - excluded_tokens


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
