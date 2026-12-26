#!/usr/bin/env python3
"""Links a macOS program by name: the consumer request ld64.lld reads instead of an SDK stub.

Usage (CMake runs it as the link launcher; cmake/macos-from-linux.cmake):
  link_by_name.py --table <api>/install_names.json --arch arm64 --minimum 14.0 --nm <llvm-nm>
                  --work <dir> -- <the link command>

Collects the symbols the link inputs (objects and static archives on the
command line, and the archives named by -l with the -L directories) leave
undefined, maps each to its library's install name through the generated
table (tools/macos_api/generate.py's install_names.json), writes one text
stub per library that lists only those symbols (`--- !tapi-tbd`, version 4,
written here; libSystem's lists every symbol the table gives it), removes the command's -framework, -F, -lSystem and -lobjc
flags, and runs the command with the stubs added as inputs. The linker then
writes LC_LOAD_DYLIB for each install name and binds each import to it, as
Go's linker does for its programs; no Apple file takes part.

A symbol the table lacks is left to the linker, which names it; add the API
it belongs to to the generator's roots (tools/macos_api/README.md). With
--strict the launcher refuses the link first and names every such symbol an
object leaves undefined, except what another input defines or a -U allows
(tools/macos_runtimes/build_sanitizers.py links strictly).

  link_by_name.py --table <api>/install_names.json --arch arm64 --library libSystem.B.dylib --stub <file>

writes one library's stub with every symbol the table gives it, for a build
that does not link through the launcher and asks by linking which functions
exist (Meson's has_function). cmake/macos-from-linux.cmake writes
libSystem's and names it in STXMAC_SYSTEM_STUB.
"""

import argparse
import hashlib
import json
import os
import pathlib
import subprocess
import sys

SYSTEM_LIBRARIES = {'-lSystem', '-lobjc', '-lc', '-lm', '-lpthread', '-ldl', '-lSystem.B', '-lresolv', '-liconv'}
INPUT_SUFFIXES = ('.o', '.obj', '.a')
CLASS_PREFIXES = ('_OBJC_CLASS_$_', '_OBJC_METACLASS_$_')
EHTYPE_PREFIX = '_OBJC_EHTYPE_$_'
IVAR_PREFIX = '_OBJC_IVAR_$_'
SELECTOR_STUB_PREFIX = '_objc_msgSend$'
SYSTEM_LIBRARY = 'libSystem.B.dylib'
# What ld64.lld defines itself (lld/MachO SyntheticSections.cpp addHeaderSymbol, SymbolTable.cpp
# recoverFromUndefinedSymbol): the image header symbols, the boundary symbols of a section or
# segment, and dtrace probes. A strict link does not ask a library for them.
LINKER_SYMBOLS = {'___dso_handle', '__mh_execute_header', '__mh_bundle_header', '__mh_dylib_header',
                  '__mh_dylinker_header', '__mh_object_header'}
LINKER_PREFIXES = ('section$start$', 'section$end$', 'segment$start$', 'segment$end$', '___dtrace_')


def strip_system_libraries(command: list) -> list:
    """The command without the flags that name SDK libraries or framework paths."""
    kept = []
    index = 0
    while index < len(command):
        item = command[index]
        if item in ('-framework', '-weak_framework', '-F'):
            index += 2
            continue
        if item == '-Xlinker' and command[index + 1:index + 2] in (['-framework'], ['-weak_framework']):
            index += 4
            continue
        if item.startswith('-F') or item in SYSTEM_LIBRARIES:
            index += 1
            continue
        if item.startswith('-Wl,'):
            parts = item[4:].split(',')
            filtered, skip = [], False
            for part in parts:
                if skip:
                    skip = False
                    continue
                if part in ('-framework', '-weak_framework'):
                    skip = True
                    continue
                if part in SYSTEM_LIBRARIES or part.startswith('-F'):
                    continue
                filtered.append(part)
            if filtered:
                kept.append('-Wl,' + ','.join(filtered))
            index += 1
            continue
        kept.append(item)
        index += 1
    return kept


def linker_view(command: list) -> list:
    """The command with what -Xlinker and -Wl, hand the linker as plain arguments (an archive loaded
    whole is `-Xlinker -force_load -Xlinker <archive>`)."""
    view = []
    for index, item in enumerate(command):
        if item == '-Xlinker':
            continue
        if item.startswith('-Wl,') and not (index > 0 and command[index - 1] == '-Xlinker'):
            view.extend(item[4:].split(','))
        else:
            view.append(item)
    return view


