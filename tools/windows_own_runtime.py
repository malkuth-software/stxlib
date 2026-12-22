#!/usr/bin/env python3
"""Build STXlib's own Windows runtime from this checkout, and prove a build used nothing else.

STXlib's and stx's Windows CI build for x86_64-pc-windows-msvc and aarch64-pc-windows-msvc on
STXlib's own runtime (owner, 2026-11-24: no MinGW, no Visual C++ tools, no Windows SDK;
2026-12-07: "building through stxlib runtime"). Only the compiler binaries come from the pinned
LLVM 23.1.7 (template_harness harness/windows_toolchain.json, restored by its windows-tools
action); every header and library comes from this checkout or what this tool builds from it.
GUI.Forms' tools/own_runtime.py does the same for GUI.Forms from the STXlib commit stx pins; this
is its STXlib side, with this checkout as the source.

  build     builds static libc++ 23.1.7 against STXlib's C and Windows API headers
            (tools/windows_libcxx/build_libcxx.sh, from the sha256-pinned LLVM source) into
            <out>/libcxx, then src/hosted/windows/own_runtime (the startup objects, the C++
            runtime, the C library with llvm-libc's portable core from the same LLVM source,
            the builtins and the import libraries) into <out>/own-runtime with
            cmake/windows-msvc-own.cmake in its bootstrap form. Each is built only when the
            stamp.json inside it does not record the same inputs (CI restores both from caches
            keyed by `key` before configuring, so a warm job builds neither). Prints the
            settings the toolchain reads; --github-env appends them to $GITHUB_ENV, with
            STXLIB_WINDOWS_TOOLCHAIN naming the toolchain file, so a consumer configures with
            -DCMAKE_TOOLCHAIN_FILE="$STXLIB_WINDOWS_TOOLCHAIN" alone.
  key       prints the two cache keys: libcxx_key= (the LLVM source, the architecture, the
            libc++ recipe and the C and Windows API headers it is built against) and
            runtime_key= (libc++'s stamp with the own runtime's sources, the toolchain file and
            this tool), and with --out libcxx_path= and runtime_path= (relative to the working
            directory); --github-output appends them to $GITHUB_OUTPUT.
  evidence  for a configured and built tree: the compiler's #include search list (clang -v),
            which must be libc++'s, clang's resource, STXlib's C library and Windows API
            directories and nothing else; the link commands (ninja -t commands), which must
            name stxlib_libc.lib and libc++.lib and no library in a MinGW, MSYS2, Visual C++
            or Windows SDK folder, nor ucrtbase.lib; every link map (-DGUI_FORMS_LINK_MAP=ON),
            none naming such a folder; and every program's and DLL's import table
            (llvm-objdump -p), none naming a C or C++ runtime DLL (ucrtbase.dll, any
            api-ms-win-crt-* forwarder, msvcrt.dll, vcruntime*, msvcp*, libc++.dll).

--arch x64 or arm64 picks the target (default: GUI_FORMS_WINDOWS_ARCH, else HARNESS_WINDOWS_ARCH,
else HARNESS_WINDOWS_NATIVE_ARCH, which the harness's restore writes, else x64). On a host other
than Windows the build is a cross build (CMAKE_SYSTEM_NAME Windows through wrapper toolchain
files that name clang, clang++ and lld-link), for checking the target on a Mac.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import urllib.request

ROOT: Path = Path(__file__).resolve().parents[1]
TOOLCHAIN: Path = ROOT / 'cmake/windows-msvc-own.cmake'
LLVM_VERSION: str = '23.1.7'
LLVM_SOURCE_URL: str = (f'https://github.com/llvm/llvm-project/releases/download/llvmorg-{LLVM_VERSION}/'
                        f'llvm-project-{LLVM_VERSION}.src.tar.xz')
# The same pin as GUI.Forms' tools/own_runtime.py.
LLVM_SOURCE_SHA256: str = 'dad1251bcc0b96000c6dc68097b571b7de9794cb77c30c0adbd35d297de6923c'
# The parts of the LLVM source a runtimes build of libc++ reads; libc/ is also the C library's
# portable core (src/hosted/windows/libc).
LLVM_SOURCE_PARTS: tuple[str, ...] = ('runtimes/', 'libcxx/', 'libcxxabi/', 'libc/', 'cmake/', 'llvm/cmake/',
                                      'llvm/utils/', 'third-party/')
# What libc++'s build reads from this checkout: its recipe and the headers it compiles against.
LIBCXX_INPUTS: tuple[str, ...] = ('tools/windows_libcxx', 'tools/windows_own_runtime.py', 'src/hosted/windows/crt',
                                 'src/hosted/windows/api/include')
# What the own runtime's build reads from this checkout besides libc++: its sources (the startup,
# the C++ runtime, the builtins, the import library definitions), the toolchain file and this tool.
RUNTIME_INPUTS: tuple[str, ...] = ('src/hosted/windows', 'src/hosted/windows_msvc_startup',
                                   'src/hosted/exceptions',
                                   'cmake/windows-msvc-own.cmake', 'tools/windows_own_runtime.py')
# The Windows targets: architecture -> (triple, CMAKE_SYSTEM_PROCESSOR).
ARCHES: dict[str, tuple[str, str]] = {'x64': ('x86_64-pc-windows-msvc', 'AMD64'),
                                      'arm64': ('aarch64-pc-windows-msvc', 'ARM64')}
# The archives and import libraries a usable own-runtime prefix holds (the toolchain checks the same).
REQUIRED_RUNTIME: tuple[str, ...] = ('stx_msvc_startup.lib', 'stxlib_msvc_runtime_static.lib',
                                     'stxlib_msvc_runtime_module.lib', 'stxlib_libc.lib', 'kernel32.lib')
# Folder names a header or library of a build may never come from: MinGW-w64 and MSYS2 trees (Git for
# Windows' mingw64 among them), the Windows SDK and Visual C++.
FORBIDDEN_FOLDERS: re.Pattern[str] = re.compile(
    r'mingw|msys64|clang64|windows kits|microsoft visual studio|vc[/\\]tools[/\\]msvc', re.IGNORECASE)
# The runtime DLLs an image of an own-runtime build may never import: Microsoft's C runtime and its
# api-ms-win-crt-* forwarders, the Visual C++ runtimes, MinGW's and LLVM's shared runtimes.
FORBIDDEN_IMPORTS: re.Pattern[str] = re.compile(
    r'ucrtbased?\.dll|api-ms-win-crt-.*\.dll|msvcrt\.dll|msvcr\d+d?\.dll|vcruntime\d+(_\d+)?d?\.dll|'
    r'msvcp\d+(_\w+)?d?\.dll|concrt\d+d?\.dll|libc\+\+\.dll|libunwind\.dll|libgcc_s.*\.dll|libstdc\+\+.*\.dll|'
    r'libwinpthread.*\.dll', re.IGNORECASE)


def run(*command: str | Path, cwd: Path | None = None, environment: dict[str, str] | None = None) -> None:
    print('+ ' + ' '.join(str(part) for part in command), flush=True)
    subprocess.run([str(part) for part in command], check=True, cwd=cwd, env=environment)


def default_arch() -> str:
    name: str
    for name in ('GUI_FORMS_WINDOWS_ARCH', 'HARNESS_WINDOWS_ARCH', 'HARNESS_WINDOWS_NATIVE_ARCH'):
        value: str = os.environ.get(name, '').strip().lower()
        if value:
            if value not in ARCHES:
                raise SystemExit(f'{name} is x64 or arm64, not {value}')
            return value
    return 'x64'


def windows_target(arch: str) -> str:
    """The triple to build for: GUI_FORMS_WINDOWS_TARGET, which the toolchain file reads too
    (cmake/windows-msvc-own.cmake), naming a compiler's stx target, else ARCHES' own."""
    target: str = ARCHES[arch][0]
    given: str = os.environ.get('GUI_FORMS_WINDOWS_TARGET', '').strip()
    if given in ('', target):
        return target
    if given != target.replace('-pc-', '-stx-'):
        raise SystemExit(f'GUI_FORMS_WINDOWS_TARGET is {given}, which is not a target for {arch}')
    return given


def tree_digest(relative: str) -> str:
    """The sha256 of every file under ROOT/relative (or of that file), by path and content."""
    base: Path = ROOT / relative
    files: list[Path] = [base] if base.is_file() else sorted(path for path in base.rglob('*') if path.is_file())
    digest: hashlib._Hash = hashlib.sha256()
    path: Path
    for path in files:
        digest.update(path.relative_to(ROOT).as_posix().encode('utf-8') + b'\0')
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def libcxx_stamp(arch: str) -> dict[str, str]:
    stamp: dict[str, str] = {'llvm': LLVM_SOURCE_SHA256, 'arch': arch}
    if windows_target(arch) != ARCHES[arch][0]:
        stamp['target'] = windows_target(arch)
    relative: str
    for relative in LIBCXX_INPUTS:
        stamp[relative] = tree_digest(relative)
    return stamp


def runtime_stamp(arch: str) -> dict[str, str]:
    stamp: dict[str, str] = {'libcxx': stamp_digest(libcxx_stamp(arch)), 'arch': arch}
    relative: str
    for relative in RUNTIME_INPUTS:
        stamp[relative] = tree_digest(relative)
    return stamp


def stamp_digest(stamp: dict[str, str]) -> str:
    return hashlib.sha256(json.dumps(stamp, sort_keys=True).encode('utf-8')).hexdigest()


def append_github(variable: str, lines: list[str]) -> None:
    target: str = os.environ.get(variable, '')
    if target:
        with open(target, 'a', encoding='utf-8') as output:
            for line in lines:
                output.write(line + '\n')


def command_key(arguments: argparse.Namespace) -> None:
    arch: str = arguments.arch
    libcxx: str = stamp_digest(libcxx_stamp(arch))
    runtime: str = stamp_digest(runtime_stamp(arch))
    print(f'libc++ key: LLVM {LLVM_VERSION}, {arch}: {libcxx}; own runtime: {runtime}', flush=True)
    lines: list[str] = [f'libcxx_key=stxlib-windows-libcxx-v2-{arch}-{libcxx}',
                        f'runtime_key=stxlib-windows-own-runtime-v1-{arch}-{runtime}']
    if arguments.out is not None:
        base: Path = Path(os.path.relpath(arguments.out.resolve(), Path.cwd()))
        lines.append('libcxx_path=' + (base / 'libcxx').as_posix())
        lines.append('runtime_path=' + (base / 'own-runtime').as_posix())
    if arguments.github_output:
        append_github('GITHUB_OUTPUT', lines)
    line: str
    for line in lines:
        print(line)


def fetch_llvm_source(work: Path) -> Path:
    """The LLVM source root, downloaded and checked against its sha256 once."""
    source: Path = work / f'llvm-project-{LLVM_VERSION}.src'
    if (source / 'runtimes/CMakeLists.txt').is_file():
        return source
    archive: Path = work / f'llvm-project-{LLVM_VERSION}.src.tar.xz'
    if not archive.is_file():
        print(f'downloading {LLVM_SOURCE_URL}', flush=True)
        partial: Path = archive.with_suffix('.partial')
        with urllib.request.urlopen(LLVM_SOURCE_URL, timeout=600) as response, partial.open('wb') as output:
            shutil.copyfileobj(response, output, 1 << 20)
        partial.replace(archive)
    digest: hashlib._Hash = hashlib.sha256()
    with archive.open('rb') as data:
        for block in iter(lambda: data.read(1 << 20), b''):
            digest.update(block)
    if digest.hexdigest() != LLVM_SOURCE_SHA256:
        archive.unlink()
        raise RuntimeError(f'{archive.name}: sha256 {digest.hexdigest()}, expected {LLVM_SOURCE_SHA256}')
    top: str = source.name + '/'
    with tarfile.open(archive, 'r:xz') as tar:
        members: list[tarfile.TarInfo] = [member for member in tar.getmembers()
                                          if member.name.startswith(top)
                                          and member.name[len(top):].startswith(LLVM_SOURCE_PARTS)]
        tar.extractall(work, members=members, filter='data')
    archive.unlink()
    return source


def lld_link_candidates(clang: Path) -> list[Path]:
    """Where lld-link may be, in the toolchain file's order: clang's bin directory, the same after
    its links are followed, Homebrew's lld@22 keg beside llvm@22. PATH comes after these."""
    bin_directory: Path = clang.parent
    real_bin: Path = clang.resolve().parent
    candidates: list[Path] = [bin_directory / 'lld-link', real_bin / 'lld-link',
                              bin_directory.parent.parent / 'lld@22/bin/lld-link']
    if len(real_bin.parents) >= 4:
        candidates.append(real_bin.parents[3] / 'opt/lld@22/bin/lld-link')
    return candidates


