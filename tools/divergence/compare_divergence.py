#!/usr/bin/env python3
"""Compares the oracle outputs of the optimisation divergence builds.

Kept identical in STXlib and gui_forms_tests (tools/divergence/
compare_divergence.py in each); change both together.

The same sources are built three ways (tools/divergence/divergence_builds.py
and its documentation):

  A  the shipped flags plus -ftrivial-auto-var-init=zero;
  B  the same optimisation level without the undefined-behaviour licences
     (-fwrapv -fno-strict-aliasing -fno-delete-null-pointer-checks
     -fno-finite-loops) and -ftrivial-auto-var-init=pattern;
  C  -O0 with -ftrivial-auto-var-init=pattern.

Each build runs the oracle one or more times. Code without undefined
behaviour gives the same bytes in every build and every run; this script
reports every place where it did not.

Layout read (one directory per build, one per run):

  RESULTS/<build>/identity.tsv          what the build is (flags, compiler, commit)
  RESULTS/<build>/run<N>/<output>       the oracle's outputs of run N

An output named `*.tsv` is keyed: each line is `<key>` TAB `<value>`, and
outputs are compared key by key (a test, a bit-identity item, an interface
case, a block of bit flips). Any other output is compared whole.

Classes of divergence:

  nondeterministic  two runs of one build differ: address, time or thread
                    scheduling reaches the output. Neutralise the source.
  A|B=C             A alone differs: undefined behaviour exploited under the
                    shipped licences, or a read of an uninitialised local
                    (A zero-initialises, B and C use the pattern).
  A=C|B             B alone differs: removing the licences changed what the
                    code did (wrapping, aliasing, null checks, loop finiteness).
  A=B|C             C alone differs: optimisation-dependent; undefined
                    behaviour the removed licences do not cover, or an
                    optimiser fault.
  A|B|C             all three differ.
  missing           an output or key exists in some runs and not in others.

Usage:
  compare_divergence.py --results DIR [--builds A,B,C] [--baseline FILE]
                        [--shrink-from FILE] [--json PATH] [--limit N]

Exit status: 0 when every divergence is covered by the baseline and no
baseline line is stale; 1 otherwise; 2 on a usage error or missing results.

Baseline (shrink-only): one line per known divergence,
`<output>` TAB `<key>` TAB `<class>` TAB `<reason>`. A reason starting with
`unreviewed` is refused. A line whose divergence no longer appears fails the
run until it is removed. With --shrink-from OLD, a line not in OLD fails.
"""

import argparse
import json
import sys
from pathlib import Path

LIMITS = (
    "Limits: this compares bytes, nothing more. It sees only undefined behaviour that the optimiser "
    "exploited, on paths the oracle drives, and that the builds treat differently. Agreement is not "
    "evidence that no undefined behaviour is present; it does not replace UBSan or MemorySanitizer. "
    "Outputs outside the oracle (test logs, timings) are not compared, and non-determinism shows only "
    "when it differs between the runs made."
)

MEANINGS = {
    "nondeterministic": "two runs of one build differ: address, time or scheduling reaches the output",
    "A|B=C": "A alone differs: undefined behaviour under the shipped licences, or an uninitialised read "
             "(A zero-initialises, B and C use the pattern)",
    "A=C|B": "B alone differs: removing the licences changed the result (wrapping, aliasing, null checks, "
             "loop finiteness)",
    "A=B|C": "C alone differs: optimisation-dependent; undefined behaviour outside the removed licences, "
             "or an optimiser fault",
    "A|B|C": "all three builds differ",
    "missing": "present in some runs and not in others (a crash, a refusal or a skipped step)",
}

WHOLE = "(whole output)"
CONTEXT = 24


class UsageError(Exception):
    pass


def read_keyed(text):
    """Keyed lines in order; a line without a tab is keyed by its number; a
    repeated key gets `#2`, `#3` and so on."""
    values = {}
    seen = {}
    for number, line in enumerate(text.split("\n"), 1):
        if line == "":
            continue
        if "\t" in line:
            key, value = line.split("\t", 1)
        else:
            key, value = "line %d" % number, line
        count = seen.get(key, 0) + 1
        seen[key] = count
        if count > 1:
            key = "%s#%d" % (key, count)
        values[key] = value
    return values


def read_identity(path):
    if not path.is_file():
        return {}
    return read_keyed(path.read_text(encoding="utf-8", errors="replace"))


def load(results, builds):
    """{build: {run: {output: text or bytes}}} and {build: identity}."""
    runs = {}
    identities = {}
    for build in builds:
        root = results / build
        if not root.is_dir():
            raise UsageError("no results for build %s in %s" % (build, results))
        identities[build] = read_identity(root / "identity.tsv")
        found = {}
        for run in sorted(root.iterdir()):
            if not run.is_dir() or not run.name.startswith("run"):
                continue
            outputs = {}
            for path in sorted(run.rglob("*")):
                if path.is_file():
                    outputs[path.relative_to(run).as_posix()] = path.read_bytes()
            found[run.name] = outputs
        if not found:
            raise UsageError("build %s has no run directories in %s" % (build, root))
        runs[build] = found
    return runs, identities


