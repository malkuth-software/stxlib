#!/usr/bin/env python3
"""The optimisation divergence job: one tree, three builds, one oracle.

A local job (docs/dev/divergence_builds.md), run on the M4 or the Linux
build host once per checkpoint; never in CI. It

1. configures and builds the same sources three ways with the pinned LLVM:
     A  the shipped flags (Release) plus -ftrivial-auto-var-init=zero;
     B  the same optimisation level with -fwrapv -fno-strict-aliasing
        -fno-delete-null-pointer-checks -fno-finite-loops
        -ftrivial-auto-var-init=pattern;
     C  -O0 with -ftrivial-auto-var-init=pattern;
2. checks that the comparison sees what it must: the probe
   (tests/divergence_probe.cpp) seeds an uninitialised read, which must come
   out as `A|B=C`, and an address in the output, which must come out as
   `nondeterministic`; its clean lines must agree. The job stops if not;
3. runs the oracle in each build, `--repeats` times (default 2), with the
   time zone and locale fixed and address randomisation left on, so that
   address-dependent outputs differ between runs and are attributed as
   non-determinism rather than as a build divergence:
     tests.tsv              ctest outcomes, test by test (`--test-repeats` runs);
     bit_identity.tsv       stxlib_bit_identity (tests/bit_identity_expected.txt's items);
     bit_identity_dekker.tsv
     ic_trace.tsv           stxlib_ic_run --trace, case by case;
     ic_gate.json           the interface-contract run's integrity counts;
     xml_flip.tsv           stxlib_xml_fuzz_standalone --digest (seeded bit flips);
     json_flip.tsv          stxlib_json_fuzz_standalone --digest;
     status.tsv             every oracle program's exit status;
4. compares the outputs (tools/divergence/compare_divergence.py) against the
   shrink-only baseline tools/divergence/baseline.txt and writes
   WORK/report.txt and WORK/report.json.

Usage:
  divergence_builds.py --work DIR [--source DIR] [--cc clang] [--cxx clang++]
                       [--jobs N] [--repeats N] [--test-repeats N]
                       [--ic-cases N] [--ic-steps N] [--skip-build]
                       [--baseline-base REV] [--ctest-args "..."]

Exit status: 0 when the self-check holds and every divergence is in the
baseline; 1 on a divergence, a baseline problem or a failed self-check; 2 on
a configure or build failure or a usage error.
"""

import argparse
import os
import platform
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import compare_divergence  # noqa: E402

SOURCE_DEFAULT = Path(__file__).resolve().parent.parent.parent
BASELINE = Path("tools/divergence/baseline.txt")

LICENCES_REMOVED = ["-fwrapv", "-fno-strict-aliasing", "-fno-delete-null-pointer-checks", "-fno-finite-loops"]

# What each build adds to the shipped flags. The release flags of C replace
# CMake's Release optimisation level; NDEBUG stays, so assertions are alike.
BUILDS = {
    "A": {"extra": ["-ftrivial-auto-var-init=zero"], "release": None},
    "B": {"extra": LICENCES_REMOVED + ["-ftrivial-auto-var-init=pattern"], "release": None},
    "C": {"extra": ["-ftrivial-auto-var-init=pattern"], "release": "-O0 -DNDEBUG"},
}

# libc++ shuffles equal elements of unstable sorts with a seed taken from an
# address (STXLIB_RANDOMIZE_UNSTABLE_ORDER, CMakeLists.txt). Fixed here, the
# same in every build, so the order cannot differ by address.
UNSTABLE_ORDER_SEED = "20261213"

CTEST_LINE = re.compile(r"Test\s+#\d+:\s+(\S+)\s+\.*\s*(.*?)\s+[0-9.]+\s+sec\s*$")

SEEDED = {("probe.tsv", "seeded.uninitialised"): "A|B=C",
          ("probe.tsv", "seeded.address"): "nondeterministic"}


class JobError(Exception):
    pass


def say(text):
    print("divergence_builds: %s" % text, flush=True)


