#!/usr/bin/env python3
"""Runs the MSVC runtime conformance suite (tests/msvc_runtime) and
compares STXlib's C++ runtime and C library with Microsoft's vcruntime and
UCRT, case by case.

Each case was built twice from one source: in the oracle tree against
vcruntime and the UCRT and in the ours tree against STXlib's runtime and C
library, static (case_<name>.exe) and shared (case_<name>_shared.exe). A
case matches when its stdout and exit code equal the oracle's. A case in
EXPECTED_CASES is built on the ours side only and compared with
tests/msvc_runtime/cases/<name>.expected instead (exit code 0; a line
"a || b" accepts either). The exceptions program of every platform
(tests/exceptions) is compared the same way with conformance.expected. In
trees built for <arch>-stx-windows-msvc (bin/target.txt), whose exceptions
are STXlib's own, a case with a <name>.stx.expected is compared with that
instead of the oracle or its <name>.expected, because there the two
runtimes differ on purpose (a captured exception is never copied, so an
exception_ptr's rethrow hands the handler the one held object),
and the exceptions program's stopping modes (modes.txt) run too. The import scan then checks that no program or
DLL of the ours tree imports a C or C++ runtime DLL: vcruntime140*,
msvcp140*, ucrtbase*, msvcrt or an api-ms-win-crt-* forwarder.

Run it once per architecture, x64 and arm64, each on a host of that
architecture with trees built for it.

Prints one line per comparison and per scanned image, then a summary line;
each program's output is kept under --log-dir. Exits 0 only when every case
matches and the scan is clean.

    run_conformance.py --oracle-bin D:/.../conformance-oracle/bin \\
        --ours-bin D:/.../conformance-ours/bin --log-dir D:/.../logs/conformance \\
        --readobj D:/.../llvm-readobj.exe
"""

import argparse
import pathlib
import re
import subprocess
import sys

CASES = [
    "basic",
    "hierarchy",
    "nested",
    "rethrow",
    "unwind",
    "destructor_throw",
    "noexcept_violation",
    "exception_pointer",
    "exception_pointer_strings",
    "structured",
    "rtti",
    "threads",
    "copy_throw",
    "unhandled",
    "standard_exceptions",
    "objects",
    "states",
    "structured_and_jump",
    "structured_unwind",
]

CASES = CASES + ["c_format", "c_threads", "c_spawn"]

# Cases built only against the shared runtime on the ours side.
SHARED_ONLY_CASES = ["cross_dll", "c_dll"]

# Cases with an expected output in the suite instead of an oracle run.
EXPECTED_CASES = ["c_text", "c_rules", "c_heap_guard", "exception_pointer_header"]

TESTS_DIR = pathlib.Path(__file__).resolve().parents[2] / "tests"
CASES_DIR = TESTS_DIR / "msvc_runtime" / "cases"
EXCEPTIONS_DIR = TESTS_DIR / "exceptions"

FORBIDDEN_IMPORT_PREFIXES = ("vcruntime", "msvcp", "ucrtbase", "msvcrt", "api-ms-win-crt-")

TIMEOUT_SECONDS = 120


def run_program(program: pathlib.Path, log_dir: pathlib.Path, label: str, mode: str = "") -> tuple[str, int]:
    try:
        completed = subprocess.run(
            [str(program), mode] if mode else [str(program)],
            cwd=str(program.parent),
            stdin=subprocess.DEVNULL,
            capture_output=True,
            timeout=TIMEOUT_SECONDS,
        )
        output = completed.stdout.decode("utf-8", "replace").replace("\r\n", "\n")
        errors = completed.stderr.decode("utf-8", "replace").replace("\r\n", "\n")
        code = completed.returncode
    except subprocess.TimeoutExpired:
        output = ""
        errors = "timed out\n"
        code = -999
    (log_dir / f"{label}.out").write_text(output, encoding="utf-8")
    (log_dir / f"{label}.err").write_text(errors + f"exit code {code}\n", encoding="utf-8")
    return output, code


def first_difference(expected: str, actual: str) -> str:
    expected_lines = expected.split("\n")
    actual_lines = actual.split("\n")
    count = max(len(expected_lines), len(actual_lines))
    for index in range(count):
        left = expected_lines[index] if index < len(expected_lines) else "<end>"
        right = actual_lines[index] if index < len(actual_lines) else "<end>"
        if left != right:
            return f"line {index + 1}: oracle {left!r} ours {right!r}"
    return "same output"


def compare(case: str, oracle: tuple[str, int], ours_bin: pathlib.Path, suffix: str, log_dir: pathlib.Path) -> bool:
    program = ours_bin / f"case_{case}{suffix}.exe"
    variant = "shared" if suffix else "static"
    if not program.exists():
        print(f"MISSING {case} {variant}: {program.name}")
        return False
    output, code = run_program(program, log_dir, f"ours_{case}_{variant}")
    if output == oracle[0] and code == oracle[1]:
        print(f"match   {case} {variant} (exit {code})")
        return True
    detail = first_difference(oracle[0], output)
    print(f"DIFFER  {case} {variant}: exit oracle {oracle[1]} ours {code}; {detail}")
    return False