def cross_tools() -> dict[str, Path]:
    """clang, clang++ and lld-link for a cross build: clang and clang++ from PATH, lld-link from
    GUI_FORMS_LLD_LINK, else lld_link_candidates, else PATH. A tool not found is left out, and the
    toolchain file's own search reports it."""
    tools: dict[str, Path] = {}
    name: str
    for name in ('clang', 'clang++'):
        found: str | None = shutil.which(name)
        if found is not None:
            tools[name] = Path(found).absolute()
    given: str = os.environ.get('GUI_FORMS_LLD_LINK', '')
    if given:
        tools['lld-link'] = Path(given)
        return tools
    candidate: Path
    for candidate in lld_link_candidates(tools['clang']) if 'clang' in tools else []:
        if candidate.is_file() and os.access(candidate, os.X_OK):
            tools['lld-link'] = candidate
            return tools
    on_path: str | None = shutil.which('lld-link')
    if on_path is not None:
        tools['lld-link'] = Path(on_path).absolute()
    return tools


# The cache names each toolchain file gives its tools: cmake/windows-msvc-own.cmake (_gf) and
# tools/windows_libcxx/toolchain.cmake (_stx).
TOOL_ENTRIES: dict[str, tuple[str, str]] = {'clang': ('clang', 'LLVM C driver'),
                                            'clang++': ('clangxx', 'LLVM C++ driver'),
                                            'lld-link': ('lld_link', 'LLVM COFF linker')}


