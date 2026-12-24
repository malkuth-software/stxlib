#!/usr/bin/env python3
"""Builds compiler-rt's AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer runtimes for macOS.

Usage (build_runtimes.sh runs it after the C++ runtimes and the builtins):
  python3 -I tools/macos_runtimes/build_sanitizers.py --llvm-src <llvm-project> --arch arm64 \
      --api <stxlib>/src/hosted/macos/api --runtimes <prefix> --work <dir> --out <prefix>/lib/darwin

The NUC builds every macOS target and the hosted Macs run what it built
(owner ruling, 2026-12-23), sanitizer runs included, so the runtimes those
runs load come from here too: libclang_rt.asan_osx_dynamic.dylib,
libclang_rt.ubsan_osx_dynamic.dylib and libclang_rt.tsan_osx_dynamic.dylib,
the three macOS has (its sanitizers are dynamic only). As build_builtins.py
does for the builtins, this reads compiler-rt's own source lists from each
component's CMakeLists.txt (not copied) and builds the one target: each
dylib is the objects compiler-rt's Darwin build links into it (interception,
sanitizer_common with its libc, coverage and symbolizer parts, lsan's common
part, ubsan, and the sanitizer's own sources), compiled against clang's
resource headers, STXlib's generated macOS declarations and the libc++
headers of --runtimes only, with compiler-rt's flags (no RTTI or exceptions
but in ubsan's C++ ABI part, hidden visibility, no builtins), and linked by
name (tools/macos_api/link_by_name.py) with ld64.lld, the hooks a program
may define left undefined as compiler-rt leaves them (its weak_symbols.txt
lists), install name @rpath/<name>. Nothing from Apple is read.

A source that does not compile fails the build and is named: the sanitizers
reach Mach, dyld and malloc-zone interfaces, so a missing declaration is a
generator gap (add the header to tools/macos_api/roots.txt and generate
again on a Mac).

A consumer links one with cmake/macos-from-linux.cmake's STXMAC_SANITIZE.
"""

import argparse
import concurrent.futures
import importlib.util
import pathlib
import re
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
_spec = importlib.util.spec_from_file_location('build_builtins', HERE / 'build_builtins.py')
build_builtins = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(build_builtins)

# The include path of every compile, relative to the LLVM source (macos_api/scan.py reads it too:
# what resolves there is compiler-rt's own, not a system header).
INCLUDE_DIRECTORIES = ('compiler-rt/lib', 'compiler-rt/include')
# (component directory under compiler-rt/lib, its CMakeLists.txt relative to it, the variables).
COMMON = [
    ('interception', 'CMakeLists.txt', ['INTERCEPTION_SOURCES']),
    ('sanitizer_common', 'CMakeLists.txt', ['SANITIZER_SOURCES', 'SANITIZER_LIBCDEP_SOURCES',
                                            'SANITIZER_COVERAGE_SOURCES', 'SANITIZER_SYMBOLIZER_SOURCES']),
]
RUNTIMES = {
    'asan': COMMON + [
        ('lsan', 'CMakeLists.txt', ['LSAN_COMMON_SOURCES']),
        ('ubsan', 'CMakeLists.txt', ['UBSAN_SOURCES']),
        ('asan', 'CMakeLists.txt', ['ASAN_SOURCES', 'ASAN_CXX_SOURCES']),
    ],
    'ubsan': COMMON + [
        ('ubsan', 'CMakeLists.txt', ['UBSAN_SOURCES', 'UBSAN_STANDALONE_SOURCES', 'UBSAN_CXXABI_SOURCES']),
    ],
    'tsan': COMMON + [
        ('ubsan', 'CMakeLists.txt', ['UBSAN_SOURCES']),
        ('tsan/rtl', 'CMakeLists.txt', ['TSAN_SOURCES', 'TSAN_CXX_SOURCES', 'TSAN_ASM_SOURCES']),
    ],
}
DEFINES = {'asan': ['-DASAN_DYNAMIC=1'], 'ubsan': [], 'tsan': []}
WEAK_SYMBOLS = {
    'asan': ['asan/weak_symbols.txt', 'lsan/weak_symbols.txt', 'sanitizer_common/weak_symbols.txt',
             'ubsan/weak_symbols.txt'],
    'ubsan': ['sanitizer_common/weak_symbols.txt', 'ubsan/weak_symbols.txt'],
    'tsan': ['sanitizer_common/weak_symbols.txt', 'ubsan/weak_symbols.txt'],
}
# Another system's entry points or a static runtime's start-up object; the rest guard themselves with
# SANITIZER_APPLE and compile to nothing for another system.
NOT_FOR_MACOS = re.compile(r'(_win|_fuchsia|_rtems|_solaris|_netbsd|_preinit|dll_thunk|dynamic_runtime_thunk'
                           r'|weak_interception|_emscripten|_haiku)[^/]*$')
CXXABI_VARIABLE = 'UBSAN_CXXABI_SOURCES'


def sources_of(lib: pathlib.Path, runtime: str, arch: str) -> list:
    """[(path, rtti)] in link order, each source once."""
    chosen: dict[str, bool] = {}
    for directory, cmake, variables in RUNTIMES[runtime]:
        listing = lib / directory / cmake
        if not listing.is_file():
            raise SystemExit('build_sanitizers: no %s' % listing)
        lists = build_builtins.source_lists(listing.read_text(encoding='utf-8'))
        for variable in variables:
            items = lists.get(variable, [])
            if not items and variable != 'TSAN_ASM_SOURCES':
                raise SystemExit('build_sanitizers: %s lists no %s (compiler-rt changed its lists)'
                                 % (listing, variable))
            for item in items:
                if NOT_FOR_MACOS.search(item):
                    continue
                if item.endswith('.S') and not (('aarch64' in item) == (arch == 'arm64')):
                    continue
                path = lib / directory / item
                if not path.is_file():
                    raise SystemExit('build_sanitizers: %s lists %s, which is absent' % (listing, item))
                chosen.setdefault(str(path), variable == CXXABI_VARIABLE)
    return list(chosen.items())