def command_output(command, cwd=None):
    try:
        completed = subprocess.run(command, cwd=cwd, capture_output=True, text=True, check=False)
    except OSError:
        return ""
    return completed.stdout.strip()


def oracle_environment():
    """The runs' environment: time zone and locale fixed; nothing else changed."""
    environment = dict(os.environ)
    environment["TZ"] = "UTC"
    environment["LC_ALL"] = "C"
    environment.pop("STX_SIMD_LEVEL", None)
    return environment


def configure(options, name, tree):
    build = BUILDS[name]
    base = shlex.split(options.base_cxx_flags)
    flags = " ".join(base + build["extra"])
    c_flags = " ".join(build["extra"])
    link = options.base_link_flags
    command = ["cmake", "-S", str(options.source), "-B", str(tree), "-G", options.generator,
               "-DCMAKE_BUILD_TYPE=Release",
               "-DCMAKE_C_COMPILER=%s" % options.cc, "-DCMAKE_CXX_COMPILER=%s" % options.cxx,
               "-DCMAKE_C_FLAGS=%s" % c_flags, "-DCMAKE_CXX_FLAGS=%s" % flags,
               "-DCMAKE_EXE_LINKER_FLAGS=%s" % link, "-DCMAKE_SHARED_LINKER_FLAGS=%s" % link,
               "-DSTXLIB_TESTS=ON", "-DSTXLIB_DIVERGENCE_PROBE=ON",
               "-DSTXLIB_UNSTABLE_ORDER_SEED=%s" % UNSTABLE_ORDER_SEED]
    if build["release"] is not None:
        command += ["-DCMAKE_C_FLAGS_RELEASE=%s" % build["release"],
                    "-DCMAKE_CXX_FLAGS_RELEASE=%s" % build["release"]]
    if options.launcher:
        command += ["-DCMAKE_C_COMPILER_LAUNCHER=%s" % options.launcher,
                    "-DCMAKE_CXX_COMPILER_LAUNCHER=%s" % options.launcher]
    say("configure %s" % name)
    if subprocess.run(command, check=False).returncode != 0:
        raise JobError("configuring build %s failed" % name)
    release = build["release"] if build["release"] is not None else "CMake Release (-O3 -DNDEBUG)"
    return [("build", name), ("cxx flags", flags), ("c flags", c_flags), ("release flags", release),
            ("link flags", link), ("unstable order seed", UNSTABLE_ORDER_SEED)]


CACHED_FLAGS = ("CMAKE_C_FLAGS", "CMAKE_CXX_FLAGS", "CMAKE_C_FLAGS_RELEASE", "CMAKE_CXX_FLAGS_RELEASE",
                "CMAKE_CXX_COMPILER")


def cached_flags(tree):
    """The flags the tree was configured with, as CMake's cache holds them."""
    found = []
    cache = tree / "CMakeCache.txt"
    if not cache.is_file():
        return found
    for line in cache.read_text(encoding="utf-8", errors="replace").split("\n"):
        name = line.split(":", 1)[0]
        if name in CACHED_FLAGS and "=" in line:
            found.append(("cache " + name, line.split("=", 1)[1]))
    return found


def build_tree(options, name, tree):
    say("build %s" % name)
    command = ["cmake", "--build", str(tree), "--parallel", str(options.jobs)]
    if subprocess.run(command, check=False).returncode != 0:
        raise JobError("building %s failed" % name)


def find_program(tree, program):
    direct = tree / program
    if direct.is_file():
        return direct
    for path in tree.rglob(program):
        if path.is_file() and os.access(path, os.X_OK):
            return path
    return None


def run_program(tree, program, arguments, output, status, environment, keyed=True):
    """Runs one oracle program; its stdout goes to `output` (tabs kept), its
    exit status to `status`."""
    path = find_program(tree, program)
    if path is None:
        status.append((program, "absent"))
        return
    completed = subprocess.run([str(path)] + arguments, capture_output=True, check=False, env=environment)
    status.append((program + " " + " ".join(arguments), "exit %d" % completed.returncode))
    if output is not None:
        output.write_bytes(completed.stdout if not keyed else keyed_lines(completed.stdout))


