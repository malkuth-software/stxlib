"""The probes the generator runs on the Mac, against the SDK installed there, and the readers of
their outputs.

Each probe is a program or a compile we write. Nothing a probe reads or
writes leaves the Mac; the generator keeps only the facts parsed here:

- `ast_dump`: clang's JSON AST of the umbrella unit, per architecture and
  language (Objective-C++ and C++), streamed through ast_stream.py.
- `include_listings`: per public header, its include directives (with the
  lines they stand at and the files they enter) and its macro definitions
  (names and a hash of each body), from `-E -dD -dI` of a unit that includes
  that header alone (fragments.parse_listing).
- `macro_names`: the names of the macros the SDK headers define, with the
  header each comes from and whether it takes arguments (`-E -dD`; only the
  name, the argument flag and the line marker are read).
- `trial`: a unit of one candidate declaration per line, compiled until no
  line fails (each failing line's candidate is dropped): decides which
  macros are constants, lvalues, strings or member names.
- `declared_types`: the type clang gives each probe variable
  (`-ast-dump-filter=stxmac_`, so only our own declarations are dumped).
- `values`: a program that prints sizes, alignments, offsets, enumerator
  and constant values, macro values (with dladdr for addresses), function-
  like macro tables over their inputs, and our inline helpers' results.
  Built per architecture; the x86_64 build runs under Rosetta.
- `symbols`: an object holding a table of addresses of every function and
  variable used, whose relocations give each name's symbol spelling on
  each architecture (the `$INODE64` and `$UNIX2003` families); `llvm-nm -m`
  marks the weak imports (newer than the minimum). Linked against the SDK,
  its bind table gives each symbol's install name, and its load commands
  each library's versions; linked again at the SDK's version, it names the
  install name of each symbol newer than the minimum, which the first link
  cannot bind.
- `objc_methods`: a program that asks the Objective-C runtime for every
  used method's type encoding.
- `tbd_exports`: the symbol names libSystem's text stub and the stubs of
  the libraries it re-exports list for one architecture; only the names
  are read, to choose which of our sources' names the symbols probe asks
  for (a name our sources declare themselves, which no SDK header holds).
"""

import concurrent.futures
import json
import os
import pathlib
import re
import shlex
import subprocess
from typing import Iterable, Optional

LINE_MARKER = re.compile(r'^# (\d+) "((?:[^"\\]|\\.)*)"')
DEFINE = re.compile(r'^#define ([A-Za-z_][A-Za-z0-9_]*)(\()?')
ERROR_LINE = re.compile(r'^(.*?):(\d+):\d+: (?:fatal )?error:')
RELOCATION_SECTION = re.compile(r'^Relocation information \(([^,]+),([^)]+)\) (\d+) entries')
CALL_TARGET = re.compile(r'^\s+(?:bl|callq|call|b|jmp|jmpq)\s+"?(_[A-Za-z0-9_$.]+)"?\s*$')
DYLIB_USED = re.compile(r'^\s+(\S.*?) \(compatibility version ([0-9.]+), current version ([0-9.]+)\)')


class ProbeError(RuntimeError):
    pass


def run(command: list, cwd: Optional[pathlib.Path] = None, check: bool = True,
        stdout_path: Optional[pathlib.Path] = None) -> subprocess.CompletedProcess:
    if stdout_path is not None:
        with open(stdout_path, 'wb') as handle:
            result = subprocess.run([str(part) for part in command], cwd=cwd, stdout=handle,
                                    stderr=subprocess.PIPE)
    else:
        result = subprocess.run([str(part) for part in command], cwd=cwd, capture_output=True)
    if check and result.returncode != 0:
        raise ProbeError('%s\n%s' % (shlex.join(str(part) for part in command),
                                     result.stderr.decode('utf-8', 'replace')[-6000:]))
    return result


class Toolchain:
    """The Mac's compiler and SDK for one probe run."""

    def __init__(self, clang: str, sdk: str, minimum: str, llvm_bin: str) -> None:
        self.clang = clang
        self.clangxx = str(pathlib.Path(clang).with_name('clang++'))
        self.sdk = sdk
        self.minimum = minimum
        self.llvm_bin = llvm_bin

    def tool(self, name: str) -> str:
        return str(pathlib.Path(self.llvm_bin) / name)

    def target(self, arch: str) -> str:
        return '%s-apple-macos%s' % (arch, self.minimum)

    def sdk_target(self, arch: str) -> str:
        """The target at the SDK's own version, where no export is hidden as newer than the minimum."""
        settings = json.loads((pathlib.Path(self.sdk) / 'SDKSettings.json').read_text(encoding='utf-8'))
        return '%s-apple-macos%s' % (arch, settings['Version'])

    def compile_flags(self, arch: str, language: str) -> list:
        flags = ['-target', self.target(arch), '-isysroot', self.sdk, '-fno-modules', '-nostdinc++',
                 '-Wno-everything', '-ferror-limit=0']
        if language == 'objc':
            flags = ['-x', 'objective-c++', '-std=gnu++20', '-fobjc-arc'] + flags
        elif language == 'c':
            # C, for the census (census.py) only: the SDK read as a C unit reads it.
            flags = ['-x', 'c', '-std=gnu17'] + [flag for flag in flags if flag != '-nostdinc++']
        elif language == 'objc-c':
            # Objective-C (a .m unit), for the census only.
            flags = ['-x', 'objective-c', '-std=gnu17', '-fobjc-arc'] + [flag for flag in flags if flag != '-nostdinc++']
        else:
            flags = ['-x', 'c++', '-std=gnu++20'] + flags
        return flags