def link_inputs(command: list) -> list:
    """Objects and archives the command reads: file arguments, and -l archives found on -L."""
    command = linker_view(command)
    directories, names, files = [], [], []
    index = 0
    while index < len(command):
        item = command[index]
        if item in ('-o', '-arch', '-target', '-install_name', '-rpath', '-isysroot'):
            index += 2
            continue
        if item.startswith('-L') and len(item) > 2:
            directories.append(item[2:])
        elif item == '-L':
            directories.append(command[index + 1])
            index += 1
        elif item.startswith('-l') and len(item) > 2:
            names.append(item[2:])
        elif item.startswith('@'):
            response = pathlib.Path(item[1:])
            if response.is_file():
                files.extend(link_inputs(response.read_text(encoding='utf-8').split()))
        elif not item.startswith('-') and item.endswith(INPUT_SUFFIXES) and os.path.isfile(item):
            files.append(item)
        index += 1
    for name in names:
        for directory in directories:
            candidate = pathlib.Path(directory) / ('lib%s.a' % name)
            if candidate.is_file():
                files.append(str(candidate))
                break
    return files


def undefined_symbols(nm: str, files: list, arch: str) -> set:
    """Undefined minus defined external symbols over the inputs (`llvm-nm -g -P`)."""
    undefined, defined = symbol_sets(nm, files, arch)
    return undefined - defined


def symbol_sets(nm: str, files: list, arch: str) -> tuple[set, set]:
    """(undefined, defined) external symbols over the inputs (`llvm-nm -g -P`)."""
    undefined, defined = set(), set()
    for start in range(0, len(files), 200):
        output = subprocess.run([nm, '-g', '-P', '--arch=' + arch] + files[start:start + 200], check=True,
                                capture_output=True, text=True).stdout
        for line in output.splitlines():
            parts = line.split()
            if len(parts) < 2 or parts[0].endswith(':'):
                continue
            symbol, kind = parts[0], parts[1]
            if kind in ('U', 'w', 'v'):
                undefined.add(symbol)
            else:
                defined.add(symbol)
    return undefined, defined


def allowed_undefined(command: list) -> set:
    """The names the command lets stay undefined (`-U <name>`, as -Wl,-U,<name> or -Xlinker)."""
    view = linker_view(command)
    return {view[index + 1] for index, item in enumerate(view[:-1]) if item == '-U'}


def uncovered(table: dict, arch: str, undefined: set, defined: set, allowed: set) -> list:
    """The objects' undefined symbols that no input defines, the linker does not define itself, the
    command does not allow, and the table maps to no library: what a strict link refuses (--strict)."""
    _, unmapped = requests(table, arch, undefined - defined - allowed)
    return [symbol for symbol in unmapped if symbol not in LINKER_SYMBOLS and not symbol.startswith(LINKER_PREFIXES)]


def requests(table: dict, arch: str, undefined: set) -> tuple[dict, list]:
    """({install name: {'symbols': [...], 'classes': [...]}}, unmapped symbols)."""
    install = table['symbols'].get(arch, {})
    result: dict[str, dict] = {}
    unmapped = []
    for symbol in sorted(undefined):
        lookup = symbol
        if symbol.startswith(SELECTOR_STUB_PREFIX):
            # The compiler's selector stubs become calls of objc_msgSend in the linker.
            lookup = '_objc_msgSend'
        path = install.get(lookup)
        if path is None:
            unmapped.append(symbol)
            continue
        entry = result.setdefault(path, {'symbols': set(), 'classes': set(), 'ehtypes': set(), 'ivars': set()})
        if lookup.startswith(CLASS_PREFIXES):
            entry['classes'].add(lookup.split('$_', 1)[1])
        elif lookup.startswith(EHTYPE_PREFIX):
            entry['ehtypes'].add(lookup[len(EHTYPE_PREFIX):])
        elif lookup.startswith(IVAR_PREFIX):
            entry['ivars'].add(lookup[len(IVAR_PREFIX):])
        else:
            entry['symbols'].add(lookup)
    for entry in result.values():
        for key in list(entry):
            entry[key] = sorted(entry[key])
    return result, unmapped


def library_stub(table: dict, arch: str, library: str, minimum: str) -> str:
    """The text stub of one library with every symbol the table gives it."""
    install = table['symbols'].get(arch, {})
    names = {symbol for symbol, path in install.items() if pathlib.PurePosixPath(path).name == library}
    found, _ = requests(table, arch, names)
    if len(found) != 1:
        raise SystemExit('link_by_name: %d libraries named %s in the table' % (len(found), library))
    path, request = next(iter(found.items()))
    return tbd_text(path, table['libraries'].get(path, {}), arch, request, minimum)


def yaml_list(items: list) -> str:
    return '[ %s ]' % ', '.join("'%s'" % item for item in items)


