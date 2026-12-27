#!/usr/bin/env python3
"""Runs ctest for one CI build tree with the per-test watchdog.

The owner's budget (2026-11-29): a CI run takes 30 minutes, over 50 is a
problem, and any test over one minute is a problem. A test with no TIMEOUT
property of its own is stopped at 60 seconds times its tree's multiplier,
and every test that ran longer than 60 seconds is named in a warning, so a
slow test is seen on the run that grew it, not when the job runs out of
time. The multipliers live here and nowhere else:

  plain, debug   1   (the Debug trees build with -O1, .github/workflows/ci.yml)
  asan           3   (ASan+UBSan)
  tsan           5   (TSan)
  msan           3   (MSan with origins, cmake/msan-linux.cmake; no CI leg yet)
  web            3   (Emscripten under Node, the one-thread web job)

ctest runs as many tests at once as the machine has processors.

Usage:
  python3 -I tools/ci_ctest.py <build directory> <kind> [ctest arguments...]

The exit status is ctest's; 2 for an unknown kind.
"""

import os
import re
import subprocess
import sys

BUDGET_SECONDS: int = 60

MULTIPLIERS: dict[str, int] = {
    'plain': 1,
    'debug': 1,
    'asan': 3,
    'tsan': 5,
    'msan': 3,
    'web': 3,
}

# ctest's line for a finished test, e.g.
#   " 12/177 Test  #12: stxlib_conv_axis_canon ....   Passed   75.10 sec"
FINISHED: re.Pattern[str] = re.compile(r'Test\s+#\d+: (\S+) \.*\s*(?:\*+)?\s*([A-Za-z][^0-9]*?)\s+([0-9.]+) sec')


def timeout_for(kind: str) -> int:
    """The default per-test timeout of a tree of this kind, in seconds."""
    result: int = BUDGET_SECONDS * MULTIPLIERS[kind]
    return result


def command(build: str, kind: str, extra: list[str], jobs: int, log: str) -> list[str]:
    """The ctest command line for the tree."""
    result: list[str] = ['ctest', '--test-dir', build, '--output-on-failure', '--parallel', str(jobs),
                         '--timeout', str(timeout_for(kind)), '--output-log', log]
    result.extend(extra)
    return result


def slow_tests(lines: list[str]) -> list[tuple[str, float, str]]:
    """Every finished test that took longer than the budget, slowest first:
    (name, seconds, status)."""
    found: list[tuple[str, float, str]] = []
    line: str
    for line in lines:
        match = FINISHED.search(line)
        if match is None:
            continue
        seconds: float = float(match.group(3))
        if seconds > BUDGET_SECONDS:
            found.append((match.group(1), seconds, match.group(2).strip()))
    found.sort(key=lambda row: -row[1])
    return found


def main(arguments: list[str]) -> int:
    if len(arguments) < 2 or arguments[1] not in MULTIPLIERS:
        print(__doc__, file=sys.stderr)
        return 2
    build: str = arguments[0]
    kind: str = arguments[1]
    # The CPUs this process may run on, not the machine's: a container pinned to
    # four of eight CPUs runs four tests at once, as a four-CPU runner does.
    jobs: int = len(os.sched_getaffinity(0)) if hasattr(os, 'sched_getaffinity') else (os.cpu_count() or 4)
    log: str = os.path.join(build, 'ctest-ci.log')
    print(f'ci_ctest: {kind} tree, {jobs} at once, default timeout {timeout_for(kind)} s', flush=True)
    status: int = subprocess.run(command(build, kind, arguments[2:], jobs, log), check=False).returncode
    lines: list[str] = []
    if os.path.exists(log):
        with open(log, encoding='utf-8', errors='replace') as handle:
            lines = handle.read().splitlines()
    name: str
    seconds: float
    outcome: str
    for name, seconds, outcome in slow_tests(lines):
        print(f'::warning::{name} took {seconds:.1f} s ({outcome}), over the {BUDGET_SECONDS} s budget', flush=True)
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