def cross_toolchain(path: Path, real: Path, prefix: str, arch: str) -> Path:
    """A toolchain file that names the Windows target system and this host's tools as cache
    entries, then reads real (every try_compile project rereads it with a fresh cache)."""
    tools: dict[str, Path] = cross_tools()
    lines: list[str] = ['set(CMAKE_SYSTEM_NAME Windows)', f'set(CMAKE_SYSTEM_PROCESSOR {ARCHES[arch][1]})']
    tool: str
    for tool, (suffix, description) in TOOL_ENTRIES.items():
        if tool in tools:
            lines.append(f'set({prefix}_{suffix} "{tools[tool].as_posix()}" CACHE FILEPATH "{description}")')
    lines.append(f'include("{real.as_posix()}")')
    path.write_text('\n'.join(lines) + '\n', encoding='utf-8')
    return path


def own_environment() -> dict[str, str]:
    """This process's environment without the settings a previous build appended: the own
    runtime's project and libc++ are built in the toolchain's bootstrap form, with no prefix."""
    environment: dict[str, str] = dict(os.environ)
    name: str
    for name in ('GUI_FORMS_OWN_RUNTIME_PREFIX', 'GUI_FORMS_OWN_RUNTIME_SOURCE', 'GUI_FORMS_LIBCXX_PREFIX'):
        environment.pop(name, None)
    return environment


