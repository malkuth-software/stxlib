# Optimisation divergence builds

The divergence job builds the same sources three ways with the pinned LLVM
(23.1.7), runs one oracle in each build and compares the outputs byte for
byte. If the code has no undefined behaviour, every build produces the same
bytes. A difference points at undefined behaviour that the optimiser
exploited, at an optimiser fault, or at non-determinism. Unlike Alive2, the
job covers the whole pipeline, backend included, on the binaries that
actually run.

It is a local job, run once per checkpoint on the M4 or the Linux build
host. It is in no CI workflow.

## The builds

| Build | Flags |
|---|---|
| A | the shipped flags (`CMAKE_BUILD_TYPE=Release`, CMake's `-O3 -DNDEBUG`, libc++) plus `-ftrivial-auto-var-init=zero` |
| B | the same level with the undefined-behaviour licences removed: `-fwrapv -fno-strict-aliasing -fno-delete-null-pointer-checks -fno-finite-loops -ftrivial-auto-var-init=pattern` |
| C | `-O0 -DNDEBUG` with `-ftrivial-auto-var-init=pattern` |

All three keep STXlib's floating-point discipline (`-ffp-contract=off
-fno-fast-math`, checked at configure time), so floating-point results must
match as well. A zero-initialises and B pattern-initialises, so a read of an
uninitialised local makes A diverge from B and C.

## The oracle

Each build runs the oracle `--repeats` times (default 2). The outputs of a
run are:

| Output | What it holds | Keyed by |
|---|---|---|
| `tests.tsv` | ctest outcome of every test (`--test-repeats` runs, default 1) | test |
| `bit_identity.tsv`, `bit_identity_dekker.tsv` | `stxlib_bit_identity`, the items of `tests/bit_identity_expected.txt` | item |
| `ic_trace.tsv` | `stxlib_ic_run --trace`: each case's finding, outcome counts and transcript | component, mode, case |
| `ic_gate.json`, `ic_summary.txt` | the interface-contract run's integrity counts and summary | whole file |
| `xml_flip.tsv`, `json_flip.tsv` | `--digest` of the seeded bit-flip runs: failure codes and positions, or written bytes | block of 1000 inputs |
| `status.tsv` | each oracle program's exit status | program |

ctest is compared by outcome only; test logs and timings are not compared.

## Neutralised sources

The job removes the address- and time-dependent sources it knows about
before it compares:

- libc++'s unstable-sort shuffle normally takes its seed from an address.
  The job fixes the seed with `STXLIB_UNSTABLE_ORDER_SEED`, the same in all
  three builds.
- `TZ=UTC` and `LC_ALL=C` are set for every run, and `STX_SIMD_LEVEL` is
  cleared.
- STXlib's hash tables are unseeded, and the oracle draws all of its inputs
  from fixed seeds.

Address randomisation stays on, deliberately. An output that depends on an
address then differs between two runs of one build, and the comparator
reports it as `nondeterministic` rather than blaming a build. Thread
scheduling is caught the same way, but only when it changes a result between
the runs that were made.

## The self-check

Before the real oracle runs, the job runs `stxlib_divergence_probe`
(`tests/divergence_probe.cpp`, built only with `STXLIB_DIVERGENCE_PROBE`)
twice in each build:

- An uninitialised read is seeded and must come out as `A|B=C`.
- A heap address is seeded and must come out as `nondeterministic`.
- Without seeds, the probe must agree everywhere.

If any of these fails, the job stops, because the comparison cannot be
relied on to see what it is for. The most likely cause is address
randomisation being switched off on the host.

## Running it

From an STXlib checkout on the M4 or the Linux build host, with the pinned
clang on `PATH`:

```sh
python3 -I tools/divergence/divergence_builds.py --work ../divergence-work \
    --baseline-base <previous checkpoint>
```

- The three trees go to `WORK/build-{A,B,C}` and the outputs to
  `WORK/results/<build>/run<N>/`.
- The report goes to standard output, `WORK/report.txt` and
  `WORK/report.json`.
- `--skip-build` reruns the oracle on existing trees.
- `--cc` and `--cxx` name the compiler; `--launcher ccache` caches.
- `--ic-cases` and `--ic-steps` size the interface-contract run (default 100
  cases of up to 32 steps per component and mode).
- `--ctest-args` passes ctest options, for example `-R` to narrow a triage
  rerun.

The comparator can also run on its own over saved results:

```sh
python3 -I tools/divergence/compare_divergence.py --results WORK/results \
    --baseline tools/divergence/baseline.txt
```

Exit status: 0 when the self-check holds and every divergence is in the
baseline; 1 on a divergence, a baseline problem or a failed self-check; 2
on a configure, build or usage failure.

## Per checkpoint

1. Run the job on the checkpoint's STXlib head, with `--baseline-base` set
   to the previous checkpoint's commit.
2. Triage each `DIVERGENCE` line by its class:
   - `nondeterministic`: an address, the time or scheduling reaches the
     output. Remove the source or exclude it from the output.
   - `A|B=C`: an uninitialised read, or undefined behaviour under the
     shipped licences. Rerun the named test under UBSan and MemorySanitizer.
   - `A=C|B`: wrapping, aliasing, null checks or loop finiteness changed the
     result.
   - `A=B|C`: optimisation-dependent. Either undefined behaviour outside the
     removed licences or an optimiser fault. Reduce it before calling it a
     compiler bug.
   - `A|B|C`: all three differ.
   - `missing`: a crash, a refusal or a skipped step. `status.tsv` has the
     exit codes.
3. Fix the construction. A divergence that cannot be fixed at this
   checkpoint goes into the baseline as
   `output TAB key TAB class TAB reason`, with the reviewed reason, added in
   a run without `--baseline-base`. An `unreviewed` reason is refused.
4. The baseline only shrinks. A line whose divergence has gone fails the run
   until it is removed. With `--baseline-base`, a line the earlier
   checkpoint did not have fails the run.

Each report line names the output, the key (the test, item, case or block),
the class and its meaning. Every run's value is shown against the first,
with the first differing byte offset, a text excerpt and the bytes in hex.
The header names the three build identities (flags, compiler, commit,
system).

## What it does not see

The job compares bytes, and agreement between the builds is not evidence
that the code is free of undefined behaviour. Its blind spots:

- undefined behaviour that the optimiser did not exploit;
- paths the oracle does not drive;
- results that the three builds happen to treat alike;
- outputs outside the oracle;
- non-determinism that did not change between the runs made.

It does not replace UBSan, ASan or MemorySanitizer. The report states these
limits in its own output.
