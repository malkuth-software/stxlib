#!/usr/bin/env python3
"""Tests of ci_main_coverage.py: a push to main skips only what a successful pull request run did.

The lookup must never take a cancelled, failed or unfinished run, a fork's,
a push's or a schedule's, another tree's, or a receipt carried from another
run; and outside a push to main it must cover nothing. The workflow tests
keep every job a covered push skips behind the decision, so a job or step
added later cannot run (or be skipped) by accident.
"""
from __future__ import annotations
import hashlib
import io
import json
import os
from pathlib import Path
import re
import tempfile
from typing import Any
import unittest
from unittest.mock import patch
import zipfile

import ci_main_coverage

REPOSITORY: str = 'owner/repository'
TREE: str = 'a' * 40
HEAD: str = 'b' * 40
MERGE: str = 'c' * 40
KIND: str = 'checks'
WORKFLOW: str = '.github/workflows/checks.yml'
JOB: str = 'build (ubuntu-24.04)'
NEEDED: str = 'objects-linux'
WORKFLOWS: Path = Path(__file__).resolve().parents[1] / '.github' / 'workflows'
JOB_START: re.Pattern[str] = re.compile(r'^  [A-Za-z0-9_-]+:\s*$', re.MULTILINE)
STEP_START: re.Pattern[str] = re.compile(r'^      - (?:name|uses):', re.MULTILINE)


def zipped(receipt: dict[str, Any]) -> bytes:
    stream: io.BytesIO = io.BytesIO()
    archive: zipfile.ZipFile
    with zipfile.ZipFile(stream, 'w') as archive:
        archive.writestr(ci_main_coverage.RECEIPT_NAME, json.dumps(receipt))
    data: bytes = stream.getvalue()
    return data


class FakeGitHub(ci_main_coverage.GitHub):
    """One pull request run (id 10) that built the tree in its test merge commit; each test changes a field."""

    def __init__(self) -> None:
        super().__init__(REPOSITORY)
        self.receipt: dict[str, Any] = ci_main_coverage.receipt_for(KIND, TREE, MERGE, '10')
        self.run_record: dict[str, Any] = {
            'path': WORKFLOW, 'event': 'pull_request', 'head_sha': HEAD,
            'status': 'completed', 'conclusion': 'success',
            'repository': {'full_name': REPOSITORY}, 'head_repository': {'full_name': REPOSITORY}}
        self.job_records: list[dict[str, Any]] = [{'name': JOB, 'conclusion': 'success'},
                                                  {'name': 'coverage', 'conclusion': 'success'}]
        # The pull request's head has an older tree; its test merge commit has main's.
        self.trees: dict[str, str] = {HEAD: 'e' * 40, MERGE: TREE}
        self.parents: dict[str, list[str]] = {MERGE: ['f' * 40, HEAD]}
        self.held: dict[str, bool] = {NEEDED: False}
        self.producer: int = 10

    def sealed(self) -> tuple[bytes, str]:
        data: bytes = zipped(self.receipt)
        digest: str = 'sha256:' + hashlib.sha256(data).hexdigest()
        return data, digest

    def artifacts(self, name: str) -> list[dict[str, Any]]:
        data: bytes
        digest: str
        data, digest = self.sealed()
        artifact: dict[str, Any] = {'id': 7, 'name': name, 'expired': False, 'size_in_bytes': len(data),
                                    'digest': digest, 'workflow_run': {'id': self.producer}}
        return [artifact]

    def run(self, run_id: int) -> dict[str, Any]:
        return self.run_record

    def jobs(self, run_id: int) -> list[dict[str, Any]]:
        return self.job_records

    def commit(self, revision: str) -> dict[str, Any]:
        parents: list[dict[str, str]] = []
        parent: str
        for parent in self.parents.get(revision, []):
            parents.append({'sha': parent})
        commit: dict[str, Any] = {'tree': {'sha': self.trees.get(revision, 'd' * 40)}, 'parents': parents}
        return commit

    def download(self, artifact_id: int) -> bytes:
        data: bytes = self.sealed()[0]
        return data

    def run_artifacts(self, run_id: int, name: str) -> list[dict[str, Any]]:
        if name not in self.held:
            return []
        artifact: dict[str, Any] = {'name': name, 'expired': self.held[name]}
        return [artifact]


