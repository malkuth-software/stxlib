#!/usr/bin/env python3
"""Every platform and configuration a consumer builds STXlib for is in STXlib's own CI.

The class this hunts: a build of STXlib that only a downstream repository
makes, so its compile slips are found after a pin (ManagedThread on macOS,
4feed423; the FreeBSD pthread bridges, aebd4618; owner, 2026-12-28:
"everything pinnable dictates a cascade- if it pins, then anything upstream
of it needs its own tests").

The list (tools/ci_platforms.txt) names, one per line,

    <repository> platform <name> <job>
    <repository> option <NAME=VALUE> <job>

where <repository> is the consumer (gui_forms, stx), <name> a platform or
runner its workflows build on, NAME=VALUE an STXlib option it passes, and
<job> the job of STXlib's .github/workflows that builds it. # starts a
comment. The check:

  - every job a line names is a job of STXlib's workflows, and not one
    switched off (if: false);
  - an option line's job passes that option itself (-DNAME=VALUE in its
    block), so a job named for a configuration builds it;
  - with --downstream, every platform and option read from the consumers'
    files has a line: the platforms are the literal values of platform:,
    runs-on: and "runner": in their workflows (.yml), and web for a workflow
    that names emscripten; the options are the -DSTXLIB_NAME=VALUE with a
    literal value in their workflows, cmake/ modules, top-level tools/*.py
    and CMakeLists.txt.

The list's header names the consumer commits it was last read against.
Rerun with --downstream whenever a consumer's matrix or its STXlib options
change (a pin bump, a new platform); CI runs the first two checks, since
the consumers' trees are not in STXlib's checkout.

Usage: python3 -I tools/check_ci_platforms.py --root <repository root>
       --list <file> [--downstream <repository>=<path>]...
Exit status 0 when every line holds (and, with --downstream, every consumer
build has a line), 1 otherwise (each finding printed), 2 for a malformed
list. A list with no lines, or STXlib workflows with no jobs, fails, so the
check cannot pass by reading nothing.
"""

import argparse
import pathlib
import re
import sys

JOB_LINE = re.compile(r'^  ([A-Za-z0-9_-]+):\s*$')
PLATFORM_VALUE = re.compile(r'^\s+(?:-\s+)?(?:platform|runs-on):\s*([A-Za-z0-9_.-]+)\s*$')
RUNNER_VALUE = re.compile(r'"runner":\s*"([A-Za-z0-9_.-]+)"')
OPTION_VALUE = re.compile(r'-D(STXLIB_[A-Z0-9_]+)=([A-Za-z0-9_.]+)(?![$\{])')
SWITCHED_OFF = re.compile(r'^    if:\s*(?:false|\$\{\{\s*false\s*\}\})\s*$', re.MULTILINE)
LIST_NAME = re.compile(r'[A-Za-z0-9_.=-]+')
KINDS = frozenset({'platform', 'option'})
# Where a consumer's matrix and STXlib options live: its workflows, its CMake
# modules, its top-level tools and CMakeLists.txt (no whole-tree read).
DOWNSTREAM_PLACES: tuple[tuple[str, str], ...] = (
    ('.github/workflows', '*.yml'), ('cmake', '**/*.cmake'), ('tools', '*.py'), ('.', 'CMakeLists.txt'))


class ListError(Exception):
    """The list file is malformed."""


def workflow_jobs(root: pathlib.Path) -> dict[str, str]:
    """Each job of STXlib's workflows, by id, with its block's text."""
    jobs: dict[str, str] = {}
    directory = root / '.github' / 'workflows'
    for path in sorted(directory.glob('*.yml')):
        lines = path.read_text(encoding='utf-8').splitlines()
        in_jobs = False
        current = ''
        block: list[str] = []
        for line in lines + ['end:']:
            if line and not line[0].isspace() and not line.startswith('#'):
                if current:
                    jobs[current] = '\n'.join(block)
                current = ''
                block = []
                in_jobs = line.rstrip() == 'jobs:'
                continue
            if not in_jobs:
                continue
            match = JOB_LINE.match(line)
            if match is not None:
                if current:
                    jobs[current] = '\n'.join(block)
                current = match.group(1)
                block = []
                continue
            if current:
                block.append(line)
    return jobs