def keyed_lines(data):
    """Lines already `key TAB value` stay; `item hash count` becomes
    `item TAB hash count`; a `#` line is keyed by its order."""
    lines = []
    comment = 0
    for line in data.decode("utf-8", "replace").split("\n"):
        if line == "" or "\t" in line:
            if line:
                lines.append(line)
            continue
        if line.startswith("#"):
            comment += 1
            lines.append("# %d\t%s" % (comment, line))
            continue
        parts = line.split(" ", 1)
        lines.append("%s\t%s" % (parts[0], parts[1] if len(parts) > 1 else ""))
    return ("\n".join(lines) + "\n").encode("utf-8")


def ctest_outcomes(options, tree, output, environment):
    command = ["ctest", "--test-dir", str(tree), "--parallel", str(options.jobs)] + shlex.split(options.ctest_args)
    completed = subprocess.run(command, capture_output=True, text=True, check=False, env=environment)
    lines = []
    for line in completed.stdout.split("\n"):
        match = CTEST_LINE.search(line)
        if match is None:
            continue
        status = " ".join(part for part in match.group(2).replace("*", " ").split() if part)
        lines.append("%s\t%s" % (match.group(1), status or "Passed"))
    lines.sort()
    output.write_text("\n".join(lines) + "\n", encoding="utf-8")


def write_tsv(path, pairs):
    path.write_text("".join("%s\t%s\n" % (key, value) for key, value in pairs), encoding="utf-8")


def self_check(options, trees, work, environment):
    """The probe in every build, twice: seeded divergences must be caught
    and attributed, the clean lines must agree."""
    for seeded, label in ((True, "seeded"), (False, "clean")):
        results = work / "self_check" / label
        if results.exists():
            shutil.rmtree(results)
        for name, tree in trees.items():
            for number in (1, 2):
                run = results / name / ("run%d" % number)
                run.mkdir(parents=True)
                status = []
                arguments = ["--seed-uninitialised", "--seed-address"] if seeded else []
                run_program(tree, "stxlib_divergence_probe", arguments, run / "probe.tsv", status, environment)
                if status[0][1] != "exit 0":
                    raise JobError("the probe in build %s: %s" % (name, status[0][1]))
        runs, _ = compare_divergence.load(results, list(trees))
        divergences, _, _ = compare_divergence.compare(runs, list(trees))
        found = {(divergence["output"], divergence["key"]): divergence["class"] for divergence in divergences}
        expected = SEEDED if seeded else {}
        if found != expected:
            for key in sorted(set(found) | set(expected)):
                say("self-check %s: %s %s expected %s, saw %s"
                    % (label, key[0], key[1], expected.get(key, "no divergence"), found.get(key, "no divergence")))
            if seeded and ("probe.tsv", "seeded.address") not in found:
                say("self-check: the address did not change between runs; is address randomisation off?")
            return False
    say("self-check: seeded uninitialised read caught as A|B=C, seeded address as nondeterministic, "
        "clean probe agrees")
    return True


def oracle(options, name, tree, results, environment):
    for number in range(1, options.repeats + 1):
        run = results / name / ("run%d" % number)
        if run.exists():
            shutil.rmtree(run)
        run.mkdir(parents=True)
        say("oracle %s run %d" % (name, number))
        status = []
        run_program(tree, "stxlib_bit_identity", [], run / "bit_identity.tsv", status, environment)
        run_program(tree, "stxlib_bit_identity_dekker", [], run / "bit_identity_dekker.tsv", status, environment)
        ic = ["--cases", str(options.ic_cases), "--steps", str(options.ic_steps),
              "--trace", str(run / "ic_trace.tsv"), "--gate", str(run / "ic_gate.json")]
        run_program(tree, "stxlib_ic_run", ic, run / "ic_summary.txt", status, environment, keyed=False)
        run_program(tree, "stxlib_xml_fuzz_standalone", ["--digest"], run / "xml_flip.tsv", status, environment)
        run_program(tree, "stxlib_json_fuzz_standalone", ["--digest"], run / "json_flip.tsv", status, environment)
        if number <= options.test_repeats:
            say("ctest %s run %d" % (name, number))
            ctest_outcomes(options, tree, run / "tests.tsv", environment)
        write_tsv(run / "status.tsv", status)