def tbd_text(path: str, versions: dict, arch: str, request: dict, minimum: str) -> str:
    """A text stub (tapi-tbd v4) naming the library and the symbols this program imports from it."""
    target = '%s-macos' % arch
    lines = ['--- !tapi-tbd', 'tbd-version:     4', 'targets:         [ %s ]' % target,
             "install-name:    '%s'" % path,
             'current-version: %s' % versions.get('current_version', '1'),
             'compatibility-version: %s' % versions.get('compatibility_version', '1'),
             'exports:', '  - targets:         [ %s ]' % target]
    if request.get('symbols'):
        lines.append('    symbols:         %s' % yaml_list(request['symbols']))
    if request.get('classes'):
        lines.append('    objc-classes:    %s' % yaml_list(request['classes']))
    if request.get('ehtypes'):
        lines.append('    objc-eh-types:   %s' % yaml_list(request['ehtypes']))
    if request.get('ivars'):
        lines.append('    objc-ivars:      %s' % yaml_list(request['ivars']))
    lines.append('...')
    return '\n'.join(lines) + '\n'


def write_requests(table: dict, arch: str, minimum: str, work: pathlib.Path, undefined: set) -> tuple[list, list]:
    # Link-time optimisation calls C functions that no input names: std::sin is an intrinsic in bitcode and
    # a call of _sin after code generation. The linker binds only what the program uses in the end.
    system = {symbol for symbol, path in table['symbols'].get(arch, {}).items()
              if pathlib.PurePosixPath(path).name == SYSTEM_LIBRARY}
    found, unmapped = requests(table, arch, undefined | system)
    work.mkdir(parents=True, exist_ok=True)
    paths = []
    for path, request in sorted(found.items()):
        text = tbd_text(path, table['libraries'].get(path, {}), arch, request, minimum)
        name = '%s-%s.tbd' % (pathlib.PurePosixPath(path).name, hashlib.sha256(path.encode('utf-8')).hexdigest()[:8])
        target = work / name
        if not target.is_file() or target.read_text(encoding='utf-8') != text:
            target.write_text(text, encoding='utf-8', newline='\n')
        paths.append(str(target))
    return paths, unmapped


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--table', required=True)
    parser.add_argument('--arch', required=True)
    parser.add_argument('--minimum', default='14.0')
    parser.add_argument('--nm')
    parser.add_argument('--work')
    parser.add_argument('--library', default=SYSTEM_LIBRARY)
    parser.add_argument('--stub')
    parser.add_argument('--strict', action='store_true',
                        help='refuse the link, naming each, when an object leaves a symbol undefined that '
                             'no input defines, no -U allows and no generated library exports')
    parser.add_argument('command', nargs=argparse.REMAINDER)
    arguments = parser.parse_args()
    table = json.loads(pathlib.Path(arguments.table).read_text(encoding='utf-8'))
    if arguments.stub:
        stub = pathlib.Path(arguments.stub)
        text = library_stub(table, arguments.arch, arguments.library, arguments.minimum)
        if not stub.is_file() or stub.read_text(encoding='utf-8') != text:
            stub.parent.mkdir(parents=True, exist_ok=True)
            stub.write_text(text, encoding='utf-8', newline='\n')
        return 0
    if not arguments.nm or not arguments.work:
        parser.error('a link needs --nm and --work')
    command = arguments.command[1:] if arguments.command[:1] == ['--'] else arguments.command
    if not command:
        parser.error('no link command')
    output = command[command.index('-o') + 1] if '-o' in command else 'a.out'
    work = pathlib.Path(arguments.work) / (pathlib.PurePosixPath(output).name + '.request')
    inputs = link_inputs(command)
    undefined = undefined_symbols(arguments.nm, inputs, arguments.arch)
    if arguments.strict:
        objects = [item for item in inputs if not item.endswith('.a')]
        object_undefined, _ = symbol_sets(arguments.nm, objects, arguments.arch)
        _, defined = symbol_sets(arguments.nm, inputs, arguments.arch)
        refused = uncovered(table, arguments.arch, object_undefined, defined, allowed_undefined(command))
        for symbol in refused:
            print('link_by_name: %s is undefined, allowed by no -U and in no generated library '
                  '(tools/macos_api roots)' % symbol, file=sys.stderr)
        if refused:
            return 1
    stubs, unmapped = write_requests(table, arguments.arch, arguments.minimum, work, undefined)
    for symbol in unmapped:
        print('link_by_name: %s is in no generated library (tools/macos_api roots)' % symbol, file=sys.stderr)
    return subprocess.run(strip_system_libraries(command) + stubs).returncode


if __name__ == '__main__':
    sys.exit(main())