def build_libcxx(out: Path, jobs: int, arch: str) -> Path:
    prefix: Path = out / 'libcxx'
    tools: Path = ROOT / 'tools/windows_libcxx'
    script: Path = tools / 'build_libcxx.sh'
    if platform.system() != 'Windows':
        # The script names its own toolchain file; the cross copy names a wrapper of it and keeps
        # the STXlib root it would compute.
        cross: Path = cross_toolchain(out / 'libcxx-cross.cmake', tools / 'toolchain.cmake', '_stx', arch)
        text: str = script.read_text(encoding='utf-8')
        text = text.replace('-DCMAKE_TOOLCHAIN_FILE="$here/toolchain.cmake"',
                            f'-DCMAKE_TOOLCHAIN_FILE="{cross.as_posix()}"')
        text = re.sub(r'^root=.*$', f'root="{ROOT.as_posix()}"', text, count=1, flags=re.MULTILINE)
        script = out / 'build_libcxx_cross.sh'
        script.write_text(text, encoding='utf-8')
    llvm_source: Path = fetch_llvm_source(out)
    # LLVM 23's libc++ selects /std:c++latest from the simulated ABI; clang++ targets the MSVC ABI
    # too but takes the GNU spelling -std=c++26. Correct the one option selector in the verified
    # extraction and leave ABI selection alone (GUI.Forms' tools/own_runtime.py does the same). A
    # retry may reuse this source directory.
    project: Path = llvm_source / 'libcxx/CMakeLists.txt'
    project_text: str = project.read_text(encoding='utf-8')
    selector: str = 'if (LIBCXX_TARGETING_CLANG_CL)'
    corrected: str = 'if (LIBCXX_TARGETING_CLANG_CL AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")'
    if project_text.count(selector) == 1:
        project.write_text(project_text.replace(selector, corrected), encoding='utf-8', newline='\n')
    elif project_text.count(corrected) != 1:
        raise RuntimeError('unexpected LLVM libc++ standard selection in ' + project.as_posix())
    # The own runtime owns exception records; LLVM 23's MSVC implementation uses a different record
    # owner and needs the Microsoft CRT headers. Replace only that translation unit fragment.
    shutil.copyfile(tools / 'exception_pointer_stx.ipp',
                    llvm_source / 'libcxx/src/support/runtime/exception_pointer_msvc.ipp')
    shutil.rmtree(prefix, ignore_errors=True)
    shutil.rmtree(out / 'libcxx-tree', ignore_errors=True)
    environment: dict[str, str] = dict(own_environment(), LLVM_SRC=llvm_source.as_posix(),
                                       BUILD_DIR=(out / 'libcxx-tree').as_posix(), PREFIX=prefix.as_posix(),
                                       JOBS=str(jobs), TARGET=windows_target(arch))
    run('sh', script, environment=environment)
    # The licence every image that embeds libc++ ships.
    shutil.copyfile(llvm_source / 'libcxx/LICENSE.TXT', prefix / 'LICENSE.TXT')
    # The libc++ build tree is not needed again; the source is, for the C library
    # (command_build removes it).
    shutil.rmtree(out / 'libcxx-tree', ignore_errors=True)
    return prefix


