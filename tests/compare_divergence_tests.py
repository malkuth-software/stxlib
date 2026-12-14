#!/usr/bin/env python3
"""tools/divergence/compare_divergence.py's own tests (the optimisation
divergence builds): each class of divergence is caught and attributed, a
clean tree with an empty baseline passes, and the baseline only shrinks.
The job's probe (tests/divergence_probe.cpp) checks the same classes on the
real binaries; these check the comparator on outputs written here."""

import io
import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools" / "divergence"))

import compare_divergence  # noqa: E402
import divergence_builds  # noqa: E402

PATTERN = "aaaaaaaaaaaaaaaa"


def write_results(root, outputs):
    """outputs: {build: [ {file: text}, ... one dict per run ]}."""
    for build, runs in outputs.items():
        (root / build).mkdir(parents=True, exist_ok=True)
        (root / build / "identity.tsv").write_text("build\t%s\n" % build, encoding="utf-8")
        for number, files in enumerate(runs, 1):
            run = root / build / ("run%d" % number)
            run.mkdir(parents=True, exist_ok=True)
            for name, text in files.items():
                (run / name).write_text(text, encoding="utf-8")


def same_everywhere(files, repeats=2):
    return {build: [dict(files) for _ in range(repeats)] for build in ("A", "B", "C")}


def compare(root, *extra):
    stream = io.StringIO()
    report = root / "report.json"
    status = compare_divergence.run(["--results", str(root / "results"), "--json", str(report)] + list(extra),
                                    stream)
    found = json.loads(report.read_text(encoding="utf-8"))
    return status, found, stream.getvalue()


def classes(found):
    return {(divergence["output"], divergence["key"]): divergence["class"] for divergence in found["divergences"]}