def umbrella_text(headers: Iterable[str], plain: Iterable[str]) -> str:
    """Every header; those outside `plain` hold Objective-C and are read in Objective-C++ only."""
    headers, plain = sorted(headers), set(plain)
    lines = ['// The SDK headers our sources include (tools/macos_api/roots.txt), for the probes.']
    lines += ['#include <%s>' % header for header in headers if header in plain]
    lines += ['#ifdef __OBJC__'] + ['#include <%s>' % header for header in headers if header not in plain] + ['#endif']
    return '\n'.join(lines) + '\n'


def existing_headers(sdk: str, headers: Iterable[str]) -> list:
    """The header names that exist in the SDK: usr/include/<name>, or <Framework>/<file> under
    System/Library/Frameworks/<Framework>.framework/Headers (sub-frameworks included)."""
    root = pathlib.Path(sdk)
    found = []
    for header in sorted(set(headers)):
        if (root / 'usr/include' / header).is_file():
            found.append(header)
            continue
        if '/' in header:
            framework, rest = header.split('/', 1)
            base = root / 'System/Library/Frameworks' / (framework + '.framework') / 'Headers' / rest
            if base.is_file():
                found.append(header)
                continue
            # Sub-frameworks (ApplicationServices' HIServices, CoreServices' CarbonCore).
            nested = list((root / 'System/Library/Frameworks').glob(
                '*.framework/Frameworks/%s.framework/Headers/%s' % (framework, rest)))
            if nested:
                found.append(header)
    return found


def self_contained(toolchain: 'Toolchain', headers: Iterable[str], work: pathlib.Path, language: str) -> list:
    """The headers that compile when included alone in `language`. In Objective-C++ the others are parts another header includes in
    its own order (unwind.h's unwind_itanium.h and unwind_arm_ehabi.h, one per ABI), so the umbrella
    leaves them to it."""
    def compiles(entry: tuple) -> bool:
        index, header = entry
        source = work / ('alone-%d.mm' % index)
        source.write_text('#include <%s>\n' % header, encoding='utf-8')
        result = run([toolchain.clangxx] + toolchain.compile_flags('arm64', language) +
                     ['-fsyntax-only', str(source)], check=False)
        source.unlink()
        return result.returncode == 0
    listed = sorted(headers)
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        kept = list(pool.map(compiles, enumerate(listed)))
    return [header for header, keep in zip(listed, kept) if keep]


def ast_dump(toolchain: Toolchain, arch: str, language: str, umbrella: pathlib.Path,
             out: pathlib.Path) -> pathlib.Path:
    # -fno-builtin: a library function the SDK declares keeps the type the SDK writes. With builtins
    # on, clang gives its declaration the builtin's signature, spelled with clang's own sugar
    # (`__size_t (void *, __size_t, __size_t, FILE *)` for fread, restrict dropped), which no SDK
    # header declares (language_words.json's sugar; generate.sugar_spellings).
    run([toolchain.clangxx] + toolchain.compile_flags(arch, language) +
        ['-fno-builtin', '-fsyntax-only', '-Xclang', '-ast-dump=json', str(umbrella)], stdout_path=out)
    return out


def parse_macro_definitions(text: str) -> dict:
    """{name: {'file': header, 'function_like': bool}} from `-E -dD` output: only each
    directive's name, whether a parameter list follows, and the line marker before it."""
    macros = {}
    current = ''
    for line in text.splitlines():
        marker = LINE_MARKER.match(line)
        if marker:
            current = json.loads('"' + marker.group(2) + '"')
            continue
        match = DEFINE.match(line)
        if match:
            macros[match.group(1)] = {'file': current, 'function_like': match.group(2) is not None}
    return macros


def predefined_macros(toolchain: Toolchain, architectures: Iterable[str]) -> set:
    """What the compiler defines before any header, in any of our four languages: never ours to define."""
    names = set()
    for arch in architectures:
        for language in ('objc', 'plain', 'c', 'objc-c'):
            output = run([toolchain.clangxx] + toolchain.compile_flags(arch, language) + ['-E', '-dM', '/dev/null']).stdout
            names |= {line.split()[1].split('(')[0] for line in output.decode('utf-8').splitlines() if line.startswith('#define ')}
    return names


def macro_names(toolchain: Toolchain, arch: str, umbrella: pathlib.Path, work: pathlib.Path) -> dict:
    out = work / ('macros-%s.txt' % arch)
    run([toolchain.clangxx] + toolchain.compile_flags(arch, 'objc') + ['-E', '-dD', str(umbrella)],
        stdout_path=out)
    return parse_macro_definitions(out.read_text(encoding='utf-8', errors='replace'))


