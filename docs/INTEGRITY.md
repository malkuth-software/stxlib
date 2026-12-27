# STXlib integrity (STXC)

The integrity document for STXlib and GUI.Forms is one document, kept in the
GUI.Forms repository: `docs/integrity/STXC.md` (branch
`claude/stxc-integrity` until it merges). It states every STXC claim with
the mechanism that enforces it and where that mechanism runs, lists every
claim not yet enforced as a gap, and carries the dependency diagrams. Its
claim ids are used below.

This page is the STXlib part of it: what STXlib's own tree enforces, read at
`origin/main` `99883b7` (2026-11-30). Nothing here was built or run to write
it.

## What CI runs on every change

`.github/workflows/ci.yml`:

| Job | What it proves | Claims |
|---|---|---|
| `linux-glibc (debug)` | Debug tree at `-O1` with libc++; the bit-identity lines; clang-tidy (advisory, never failing) | |
| `linux-glibc (no-exceptions)` | every target with `-fno-exceptions`; `stxlib_no_exception_symbols` | EXC-1 |
| `linux-glibc (asan)` | the whole suite under ASan and UBSan (`-fno-sanitize-recover=all`); then the module-unload test under LSan | UAF-6, DF-7, LK-1, OOB-14, NUL-2 |
| `linux-glibc (tsan-1)`, `(tsan-2)` | the whole suite under TSan, split in two | CONC-9 |
| `linux-musl`, `linux-aarch64`, `windows` | plain builds and the suite (no sanitizers) | |
| `census` | the construct census of every source (`proofs/b1/tools/census.py`) | |

Every tree's ctest runs through `tools/ci_ctest.py`: a test with no TIMEOUT
of its own stops at 60 seconds times the tree's multiplier (WD-3).
Every Python test is registered through `stxlib_python_test`
(`cmake/StxlibPythonTests.cmake`) with a weight. The heavy ones (whole-tree
scans, and those over 2 s alone on the M4) share one RESOURCE_LOCK, so ctest
never runs two at once, and start first; `stxlib_python_test_weights`
(`tools/check_test_weights.py`) fails a tree where a Python test has no
weight, a heavy one lacks the lock, or a whole-tree scan is registered light.

The checks registered as ctest tests (`CMakeLists.txt`), so they run in
every leg that configures them:

| Test | Check | Claims |
|---|---|---|
| `stxlib_thread_safety_gate`, `_refuses` | `-Werror=thread-safety` accepts the uses and rejects the misuse; the analysis is on for every target under Clang | CONC-1 |
| `stxlib_globals` | every mutable global is atomic, thread-local, guarded or pre-thread (`tools/globals_allowance.txt`, 33) | CONC-3 |
| `stxlib_cast_zones`, `stxlib_cast_smells` | no raw pointer cast outside `include/stxlib/casts.hpp`, the host surface and the allocator zone; S1 to S5 verdicts (`tools/cast_smells_baseline.txt`, 215) | CAST-1, CAST-3, UAF-4 |
| `stxlib_stx_minmallocpp_interleave_0` to `_6` (`_9` with a sanitizer), `_partition` | the allocator's ownership protocol under every interleaving with up to two preemptions, in 7 shards (10 with a sanitizer) by subtree of the search, two levels down, and the check that the shards run every schedule once (POSIX) | CONC-5 |
| `stxlib_stx_minmallocpp_surface`, `_fixed_surface` | the allocator's objects call only listed host functions; the fixed region calls no mapping function | LK-5 |
| `stxlib_ic_declarations`, `stxlib_ic_deductions`, `stxlib_ic_model_checks` | the behavioural declarations' outputs are current, the deductions are current, and a recorded model-checker run discharges an obligation only while its hashes match | UAF-9, UAF-10, UAF-12, UAF-13, IO-1, OOB-6 |
| `stxlib_ic_engine_run_0` to `_12`, `_partition` | the block engine over every component, 200 cases, in 13 shards by case, and the check that the shards hold every case once | OOB-6 |
| `stxlib_fft_walk_generator`, `_self_test` | the generated FFT kernels are the generator's output, which it writes only after checking every access; nine planted misses are refused | OOB-1 |
| `stxlib_xml_bounded_tests`, `stxlib_xml_bounded_surface`, `stxlib_xml_bounded_only_*` | bounded XML refuses by name when storage runs out, reaches no allocation, and a bounded-only consumer cannot name the allocating forms | OOB-11, XML-1, XML-2 |
| `stxlib_death_*` | must-end cases: double and foreign release (tag mode), the stale XML document, the fail-fast reporter contract | DF-1, UAF-14, EXC-7 |
| `stxlib_io_tests`, `stxlib_io_machines_tests` | the I/O layer and every cell of its machines' tables | IO-4 |
| `stxlib_bit_identity*` | each host prints the frozen floating-point lines | |