class Classes(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        self.results = self.root / "results"

    def tearDown(self):
        self.directory.cleanup()

    def test_clean_tree_and_empty_baseline_pass(self):
        baseline = self.root / "baseline.txt"
        baseline.write_text("# empty\n", encoding="utf-8")
        write_results(self.results, same_everywhere({"tests.tsv": "a\tPassed\nb\tPassed\n",
                                                     "ic_gate.json": "{\"x\": 1}\n"}))
        status, found, text = compare(self.root, "--baseline", str(baseline))
        self.assertEqual(status, 0)
        self.assertEqual(found["divergences"], [])
        self.assertIn("Limits:", text)
        self.assertNotIn("proved", text.lower())
        self.assertNotIn("proven", text.lower())

    def test_uninitialised_read_is_a_alone(self):
        # Zero initialisation in A, the pattern in B and C.
        outputs = {"A": [{"probe.tsv": "clean\t1\nseeded\t%s\n" % ("0" * 16)}] * 2,
                   "B": [{"probe.tsv": "clean\t1\nseeded\t%s\n" % PATTERN}] * 2,
                   "C": [{"probe.tsv": "clean\t1\nseeded\t%s\n" % PATTERN}] * 2}
        write_results(self.results, outputs)
        status, found, text = compare(self.root)
        self.assertEqual(status, 1)
        self.assertEqual(classes(found), {("probe.tsv", "seeded"): "A|B=C"})
        self.assertIn("DIVERGENCE A|B=C output probe.tsv key seeded", text)
        self.assertIn("at byte 0", text)

    def test_each_build_pattern_is_named(self):
        outputs = {"A": [{"o.tsv": "b\t1\nc\t1\nall\t1\n"}],
                   "B": [{"o.tsv": "b\t2\nc\t1\nall\t2\n"}],
                   "C": [{"o.tsv": "b\t1\nc\t3\nall\t3\n"}]}
        write_results(self.results, outputs)
        _, found, _ = compare(self.root)
        self.assertEqual(classes(found), {("o.tsv", "b"): "A=C|B", ("o.tsv", "c"): "A=B|C",
                                          ("o.tsv", "all"): "A|B|C"})

    def test_address_dependent_output_is_nondeterministic(self):
        # Differs between two runs of one build: attributed to non-determinism,
        # not to a build, even when the builds differ too.
        outputs = {"A": [{"probe.tsv": "address\t0x1000\n"}, {"probe.tsv": "address\t0x7000\n"}],
                   "B": [{"probe.tsv": "address\t0x2000\n"}, {"probe.tsv": "address\t0x2000\n"}],
                   "C": [{"probe.tsv": "address\t0x3000\n"}, {"probe.tsv": "address\t0x5000\n"}]}
        write_results(self.results, outputs)
        status, found, text = compare(self.root)
        self.assertEqual(status, 1)
        self.assertEqual(classes(found), {("probe.tsv", "address"): "nondeterministic"})
        self.assertEqual(found["divergences"][0]["builds"], ["A", "C"])
        self.assertIn("unsteady in: A, C", text)

    def test_first_differing_byte_of_a_whole_output(self):
        outputs = same_everywhere({"ic_gate.json": "{\"steps\": 123}\n"}, repeats=1)
        outputs["C"] = [{"ic_gate.json": "{\"steps\": 124}\n"}]
        write_results(self.results, outputs)
        _, found, text = compare(self.root)
        self.assertEqual(classes(found), {("ic_gate.json", compare_divergence.WHOLE): "A=B|C"})
        self.assertIn("at byte 12", text)

    def test_missing_output_and_missing_key(self):
        outputs = same_everywhere({"tests.tsv": "a\tPassed\nb\tPassed\n", "x.tsv": "k\t1\n"}, repeats=1)
        outputs["B"] = [{"tests.tsv": "a\tPassed\n"}]
        write_results(self.results, outputs)
        _, found, _ = compare(self.root)
        self.assertEqual(classes(found), {("tests.tsv", "b"): "missing",
                                          ("x.tsv", compare_divergence.WHOLE): "missing"})

    def test_an_output_run_fewer_times_is_not_missing(self):
        # ctest runs only in the first run by default.
        outputs = {build: [{"tests.tsv": "a\tPassed\n", "o.tsv": "k\t1\n"}, {"o.tsv": "k\t1\n"}]
                   for build in ("A", "B", "C")}
        write_results(self.results, outputs)
        status, found, _ = compare(self.root)
        self.assertEqual(status, 0)
        self.assertEqual(found["divergences"], [])


class Baseline(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        outputs = {"A": [{"o.tsv": "k\t0\nsteady\t1\n"}], "B": [{"o.tsv": "k\t1\nsteady\t1\n"}],
                   "C": [{"o.tsv": "k\t1\nsteady\t1\n"}]}
        write_results(self.root / "results", outputs)
        self.baseline = self.root / "baseline.txt"

    def tearDown(self):
        self.directory.cleanup()

    def baseline_lines(self, *lines, path=None):
        (path or self.baseline).write_text("# header\n" + "".join(line + "\n" for line in lines), encoding="utf-8")

    def test_a_listed_divergence_passes(self):
        self.baseline_lines("o.tsv\tk\tA|B=C\treviewed: zero init hides a missing write in f()")
        status, found, text = compare(self.root, "--baseline", str(self.baseline))
        self.assertEqual(status, 0)
        self.assertIn("baselined A|B=C output o.tsv key k", text)

    def test_unreviewed_is_refused(self):
        self.baseline_lines("o.tsv\tk\tA|B=C\tunreviewed: later")
        status, found, _ = compare(self.root, "--baseline", str(self.baseline))
        self.assertEqual(status, 1)
        self.assertTrue(any("unreviewed" in problem for problem in found["problems"]))

    def test_stale_line_fails(self):
        self.baseline_lines("o.tsv\tk\tA|B=C\treviewed", "o.tsv\tsteady\tA|B=C\treviewed: fixed since")
        status, found, _ = compare(self.root, "--baseline", str(self.baseline))
        self.assertEqual(status, 1)
        self.assertTrue(any("stale" in problem and "steady" in problem for problem in found["problems"]))

    def test_changed_class_fails(self):
        self.baseline_lines("o.tsv\tk\tA=B|C\treviewed")
        status, found, _ = compare(self.root, "--baseline", str(self.baseline))
        self.assertEqual(status, 1)
        self.assertTrue(any("is now A|B=C" in problem for problem in found["problems"]))

    def test_malformed_line_fails(self):
        self.baseline_lines("o.tsv\tk\tA|B=C")
        status, _, _ = compare(self.root, "--baseline", str(self.baseline))
        self.assertEqual(status, 1)

    def test_baseline_only_shrinks(self):
        earlier = self.root / "earlier.txt"
        self.baseline_lines(path=earlier)
        self.baseline_lines("o.tsv\tk\tA|B=C\treviewed")
        status, found, _ = compare(self.root, "--baseline", str(self.baseline), "--shrink-from", str(earlier))
        self.assertEqual(status, 1)
        self.assertTrue(any("only shrinks" in problem for problem in found["problems"]))
        self.baseline_lines("o.tsv\tk\tA|B=C\treviewed", path=earlier)
        status, _, _ = compare(self.root, "--baseline", str(self.baseline), "--shrink-from", str(earlier))
        self.assertEqual(status, 0)


class JobPieces(unittest.TestCase):
    def test_ctest_lines(self):
        dots = " " + "." * 25
        lines = {
            "  1/9 Test   #1: stxlib_a_tests" + dots + "   Passed    0.12 sec": ("stxlib_a_tests", "Passed"),
            "  2/9 Test  #12: stxlib_b_tests" + dots + "***Failed    0.30 sec": ("stxlib_b_tests", "Failed"),
            "  3/9 Test   #3: stxlib_c_tests" + dots + "***Timeout 600.01 sec": ("stxlib_c_tests", "Timeout"),
            "  4/9 Test   #4: stxlib_d_tests ...***Exception: SegFault  0.05 sec":
                ("stxlib_d_tests", "Exception: SegFault"),
        }
        for line, (name, status) in lines.items():
            match = divergence_builds.CTEST_LINE.search(line)
            self.assertIsNotNone(match, line)
            self.assertEqual(match.group(1), name)
            self.assertEqual(" ".join(match.group(2).replace("*", " ").split()), status)

    def test_keyed_lines(self):
        data = b"# stxlib bit identity\nmath.exp.double bb5b 5144\nalready\tkeyed\n\n"
        self.assertEqual(divergence_builds.keyed_lines(data),
                         b"# 1\t# stxlib bit identity\nmath.exp.double\tbb5b 5144\nalready\tkeyed\n")

    def test_the_three_builds(self):
        self.assertEqual(divergence_builds.BUILDS["A"]["extra"], ["-ftrivial-auto-var-init=zero"])
        self.assertEqual(divergence_builds.BUILDS["B"]["extra"],
                         ["-fwrapv", "-fno-strict-aliasing", "-fno-delete-null-pointer-checks", "-fno-finite-loops",
                          "-ftrivial-auto-var-init=pattern"])
        self.assertEqual(divergence_builds.BUILDS["C"]["extra"], ["-ftrivial-auto-var-init=pattern"])
        self.assertTrue(divergence_builds.BUILDS["C"]["release"].startswith("-O0"))


if __name__ == "__main__":
    unittest.main()