def build_own_runtime(libcxx: Path, out: Path, arch: str) -> Path:
    tree: Path = out / 'own-runtime'
    toolchain: Path = TOOLCHAIN
    if platform.system() != 'Windows':
        toolchain = cross_toolchain(out / 'own-runtime-cross.cmake', TOOLCHAIN, '_gf', arch)
    shutil.rmtree(tree, ignore_errors=True)
    llvm_source: Path = fetch_llvm_source(out)
    environment: dict[str, str] = own_environment()
    run('cmake', '-S', ROOT / 'src/hosted/windows/own_runtime', '-B', tree, '-G', 'Ninja',
        '-DCMAKE_BUILD_TYPE=Release', f'-DCMAKE_TOOLCHAIN_FILE={toolchain.as_posix()}',
        f'-DGUI_FORMS_WINDOWS_ARCH={arch}', f'-DGUI_FORMS_OWN_RUNTIME_SOURCE={ROOT.as_posix()}',
        f'-DGUI_FORMS_LIBCXX_PREFIX={libcxx.as_posix()}',
        f'-DSTXLIB_LLVM_LIBC_SOURCE={(llvm_source / "libc").as_posix()}', environment=environment)
    run('cmake', '--build', tree, environment=environment)
    missing: list[str] = [name for name in REQUIRED_RUNTIME if not (tree / 'lib' / name).is_file()]
    if missing:
        raise SystemExit('own runtime: ' + str(tree / 'lib') + ' lacks ' + ', '.join(missing))
    return tree