def include_listings(toolchain: Toolchain, arch: str, language: str, headers: Iterable[str], work: pathlib.Path,
                     parse, prelude: str = '') -> dict:
    """{header: parse(listing)} of a unit that includes only that header (after `prelude`, our own
    lines), preprocessed with its include directives and macro definitions shown (`-E -dD -dI`).
    The parser keeps line markers, directive names and lines, and macro names with a hash of each
    body; the listing itself is deleted."""
    def one(entry: tuple):
        index, header = entry
        stem = 'listing-%s-%s-%d' % (arch, language, index)
        source = work / (stem + '.mm')
        out = work / (stem + '.txt')
        source.write_text(prelude + '#include <%s>\n' % header, encoding='utf-8')
        run([toolchain.clangxx] + toolchain.compile_flags(arch, language) + ['-E', '-dD', '-dI', str(source)],
            stdout_path=out)
        parsed = parse(out.read_text(encoding='utf-8', errors='replace'))
        source.unlink()
        out.unlink()
        return parsed
    listed = sorted(headers)
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        parsed = list(pool.map(one, enumerate(listed)))
    return dict(zip(listed, parsed))


def feature_values(toolchain: Toolchain, arch: str, language: str, work: pathlib.Path, names: Iterable[str]) -> dict:
    """{name: its value, '' when defined empty, None when undefined} after <sys/cdefs.h> and
    <Availability.h>, as the variant compiles: a name is a macro, or a `__has_feature(...)` test
    (its value 0 or 1)."""
    names = list(names)
    lines = ['#include <sys/cdefs.h>', '#include <Availability.h>']
    for index, name in enumerate(names):
        if '(' in name or name == '__has_ptrcheck':
            lines += ['#if %s' % name, 'stxmac_feature %d 1' % index, '#else', 'stxmac_feature %d 0' % index, '#endif']
        else:
            lines += ['#ifdef %s' % name, 'stxmac_feature %d = %s' % (index, name), '#endif']
    source = work / ('features-%s-%s.mm' % (arch, language))
    source.write_text('\n'.join(lines) + '\n', encoding='utf-8')
    result = run([toolchain.clangxx] + toolchain.compile_flags(arch, language) + ['-E', '-P', str(source)])
    source.unlink()
    found = {name: None for name in names}
    for line in result.stdout.decode('utf-8', 'replace').splitlines():
        match = re.match(r'^stxmac_feature (\d+) (=\s*)?(.*)$', line.strip())
        if match:
            found[names[int(match.group(1))]] = ' '.join(match.group(3).split())
    return found


def failing_lines(stderr: str, source_name: str) -> set:
    lines = set()
    for line in stderr.splitlines():
        match = ERROR_LINE.match(line)
        if match and match.group(1).endswith(source_name):
            lines.add(int(match.group(2)))
    return lines


def trial(toolchain: Toolchain, arch: str, language: str, umbrella: pathlib.Path, work: pathlib.Path,
          name: str, candidates: dict, extra_flags: Iterable[str] = (), prefix: str = '') -> dict:
    """Of {key: line text}, the candidates whose line compiles after the umbrella (and `prefix`,
    fixed text of our own). Rounds drop every failing line until a round has none (at most 8)."""
    remaining = dict(candidates)
    head = ['#include "%s"' % umbrella] + (prefix.rstrip('\n').split('\n') if prefix else [])
    for _ in range(8):
        if not remaining:
            return remaining
        keys = sorted(remaining)
        source = work / ('%s.mm' % name)
        source.write_text('\n'.join(head + [remaining[key] for key in keys]) + '\n', encoding='utf-8')
        result = run([toolchain.clangxx] + toolchain.compile_flags(arch, language) + list(extra_flags) +
                     ['-fsyntax-only', str(source)], check=False)
        if result.returncode == 0:
            return remaining
        failed = failing_lines(result.stderr.decode('utf-8', 'replace'), source.name)
        if not failed or any(line <= len(head) for line in failed):
            raise ProbeError('trial %s fails outside its candidate lines:\n%s'
                             % (name, result.stderr.decode('utf-8', 'replace')[-4000:]))
        for line in failed:
            index = line - len(head) - 1
            if 0 <= index < len(keys):
                remaining.pop(keys[index], None)
    raise ProbeError('trial %s did not settle' % name)


def declared_types(toolchain: Toolchain, arch: str, language: str, umbrella: pathlib.Path,
                   work: pathlib.Path, name: str, lines: dict) -> dict:
    """{key: (qualType, desugaredQualType)} of `stxmac_<name>_<key>` variables declared by lines."""
    source = work / ('%s.mm' % name)
    keys = sorted(lines)
    source.write_text('#include "%s"\n' % umbrella + '\n'.join(lines[key] for key in keys) + '\n',
                      encoding='utf-8')
    out = work / ('%s.json' % name)
    run([toolchain.clangxx] + toolchain.compile_flags(arch, language) +
        ['-fsyntax-only', '-Xclang', '-ast-dump=json', '-Xclang', '-ast-dump-filter=stxmac_' + name + '_',
         str(source)], stdout_path=out)
    return parse_filtered_dump(out.read_text(encoding='utf-8'), 'stxmac_' + name + '_')