def covered(github: FakeGitHub, needed: list[str] | None = None, jobs: list[str] | None = None) -> int | None:
    wanted: list[str] = [NEEDED] if needed is None else needed
    named: list[str] = [JOB] if jobs is None else jobs
    receipt: dict[str, Any] | None = ci_main_coverage.covering_receipt(github, KIND, TREE, 20, WORKFLOW, named,
                                                                       wanted)
    if receipt is None:
        return None
    producer: int = int(receipt['run_id'])
    return producer


class CoveringReceiptTests(unittest.TestCase):
    def setUp(self) -> None:
        printing: Any = patch('builtins.print')
        printing.start()
        self.addCleanup(printing.stop)

    def test_takes_the_merged_pull_requests_successful_run_of_this_tree(self) -> None:
        self.assertEqual(covered(FakeGitHub()), 10)

    def test_takes_a_merge_group_run_whose_head_is_this_tree(self) -> None:
        github: FakeGitHub = FakeGitHub()
        github.run_record['event'] = 'merge_group'
        github.trees[HEAD] = TREE
        github.receipt['revision'] = HEAD
        self.assertEqual(covered(github), 10)

    def test_never_takes_a_cancelled_run_even_when_its_jobs_had_passed(self) -> None:
        # A pull request merged while its run was going: the run was
        # cancelled after the named job had already passed.
        github: FakeGitHub = FakeGitHub()
        github.run_record['conclusion'] = 'cancelled'
        self.assertIsNone(covered(github))

    def test_never_takes_a_failed_skipped_or_unfinished_run(self) -> None:
        conclusion: str
        for conclusion in ('failure', 'timed_out', 'skipped', 'neutral', 'action_required', 'stale'):
            github: FakeGitHub = FakeGitHub()
            github.run_record['conclusion'] = conclusion
            self.assertIsNone(covered(github), conclusion)
        going: FakeGitHub = FakeGitHub()
        going.run_record['status'] = 'in_progress'
        going.run_record['conclusion'] = None
        self.assertIsNone(covered(going))

    def test_never_takes_a_push_schedule_or_dispatch_run(self) -> None:
        event: str
        for event in ('push', 'schedule', 'workflow_dispatch', 'pull_request_target'):
            github: FakeGitHub = FakeGitHub()
            github.run_record['event'] = event
            self.assertIsNone(covered(github), event)

    def test_never_takes_a_fork_or_another_workflow(self) -> None:
        fork: FakeGitHub = FakeGitHub()
        fork.run_record['head_repository'] = {'full_name': 'someone/repository'}
        self.assertIsNone(covered(fork))
        other: FakeGitHub = FakeGitHub()
        other.run_record['path'] = '.github/workflows/other.yml'
        self.assertIsNone(covered(other))

    def test_never_takes_this_run_or_a_newer_one(self) -> None:
        github: FakeGitHub = FakeGitHub()
        github.producer = 20
        github.receipt['run_id'] = '20'
        self.assertIsNone(covered(github))

    def test_needs_every_named_job_to_have_succeeded(self) -> None:
        failed: FakeGitHub = FakeGitHub()
        failed.job_records[0]['conclusion'] = 'failure'
        self.assertIsNone(covered(failed))
        skipped: FakeGitHub = FakeGitHub()
        skipped.job_records[0]['conclusion'] = 'skipped'
        self.assertIsNone(covered(skipped))
        missing: FakeGitHub = FakeGitHub()
        missing.job_records = [{'name': 'coverage', 'conclusion': 'success'}]
        self.assertIsNone(covered(missing))
        self.assertEqual(covered(FakeGitHub(), jobs=[]), 10)

    def test_needs_this_tree_checked_out(self) -> None:
        # The test merge commit was made on an older main: another tree.
        github: FakeGitHub = FakeGitHub()
        github.trees[MERGE] = 'd' * 40
        self.assertIsNone(covered(github))
        # A commit with this tree that does not merge the run's head.
        stranger: FakeGitHub = FakeGitHub()
        stranger.parents[MERGE] = ['f' * 40]
        self.assertIsNone(covered(stranger))

    def test_needs_a_full_receipt_of_its_own_work(self) -> None:
        partial: FakeGitHub = FakeGitHub()
        partial.receipt['coverage'] = 'selected'
        self.assertIsNone(covered(partial))
        carried: FakeGitHub = FakeGitHub()
        carried.receipt['carried_from'] = '5'
        self.assertIsNone(covered(carried))
        other_kind: FakeGitHub = FakeGitHub()
        other_kind.receipt['kind'] = 'other'
        self.assertIsNone(covered(other_kind))

    def test_needs_an_intact_receipt(self) -> None:
        github: FakeGitHub = FakeGitHub()
        original: Any = github.artifacts

        def tampered(name: str) -> list[dict[str, Any]]:
            artifacts: list[dict[str, Any]] = original(name)
            artifacts[0]['digest'] = 'sha256:' + '0' * 64
            return artifacts

        github.artifacts = tampered  # type: ignore[method-assign]
        self.assertIsNone(covered(github))

    def test_a_branch_prefix_takes_only_that_branchs_runs(self) -> None:
        checkpoint: FakeGitHub = FakeGitHub()
        checkpoint.run_record['head_branch'] = 'checkpoint/2026-12-01-rollup-2'
        found: dict[str, Any] | None = ci_main_coverage.covering_receipt(
            checkpoint, KIND, TREE, 20, WORKFLOW, [JOB], [NEEDED], branch_prefix='checkpoint/')
        self.assertIsNotNone(found)
        feature: FakeGitHub = FakeGitHub()
        feature.run_record['head_branch'] = 'claude/feature'
        self.assertIsNone(ci_main_coverage.covering_receipt(feature, KIND, TREE, 20, WORKFLOW, [JOB], [NEEDED],
                                                            branch_prefix='checkpoint/'))
        unnamed: FakeGitHub = FakeGitHub()
        self.assertIsNone(ci_main_coverage.covering_receipt(unnamed, KIND, TREE, 20, WORKFLOW, [JOB], [NEEDED],
                                                            branch_prefix='checkpoint/'))
        self.assertEqual(covered(feature), 10)

    def test_needs_every_named_artifact_unexpired(self) -> None:
        expired: FakeGitHub = FakeGitHub()
        expired.held[NEEDED] = True
        self.assertIsNone(covered(expired))
        absent: FakeGitHub = FakeGitHub()
        absent.held = {}
        self.assertIsNone(covered(absent))
        self.assertEqual(covered(FakeGitHub(), []), 10)