def settings(out: Path, arch: str) -> dict[str, str]:
    return {'GUI_FORMS_OWN_RUNTIME_SOURCE': ROOT.as_posix(),
            'GUI_FORMS_OWN_RUNTIME_PREFIX': (out / 'own-runtime').as_posix(),
            'GUI_FORMS_LIBCXX_PREFIX': (out / 'libcxx').as_posix(),
            'GUI_FORMS_WINDOWS_ARCH': arch,
            'STXLIB_WINDOWS_TOOLCHAIN': TOOLCHAIN.as_posix()}


def stamp_matches(folder: Path, stamp: dict[str, str], required: tuple[str, ...]) -> bool:
    """Whether folder/stamp.json records exactly these inputs and folder holds every required file."""
    path: Path = folder / 'stamp.json'
    return (path.is_file() and json.loads(path.read_text(encoding='utf-8')) == stamp
            and all((folder / name).is_file() for name in required))


def write_stamp(folder: Path, stamp: dict[str, str]) -> None:
    (folder / 'stamp.json').write_text(json.dumps(stamp, indent=2) + '\n', encoding='utf-8')


def command_build(arguments: argparse.Namespace) -> None:
    out: Path = arguments.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    arch: str = arguments.arch
    libcxx: Path = out / 'libcxx'
    stamp: dict[str, str] = libcxx_stamp(arch)
    if stamp_matches(libcxx, stamp, ('lib/libc++.lib', 'LICENSE.TXT')):
        print(f'libc++: reused (LLVM {LLVM_VERSION}, {arch})', flush=True)
    else:
        build_libcxx(out, arguments.jobs, arch)
        write_stamp(libcxx, stamp)
        print(f'libc++: built (LLVM {LLVM_VERSION}, {arch})', flush=True)
    runtime: Path = out / 'own-runtime'
    stamp = runtime_stamp(arch)
    if stamp_matches(runtime, stamp, tuple('lib/' + name for name in REQUIRED_RUNTIME)):
        print(f'own runtime: reused ({arch})', flush=True)
    else:
        build_own_runtime(libcxx, out, arch)
        write_stamp(runtime, stamp)
        print(f'own runtime: built from this checkout ({arch})', flush=True)
    # The LLVM source is not needed again once both are built.
    shutil.rmtree(out / f'llvm-project-{LLVM_VERSION}.src', ignore_errors=True)
    values: dict[str, str] = settings(out, arch)
    lines: list[str] = [f'{name}={value}' for name, value in values.items()]
    line: str
    for line in lines:
        print(line)
    if arguments.github_env:
        append_github('GITHUB_ENV', lines)