def weak_flags(lib: pathlib.Path, runtime: str) -> list:
    flags = []
    for listing in WEAK_SYMBOLS[runtime]:
        path = lib / listing
        if not path.is_file():
            continue
        for line in path.read_text(encoding='utf-8').splitlines():
            name = line.strip()
            if name and not name.startswith('#'):
                flags.append('-Wl,-U,' + name)
    return flags


def run_one(command: list) -> tuple[list, int, str]:
    result = subprocess.run(command, capture_output=True, text=True)
    return command, result.returncode, result.stderr


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--llvm-src', required=True)
    parser.add_argument('--arch', required=True, choices=sorted(build_builtins.ARCH_LISTS))
    parser.add_argument('--api', required=True)
    parser.add_argument('--runtimes', required=True, help='the prefix with include/c++/v1 and lib/*.a')
    parser.add_argument('--work', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--llvm-bin', default='')
    parser.add_argument('--jobs', type=int, default=8)
    arguments = parser.parse_args()
    lib, include = (pathlib.Path(arguments.llvm_src) / directory for directory in INCLUDE_DIRECTORIES)
    api = pathlib.Path(arguments.api)
    runtimes = pathlib.Path(arguments.runtimes)
    bin_dir = pathlib.Path(arguments.llvm_bin) if arguments.llvm_bin else pathlib.Path(shutil.which('clang')).parent
    clang = str(bin_dir / 'clang')
    resource = subprocess.run([clang, '-print-resource-dir'], check=True, capture_output=True,
                              text=True).stdout.strip()
    target = '%s-apple-macos14.0' % arguments.arch
    work = pathlib.Path(arguments.work)
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    out = pathlib.Path(arguments.out)
    out.mkdir(parents=True, exist_ok=True)
    driver = ['--no-default-config', '-target', target, '-mlinker-version=1167']
    c_headers = ['-nostdinc', '-isystem', resource + '/include', '-isystem', str(api / 'include')]
    cxx_headers = ['-nostdinc', '-nostdinc++', '-isystem', str(runtimes / 'include/c++/v1'),
                   '-isystem', resource + '/include', '-isystem', str(api / 'include')]
    common = ['-I', str(lib), '-I', str(include), '-O3', '-g0', '-fPIC', '-fno-builtin', '-fno-stack-protector',
              '-fvisibility=hidden', '-fno-lto', '-fno-omit-frame-pointer', '-funwind-tables',
              '-ffunction-sections', '-fdata-sections', '-Wno-everything']
    for runtime in sorted(RUNTIMES):
        name = 'libclang_rt.%s_osx_dynamic.dylib' % runtime
        commands = []
        objects = []
        for index, (source, rtti) in enumerate(sources_of(lib, runtime, arguments.arch)):
            obj = work / runtime / ('%04d-%s.o' % (index, pathlib.Path(source).stem))
            obj.parent.mkdir(parents=True, exist_ok=True)
            if source.endswith('.S'):
                language = c_headers
            elif source.endswith('.c'):
                language = c_headers + ['-x', 'c', '-std=c11']
            else:
                language = cxx_headers + ['-x', 'c++', '-std=c++17', '-fno-exceptions',
                                          '-frtti' if rtti else '-fno-rtti', '-fvisibility-inlines-hidden']
            commands.append([clang] + driver + language + common + DEFINES[runtime] +
                            ['-c', source, '-o', str(obj)])
            objects.append(str(obj))
        failures = []
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, arguments.jobs)) as pool:
            for command, status, stderr in pool.map(run_one, commands):
                if status != 0:
                    failures.append((command[-3], stderr))
        for source, stderr in failures:
            print('build_sanitizers: %s (%s) does not compile:\n%s' % (source, runtime, stderr[-3000:]),
                  file=sys.stderr)
        if failures:
            return 1
        dylib = out / name
        link = [sys.executable, '-I', str(HERE.parent / 'macos_api/link_by_name.py'),
                '--table', str(api / 'install_names.json'), '--arch', arguments.arch, '--minimum', '14.0',
                '--nm', str(bin_dir / 'llvm-nm'), '--work', str(work / runtime / 'requests'), '--',
                clang] + driver + ['-dynamiclib', '-nostdlib', '-fuse-ld=lld',
                                   '--ld-path=' + str(bin_dir / 'ld64.lld'), '-Wl,-adhoc_codesign',
                                   '-Wl,-headerpad_max_install_names', '-install_name', '@rpath/' + name,
                                   '-o', str(dylib)] + objects + weak_flags(lib, runtime) + \
            [str(runtimes / 'lib/libc++abi.a'), str(runtimes / 'lib/libunwind.a'),
             str(runtimes / 'lib/libclang_rt.osx.a'), '-lSystem']
        _, status, stderr = run_one(link)
        if status != 0:
            print('build_sanitizers: %s does not link:\n%s' % (name, stderr[-6000:]), file=sys.stderr)
            return 1
        print('build_sanitizers: %d objects -> %s' % (len(objects), dylib))
    return 0


if __name__ == '__main__':
    sys.exit(main())