def outputs_of(output: Path) -> dict[str, str]:
    pairs: dict[str, str] = {}
    line: str
    for line in output.read_text(encoding='utf-8').splitlines():
        name: str
        value: str
        name, _, value = line.partition('=')
        pairs[name] = value
    return pairs


class MainTests(unittest.TestCase):
    def outputs(self, event: str, ref: str) -> dict[str, str]:
        with tempfile.TemporaryDirectory() as directory:
            output: Path = Path(directory) / 'output'
            environment: dict[str, str] = {'GITHUB_EVENT_NAME': event, 'GITHUB_REF': ref,
                                           'GITHUB_OUTPUT': str(output), 'GITHUB_RUN_ID': '20',
                                           'GITHUB_REPOSITORY': REPOSITORY}
            with patch.dict(os.environ, environment), patch('builtins.print'):
                with patch.object(ci_main_coverage, 'covering_receipt',
                                  return_value=ci_main_coverage.receipt_for(KIND, TREE, MERGE, '10')):
                    with patch.object(ci_main_coverage, 'git_field', return_value=TREE):
                        ci_main_coverage.main(['lookup', '--kind', KIND, '--workflow', WORKFLOW, '--job', JOB])
            pairs: dict[str, str] = outputs_of(output)
        return pairs

    def test_a_push_to_main_takes_the_covering_run(self) -> None:
        self.assertEqual(self.outputs('push', 'refs/heads/main'), {'covered': 'true', 'producer-run': '10'})

    def test_nothing_else_is_ever_covered(self) -> None:
        event: str
        ref: str
        for event, ref in (('pull_request', 'refs/pull/5/merge'), ('merge_group', 'refs/heads/main'),
                           ('schedule', 'refs/heads/main'), ('workflow_dispatch', 'refs/heads/main'),
                           ('push', 'refs/heads/checkpoint/2026-11-30')):
            self.assertEqual(self.outputs(event, ref), {'covered': 'false', 'producer-run': ''}, event + ' ' + ref)

    def test_a_failed_lookup_runs_in_full(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            output: Path = Path(directory) / 'output'
            environment: dict[str, str] = {'GITHUB_EVENT_NAME': 'push', 'GITHUB_REF': 'refs/heads/main',
                                           'GITHUB_OUTPUT': str(output), 'GITHUB_RUN_ID': '20',
                                           'GITHUB_REPOSITORY': REPOSITORY}
            with patch.dict(os.environ, environment), patch('builtins.print'):
                with patch.object(ci_main_coverage, 'git_field', side_effect=ValueError('no tree')):
                    self.assertEqual(ci_main_coverage.main(['lookup', '--kind', KIND, '--workflow', WORKFLOW]), 0)
            self.assertEqual(outputs_of(output), {'covered': 'false', 'producer-run': ''})

    def test_write_records_the_tree_this_run_checked_out(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            output: Path = Path(directory) / 'output'
            receipt_directory: Path = Path(directory) / 'receipt'
            environment: dict[str, str] = {'GITHUB_OUTPUT': str(output), 'GITHUB_RUN_ID': '10'}
            fields: dict[str, str] = {'%T': TREE, '%H': MERGE}
            with patch.dict(os.environ, environment), patch('builtins.print'):
                with patch.object(ci_main_coverage, 'git_field', side_effect=lambda code, source: fields[code]):
                    ci_main_coverage.main(['write', '--kind', KIND, '--out', str(receipt_directory)])
            receipt: dict[str, Any] = json.loads((receipt_directory / 'receipt.json').read_text(encoding='utf-8'))
            self.assertEqual(receipt, ci_main_coverage.receipt_for(KIND, TREE, MERGE, '10'))
            self.assertTrue(ci_main_coverage.full_receipt(receipt, KIND, TREE, 10))
            self.assertEqual(outputs_of(output), {'artifact': 'tree-' + KIND + '-' + TREE})


def job_text(workflow: str, name: str) -> str:
    """The text of the top-level job `name` in workflow."""
    start: int = workflow.index('\n  ' + name + ':\n')
    following: re.Match[str] | None = JOB_START.search(workflow, start + 2)
    end: int = following.start() if following is not None else len(workflow)
    return workflow[start:end]


def job_names(workflow: str) -> list[str]:
    """The top-level job ids of workflow."""
    jobs: str = workflow[workflow.index('\njobs:\n'):]
    names: list[str] = []
    match: re.Match[str]
    for match in JOB_START.finditer(jobs):
        names.append(match.group(0).strip().rstrip(':'))
    return names


def first_line(step: str) -> str:
    line: str = step.strip().splitlines()[0]
    return line


CI: Path = WORKFLOWS / 'ci.yml'
SKIP: str = "if: ${{ !cancelled() && needs.coverage.outputs.covered != 'true' }}"
SAVE_IF: str = "if: needs.coverage.outputs.covered == 'true'"
# A job that never runs on the self-hosted NUC also stops for the CI freeze
# (the org variable CI_FREEZE=1), as the last term of its condition.
FREEZE: str = " && vars.CI_FREEZE != '1'"
SAVERS: tuple[str, ...] = ('main-cache', 'main-cache-musl')
SAVE_KEY: str = '${{ github.sha }}-${{ github.run_attempt }}'
# The full row list of a matrix the CI freeze switches: the || branch of
# include: ${{ fromJSON(vars.CI_FREEZE == '1' && '[...]' || '[...]') }}.
FREEZE_ROWS: re.Pattern[str] = re.compile(r"fromJSON\(vars\.CI_FREEZE == '1'.*?\|\| '(\[.*?\])'\) \}\}", re.DOTALL)


def matrix_values(job: str, field: str) -> list[str]:
    """A matrix field's values: from the block rows, an inline list, or the freeze switch's full row list."""
    values: list[str] = re.findall(r'^ +(?:- )?' + field + r': ([^\s\[]\S*)$', job, re.MULTILINE)
    listed: re.Match[str] | None = re.search(r'^ +' + field + r': \[([^\]]*)\]$', job, re.MULTILINE)
    if not values and listed is not None:
        values = [value.strip() for value in listed.group(1).split(',') if value.strip()]
    switched: re.Match[str] | None = FREEZE_ROWS.search(job)
    if not values and switched is not None:
        rows: list[dict[str, Any]] = json.loads(switched.group(1))
        values = [str(row[field]) for row in rows if field in row]
    return values


def waits_for_coverage(job: str, condition: str) -> bool:
    """Whether job's condition is `condition`, or `condition` with further terms after it
    (the freeze term, or a job's own: freebsd runs only where the NUC's sysroots are)."""
    if not condition.endswith(' }}'):
        frozen: str = condition + FREEZE
        return ('    ' + condition + '\n') in job or ('    ' + frozen + '\n') in job
    head: str = '    ' + condition[:-len(' }}')]
    line: str
    for line in job.split('\n'):
        if line == head + ' }}' or (line.startswith(head + ' && ') and line.endswith(' }}')):
            return True
    return False


def displayed_names(workflow: str, name: str) -> list[str]:
    """The names a job's runs show: its `name:`, once per value of the matrix field it
    names, or its id when it has none."""
    job: str = job_text(workflow, name)
    shown: re.Match[str] | None = re.search(r'^    name: (.+)$', job, re.MULTILINE)
    if shown is None:
        return [name]
    display: str = shown.group(1)
    field: re.Match[str] | None = re.search(r'\$\{\{ matrix\.(\w+) \}\}', display)
    if field is None:
        return [display]
    return [display.replace(field.group(0), value) for value in matrix_values(job, field.group(1))]


class WorkflowTests(unittest.TestCase):
    def setUp(self) -> None:
        self.workflow: str = CI.read_text(encoding='utf-8')
        self.coverage: str = job_text(self.workflow, 'coverage')

    def test_every_job_but_the_decision_and_the_savers_waits_for_it(self) -> None:
        names: list[str] = job_names(self.workflow)
        self.assertEqual(names[0], 'coverage')
        name: str
        for name in names[1:]:
            job: str = job_text(self.workflow, name)
            self.assertIn('    needs: coverage\n', job, name)
            if name in SAVERS:
                self.assertTrue(waits_for_coverage(job, SAVE_IF), name)
            else:
                self.assertTrue(waits_for_coverage(job, SKIP), name)

    def test_only_a_push_to_main_looks_up_and_only_a_checkpoint_pull_request_records(self) -> None:
        lookup: str = self.coverage[self.coverage.index('id: lookup'):]
        self.assertIn("github.event_name == 'push' && github.ref == 'refs/heads/main'", lookup.splitlines()[1])
        self.assertIn('lookup --kind stxlib-ci --workflow .github/workflows/ci.yml\n'
                      '          --producer-branch-prefix checkpoint/\n', lookup)
        record: str = self.coverage[self.coverage.index('id: record'):]
        self.assertEqual("        if: github.event_name == 'pull_request' && startsWith(github.head_ref, 'checkpoint/')",
                         record.splitlines()[1])

    def test_a_checkpoint_pull_request_runs_the_stxc_passes_over_the_whole_tree(self) -> None:
        # The covered push skips the debug leg, so the run it takes must have
        # checked the whole tree: only a non-checkpoint pull request narrows.
        glibc: str = job_text(self.workflow, 'linux-glibc')
        step: str = glibc[glibc.index('- name: STXC passes (D1, D2)'):]
        step = step[:step.index('\n      - ')]
        self.assertIn('          HEAD_REF: ${{ github.head_ref }}\n', step)
        self.assertNotIn('${{ github.head_ref }}', step[step.index('run: |'):])
        narrowing: str = 'if [ "$EVENT" = pull_request ] && [[ "$HEAD_REF" != checkpoint/* ]]; then\n'
        self.assertEqual(step.count(narrowing), 1)
        self.assertEqual(step.count('--changed-from'), 1)
        self.assertLess(step.index(narrowing), step.index('--changed-from'))
        self.assertLess(step.index('--changed-from'), step.index('          fi\n'))

    def test_the_lookup_names_every_job_it_skips(self) -> None:
        # Every job that waits for the lookup, by the names its runs show, in workflow order.
        expected: list[str] = []
        name: str
        for name in job_names(self.workflow)[1:]:
            if name not in SAVERS and waits_for_coverage(job_text(self.workflow, name), SKIP):
                expected.extend(displayed_names(self.workflow, name))
        self.assertGreater(len(expected), 0)
        self.assertEqual(re.findall(r'--job "([^"]+)"', self.coverage), expected)

    def test_every_handed_cache_is_required_and_saved_under_main_own_key(self) -> None:
        handed: list[str] = []
        glibc: str = job_text(self.workflow, 'linux-glibc')
        legs: list[str] = matrix_values(glibc, 'leg')
        caches: list[str] = matrix_values(glibc, 'cache')
        self.assertEqual(len(legs), len(caches))
        # Each build leg's own save key, with its matrix values in place.
        keys: dict[str, str] = {}
        index: int
        for index in range(len(legs)):
            handed.append('linux-glibc-' + legs[index])
            keys[handed[-1]] = 'ccache-v2-linux-glibc-' + caches[index] + '-' + SAVE_KEY + '-' + legs[index]
        handed.extend(['linux-musl', 'linux-aarch64'])
        keys['linux-musl'] = 'ccache-v2-linux-musl-' + SAVE_KEY
        keys['linux-aarch64'] = 'ccache-v2-linux-aarch64-' + SAVE_KEY
        tree: str
        for tree in matrix_values(job_text(self.workflow, 'windows'), 'tree'):
            handed.append('windows-' + tree)
            keys[handed[-1]] = 'ccache-v2-windows-' + tree + '-' + SAVE_KEY
        self.assertEqual(re.findall(r'--needs-artifact stxlib-ccache-(\S+)', self.coverage), handed)
        # The keys above are the ones the build jobs save under.
        build_keys: dict[str, str] = {
            'linux-glibc': 'ccache-v2-linux-glibc-${{ matrix.cache }}-' + SAVE_KEY + '-${{ matrix.leg }}',
            'linux-musl': keys['linux-musl'], 'linux-aarch64': keys['linux-aarch64'],
            'windows': 'ccache-v2-windows-${{ matrix.tree }}-' + SAVE_KEY}
        name: str
        for name in build_keys:
            job: str = job_text(self.workflow, name)
            self.assertIn('          key: ' + build_keys[name] + '\n', job, name)
            self.assertIn("name: Hand this leg's compiler cache to main", job, name)
            self.assertIn('name: stxlib-ccache-', job, name)
            self.assertIn('STXLIB_BUILD_START=$(date +%s)', job, name)
        saver: str = job_text(self.workflow, 'main-cache')
        entries: list[str] = matrix_values(saver, 'entry')
        prefixes: list[str] = matrix_values(saver, 'prefix')
        suffixes: list[str] = [value.strip("'") for value in matrix_values(saver, 'suffix')]
        self.assertEqual(sorted(entries + ['linux-musl']), sorted(handed))
        for index in range(len(entries)):
            self.assertEqual(prefixes[index] + SAVE_KEY + suffixes[index], keys[entries[index]], entries[index])
        self.assertIn('key: ${{ matrix.prefix }}' + SAVE_KEY + '${{ matrix.suffix }}', saver)
        musl: str = job_text(self.workflow, 'main-cache-musl')
        self.assertIn('key: ' + keys['linux-musl'] + '\n', musl)
        self.assertIn('container: alpine:edge', musl)

    def test_only_a_successful_pull_request_hands_its_cache_on(self) -> None:
        # The build jobs are the ones that save a compiler cache, .ccache (not
        # the savers, which only download; a saved toolchain is no compiler
        # cache): each hands its cache on exactly once per leg.
        compiler_cache: re.Pattern[str] = re.compile(
            r"      - uses: actions/cache/save@v\d+\n(?:        [^\n]*\n)*?          path: \.ccache\n")
        builders: list[str] = []
        name: str
        for name in job_names(self.workflow):
            job: str = job_text(self.workflow, name)
            if name not in SAVERS and compiler_cache.search(job) is not None:
                builders.append(name)
        self.assertGreater(len(builders), 0)
        hand_step: str = ("      - name: Hand this leg's compiler cache to main\n"
                          "        if: success() && github.event_name == 'pull_request'\n"
                          "        continue-on-error: true\n"
                          "        id: hand\n")
        # A hand-over that fails uploads nothing (main then builds) and fails no pull request.
        upload_step: re.Pattern[str] = re.compile(
            r"      - uses: actions/upload-artifact@v\d+\n        if: steps\.hand\.outcome == 'success'\n"
            r"(?:        [^\n]*\n)*?          name: stxlib-ccache-")
        for name in builders:
            job = job_text(self.workflow, name)
            self.assertEqual(job.count(hand_step), 1, name)
            self.assertEqual(job.count("name: Hand this leg's compiler cache to main"), 1, name)
            self.assertEqual(len(upload_step.findall(job)), 1, name)
        for name in SAVERS:
            job = job_text(self.workflow, name)
            self.assertNotIn('upload-artifact', job, name)
            self.assertNotIn('steps.hand.outcome', job, name)
        handing: list[str] = re.findall(r"name: Hand this leg's compiler cache to main\n +if: (.+)", self.workflow)
        self.assertEqual(len(handing), len(builders))


if __name__ == '__main__':
    unittest.main()