def classify(builds, canonical):
    """The class of a divergence between builds, from which builds agree."""
    groups = []
    for build in builds:
        for group in groups:
            if canonical[group[0]] == canonical[build]:
                group.append(build)
                break
        else:
            groups.append([build])
    if len(groups) == 1:
        return None
    return "|".join("=".join(group) for group in groups)


def first_difference(left, right):
    """The first byte offset at which two byte strings differ (or the shorter length)."""
    limit = min(len(left), len(right))
    for index in range(limit):
        if left[index] != right[index]:
            return index
    return limit


def excerpt(data, offset):
    start = max(0, offset - CONTEXT)
    piece = data[start:offset + CONTEXT]
    shown = piece.decode("utf-8", errors="replace").replace("\t", "\\t").replace("\n", "\\n")
    hexed = " ".join("%02x" % byte for byte in data[offset:offset + 8])
    return "at byte %d: ...%s...  [%s]" % (offset, shown, hexed if hexed else "end")


def describe(values, order):
    """Context lines: every observed value against the first one, with the
    first differing byte."""
    lines = []
    reference = None
    for name in order:
        value = values[name]
        if value is None:
            lines.append("%s: absent" % name)
            continue
        if reference is None:
            reference = (name, value)
            lines.append("%s: %d bytes" % (name, len(value)))
            continue
        if value == reference[1]:
            lines.append("%s: same as %s" % (name, reference[0]))
            continue
        offset = first_difference(reference[1], value)
        lines.append("%s: first differs from %s %s" % (name, reference[0], excerpt(value, offset)))
        lines.append("%s %s" % (" " * len(name), "  %s %s" % (reference[0], excerpt(reference[1], offset))))
    return lines


def judge(builds, values, observed, key):
    """The divergence of one key, or None when every run of every build agrees."""
    unsteady = []
    canonical = {}
    for build in builds:
        seen = {observed["%s/%s" % (build, run)] for run in values[build]}
        if len(seen) > 1:
            unsteady.append(build)
        canonical[build] = observed["%s/%s" % (build, next(iter(values[build])))]
    if any(value is None for value in observed.values()):
        klass = "missing"
    elif unsteady:
        klass = "nondeterministic"
    else:
        klass = classify(builds, canonical)
    if klass is None:
        return None
    divergence = {"key": key, "class": klass, "meaning": MEANINGS.get(klass, "builds disagree"),
                  "context": describe(observed, list(observed))}
    if klass == "nondeterministic":
        divergence["builds"] = unsteady
    return divergence


def compare(runs, builds):
    """Every divergence, as dicts: output, key, class, context."""
    outputs = sorted({output for build in builds for run in runs[build].values() for output in run})
    divergences = []
    compared_keys = 0
    for output in outputs:
        keyed = output.endswith(".tsv")
        # values[build][run] = {key: bytes}, for the runs that wrote the
        # output (a build may run some outputs fewer times, as ctest).
        values = {}
        for build in builds:
            present = {}
            for run, files in runs[build].items():
                data = files.get(output)
                if data is None:
                    continue
                if keyed:
                    present[run] = {key: value.encode("utf-8")
                                    for key, value in read_keyed(data.decode("utf-8", "replace")).items()}
                else:
                    present[run] = {WHOLE: data}
            values[build] = present
        lacking = [build for build in builds if not values[build]]
        compared_keys += 1 if lacking else 0
        if lacking:
            divergences.append({"output": output, "key": WHOLE, "class": "missing",
                                "meaning": MEANINGS["missing"],
                                "context": ["no run of build %s wrote it" % ", ".join(lacking)]})
            continue
        keys = []
        seen = set()
        for build in builds:
            for found in values[build].values():
                for key in found:
                    if key not in seen:
                        seen.add(key)
                        keys.append(key)
        for key in keys:
            compared_keys += 1
            observed = {}
            for build in builds:
                for run, found in values[build].items():
                    observed["%s/%s" % (build, run)] = found.get(key)
            divergence = judge(builds, values, observed, key)
            if divergence is None:
                continue
            divergence["output"] = output
            divergences.append(divergence)
    return divergences, len(outputs), compared_keys


def read_baseline(path):
    """{(output, key): (class, reason, line number)}; raises UsageError on a malformed line."""
    entries = {}
    problems = []
    if path is None or not path.is_file():
        return entries, problems
    for number, line in enumerate(path.read_text(encoding="utf-8").split("\n"), 1):
        if line.strip() == "" or line.startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) != 4 or not all(field.strip() for field in fields):
            problems.append("%s:%d: a line is output TAB key TAB class TAB reason" % (path, number))
            continue
        output, key, klass, reason = fields
        if reason.strip().lower().startswith("unreviewed"):
            problems.append("%s:%d: unreviewed entries are refused; give the reviewed reason" % (path, number))
            continue
        if (output, key) in entries:
            problems.append("%s:%d: %s %s is listed twice" % (path, number, output, key))
            continue
        entries[(output, key)] = (klass, reason, number)
    return entries, problems