def matches_expected(case: str, ours_bin: pathlib.Path, log_dir: pathlib.Path,
                     expected_file: pathlib.Path | None = None) -> bool:
    program = ours_bin / f"case_{case}.exe"
    if not program.exists():
        print(f"MISSING {case}: {program.name}")
        return False
    output, code = run_program(program, log_dir, f"ours_{case}")
    expected = (expected_file or CASES_DIR / f"{case}.expected").read_text(encoding="utf-8").rstrip("\n").split("\n")
    # A last line "exit <code>" is the exit code of a case that ends by std::terminate.
    wanted_code = int(expected.pop().split()[1]) if expected[-1].startswith("exit ") else 0
    actual = output.rstrip("\n").split("\n")
    for index in range(max(len(expected), len(actual))):
        wanted = expected[index] if index < len(expected) else "<end>"
        got = actual[index] if index < len(actual) else "<end>"
        if got not in wanted.split(" || "):
            print(f"DIFFER  {case}: line {index + 1}: expected {wanted!r} ours {got!r}")
            return False
    if code != wanted_code:
        print(f"DIFFER  {case}: exit {code}, expected {wanted_code}")
        return False
    print(f"match   {case} expected (exit {code})")
    return True


def stops_with_report(program: str, line: str, ours_bin: pathlib.Path, log_dir: pathlib.Path) -> bool:
    """One stopping mode of the exceptions program: a line of modes.txt."""
    mode, after, pattern = line.split("|", 2)
    label = f"ours_{program}_{mode}"
    output, code = run_program(ours_bin / f"case_{program}.exe", log_dir, label, mode)
    errors = (log_dir / f"{label}.err").read_text(encoding="utf-8")
    wanted = "before the throw\n" + (after + "\n" if after else "")
    if output != wanted or code == 0 or re.search(pattern, errors, re.DOTALL) is None:
        print(f"DIFFER  {program} {mode}: exit {code}; stdout {output!r}; report matches {pattern!r}: "
              f"{re.search(pattern, errors, re.DOTALL) is not None}")
        return False
    print(f"match   {program} {mode} (exit {code})")
    return True


def imports_of(readobj: pathlib.Path, image: pathlib.Path) -> list[str]:
    completed = subprocess.run([str(readobj), "--coff-imports", str(image)], capture_output=True, text=True)
    names = []
    for line in completed.stdout.splitlines():
        stripped = line.strip()
        if stripped.startswith("Name:") and stripped.lower().endswith(".dll"):
            names.append(stripped.split(":", 1)[1].strip())
    return sorted(set(names))


def scan(readobj: pathlib.Path, ours_bin: pathlib.Path, oracle_bin: pathlib.Path) -> bool:
    clean = True
    images = sorted(ours_bin.glob("*.exe")) + sorted(ours_bin.glob("*.dll"))
    for image in images:
        names = imports_of(readobj, image)
        forbidden = [name for name in names if name.lower().startswith(FORBIDDEN_IMPORT_PREFIXES)]
        if forbidden:
            clean = False
            print(f"IMPORTS {image.name}: {', '.join(forbidden)}")
    print(f"scanned {len(images)} ours images: {'no C or C++ runtime DLL import' if clean else 'forbidden imports found'}")
    sample = oracle_bin / "case_exception_pointer.exe"
    if sample.exists():
        print(f"oracle  {sample.name} imports {', '.join(imports_of(readobj, sample))}")
    return clean


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--oracle-bin", required=True, type=pathlib.Path)
    parser.add_argument("--ours-bin", required=True, type=pathlib.Path)
    parser.add_argument("--log-dir", required=True, type=pathlib.Path)
    parser.add_argument("--readobj", required=True, type=pathlib.Path)
    parser.add_argument("--case", action="append", help="run only these cases")
    arguments = parser.parse_args()
    arguments.log_dir.mkdir(parents=True, exist_ok=True)
    selected = arguments.case
    total = 0
    matched = 0
    target_file = arguments.ours_bin / "target.txt"
    own_exceptions = target_file.exists() and "-stx-" in target_file.read_text(encoding="utf-8")
    for case in CASES + SHARED_ONLY_CASES:
        if selected and case not in selected:
            continue
        own_expected = CASES_DIR / f"{case}.stx.expected"
        if own_exceptions and own_expected.exists():
            for suffix in ["", "_shared"]:
                total = total + 1
                if matches_expected(case + suffix, arguments.ours_bin, arguments.log_dir, own_expected):
                    matched = matched + 1
            continue
        oracle_program = arguments.oracle_bin / f"case_{case}.exe"
        if not oracle_program.exists():
            print(f"MISSING {case} oracle: {oracle_program.name}")
            total = total + 1
            continue
        oracle = run_program(oracle_program, arguments.log_dir, f"oracle_{case}")
        suffixes = ["_shared"] if case in SHARED_ONLY_CASES else ["", "_shared"]
        for suffix in suffixes:
            total = total + 1
            if compare(case, oracle, arguments.ours_bin, suffix, arguments.log_dir):
                matched = matched + 1
    for case in EXPECTED_CASES:
        if selected and case not in selected:
            continue
        total = total + 1
        own_expected = CASES_DIR / f"{case}.stx.expected"
        expected_file = own_expected if own_exceptions and own_expected.exists() else None
        if matches_expected(case, arguments.ours_bin, arguments.log_dir, expected_file):
            matched = matched + 1
    if not selected or "exceptions" in selected:
        modes = [text for text in (EXCEPTIONS_DIR / "modes.txt").read_text(encoding="utf-8").splitlines()
                 if text and not text.startswith("#")]
        for program in ["exceptions", "exceptions_shared"]:
            total = total + 1
            if matches_expected(program, arguments.ours_bin, arguments.log_dir, EXCEPTIONS_DIR / "conformance.expected"):
                matched = matched + 1
            for line in modes if own_exceptions else []:
                total = total + 1
                if stops_with_report(program, line, arguments.ours_bin, arguments.log_dir):
                    matched = matched + 1
    clean = scan(arguments.readobj, arguments.ours_bin, arguments.oracle_bin)
    print(f"summary: {matched}/{total} comparisons match; import scan {'clean' if clean else 'FAILED'}")
    return 0 if matched == total and clean else 1


if __name__ == "__main__":
    sys.exit(main())
