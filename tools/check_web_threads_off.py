#!/usr/bin/env python3
"""The web built without threads stays without them (stxlib_web_threads_off).

With STXLIB_EMSCRIPTEN_THREADS OFF nothing is compiled or linked with
-pthread (CMakeLists.txt, cmake/emscripten.cmake): the module needs no
SharedArrayBuffer, so a page embeds it without cross-origin isolation. One
target built with -pthread makes its program a threaded module, and a
library built with it carries the atomics into every program that links it.

Two readings, each of what the build really did:
  - build.ninja (the Ninja generator's file): every compile and link
    statement of the named targets, whose flags must hold no -pthread and no
    -s USE_PTHREADS or SHARED_MEMORY setting;
  - each program's .wasm: no memory, defined or imported, may be shared (the
    limits' flag bit 1, WebAssembly core specification, binary format,
    "Limits"; the threads proposal's shared memories).

--expect-violation inverts the result for the negative control: the named
probe target, built with -pthread on purpose, must be caught by both
readings, or the check is blind.

Usage:
  check_web_threads_off.py --ninja build.ninja [--target NAME ...]
      [--wasm PATH ...] [--expect-violation]
"""

import argparse
import re
import sys
from pathlib import Path

THREAD_FLAGS = re.compile(r"(?:^|\s)(-pthread|-s\s*USE_PTHREADS(?:=\S*)?|-sUSE_PTHREADS(?:=\S*)?|"
                          r"-s\s*SHARED_MEMORY(?:=\S*)?|-sSHARED_MEMORY(?:=\S*)?)(?=\s|$)")
FLAG_VARIABLES = ("FLAGS", "LINK_FLAGS", "LINK_LIBRARIES", "LANGUAGE_COMPILE_FLAGS")


def target_of(outputs, targets):
    """The named target a build statement belongs to, or None."""
    for output in outputs:
        found = re.search(r"CMakeFiles/([^/]+)\.dir/", output)
        if found and found.group(1) in targets:
            return found.group(1)
        name = Path(output).name
        for target in targets:
            if name in (target + ".js", target + ".html", target + ".wasm", "lib" + target + ".a", target):
                return target
    return None


def ninja_findings(path, targets):
    """One line per target: its first statement with a thread flag, and how many have one."""
    first = {}
    counts = {}
    text = Path(path).read_text(encoding="utf-8", errors="replace")
    for block in re.split(r"\n(?=build )", text):
        head = re.match(r"build ([^:]*):\s*(\S+)", block)
        if not head:
            continue
        outputs = head.group(1).replace("$ ", "\0").split()
        outputs = [output.replace("\0", " ") for output in outputs]
        target = target_of(outputs, targets)
        if target is None:
            continue
        for line in block.splitlines()[1:]:
            variable = re.match(r"\s+(\w+)\s*=\s*(.*)", line)
            if not variable or variable.group(1) not in FLAG_VARIABLES:
                continue
            flag = THREAD_FLAGS.search(variable.group(2))
            if flag:
                first.setdefault(target, f"{outputs[0]}: {variable.group(1)} holds {flag.group(1).strip()}")
                counts[target] = counts.get(target, 0) + 1
                break
    findings = [f"{target}: {first[target]} ({counts[target]} statements)" for target in sorted(first)]
    return findings


def leb(data, at):
    value = 0
    shift = 0
    while True:
        byte = data[at]
        at += 1
        value |= (byte & 0x7F) << shift
        shift += 7
        if byte < 0x80:
            return value, at


def limits(data, at):
    flags, at = leb(data, at)
    _, at = leb(data, at)
    if flags & 0x01:
        _, at = leb(data, at)
    return flags, at


def shared_memories(path):
    """The descriptions of every shared memory the module defines or imports."""
    data = Path(path).read_bytes()
    if data[:4] != b"\0asm":
        raise ValueError(f"{path} is not a WebAssembly module")
    found = []
    at = 8
    while at < len(data):
        section = data[at]
        size, at = leb(data, at + 1)
        end = at + size
        if section == 2:
            count, cursor = leb(data, at)
            for _ in range(count):
                for _ in range(2):
                    length, cursor = leb(data, cursor)
                    cursor += length
                kind = data[cursor]
                cursor += 1
                if kind == 0:
                    _, cursor = leb(data, cursor)
                elif kind == 1:
                    cursor += 1
                    _, cursor = limits(data, cursor)
                elif kind == 2:
                    flags, cursor = limits(data, cursor)
                    if flags & 0x02:
                        found.append("an imported shared memory")
                elif kind == 3:
                    cursor += 2
                elif kind == 4:
                    cursor += 1
                    _, cursor = leb(data, cursor)
                else:
                    raise ValueError(f"{path}: an import of unknown kind {kind}")
        elif section == 5:
            count, cursor = leb(data, at)
            for _ in range(count):
                flags, cursor = limits(data, cursor)
                if flags & 0x02:
                    found.append("a shared memory")
        at = end
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--ninja", required=True)
    parser.add_argument("--target", action="append", default=[])
    parser.add_argument("--wasm", action="append", default=[])
    parser.add_argument("--expect-violation", action="store_true")
    arguments = parser.parse_args()

    flag_findings = ninja_findings(arguments.ninja, set(arguments.target))
    memory_findings = []
    for wasm in arguments.wasm:
        if not Path(wasm).is_file():
            memory_findings.append(f"{wasm}: missing (the program was not built)")
            continue
        for memory in shared_memories(wasm):
            memory_findings.append(f"{wasm}: {memory}")

    if arguments.expect_violation:
        blind = []
        if not flag_findings:
            blind.append("build.ninja: the probe's -pthread was not found")
        if arguments.wasm and not memory_findings:
            blind.append("wasm: the probe's shared memory was not found")
        for line in blind:
            print(f"check_web_threads_off: blind: {line}")
        if blind:
            return 1
        print(f"check_web_threads_off: the probe is caught ({len(flag_findings)} flag, {len(memory_findings)} memory)")
        return 0

    for line in flag_findings + memory_findings:
        print(f"check_web_threads_off: {line}")
    if flag_findings or memory_findings:
        return 1
    print(f"check_web_threads_off: {len(arguments.target)} targets, {len(arguments.wasm)} modules, no threads")
    return 0


if __name__ == "__main__":
    sys.exit(main())