def cache_values(tree: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    line: str
    for line in (tree / 'CMakeCache.txt').read_text(encoding='utf-8', errors='replace').splitlines():
        match: re.Match[str] | None = re.match(r'^([A-Za-z0-9_]+):[A-Z]+=(.*)$', line)
        if match is not None:
            values[match.group(1)] = match.group(2)
    return values


def normal(path: str) -> str:
    return os.path.normcase(os.path.normpath(path.strip().replace('\\', '/'))).replace('\\', '/')


def check_include_list(tree: Path) -> list[str]:
    """Problems with the C++ #include search list the tree's compiler uses."""
    values: dict[str, str] = cache_values(tree)
    compiler: str = values['CMAKE_CXX_COMPILER']
    flags: list[str] = shlex.split(values.get('CMAKE_CXX_FLAGS', ''))
    target: str = values.get('CMAKE_CXX_COMPILER_TARGET', '') or ARCHES[default_arch()][0]
    result: subprocess.CompletedProcess[str] = subprocess.run(
        [compiler, f'--target={target}', *flags, '-v', '-E', '-x', 'c++', '-o', os.devnull, '-'],
        input='', capture_output=True, text=True, check=True)
    listing: list[str] = []
    inside: bool = False
    line: str
    for line in result.stderr.splitlines():
        if line.startswith('#include <...> search starts here:'):
            inside = True
        elif line.startswith('End of search list.'):
            inside = False
        elif inside:
            listing.append(line.strip())
    resource: str = subprocess.run([compiler, f'--target={target}', '-print-resource-dir'], capture_output=True,
                                   text=True, check=True).stdout.strip()
    source: str = values.get('GUI_FORMS_OWN_RUNTIME_SOURCE', '')
    expected: list[str] = [normal(values.get('GUI_FORMS_LIBCXX_PREFIX', '') + '/include/c++/v1'),
                           normal(resource + '/include'),
                           normal(source + '/src/hosted/windows/crt/include'),
                           normal(source + '/src/hosted/windows/api/include')]
    print('#include <...> search list (clang -v):', flush=True)
    for line in listing:
        print('  ' + line)
    if [normal(entry) for entry in listing] != expected:
        return ['the #include search list is not libc++, clang resource, STXlib C library, STXlib Windows API: '
                + '; '.join(listing)]
    return []


def check_link_commands(tree: Path) -> list[str]:
    """Problems in the tree's link commands (ninja -t commands). With -nostdlib and /NODEFAULTLIB a
    link reads only what its command names, so the commands are the complete list of libraries."""
    listing: str = subprocess.run(['ninja', '-C', str(tree), '-t', 'commands'], capture_output=True, text=True,
                                  check=True).stdout
    links: list[str] = [line for line in listing.splitlines() if '-fuse-ld=lld' in line or 'lld-link' in line]
    libraries: set[str] = set()
    problems: list[str] = []
    line: str
    for line in links:
        match: re.Match[str]
        for match in re.finditer(r'"([^"]+)"|(\S+)', line):
            token: str = match.group(1) or match.group(2)
            value: str = token.split(':', 1)[1] if token.upper().startswith('/LIBPATH:') else token
            if value.lower().endswith(('.lib', '.a')) or token.upper().startswith('/LIBPATH:'):
                if FORBIDDEN_FOLDERS.search(value):
                    problems.append('a link names ' + value)
                libraries.add(Path(value.replace('\\', '/')).name.lower())
    print(f'link commands: {len(links)}; libraries named: {", ".join(sorted(libraries))}', flush=True)
    if not links:
        problems.append('no link command in ' + str(tree))
    required: str
    for required in ('stxlib_libc.lib', 'libc++.lib'):
        if links and required not in libraries:
            problems.append(f'no link names {required}: not an own-runtime link')
    if 'ucrtbase.lib' in libraries:
        problems.append('a link names ucrtbase.lib: the C library is stxlib_libc.lib')
    return problems


def objdump_tool(tree: Path) -> str:
    """llvm-objdump beside the tree's compiler, else on PATH."""
    compiler: Path = Path(cache_values(tree)['CMAKE_C_COMPILER'])
    beside: Path
    for beside in (compiler.parent / 'llvm-objdump', compiler.parent / 'llvm-objdump.exe'):
        if beside.is_file():
            return str(beside)
    found: str | None = shutil.which('llvm-objdump')
    if found is None:
        raise SystemExit('own runtime evidence: llvm-objdump is needed to read the import tables')
    return found


def check_image_imports(tree: Path) -> list[str]:
    """Problems in the import tables of the tree's programs and DLLs (CMake's own probes under
    CMakeFiles left out): any import of a C or C++ runtime DLL (FORBIDDEN_IMPORTS), delay-loaded
    ones included."""
    images: list[Path] = sorted(path for pattern in ('*.exe', '*.dll') for path in tree.rglob(pattern)
                                if 'CMakeFiles' not in path.relative_to(tree).parts)
    if not images:
        return ['no program or DLL under ' + str(tree)]
    objdump: str = objdump_tool(tree)
    problems: list[str] = []
    image: Path
    for image in images:
        listing: str = subprocess.run([objdump, '-p', str(image)], check=True, capture_output=True,
                                      text=True).stdout
        name: str
        for name in re.findall(r'Name:\s*(\S+\.dll)\b', listing, re.IGNORECASE):
            if FORBIDDEN_IMPORTS.fullmatch(name):
                problems.append(f'{image.relative_to(tree)} imports {name}')
    print(f'images: {len(images)}, {len(problems)} runtime DLL imports', flush=True)
    return problems


def check_link_maps(tree: Path) -> list[str]:
    """Problems in the tree's link maps (lld-link /lldmap writes <image>.map beside the image)."""
    maps: list[Path] = sorted(path for path in tree.rglob('*.map')
                              if path.with_suffix('.exe').is_file() or path.with_suffix('.dll').is_file())
    if not maps:
        return ['no link map under ' + str(tree) + ' (configure with -DGUI_FORMS_LINK_MAP=ON)']
    problems: list[str] = []
    link_map: Path
    for link_map in maps:
        line: str
        for line in link_map.read_text(encoding='utf-8', errors='replace').splitlines():
            if FORBIDDEN_FOLDERS.search(line):
                problems.append(f'{link_map.relative_to(tree)}: {line.strip()}')
                break
    print(f'link maps: {len(maps)}, {len(problems)} naming a forbidden folder', flush=True)
    return problems


def command_evidence(arguments: argparse.Namespace) -> None:
    tree: Path = arguments.build.resolve()
    problems: list[str] = (check_include_list(tree) + check_link_commands(tree) + check_link_maps(tree)
                           + check_image_imports(tree))
    problem: str
    for problem in problems:
        print('own runtime evidence: ' + problem, file=sys.stderr)
    if problems:
        raise SystemExit(1)
    print('own runtime evidence: headers and libraries are STXlib\'s own runtime\'s only', flush=True)


def main() -> None:
    parser: argparse.ArgumentParser = argparse.ArgumentParser(description=__doc__,
                                                              formatter_class=argparse.RawDescriptionHelpFormatter)
    commands: argparse._SubParsersAction = parser.add_subparsers(dest='command', required=True)
    build: argparse.ArgumentParser = commands.add_parser('build', help='build libc++ and the own runtime into --out')
    build.add_argument('--out', type=Path, required=True)
    build.add_argument('--jobs', type=int, default=os.cpu_count() or 4)
    build.add_argument('--github-env', action='store_true', help='append the settings to $GITHUB_ENV')
    build.add_argument('--arch', choices=tuple(ARCHES), default=None, help='the Windows target (see above)')
    key: argparse.ArgumentParser = commands.add_parser('key', help="print the libc++ and own-runtime cache keys")
    key.add_argument('--arch', choices=tuple(ARCHES), default=None, help='as for build')
    key.add_argument('--out', type=Path, help='also print path=<out>, the folder to cache')
    key.add_argument('--github-output', action='store_true', help='append key= (and path=) to $GITHUB_OUTPUT')
    evidence: argparse.ArgumentParser = commands.add_parser('evidence', help='prove a tree used the own runtime')
    evidence.add_argument('--build', type=Path, required=True, help='a configured and built tree')
    arguments: argparse.Namespace = parser.parse_args()
    if arguments.command in ('build', 'key') and arguments.arch is None:
        arguments.arch = default_arch()
    if arguments.command == 'build':
        command_build(arguments)
    elif arguments.command == 'key':
        command_key(arguments)
    else:
        command_evidence(arguments)


if __name__ == '__main__':
    main()