def line_of(item):
    """A baseline item's line number, to report in file order."""
    return item[1][2]


def apply_baseline(divergences, entries, path):
    """Marks covered divergences; returns the stale and the class-changed baseline problems."""
    problems = []
    used = set()
    for divergence in divergences:
        entry = entries.get((divergence["output"], divergence["key"]))
        if entry is None:
            continue
        if entry[0] != divergence["class"]:
            problems.append("%s:%d: %s %s is baselined as %s but is now %s"
                            % (path, entry[2], divergence["output"], divergence["key"], entry[0],
                               divergence["class"]))
            used.add((divergence["output"], divergence["key"]))
            continue
        divergence["baselined"] = entry[1]
        used.add((divergence["output"], divergence["key"]))
    for (output, key), entry in sorted(entries.items(), key=line_of):
        if (output, key) not in used:
            problems.append("%s:%d: stale: %s %s no longer diverges; remove the line (shrink-only)"
                            % (path, entry[2], output, key))
    return problems


def shrink_problems(entries, old_entries, path):
    problems = []
    for (output, key), entry in sorted(entries.items(), key=line_of):
        old = old_entries.get((output, key))
        if old is None or old[0] != entry[0]:
            problems.append("%s:%d: %s %s is not in the earlier baseline; the baseline only shrinks"
                            % (path, entry[2], output, key))
    return problems


def report(divergences, identities, builds, runs, outputs, keys, problems, limit, stream):
    print("Optimisation divergence comparison", file=stream)
    for build in builds:
        identity = identities.get(build, {})
        print("  build %s (%d runs): %s" % (build, len(runs[build]),
                                            "; ".join("%s %s" % item for item in identity.items()) or "no identity"),
              file=stream)
    print("  compared: %d outputs, %d keys" % (outputs, keys), file=stream)
    open_divergences = [divergence for divergence in divergences if "baselined" not in divergence]
    print("  divergences: %d (%d in the baseline)"
          % (len(divergences), len(divergences) - len(open_divergences)), file=stream)
    print(LIMITS, file=stream)
    shown = 0
    for divergence in divergences:
        if limit and shown >= limit:
            print("... %d more not shown (--limit)" % (len(divergences) - shown), file=stream)
            break
        shown += 1
        status = "baselined" if "baselined" in divergence else "DIVERGENCE"
        print("%s %s output %s key %s" % (status, divergence["class"], divergence["output"], divergence["key"]),
              file=stream)
        print("    meaning: %s" % divergence["meaning"], file=stream)
        if "builds" in divergence:
            print("    unsteady in: %s" % ", ".join(divergence["builds"]), file=stream)
        if "baselined" in divergence:
            print("    baseline reason: %s" % divergence["baselined"], file=stream)
        for line in divergence["context"]:
            print("    %s" % line, file=stream)
    for problem in problems:
        print("BASELINE %s" % problem, file=stream)
    passed = not open_divergences and not problems
    print("result: %s" % ("no unlisted divergence" if passed else "divergences or baseline problems above"),
          file=stream)
    return passed


def run(arguments, stream=sys.stdout):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--results", required=True, type=Path)
    parser.add_argument("--builds", default="A,B,C")
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--shrink-from", type=Path)
    parser.add_argument("--json", type=Path)
    parser.add_argument("--limit", type=int, default=0)
    options = parser.parse_args(arguments)
    builds = [build for build in options.builds.split(",") if build]
    try:
        if len(builds) < 2:
            raise UsageError("--builds names at least two builds")
        runs, identities = load(options.results, builds)
        divergences, outputs, keys = compare(runs, builds)
        entries, problems = read_baseline(options.baseline)
        if options.baseline is not None and options.baseline.is_file():
            problems += apply_baseline(divergences, entries, options.baseline)
        if options.shrink_from is not None:
            old_entries, old_problems = read_baseline(options.shrink_from)
            problems += shrink_problems(entries, old_entries, options.baseline)
    except UsageError as error:
        print("compare_divergence: %s" % error, file=sys.stderr)
        return 2
    passed = report(divergences, identities, builds, runs, outputs, keys, problems, options.limit, stream)
    if options.json is not None:
        options.json.write_text(json.dumps({"builds": builds, "identities": identities, "outputs": outputs,
                                            "keys": keys, "divergences": divergences, "problems": problems,
                                            "limits": LIMITS, "passed": passed}, indent=1) + "\n",
                                encoding="utf-8")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(run(sys.argv[1:]))