def parse_filtered_dump(text: str, prefix: str) -> dict:
    """The filtered dump is a sequence of JSON objects (one per matching declaration)."""
    decoder = json.JSONDecoder()
    result = {}
    index = 0
    length = len(text)
    while index < length:
        while index < length and text[index] in ' \t\r\n':
            index += 1
        if index >= length:
            break
        if text[index] != '{':
            # "Dumping <name>:" headers between the objects.
            newline = text.find('\n', index)
            index = length if newline < 0 else newline + 1
            continue
        node, index = decoder.raw_decode(text, index)
        name = node.get('name', '')
        if name.startswith(prefix):
            spelling = node.get('type', {})
            result[name[len(prefix):]] = (spelling.get('qualType', ''),
                                          spelling.get('desugaredQualType', spelling.get('qualType', '')))
    return result


# --- the values program --------------------------------------------------------------------------
VALUES_PRELUDE = r'''
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
static void stxmac_u(const char *key, __UINT64_TYPE__ value, int negative) {
    printf("%s\tint\t%d\t%llu\n", key, negative, value);
}
static void stxmac_f(const char *key, double value) {
    __UINT64_TYPE__ bits; memcpy(&bits, &value, sizeof bits);
    printf("%s\tfloat\t%016llx\n", key, bits);
}
static void stxmac_s(const char *key, const char *text, __SIZE_TYPE__ size) {
    printf("%s\tstring\t", key);
    for (__SIZE_TYPE__ index = 0; index < size; ++index) { printf("%02x", (unsigned char)text[index]); }
    printf("\n");
}
static void stxmac_p(const char *key, const void *pointer) {
    Dl_info info; memset(&info, 0, sizeof info);
    const char *symbol = "";
    __UINT64_TYPE__ offset = 0;
    /* Only a library's own symbol names an address: a pointer into this program is not one. */
    if (pointer != 0 && dladdr(pointer, &info) != 0 && info.dli_sname != 0 && info.dli_saddr != 0 &&
        info.dli_fname != 0 && (strncmp(info.dli_fname, "/usr/lib/", 9) == 0 ||
                                strncmp(info.dli_fname, "/System/", 8) == 0)) {
        symbol = info.dli_sname;
        offset = (__UINT64_TYPE__)((const char *)pointer - (const char *)info.dli_saddr);
    }
    printf("%s\tpointer\t%llu\t%s\t%llu\n", key, (__UINT64_TYPE__)(__UINTPTR_TYPE__)pointer, symbol, offset);
}
static void stxmac_b(const char *key, const void *bytes, __SIZE_TYPE__ size) {
    printf("%s\tbytes\t", key);
    for (__SIZE_TYPE__ index = 0; index < size; ++index) { printf("%02x", ((const unsigned char *)bytes)[index]); }
    printf("\n");
}
'''


def values_source(umbrella: pathlib.Path, statements: list) -> str:
    return ('#include "%s"\n' % umbrella + VALUES_PRELUDE + 'int main(void) {\n' +
            ''.join('    %s\n' % statement for statement in statements) + '    return 0;\n}\n')


def parse_values(text: str) -> dict:
    values = {}
    for line in text.splitlines():
        parts = line.split('\t')
        if len(parts) < 3:
            continue
        key, kind = parts[0], parts[1]
        if kind == 'int':
            magnitude = int(parts[3])
            values[key] = ('int', magnitude - (1 << 64) if parts[2] == '1' else magnitude)
        elif kind == 'float':
            values[key] = ('float', parts[2])
        elif kind == 'string':
            values[key] = ('string', bytes.fromhex(parts[2]))
        elif kind == 'pointer':
            values[key] = ('pointer', int(parts[2]), parts[3], int(parts[4]))
        elif kind == 'bytes':
            values[key] = ('bytes', bytes.fromhex(parts[2]))
    return values


def build_and_run(toolchain: Toolchain, arch: str, language: str, source: pathlib.Path,
                  executable: pathlib.Path, link_flags: Iterable[str]) -> str:
    flags = toolchain.compile_flags(arch, language)
    run([toolchain.clangxx] + flags + [str(source), '-o', str(executable)] + list(link_flags))
    command = [str(executable)]
    if arch == 'x86_64' and os.uname().machine == 'arm64':
        command = ['arch', '-x86_64'] + command
    return run(command).stdout.decode('utf-8')


def values(toolchain: Toolchain, arch: str, umbrella: pathlib.Path, work: pathlib.Path, statements: list,
           link_flags: Iterable[str], name: str = 'values') -> dict:
    source = work / ('%s-%s.mm' % (name, arch))
    source.write_text(values_source(umbrella, statements), encoding='utf-8')
    output = build_and_run(toolchain, arch, 'objc', source, work / ('%s-%s' % (name, arch)), link_flags)
    return parse_values(output)