## Proofs recorded

`proofs/ic/model_checks.json` records three GenMC (RC11) runs of
2026-11-29, each with the hashes of the files it read:

| Obligation | Model | Runs |
|---|---|---|
| `stxlib.stx_minmallocpp.ownership_weak_memory` | `proofs/genmc/stx_minmallocpp_ownership.c` | 3 scenarios pass, 2 broken variants fail |
| `stxlib.io.detail.lane.protocol_weak_memory` | `proofs/genmc/stxlib_io_lanes.c` | 2 pass, 4 broken fail |
| `stxlib.io.detail.streamlife.cancel_race_weak_memory` | `proofs/genmc/stxlib_io_cancel.c` | 2 pass, 3 broken fail |

`proofs/ic/GATE.md`: 27 components, 512 of 522 obligations discharged; the
10 open ones name the tests that cover them.

`proofs/REPORT.md` records the ESBMC 8.6 runs of 2026-11-29 on the M4
(the allocator's size classes, alignment rule, block index, run lists and
page bitmap: VERIFICATION SUCCESSFUL within the stated bounds). These are
not hash-checked (DF-6, OOB-4: INT).

## STXlib's gaps

From section 6.1 of the integrity document, the ones in this tree:

- **UNI-2.** `-Wall -Wextra -Wpedantic -Wconversion -Wshadow` are warnings,
  not failures; only `thread-safety` is an error.
- **CERT-3, CERT-5.** `tools/check_std_rules.py` has no float-loop-counter
  or bare-termination rule.
- **OOB-2, OOB-3.** The FFT checked-lane run (`STXLIB_FFT_CHECKED_LANES`)
  is in no CI leg and has no recorded run.
- **OOB-5, UAF-11, UAF-15, LK-7.** Argued in `proofs/REPORT.md`, not
  machine-checked: the free-run index, the release refusal, trampoline
  revocation, thread records.
- **CONC-8.** Channels, `AtomicPool` and the atomic waits have no
  weak-memory model check (the context-wake model on
  `claude/io-migration-2` covers part of channels, not yet recorded).
- **IO-5, IO-6.** Open obligations of `Loop`, `LoopThread` and `Stopping`;
  the poll backend (`STXLIB_IO_POLL`) in no CI configuration.
- **WD-5, WD-6.** `linux-glibc` (90 minutes), `windows` (80) and
  `linux-aarch64` (60) exceed the 50-minute line; tests such as
  `stxlib_fft_checked_lanes` (3600 s) keep limits over 60 seconds.
- **TC-2.** The jobs take the newest LLVM 23.1.x their package source has
  and warn when it is not 23.1.7.
- `proofs/REPORT.md`'s row for the GenMC ownership model still says
  "written, not yet run"; `proofs/ic/model_checks.json` records the run.

## Coming with rollup 2

- `tools/check_wait_rules.py` and ctest `stxlib_wait_rules` (STXC-CONC-W;
  `tools/wait_baseline.txt`, 40 lines; 23 in-source registrations), and the
  GenMC model `proofs/genmc/stxlib_context_wake.c`, on
  `claude/io-migration-2` (`36fb2a37e`).
- E1 recursion bounds and E5 verdicts for STXlib on `claude/stxc-leftovers`
  (`2f59360`).
- The open D1 gates and D2 on `claude/stxc-wave2-sweep` (`1a8b352`).

## STXlib's own dependency cycle

The ecosystem audit found STXlib's seven source areas (algorithms, core,
header-only, hosted, mcp, state, zones) to form one cycle among themselves:
1,141 of 16,460 cross-area pairs point up in the least-upward order. The
diagram is `docs/integrity/diagrams/stxlib_areas.svg` in GUI.Forms; the
order STXlib's areas must follow is for the R5 table to fix.