def read_list(path: pathlib.Path) -> list[tuple[str, str, str, str]]:
    """The list's lines: (repository, kind, value, job)."""
    entries: list[tuple[str, str, str, str]] = []
    seen: set[tuple[str, str, str, str]] = set()
    for number, raw in enumerate(path.read_text(encoding='utf-8').splitlines(), start=1):
        text = raw.split('#', 1)[0].strip()
        if not text:
            continue
        fields = text.split()
        if len(fields) != 4 or any(LIST_NAME.fullmatch(field) is None for field in fields):
            raise ListError(f'{path}:{number}: a line is <repository> <platform|option> <value> <job>')
        repository, kind, value, job = fields
        if kind not in KINDS:
            raise ListError(f'{path}:{number}: the kind is platform or option, not {kind}')
        if kind == 'option' and re.fullmatch(r'STXLIB_[A-Z0-9_]+=[A-Za-z0-9_.]+', value) is None:
            raise ListError(f'{path}:{number}: an option is STXLIB_NAME=VALUE, not {value}')
        entry = (repository, kind, value, job)
        if entry in seen:
            raise ListError(f'{path}:{number}: {repository} {kind} {value} {job} is listed twice')
        seen.add(entry)
        entries.append(entry)
    return entries


def downstream_builds(repository: str, root: pathlib.Path) -> set[tuple[str, str, str]]:
    """The platforms and STXlib options one consumer's files name."""
    found: set[tuple[str, str, str]] = set()
    paths: list[pathlib.Path] = []
    for folder, pattern in DOWNSTREAM_PLACES:
        directory = root / folder
        if directory.is_dir():
            paths.extend(path for path in sorted(directory.glob(pattern)) if path.is_file())
    for path in paths:
        try:
            text = path.read_text(encoding='utf-8')
        except (UnicodeDecodeError, OSError):
            continue
        in_workflows = path.suffix == '.yml' and path.parent.name == 'workflows'
        if in_workflows:
            for line in text.splitlines():
                match = PLATFORM_VALUE.match(line)
                if match is not None:
                    found.add((repository, 'platform', match.group(1)))
                for runner in RUNNER_VALUE.findall(line):
                    found.add((repository, 'platform', runner))
            if 'emscripten' in text:
                found.add((repository, 'platform', 'web'))
        for name, value in OPTION_VALUE.findall(text):
            found.add((repository, 'option', f'{name}={value}'))
    return found


def check(root: pathlib.Path, entries: list[tuple[str, str, str, str]],
          downstream: dict[str, pathlib.Path]) -> list[str]:
    """Every finding, as text; none when the list holds."""
    findings: list[str] = []
    jobs = workflow_jobs(root)
    if not jobs:
        findings.append('.github/workflows: no jobs read')
    if not entries:
        findings.append('the list has no lines')
    for repository, kind, value, job in entries:
        block = jobs.get(job)
        if block is None:
            findings.append(f'{repository} {kind} {value}: STXlib CI has no job {job}')
            continue
        if SWITCHED_OFF.search(block) is not None:
            findings.append(f'{repository} {kind} {value}: job {job} is switched off')
        if kind == 'option' and f'-D{value}' not in block:
            findings.append(f'{repository} option {value}: job {job} does not pass -D{value}')
    listed = {(repository, kind, value) for repository, kind, value, _ in entries}
    for repository, path in sorted(downstream.items()):
        if not path.is_dir():
            findings.append(f'{repository}: {path} is not a directory')
            continue
        builds = downstream_builds(repository, path)
        if not builds:
            findings.append(f'{repository}: no platform or option read from {path}')
        for build in sorted(builds - listed):
            findings.append(f'{build[0]} {build[1]} {build[2]}: built downstream, and no STXlib CI job is listed for it')
    return findings


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    parser.add_argument('--root', required=True, type=pathlib.Path)
    parser.add_argument('--list', required=True, type=pathlib.Path)
    parser.add_argument('--downstream', action='append', default=[],
                        help='<repository>=<checkout>: read that consumer\'s platforms and options')
    arguments = parser.parse_args(argv)
    root: pathlib.Path = arguments.root
    list_path: pathlib.Path = arguments.list if arguments.list.is_absolute() else root / arguments.list
    downstream: dict[str, pathlib.Path] = {}
    for item in arguments.downstream:
        name, separator, location = item.partition('=')
        if not separator or not name or not location:
            print(f'--downstream is <repository>=<path>, not {item}')
            return 2
        downstream[name] = pathlib.Path(location)
    try:
        entries = read_list(list_path)
    except (ListError, OSError) as error:
        print(error)
        return 2
    findings = check(root, entries, downstream)
    for finding in findings:
        print(finding)
    status = 1 if findings else 0
    if status == 0:
        print(f'ci platforms: {len(entries)} lines hold')
    return status


if __name__ == '__main__':
    sys.exit(main())