# --- symbols -------------------------------------------------------------------------------------
def symbols_source(umbrella: pathlib.Path, names: list, raw: list, classes: list) -> str:
    """A table of the address of every C name (spelling probe), raw symbol names declared by asm
    label, and a class reference per Objective-C class (weak-import probe)."""
    lines = ['#include "%s"' % umbrella]
    for index, symbol in enumerate(raw):
        lines.append('extern "C" char stxmac_raw_%d __asm__("%s");' % (index, symbol))
    lines.append('extern "C" __attribute__((used)) const void *const stxmac_refs[] = {')
    for name in names:
        lines.append('    (const void *)&%s,' % name)
    for index in range(len(raw)):
        lines.append('    (const void *)&stxmac_raw_%d,' % index)
    lines.append('    0};')
    for index, name in enumerate(classes):
        lines.append('extern "C" __attribute__((used)) const void *stxmac_class_%d(void) '
                     '{ return (__bridge const void *)[%s class]; }' % (index, name))
    lines.append('int main(void) { return stxmac_refs[0] == 0; }')
    return '\n'.join(lines) + '\n'


def parse_relocations(text: str) -> dict:
    """{section: [(address, symbol)]} from `llvm-objdump --macho -r`."""
    sections = {}
    current = None
    for line in text.splitlines():
        header = RELOCATION_SECTION.match(line.strip())
        if header:
            current = '%s,%s' % (header.group(1).strip(), header.group(2).strip())
            sections[current] = []
            continue
        parts = line.split()
        if current is None or len(parts) < 7 or not re.fullmatch(r'[0-9a-fA-F]+', parts[0]):
            continue
        sections[current].append((int(parts[0], 16), parts[-1]))
    return sections


def parse_weak_undefined(text: str) -> set:
    """Weak-import undefined symbols from `llvm-nm -m`."""
    weak = set()
    for line in text.splitlines():
        if '(undefined)' in line and 'weak' in line.split('(undefined)', 1)[1].split('external')[0]:
            weak.add(line.split()[-1])
    return weak


def library_short_name(path: str) -> str:
    """The short name llvm-objdump's bind table uses for a library (its guess from the install
    name): the framework's name, or the file name without lib's version and extension."""
    match = re.search(r'/([A-Za-z0-9_]+)\.framework/', path)
    if match:
        return match.group(1)
    base = path.rsplit('/', 1)[-1]
    base = re.sub(r'\.dylib$', '', base)
    base = re.sub(r'\.[A-Z]$', '', base)
    return base


def parse_dylibs_used(text: str) -> dict:
    libraries = {}
    for line in text.splitlines():
        match = DYLIB_USED.match(line)
        if match:
            libraries[match.group(1)] = {'compatibility_version': match.group(2), 'current_version': match.group(3)}
    return libraries


def parse_binds(text: str) -> dict:
    """{symbol: short library name} from `llvm-objdump --macho --bind --lazy-bind --weak-bind`."""
    binds = {}
    for line in text.splitlines():
        parts = line.split()
        if not parts or not parts[0].startswith('__') or not parts[-1].startswith('_'):
            continue
        if len(parts) >= 7:
            binds.setdefault(parts[-1], parts[-2])   # bind: segment section address type addend dylib symbol
        elif len(parts) == 5:
            binds.setdefault(parts[-1], parts[3])    # lazy bind: segment section address dylib symbol
    return binds


def symbols(toolchain: Toolchain, arch: str, umbrella: pathlib.Path, work: pathlib.Path, names: list,
            raw: list, classes: list, link_flags: Iterable[str]) -> dict:
    """{'spellings': {name: symbol}, 'raw': {raw: symbol}, 'weak': set, 'install': {symbol: path},
    'libraries': {path: versions}} for one architecture."""
    source = work / ('symbols-%s.mm' % arch)
    source.write_text(symbols_source(umbrella, names, raw, classes), encoding='utf-8')
    obj = work / ('symbols-%s.o' % arch)
    run([toolchain.clangxx] + toolchain.compile_flags(arch, 'objc') + ['-c', str(source), '-o', str(obj)])
    relocations = parse_relocations(run([toolchain.tool('llvm-objdump'), '--macho', '-r', str(obj)]).stdout
                                    .decode('utf-8'))
    entries = None
    for section, items in relocations.items():
        if len(items) == len(names) + len(raw):
            entries = sorted(items)
    if entries is None:
        raise ProbeError('no relocation section of %d entries in %s' % (len(names) + len(raw), obj))
    # Each pointer is eight bytes; the table's relocations, by address, are the names in order.
    spellings = {}
    for index, name in enumerate(names):
        spellings[name] = entries[index][1]
    raw_spellings = {}
    for index, symbol in enumerate(raw):
        raw_spellings[symbol] = entries[len(names) + index][1]
    weak = parse_weak_undefined(run([toolchain.tool('llvm-nm'), '-m', str(obj)]).stdout.decode('utf-8'))
    executable = work / ('symbols-%s' % arch)
    run([toolchain.clangxx, '-target', toolchain.target(arch), '-isysroot', toolchain.sdk, str(obj), '-o',
         str(executable), '-Wl,-undefined,dynamic_lookup', '-Wl,-no_fixup_chains'] + list(link_flags))
    binds = parse_binds(run([toolchain.tool('llvm-objdump'), '--macho', '--bind', '--lazy-bind', '--weak-bind',
                             str(executable)]).stdout.decode('utf-8'))
    libraries = parse_dylibs_used(run([toolchain.tool('llvm-objdump'), '--macho', '--dylibs-used',
                                       str(executable)]).stdout.decode('utf-8'))
    by_short = {library_short_name(path): path for path in libraries}
    install = {}
    for symbol, short in binds.items():
        if short in by_short:
            install[symbol] = by_short[short]
    # A symbol introduced after the minimum is hidden from a link at the minimum ($ld$hide in the
    # SDK's stubs), so it binds nowhere there. The same object linked at the SDK's version binds it;
    # only symbols the first link left unbound take their install name from the second.
    newer = work / ('symbols-%s-sdk' % arch)
    run([toolchain.clangxx, '-target', toolchain.sdk_target(arch), '-isysroot', toolchain.sdk, str(obj), '-o',
         str(newer), '-Wl,-undefined,dynamic_lookup', '-Wl,-no_fixup_chains'] + list(link_flags))
    newer_binds = parse_binds(run([toolchain.tool('llvm-objdump'), '--macho', '--bind', '--lazy-bind',
                                   '--weak-bind', str(newer)]).stdout.decode('utf-8'))
    newer_libraries = parse_dylibs_used(run([toolchain.tool('llvm-objdump'), '--macho', '--dylibs-used',
                                             str(newer)]).stdout.decode('utf-8'))
    newer_short = {library_short_name(path): path for path in newer_libraries}
    for symbol, short in newer_binds.items():
        if symbol not in install and short in newer_short:
            path = newer_short[short]
            install[symbol] = path
            libraries.setdefault(path, newer_libraries[path])
    return {'spellings': spellings, 'raw': raw_spellings, 'weak': weak, 'install': install,
            'libraries': libraries}