def baseline_from(options, work):
    """The baseline at --baseline-base, for the shrink-only check."""
    if not options.baseline_base:
        return None
    completed = subprocess.run(["git", "-C", str(options.source), "show",
                                "%s:%s" % (options.baseline_base, BASELINE.as_posix())],
                               capture_output=True, text=True, check=False)
    if completed.returncode != 0:
        raise JobError("no baseline at %s" % options.baseline_base)
    path = work / "baseline_base.txt"
    path.write_text(completed.stdout, encoding="utf-8")
    return path


def main(arguments):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--work", required=True, type=Path)
    parser.add_argument("--source", type=Path, default=SOURCE_DEFAULT)
    parser.add_argument("--cc", default="clang")
    parser.add_argument("--cxx", default="clang++")
    parser.add_argument("--generator", default="Ninja")
    parser.add_argument("--launcher", default="")
    parser.add_argument("--base-cxx-flags", default="-stdlib=libc++")
    parser.add_argument("--base-link-flags", default="-stdlib=libc++")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    parser.add_argument("--repeats", type=int, default=2)
    parser.add_argument("--test-repeats", type=int, default=1)
    parser.add_argument("--ic-cases", type=int, default=100)
    parser.add_argument("--ic-steps", type=int, default=32)
    parser.add_argument("--ctest-args", default="")
    parser.add_argument("--skip-build", action="store_true")
    parser.add_argument("--baseline-base", default="")
    parser.add_argument("--limit", type=int, default=0)
    options = parser.parse_args(arguments)
    if options.repeats < 1 or options.test_repeats < 0 or options.test_repeats > options.repeats:
        print("divergence_builds: --repeats is at least 1 and --test-repeats at most --repeats", file=sys.stderr)
        return 2
    options.source = options.source.resolve()
    work = options.work.resolve()
    work.mkdir(parents=True, exist_ok=True)
    environment = oracle_environment()
    commit = command_output(["git", "-C", str(options.source), "rev-parse", "HEAD"])
    dirty = command_output(["git", "-C", str(options.source), "status", "--porcelain", "--untracked-files=no"])
    compiler = command_output([options.cxx, "--version"]).split("\n")[0]
    common = [("commit", commit + (" with local changes" if dirty else "")), ("compiler", compiler),
              ("system", "%s %s" % (platform.system(), platform.machine()))]
    trees = {name: work / ("build-%s" % name) for name in BUILDS}
    results = work / "results"
    try:
        for name, tree in trees.items():
            identity = configure(options, name, tree) if not options.skip_build else [("build", name)]
            (results / name).mkdir(parents=True, exist_ok=True)
            if not options.skip_build:
                write_tsv(results / name / "identity.tsv", identity + cached_flags(tree) + common)
                build_tree(options, name, tree)
        if not self_check(options, trees, work, environment):
            say("self-check failed: the comparison cannot be trusted to see divergences; stopping")
            return 1
        for name, tree in trees.items():
            oracle(options, name, tree, results, environment)
        shrink_from = baseline_from(options, work)
    except JobError as error:
        say(str(error))
        return 2
    compare = ["--results", str(results), "--builds", ",".join(BUILDS),
               "--baseline", str(options.source / BASELINE), "--json", str(work / "report.json"),
               "--limit", str(options.limit)]
    if shrink_from is not None:
        compare += ["--shrink-from", str(shrink_from)]
    with open(work / "report.txt", "w", encoding="utf-8") as stream:
        status = compare_divergence.run(compare, stream)
    sys.stdout.write((work / "report.txt").read_text(encoding="utf-8"))
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