TBD_LINE = re.compile(r'^(\s*)(-\s+)?([A-Za-z][A-Za-z0-9-]*):\s*(.*)$')
TBD_SYMBOL_KEYS = ('symbols', 'weak-symbols', 'thread-local-symbols')
TBD_SECTIONS = ('exports', 'reexports', 'reexported-libraries')
# The stub targets each architecture links against: arm64 programs link arm64e stubs.
TBD_TARGETS = {'arm64': {'arm64-macos', 'arm64e-macos'}, 'x86_64': {'x86_64-macos'}}
SYSTEM_INSTALL_NAME = '/usr/lib/libSystem.B.dylib'


def tbd_flow_items(value: str) -> list:
    """The items of a YAML flow list (`[ a, 'b$c' ]`), quotes removed."""
    inner = value.strip()
    if not (inner.startswith('[') and inner.endswith(']')):
        raise ProbeError('not a flow list: %s' % value[:60])
    items = []
    for item in inner[1:-1].split(','):
        item = item.strip()
        if len(item) >= 2 and item[0] == item[-1] and item[0] in '\'"':
            item = item[1:-1]
        if item:
            items.append(item)
    return items


def parse_tbd(text: str) -> list:
    """The documents of a text stub (tapi-tbd v4): each {'install': name, 'exports': [(targets,
    symbols)], 'reexported': [(targets, install names)]}. Only these keys are read."""
    documents, document, section, entry = [], None, None, None
    logical, pending = [], ''
    for line in text.splitlines():
        if pending:
            pending += ' ' + line.strip()
            if ']' in line:
                logical.append(pending)
                pending = ''
            continue
        match = TBD_LINE.match(line)
        if match and match.group(4).startswith('[') and ']' not in match.group(4):
            pending = line
            continue
        logical.append(line)
    for line in logical:
        if line.startswith('---'):
            document = {'install': '', 'exports': [], 'reexported': []}
            documents.append(document)
            section = None
            continue
        match = TBD_LINE.match(line)
        if document is None or not match:
            continue
        indent, dash, key, value = match.groups()
        if not indent and not dash:
            section = key if key in TBD_SECTIONS else None
            if key == 'install-name':
                document['install'] = value.strip().strip('\'"')
            continue
        if section is None:
            continue
        if dash:
            entry = {'targets': set(), 'items': []}
            document['reexported' if section == 'reexported-libraries' else 'exports'].append(entry)
        if entry is None:
            continue
        if key == 'targets':
            entry['targets'] = set(tbd_flow_items(value))
        elif (key in TBD_SYMBOL_KEYS and section != 'reexported-libraries') or \
                (key == 'libraries' and section == 'reexported-libraries'):
            entry['items'].extend(tbd_flow_items(value))
    return [{'install': d['install'],
             'exports': [(e['targets'], e['items']) for e in d['exports']],
             'reexported': [(e['targets'], e['items']) for e in d['reexported']]} for d in documents]


def tbd_exports(read_stub, arch: str, install: str = SYSTEM_INSTALL_NAME) -> set:
    """Every symbol `install` and the libraries it re-exports, transitively, list for `arch`.
    read_stub(install name) gives the text of that library's stub."""
    targets = TBD_TARGETS[arch]
    exported, seen, queue = set(), set(), [install]
    while queue:
        name = queue.pop()
        if name in seen:
            continue
        seen.add(name)
        for document in parse_tbd(read_stub(name)):
            if document['install'] != name:
                continue
            for entry_targets, symbols in document['exports']:
                if entry_targets & targets:
                    exported.update(symbols)
            for entry_targets, libraries in document['reexported']:
                if entry_targets & targets:
                    queue.extend(libraries)
    return exported


def sdk_stub_reader(sdk: str):
    """read_stub for tbd_exports: a library's stub in the SDK, beside where the install name points."""
    def read_stub(install: str) -> str:
        path = pathlib.Path(sdk + re.sub(r'\.dylib$', '.tbd', install))
        if not path.is_file():
            raise ProbeError('no text stub for %s at %s' % (install, path))
        return path.read_text(encoding='utf-8')
    return read_stub


def declared_symbols_source(umbrella: pathlib.Path, declarations: list) -> str:
    """Each (declaration, referenced C name) at file scope, then a table of the referenced names'
    addresses in order (declared_symbols)."""
    lines = ['#include "%s"' % umbrella]
    lines += [declaration for declaration, _ in declarations]
    lines.append('extern "C" __attribute__((used)) const void *const stxmac_declared_refs[] = {')
    lines += ['    (const void *)&%s,' % name for _, name in declarations]
    lines.append('    0};')
    return '\n'.join(lines) + '\n'


def table_symbols(relocations: dict, count: int) -> list:
    """The symbols of the one relocation section of count entries, by address (the table's order)."""
    found = [sorted(items) for items in relocations.values() if len(items) == count]
    if len(found) != 1:
        raise ProbeError('%d relocation sections of %d entries' % (len(found), count))
    return [symbol for _, symbol in found[0]]


def declared_symbols(toolchain: Toolchain, arch: str, umbrella: pathlib.Path, work: pathlib.Path,
                     declarations: list, name: str) -> list:
    """The symbol each (declaration, referenced name) gives its name, in order: an asm label a macro
    writes, a C linkage a macro opens, as the object file records them."""
    source = work / ('%s-%s.mm' % (name, arch))
    source.write_text(declared_symbols_source(umbrella, declarations), encoding='utf-8')
    obj = work / ('%s-%s.o' % (name, arch))
    run([toolchain.clangxx] + toolchain.compile_flags(arch, 'objc') + ['-c', str(source), '-o', str(obj)])
    relocations = parse_relocations(run([toolchain.tool('llvm-objdump'), '--macho', '-r', str(obj)]).stdout
                                    .decode('utf-8'))
    return table_symbols(relocations, len(declarations))


def call_lists(toolchain: Toolchain, arch: str, umbrella: pathlib.Path, work: pathlib.Path, bodies: dict,
               name: str) -> dict:
    """{key: [called symbols, in order]} of each body, compiled at -O1 as a function of ours."""
    keys = sorted(bodies)
    source = work / ('%s-%s.mm' % (name, arch))
    lines = ['#include "%s"' % umbrella]
    for index, key in enumerate(keys):
        lines.append('extern "C" __attribute__((used)) void stxmac_cl_%d(void) { %s }' % (index, bodies[key]))
    source.write_text('\n'.join(lines) + '\n', encoding='utf-8')
    listing = work / ('%s-%s.s' % (name, arch))
    run([toolchain.clangxx] + toolchain.compile_flags(arch, 'objc') + ['-O1', '-S', str(source), '-o', str(listing)])
    calls = call_targets(listing.read_text(encoding='utf-8'))
    return {key: calls.get('_stxmac_cl_%d' % index, []) for index, key in enumerate(keys)}


def recorder_values(toolchain: Toolchain, arch: str, umbrella: pathlib.Path, work: pathlib.Path,
                    definitions: list, statements: list, link_flags: Iterable[str], name: str) -> dict:
    """values(), with definitions of ours at file scope before main (functions the SDK declares
    and the statements' expansions call, which record their arguments)."""
    source = work / ('%s-%s.mm' % (name, arch))
    text = values_source(umbrella, statements)
    marker = 'int main(void) {\n'
    source.write_text(text.replace(marker, '\n'.join(definitions) + '\n' + marker, 1), encoding='utf-8')
    output = build_and_run(toolchain, arch, 'objc', source, work / ('%s-%s' % (name, arch)), link_flags)
    return parse_values(output)


SECTION_CONTENTS = re.compile(r'^Contents of section ([^,\s]+),([^:\s]+):$')
SECTION_LINE = re.compile(r'^\s*[0-9a-fA-F]+ ((?:[0-9a-fA-F]{2,8} ?){1,4})')


def parse_section_contents(text: str) -> dict:
    """{(segment, section): bytes} from `llvm-objdump -s`."""
    sections, current = {}, None
    for line in text.splitlines():
        header = SECTION_CONTENTS.match(line.strip())
        if header:
            current = (header.group(1), header.group(2))
            sections[current] = b''
            continue
        data = SECTION_LINE.match(line)
        if current is not None and data:
            sections[current] += bytes.fromhex(data.group(1).replace(' ', ''))
    return sections


def parse_section_types(text: str) -> dict:
    """{(segment, section): type} from `llvm-objdump --macho --private-headers` (S_CSTRING_LITERALS)."""
    types, name, segment = {}, None, None
    for line in text.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] == 'sectname':
            name, segment = parts[1], None
        elif len(parts) == 2 and parts[0] == 'segname' and name is not None:
            segment = parts[1]
        elif len(parts) == 2 and parts[0] == 'type' and name is not None and segment is not None:
            types[(segment, name)] = parts[1]
            name = segment = None
    return types


def literal_section(toolchain: Toolchain, arch: str, umbrella: pathlib.Path, work: pathlib.Path, body: str,
                    literal: bytes, name: str):
    """(segment, section, type) of the one section of the body's object holding the literal; None
    when none or several do."""
    source = work / ('%s-%s.mm' % (name, arch))
    source.write_text('#include "%s"\nextern "C" __attribute__((used)) void stxmac_ls(void) { %s }\n'
                      % (umbrella, body), encoding='utf-8')
    obj = work / ('%s-%s.o' % (name, arch))
    run([toolchain.clangxx] + toolchain.compile_flags(arch, 'objc') + ['-c', str(source), '-o', str(obj)])
    contents = parse_section_contents(run([toolchain.tool('llvm-objdump'), '-s', str(obj)]).stdout.decode('utf-8'))
    types = parse_section_types(run([toolchain.tool('llvm-objdump'), '--macho', '--private-headers', str(obj)])
                                .stdout.decode('utf-8'))
    holding = [key for key, data in sorted(contents.items()) if literal in data]
    if len(holding) != 1:
        return None
    return holding[0] + (types.get(holding[0], ''),)


def call_targets(text: str) -> dict:
    """{function label: [called symbols]} from an assembly listing."""
    calls = {}
    current = None
    for line in text.splitlines():
        if re.match(r'^_[A-Za-z0-9_]+:', line):
            current = line.split(':', 1)[0]
            calls[current] = []
            continue
        match = CALL_TARGET.match(line)
        if match and current is not None:
            calls[current].append(match.group(1))
    return calls


def lvalue_calls(toolchain: Toolchain, arch: str, umbrella: pathlib.Path, work: pathlib.Path,
                 names: list) -> dict:
    """For macros that are lvalues reached through a call (errno): {macro: called symbol}."""
    source = work / ('lvalue-calls-%s.mm' % arch)
    lines = ['#include "%s"' % umbrella]
    for index, name in enumerate(names):
        lines.append('extern "C" __attribute__((used)) void *stxmac_lc_%d(void) { return (void *)&(%s); }'
                     % (index, name))
    source.write_text('\n'.join(lines) + '\n', encoding='utf-8')
    listing = work / ('lvalue-calls-%s.s' % arch)
    run([toolchain.clangxx] + toolchain.compile_flags(arch, 'objc') + ['-O1', '-S', str(source), '-o',
                                                                         str(listing)])
    calls = call_targets(listing.read_text(encoding='utf-8'))
    result = {}
    for index, name in enumerate(names):
        targets = calls.get('_stxmac_lc_%d' % index, [])
        if len(targets) == 1:
            result[name] = targets[0]
    return result


# --- the Objective-C runtime ----------------------------------------------------------------------
def objc_source(umbrella: pathlib.Path, queries: list) -> str:
    lines = ['#include "%s"' % umbrella, '#include <objc/runtime.h>', '#include <stdio.h>',
             'static void stxmac_m(const char *owner, int protocol, int instance, const char *name) {',
             '    SEL selector = sel_registerName(name);',
             '    const char *types = 0;',
             '    if (protocol) {',
             '        Protocol *found = objc_getProtocol(owner);',
             '        if (found != 0) {',
             '            struct objc_method_description d = protocol_getMethodDescription(found, selector, YES, instance);',
             '            if (d.types == 0) { d = protocol_getMethodDescription(found, selector, NO, instance); }',
             '            types = d.types;',
             '        }',
             '    } else {',
             '        Class found = objc_getClass(owner);',
             '        Method method = 0;',
             '        if (found != 0) { method = instance ? class_getInstanceMethod(found, selector) : class_getClassMethod(found, selector); }',
             '        if (method != 0) { types = method_getTypeEncoding(method); }',
             '    }',
             '    printf("%s\\t%d\\t%d\\t%s\\t%s\\n", owner, protocol, instance, name, types ? types : "");',
             '}',
             'int main(void) {']
    for owner, protocol, instance, selector in queries:
        lines.append('    stxmac_m("%s", %d, %d, "%s");' % (owner, int(protocol), int(instance), selector))
    lines.append('    return 0;\n}')
    return '\n'.join(lines) + '\n'


def objc_methods(toolchain: Toolchain, arch: str, umbrella: pathlib.Path, work: pathlib.Path, queries: list,
                 link_flags: Iterable[str]) -> dict:
    source = work / ('objc-%s.mm' % arch)
    source.write_text(objc_source(umbrella, queries), encoding='utf-8')
    output = build_and_run(toolchain, arch, 'objc', source, work / ('objc-%s' % arch), link_flags)
    result = {}
    for line in output.splitlines():
        parts = line.split('\t')
        if len(parts) == 5:
            result[(parts[0], parts[1] == '1', parts[2] == '1', parts[3])] = parts[4]
    return result


def strip_offsets(encoding: str) -> str:
    """A method type encoding without its frame offsets (`v24@0:8@16` -> `v@:@`)."""
    # Digits after '[' (an array's count) or 'b' (a bit-field's width) are part of a type.
    return re.sub(r'(?<![\[0-9b])\d+', '', encoding)
