# Provenance

Code in this repository that came from elsewhere, with its source, commit
and how it was taken. Third-party code is pinned and hashed here and never
edited in place (AGENTS.md). First-party code ported from stx_auxlib is
listed so the port can be compared with its origin.

## Ported from stx_auxlib (first party, MIT)

Copy point (decision M2): malkuth-software/stx_auxlib main at
`b6e330a73771253c87bf7afbe436476dbfc55cd2` (2026-11-13: `3d9bed2` plus the
CMake fix `d93d169`; stx_auxlib is frozen there). Every later batch copies
from this commit. Batch 1 was first read at `08c8132d41a8b210dd8dfda34b13d8da81b09e79`;
`git diff --stat 08c8132 b6e330a` over the five source files below and
`tests/ownership_death_tests.cpp` is empty, so the ports are the same at
`b6e330a`. Read from the STXlib workspace's reference clone. "Ported" means
rewritten to STXlib's vocabulary and layout with the same algorithm; the
differences are stated in each file's header comment.

| STXlib file | stx_auxlib file | Change |
|---|---|---|
| `src/core/memory.cpp` | `src/hosted/memory.cpp` | the tag value is derived from addresses, not host entropy (entropy module not yet ported); host calls through `src/hosted/host.hpp`; the report goes through `src/core/report.cpp`; release consults a per-image registry of live blocks before reading any header (stx_auxlib read the tag below any address, which faults for a foreign block at the start of a mapping) |
| `src/hosted/c_library/c_library.cpp` (`allocate_block`, `release_block`) | `src/hosted/memory_host.cpp` | the alignment is validated here too |
| `src/hosted/posix/console_posix.cpp` (`write_standard_error`) | `src/hosted/console_posix.cpp` (`write`) | standard error only; failures are ignored (used only while reporting a failure) |
| `src/core/checked.hpp` (`STXLIB_MODULAR`) | `src/checked.hpp` (`STX_AUXLIB_MODULAR`) | the marker only |
| `include/stxlib/memory.hpp` | `include/stx_auxlib/memory.hpp` | the contract, restated for STXlib; `in_backend_heap` not carried (no mimalloc backend yet) |
| `tests/death_tests.cpp` (`double_release`, `foreign_release`, `foreign_free`, `foreign_delete`) | `tests/ownership_death_tests.cpp` | one process per case started by CTest instead of a parent that starts children; `foreign_free` and `foreign_delete` skipped under ThreadSanitizer (proofs/REPORT.md) |

### Batch 2a: the platform layer's first modules, from `b6e330a`

Ported files keep the algorithm and the settled platform differences; the
interface is restated in STXlib's vocabulary (no `std::` in headers;
failures as error records; process-wide state in `stxlib_state`). Each
file's header comment names its changes.

| STXlib file | stx_auxlib file (at `b6e330a`) |
|---|---|
| `include/stxlib/capabilities.hpp`, `src/core/capabilities.cpp` | `include/stx_auxlib/capabilities.hpp`; `capability_available` in `src/hosted/desktop_posix.cpp` and `desktop_windows.cpp` |
| `include/stxlib/clocks.hpp`, `src/hosted/cxx_runtime/clocks.cpp` | `include/stx_auxlib/clocks.hpp`, `src/hosted/clocks.cpp` |
| `include/stxlib/console.hpp`, `src/core/console.cpp`, `src/hosted/console_backend.hpp` | `include/stx_auxlib/console.hpp`, `src/hosted/console.cpp`, `src/hosted/console_backend.hpp` |
| `src/hosted/posix/console_posix.cpp`, `src/hosted/windows/console_windows.cpp` | `src/hosted/console_posix.cpp`, `src/hosted/console_windows.cpp` |
| `include/stxlib/environment.hpp`, `src/core/environment.cpp`, `src/hosted/environment_backend.hpp` | `include/stx_auxlib/environment.hpp`, `src/hosted/environment.cpp`, `src/hosted/environment_backend.hpp` |
| `src/hosted/posix/environment_posix.cpp`, `src/hosted/windows/environment_windows.cpp` | `src/hosted/environment_posix.cpp`, `src/hosted/environment_windows.cpp` |
| `src/core/spin_lock.hpp` (the yielding part) | `src/hosted/environment_lock.hpp` |
| `include/stxlib/entropy.hpp`, `src/hosted/posix/entropy_posix.cpp`, `src/hosted/windows/entropy_windows.cpp` | `random::fill_entropy` in `include/stx_auxlib/random.hpp`, `src/hosted/entropy_posix.cpp`, `src/hosted/entropy_windows.cpp` |
| `include/stxlib/process.hpp`, `src/core/process.cpp` | `include/stx_auxlib/process.hpp`, `src/hosted/process.cpp` (exit tasks; `fail` and `ensure` replaced by `STXLIB_REQUIRE`) |
| `include/stxlib/terminal.hpp`, `src/hosted/posix/terminal_posix.cpp`, `src/hosted/windows/terminal_windows.cpp` | `include/stx_auxlib/terminal.hpp`, `src/hosted/terminal_posix.cpp`, `src/hosted/terminal_windows.cpp` |
| `include/stxlib/events.hpp`, `src/hosted/posix/events_posix.cpp`, `src/hosted/windows/events_windows.cpp` | `include/stx_auxlib/events.hpp`, `src/hosted/events_posix.cpp`, `src/hosted/events_windows.cpp` |
| `src/hosted/windows/utf16.hpp`, `utf16.cpp` | `append_utf16` and `append_utf8` in `src/unicode.cpp` |
| `src/core/memory.cpp` (the image value now drawn from entropy) | `src/hosted/memory.cpp` |
| `tests/console_process_tests.cpp`, `tests/console_process_check.cmake` | the same paths |
| `tests/platform_tests.cpp` | `tests/clocks_tests.cpp`, `tests/environment_tests.cpp`, the terminal and events parts of `tests/capabilities_tests.cpp` |

### Batch 2b: paths, files, desktop and child processes, from `b6e330a`

As batch 2a. Two changes run through the batch: std::filesystem is no longer
used (it cannot report exhaustion in a build without exceptions), so the
operations stx_auxlib took from it are written over the host calls; and
owned objects that may cross modules (Path, File, Child, DirectoryListing)
keep their state inline or on STXlib's allocator, with process-wide parts
(write_file's serial, the abandoned children) in `stxlib_state` (layout 3).

| STXlib file | stx_auxlib file (at `b6e330a`) |
|---|---|
| `include/stxlib/path.hpp`, `src/core/path.cpp` | `include/stx_auxlib/paths.hpp`, `src/paths.cpp` (join and parent bound only their result) |
| `include/stxlib/files.hpp`, `src/core/files.cpp`, `src/hosted/file_backend.hpp` | `include/stx_auxlib/files.hpp`, `src/hosted/files.cpp`, `src/hosted/file_backend.hpp` |
| `src/hosted/posix/file_posix.cpp`, `src/hosted/windows/file_windows.cpp` | `src/hosted/file_posix.cpp`, `src/hosted/file_windows.cpp`, and the std::filesystem calls of `files.cpp` restated over host calls |
| `include/stxlib/children.hpp`, `src/core/children.cpp`, `src/hosted/children_common.hpp` | `include/stx_auxlib/children.hpp`, `src/hosted/children_common.cpp`, `children_common.hpp` |
| `src/hosted/posix/children_posix.cpp`, `src/hosted/windows/children_windows.cpp` | `src/hosted/children_posix.cpp`, `src/hosted/children_windows.cpp` |
| `include/stxlib/desktop.hpp`, `src/core/desktop.cpp`, `src/hosted/desktop_backend.hpp` | `include/stx_auxlib/desktop.hpp`; the target checks of `src/hosted/desktop_posix.cpp` and `desktop_windows.cpp` |
| `src/hosted/posix/desktop_posix.cpp`, `src/hosted/windows/desktop_windows.cpp` | `src/hosted/desktop_posix.cpp`, `src/hosted/desktop_windows.cpp` |
| `tests/path_tests.cpp`, `tests/files_tests.cpp` | `tests/paths_tests.cpp`, `tests/files_tests.cpp` |
| `tests/children_tests.cpp` | the children and desktop parts of `tests/capabilities_tests.cpp` |

### Batch 2b2: owner decision D13 a, on batch 2b

Not a port: stx_auxlib refuses host names that are not valid Unicode and
has one durability level (its current behaviour, D13's option b). This
batch replaces both as the owner decided (D13 option a,
`decisions/2026-11-13-d13-files-paths.md`): Path text becomes WTF-8
(`src/core/wtf8.hpp`, new), with POSIX bytes that are not UTF-8, ':' and
'\' carried as U+DC00 + byte (the scheme of Python's PEP 383, extended to
the two characters Path's syntax refuses); `Durability` names three levels;
`Capability::atomic_replace` reports whether the final rename is atomic.
Host facts relied on are cited where used (`files.hpp`, `path.hpp`,
`capabilities.cpp`, the backends).

### Batch 2c: threads, the thread pool and the local time zone, from `b6e330a`

As batch 2a. std::thread, std::mutex and std::condition_variable are no
longer used (in a build without exceptions they cannot report a failed
start), so each family module calls pthreads or Win32 directly; thread
identities, their issuer and the zone's load state live in `stxlib_state`
(layout 4). Survey D11 and D12 are open: the behaviour is stx_auxlib's
current one, flagged in `threads.hpp` and `local_time.hpp`.

| STXlib file | stx_auxlib file (at `b6e330a`) |
|---|---|
| `include/stxlib/threads.hpp`, `src/core/threads.cpp`, `src/hosted/thread_backend.hpp` | `include/stx_auxlib/threads.hpp`, `src/hosted/threads.cpp` |
| `src/hosted/posix/threads_posix.cpp`, `src/hosted/windows/threads_windows.cpp` | the host calls under `src/hosted/threads.cpp`'s std::thread, std::mutex and std::condition_variable, made directly |
| `include/stxlib/thread_pool.hpp`, `src/core/thread_pool.cpp` | `include/stx_auxlib/thread_pool.hpp`, `src/hosted/thread_pool.cpp` (the algorithm of `tests/reference/atomic_pool.c`) |
| `include/stxlib/local_time.hpp`, `src/core/local_time.cpp`, `src/core/civil.hpp`, `src/hosted/local_time_backend.hpp` | `CivilTime`, `LocalTime` and `local_time` of `include/stx_auxlib/calendar.hpp`; the civil conversions of `src/calendar_detail.hpp` (Hinnant's algorithms) |
| `src/hosted/posix/local_time_posix.cpp`, `src/hosted/windows/local_time_windows.cpp` | `src/hosted/calendar_posix.cpp`, `src/hosted/calendar_windows.cpp` |
| `tests/threads_tests.cpp` | `tests/threads_tests.cpp` |
| `tests/thread_pool_tests.cpp` | `tests/thread_pool_tests.cpp`, plus checks of the header's scheduling rules (the conformance test against the C reference comes with batch 3) |
| `tests/local_time_tests.cpp` | `local_time_rules` of `tests/calendar_tests.cpp` |

### Batch 3b: owner decision D12 a, on batch 3a

The local time zone no longer reads the host's zone rules: the two
`local_time_<host>.cpp` modules now find only the host's zone name, and
`local_time` reads the compiled IANA zones (`src/core/zones.cpp`, new);
`CivilTime`, `LocalTime` (now with the daylight flag and abbreviation) and
`local_time` keep stx_auxlib's shape. `src/core/civil.hpp` adds Hinnant's
`civil_from_days` (the same paper as `days_from_civil`). stx_auxlib's
`MonotonicTime` is renamed `IntervalTime` and read from each family's own
clock (`src/hosted/<family>/clocks_<family>.cpp`, new) instead of
std::chrono::steady_clock, beside the new `ElapsedTime`.

The remaining stx_auxlib content (hosted modules, owned algorithms, and
stx_btree with the sequence tree and RowHeightIndex) is copied from
`b6e330a` in later batches, each file with its source path, commit and
SHA-256 (decision M2, `decisions/2026-11-13-survey-round-4.md`).

### Batch 3c: stxlib::algorithms (first part) and the pool conformance test, from `b6e330a`

The first modules of the second target, stxlib::algorithms (decision
M1 = 1; A0 migration note 3.1): host-free code over the boundary's
vocabulary. Each port keeps stx_auxlib's algorithm and outputs and restates
its interface in STXlib's vocabulary (fixed C arrays, View, MutableView,
OperationResult) in place of std::array, std::span, std::byte and std::expected; the
differences are stated in each file's header comment. The SIMD selection
word moves into `stxlib_state` (layout 7), so every module of a program
shares one choice. SHA-256 of each source file at `b6e330a`, read from a
`git archive` of the reference clone:

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `include/stxlib/hash.hpp` | `include/stx_auxlib/hash.hpp` | `1c11c55a13334b0dfd5b97f1ac14301765cad2e84b1d9bf12d3e6b21d8521a33` |
| `src/algorithms/hash.cpp` | `src/hash.cpp` | `129f35d7dd51afa53c656d4bdd13ee686420d081cf22c15fec3e06f8450464b1` |
| `include/stxlib/random.hpp` | `include/stx_auxlib/random.hpp` | `07cfb2c525d851ffb85e7770b31148342dd9ba629c4aaa044e67de3a019450bd` |
| `src/algorithms/random.cpp` | `src/random.cpp` | `dd11242f38fe2893d404b91a3857ac32f8ca33d9bba242d9c07332ad7b1be768` |
| `include/stxlib/simd.hpp` | `include/stx_auxlib/simd.hpp` | `5fddbe7b261342e4ef1c35c1441fdf50bae0407750936649f9ec8c30024169f0` |
| `src/algorithms/simd.cpp` | `src/simd.cpp` | `d735259f8249101aa17d7d9293df82ff7b12c3029844fce3abb3ba36b6f47a22` |
| `tests/hash_tests.cpp` | the BLAKE2s part of `tests/precedence_tests.cpp` | `a2740553d2df26cc414b63ce58e607652e69dee3d7fcefcf041336f8c98316f0` |
| `tests/random_tests.cpp` | `tests/random_tests.cpp` | `d3e7330a794592534db3e266e861216781c8cb972b3bf4b4b1d7228336cc64dd` |
| `tests/simd_tests.cpp` | `tests/simd_tests.cpp` | `a28a7708f918b4eea39ca311cb6305c046a9d93b8290e899846b54cdd6b4286a` |
| `tests/thread_pool_conformance.cpp` | `tests/thread_pool_conformance.cpp` (names, header comment and the modular marker's header only) | `7be497fe9eafe04e4d59785ec5e3143e7d0dfc328b7b8d93af0711fb825ec469` |
| `tests/reference/atomic_pool_adapter.cpp` | `tests/reference/atomic_pool_adapter.cpp` (rewritten for STXlib's OperationStatus and noexcept tasks) | `2c3beff9cd576f159763ae5b8d5660bf5addd4377560f5a70a590cfb01423ed3` |

Copied unchanged (the file's SHA-256 here equals the source's):

| File | SHA-256 |
|---|---|
| `tests/reference/random_reference.py` | `78764ba0feea222f7635e4aa72e51085f40bb87930af1da8b582cd30e08623b1` |
| `tests/reference/precedence_reference.py` | `cfb5c9604f61e51409278d0476bb99acae09f20dda32ae9f77c2d312eeb7fb2e` |

### Batch 3c2: numeric text and the calendar, from `b6e330a`

As batch 3c. Numeric text writes into storage the caller supplies (house
style section 6), whole or not at all, with the size needed reported
(`text::Formatted`, `TextWriter`, `NumberText`) in place of appending to a
std::string; the formats, digits and parse rules are unchanged. The
calendar keeps stx_auxlib's arithmetic, validity rules and ISO 8601 forms
over the boundary's CivilTime and `src/core/civil.hpp`; OperationResult replaces
std::optional and WallTime replaces WallClock::time_point.

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `include/stxlib/numeric_text.hpp` | `include/stx_auxlib/text.hpp` | `5356cee096afb9642d733039274c328b0baac0da13af89a77836f66a84801bc8` |
| `src/algorithms/numeric_text.cpp` | `src/text.cpp` | `01a107df5a7d2fd9726b041fad32ca2602a79d9e8d7f555e03000dc2090ae271` |
| `tests/numeric_text_tests.cpp` | `tests/text_tests.cpp` (without `--bench`) | `97ca940476cc3e530e832c146e4ce68b54c775887df03f78da9549fea51e1743` |
| `include/stxlib/calendar.hpp` | `include/stx_auxlib/calendar.hpp` (less CivilTime, LocalTime and local_time, which batch 2c moved to `local_time.hpp`) | `0c7d9e3535434b49407456503515390be55e976ecca7f261cafee0a341b13297` |
| `src/algorithms/calendar.cpp` | `src/calendar.cpp`, `src/calendar_detail.hpp` (`wall_from_seconds`) | `23bf4e3bae84f6a5f77a534223a49ec851135bb0276989ce2f64d571a37f0db2`, `f773b3b812414fe59d0d2c1271b7bebb7a63fe009e40b1762308437cb14d3aa0` |
| `tests/calendar_tests.cpp` | `tests/calendar_tests.cpp` (without the POSIX TZ rule checks; one compiled-zone check added) | `ee65283c36da731fadfa597722ffeffd1aed4254032380fe7acc19e59f923f9f` |

### Batch 3c3: the precedence chain, from `b6e330a`

As batch 3c. The construction and its bytes are unchanged; the records hold
fixed arrays with counts, the key trees live in Buffers allocated when the
chain is made, and the calls that allocate or need entropy return OperationResult
(precedence.hpp, "Changes from stx_auxlib").

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `include/stxlib/precedence.hpp` | `include/stx_auxlib/precedence.hpp` | `b2a95b3c556c60997bf713f0016be35bc4834b797c44bb9fb0aaacd7a1cbe6ee` |
| `src/algorithms/precedence.cpp` | `src/precedence.cpp` | `2768e87c48741bc71464b7772dc4cd44bc139834057e332c7e99e7f5bef2a442` |
| `tests/precedence_tests.cpp` | the precedence part of `tests/precedence_tests.cpp` | `a2740553d2df26cc414b63ce58e607652e69dee3d7fcefcf041336f8c98316f0` |

### Batch 3c4: Preference Ranked Voting, from `b6e330a`

As batch 3c. The rule and its order of operations are stx_auxlib's; the
working storage moves off std::vector onto STXlib Buffers in one workspace
allocated at the start of a count (voting.hpp, "Storage"; voting.cpp's
header lists the two restructured computations). Ballots stores its
rankings in Buffers and reports a failed growth.

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `include/stxlib/voting.hpp` | `include/stx_auxlib/voting.hpp` | `13f46296dc8aeae92485b0af25aeba16fdc9bd34ad1abbd4e18a0017a1409634` |
| `src/algorithms/voting.cpp` | `src/voting.cpp` | `ee1b79996755bd751c9b3a937ea58866b4c061c968b67a0bd91390e6bec345a2` |
| `tests/voting_tests.cpp` | `tests/voting_tests.cpp` | `03375548a39749ba11fa5d15b943739504a58ed247c8cf78977394e6d818e375` |

Copied unchanged (the file's SHA-256 here equals the source's). `prv-core.mjs`
is the owner's reference count, which stx_auxlib copied unchanged from the
owner's site (paymenottowork, ideas/preference-ranked-voting);
`prv_cases.txt` is the output of `node prv_reference.mjs`, regenerated on
2026-11-13 and byte for byte the same:

| File | SHA-256 |
|---|---|
| `tests/reference/prv-core.mjs` | `d57a163e5aefa721e3b09ff3b861ca69d6d75703ec7891c10f8b20b4e68e3166` |
| `tests/reference/prv_reference.mjs` | `249b29702a0942537a6110856ba212b2159d16c0fc1cec86c405984b74d0c8a9` |
| `tests/reference/prv_cases.txt` | `0be6f2625e0ef2b0c00586df02b072981373f7c9c57699868c597ada6fa115d6` |

### Batch 3c5: the owned math kernels, from `b6e330a`

As batch 3c. Every computation, constant, table entry and stated bound is
stx_auxlib's. Changed: the names (stx_auxlib to stxlib, STX_AUXLIB_ to
STXLIB_), the include paths (src/math/ to src/algorithms/math/, the private
`checked.hpp` to `core/checked.hpp`), the generators' paths (tools/ to
tools/math/, so the "Generated by" line of each table header and of
`sincos_worst_cases.hpp` names its new path, and `sincos_certificate.py`
finds the repository root one level further up), and comments naming
STXlib's own flags. `math.hpp` adds where its measured counts come from.
`tools/sincos_minimum_remainder.cpp` (the certificate's search) needs
stx_btree and arrives with it.

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `include/stxlib/math.hpp` | `include/stx_auxlib/math.hpp` | `db302af5f82e83925bd90c8db28e475f0d73a9d53b60b384fa873d0e993bb854` |
| `src/algorithms/math/atan.cpp` | `src/math/atan.cpp` | `7b1204aa6dacef1d2dab661882986b207c358b1ed665b6cfd6a1a7f44bc556ca` |
| `src/algorithms/math/atan_table128.hpp` | `src/math/atan_table128.hpp` | `3457eafe5f78624cf29688655fad598291f88b5cb7c40a708f997cea9c17cd4c` |
| `src/algorithms/math/cbrt.cpp` | `src/math/cbrt.cpp` | `65fd20b69f7256fd31ed34fc0a8dab8f6a6913749bc1f387a587ca7691334d5d` |
| `src/algorithms/math/constants.cpp` | `src/math/constants.cpp` | `d4efbc75fdebadf14484a33bc434641b7b95bf5fcf17947348b9f836293cd038` |
| `src/algorithms/math/constants.hpp` | `src/math/constants.hpp` | `59ae223d1fc514c8caa23be40a2d7d56ebdfe9b85f1306c8f699e45b64d08732` |
| `src/algorithms/math/dispatch.cpp` | `src/math/dispatch.cpp` | `40451d687d2214e659928cd44b195821d65508ab4f97b32050aaedcdfe31b7ce` |
| `src/algorithms/math/exp.cpp` | `src/math/exp.cpp` | `e2fcdbbd1c5d1f0488e764c0efd41bd78db7ff4c966ac1f99e8476ae4dc90c6e` |
| `src/algorithms/math/exp_core.hpp` | `src/math/exp_core.hpp` | `07b752ea807190242453628ec411ade334ce5764e1ad78960d15e98a7e2490fb` |
| `src/algorithms/math/exp_table256.hpp` | `src/math/exp_table256.hpp` | `22be4e6fac4f1a8dab3c2413a6143e85e6930ac8b899491545984b5d4b60b708` |
| `src/algorithms/math/hyperbolic.cpp` | `src/math/hyperbolic.cpp` | `bd7f210e3559787feab4b76e72f684c051c176fdf6023ff31d18e5abda8ea479` |
| `src/algorithms/math/hypot.cpp` | `src/math/hypot.cpp` | `2771ea067f58d6608b9340a16e221705c73da9986d4c78f9c9ce0d98d34cc287` |
| `src/algorithms/math/kernel_support.hpp` | `src/math/kernel_support.hpp` | `76160bd560dbd8b65ad64f9133a9b8526c7ab4e034aab90bdf85eceac25f96ff` |
| `src/algorithms/math/log.cpp` | `src/math/log.cpp` | `df7be49c9caf5350daf80c556681abdf8123ce46c3ec1a842294c7c82f2c0a06` |
| `src/algorithms/math/log_core.hpp` | `src/math/log_core.hpp` | `3b2dd203951f6ff040780f06cff3286ea5be90a16912dace1ad179c2cd05d99f` |
| `src/algorithms/math/log_table128.hpp` | `src/math/log_table128.hpp` | `fa28a21e8b0da3de2f8c5ee47bd4e6ff2e70b22427a3d6a5c0425a013246c3d6` |
| `src/algorithms/math/pow.cpp` | `src/math/pow.cpp` | `1fa17dfb1d7c73032b32764e08606312993a67ab597ce8a416cf87322d061618` |
| `src/algorithms/math/sincos.cpp` | `src/math/sincos.cpp` | `ea2c4abe051a70c2e45651e1030a7e4ec6da12ecf1f83dfe9cbaaa10228720e2` |
| `src/algorithms/math/sincos_core.hpp` | `src/math/sincos_core.hpp` | `bc7aa59bb172309901260fdb44d0d986b13eb2b8403563cde59a7ee43deefca1` |
| `src/algorithms/math/sincos_table256.hpp` | `src/math/sincos_table256.hpp` | `d86c98aed66963989d857943a24d8174720384ebbd6a76c24290d3e666390569` |
| `src/algorithms/math/tan.cpp` | `src/math/tan.cpp` | `00af68ac2d6936e15e8bede70ea1e69396fa5fec34fdb42c3443b636fcb29c8f` |
| `src/algorithms/math/variant.hpp` | `src/math/variant.hpp` | `577fdee72902d2bb4a0ff82a7ae2bab386362b5d7ed81a8473303f18df5e01b3` |
| `src/algorithms/math/variant_functions.hpp` | `src/math/variant_functions.hpp` | `5749c71428fbd13eb8654dc87248fc2f34726aa5adff4111a16b4fb193c805a4` |
| `tests/math_tests.cpp` | `tests/math_tests.cpp` | `ff2ea6518839ee12e48407fbf18c8f393d64b78421a903280e56a60e6ac32a43` |
| `tests/reference/sincos_worst_cases.hpp` | `tests/reference/sincos_worst_cases.hpp` | `8d5b35be286b332092cce0aabae449dbd6209895b3681745324a05debfb57105` |
| `tools/math/gen_atan_table.cpp` | `tools/gen_atan_table.cpp` | `02e9bda67f97bbab506328601e52bb7dfb621abfc706dbee6e23be7de4647153` |
| `tools/math/gen_exp_table.cpp` | `tools/gen_exp_table.cpp` | `d6d71f063d881ab3a26f197e3081696bb4cbc038856d791b31b5930db9aebaa9` |
| `tools/math/gen_log_table.cpp` | `tools/gen_log_table.cpp` | `390a8d5a02f346293c5dd995ecc59711c6669d9010be8f14ddba8cd75394492b` |
| `tools/math/gen_sincos_table.cpp` | `tools/gen_sincos_table.cpp` | `c75d2870cb5696048bc2f34ed0d881bae2ffac24de4c8c0ec0834823db2b4b2c` |
| `tools/math/sincos_certificate.py` | `tools/sincos_certificate.py` | `f23a269a9095c103cc4829b5e6a59c39f047ef8bc9efa482a7ec6e316b742fc7` |

Copied unchanged (the file's SHA-256 here equals the source's):

| File | SHA-256 |
|---|---|
| `tests/reference/wide.hpp` | `23edbf50cf5bc23674aacfc0e82770fd2a7e9b5d229d601254f089be540bae1f` |

### Batch 3c6: stx_btree's sequence tree and RowHeightIndex, from `b6e330a`

stx_btree is the owner's C++ form of bbtree (Xiangpeng Hao, MIT OR
Apache-2.0; stx_btree takes MIT): `src/algorithms/stx_btree/LICENSE` and
`NOTICE` are its own, copied unchanged, and bind these files. Only the
sequence tree and its RowHeightIndex come in this batch, the part GUI.Forms
uses; the ordered maps, the optimal search trees and their tests follow
from batch 3c7.
The templates are private (coordinator's option 1, the compiled facade):
namespace `stxlib::stx_btree`, included only by STXlib's own sources and
tests. Changed at the adaptation points only, each listed in the file's
header: pages from memory::allocate (`MemoryPageAllocator` in place of
`GlobalPageAllocator`); allocation failure refuses the edit (false,
`out_of_memory()`) where stx_auxlib threw std::bad_alloc, so `erase` and
`coarsen` return bool, the constructor reports `constructed()`, and the
reservation arithmetic reports overflow by result; `STXLIB_REQUIRE` where
stx_auxlib called std::abort; `core/checked.hpp`'s modular marker;
`set_heights` also takes plain signed 64-bit units (a template over the
element). The tests change with them (the budget allocator returns null;
the failure check reads the refusal), and the exhaustive check also runs
through the facade (`FacadeTree`, new). `include/stxlib/row_height_index.hpp`,
`src/algorithms/row_height_index.cpp` and `tests/stx_btree/row_height_bench.cpp`
are new, written for STXlib.

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `src/algorithms/stx_btree/page_allocator.hpp` | `btree/include/stx_btree/page_allocator.hpp` | `7e2dcdb884beb74f7c99a17fe02304f1650b33e0efad333ae9ade1f45f008b70` |
| `src/algorithms/stx_btree/sequence_tree.hpp` | `btree/include/stx_btree/sequence_tree.hpp` | `8db3ce9d2d46c8975d67e8bfff6294ce6114584916ae7148abdf67536efd43e5` |
| `src/algorithms/stx_btree/row_height_index.hpp` | `btree/include/stx_btree/row_height_index.hpp` | `df27bd214a4df1d436c4b9be1ff5635b83b849a2edb5e7415bdd24a124f8cd50` |
| `tests/stx_btree/sequence_tree_test.cpp` | `btree/tests/sequence_tree_test.cpp` | `03cf1f191d7cd9cd107009e4b3b9ad213d7d1f7e4ee4dc627369b732608149cf` |
| `tests/stx_btree/sequence_tree_exhaustive_test.cpp` | `btree/tests/sequence_tree_exhaustive_test.cpp` | `54f7b5350eaced04539b064b7388990db0a11ed3f1d21fa8f0b24295725a3bb0` |
| `tests/stx_btree/btree_test_support.hpp` (TestFailure and SplitMix64 only; SplitMix64 marked modular) | `btree/tests/test_support.hpp` | `f5a8ae4d3704175d7e3b09e4913bc180a22e5da15b351f522e71a0da99ef7bab` |

Copied unchanged (the file's SHA-256 here equals the source's):

| File | stx_auxlib file | SHA-256 |
|---|---|---|
| `src/algorithms/stx_btree/LICENSE` | `btree/LICENSE` | `fde6789f4937c8c9741e00f823ef07d199269180950b3db03d2d806909a05a62` |
| `src/algorithms/stx_btree/NOTICE` | `btree/NOTICE` | `5a87d6e9a4a55880424b78c8518e4a45f3d2a171f200697f9f552cd593ec2381` |
| `src/algorithms/stx_btree/ORDER_STATISTIC_RESEARCH.md` (the study: design, invariants, proof sketches, measurements) | `btree/docs/ORDER_STATISTIC_RESEARCH.md` | `0bdc4c40dd0cc9fdb8cbab0eee37e6f06c1c0b95d5c2dd222514da4ebfc82f57` |

### Batch 3c7: stx_btree's unsync ordered map, from `b6e330a`

The first part of the rest of stx_btree (the coordinator's direction on the
owner's M1: STXlib takes all of stx_auxlib's content, private until a
consumer needs an interface). The unsync map comes first so that the
minimum-remainder search of `tools/math/sincos_certificate.py` builds on
STXlib (`stxlib_sincos_minimum_remainder`, with `STXLIB_BUILD_TOOLS=ON`).
Same licence, namespace and privacy as batch 3c6. The node and tree headers
are renamed only (include paths, namespace, `STXLIB_BTREE_` inlining
macros, `MemoryPageAllocator`) but for the four marked, whose changes are in
their headers: a page the allocator refuses makes the insertion refuse with
nothing changed and `out_of_memory()` true, where stx_auxlib threw
std::bad_alloc; the pooled allocator counts its sharers itself and takes
chunks from memory::allocate (no std::shared_ptr, no std::vector). The
latched tree comes because `detail/tree_algorithms.hpp` names its policy,
but carries a static assertion that stops any instantiation until the
shared-map batch adapts its page reservation (it still catches
std::bad_alloc there). `inline_key.hpp` keeps its std::string traits,
header only: STXlib's own sources instantiate none. The test runs
unchanged but for the shared pool, now shared by copying one allocator; it
also checks every insertion against `out_of_memory()` and adds refused
insertions (new). The search tool reports a refused insertion as its own
failure; its search is unchanged.

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `src/algorithms/stx_btree/detail/inlining.hpp` | `btree/include/stx_btree/detail/inlining.hpp` | `31f757a01c1299d5bd49606118758083e6f6cb4b88a2344b1352715567066494` |
| `src/algorithms/stx_btree/detail/prefetch.hpp` | `btree/include/stx_btree/detail/prefetch.hpp` | `8d1becaeb5cc29a0d2eaf2a499de1298c1bf131c012a16f93d612cfe4a849356` |
| `src/algorithms/stx_btree/detail/vector_count.hpp` | `btree/include/stx_btree/detail/vector_count.hpp` | `9e0fbc0e604492019b0e8d4f9cf10541b9b6ba2f16cca7a70ca1ef6d6ef8c16d` |
| `src/algorithms/stx_btree/detail/node_layout.hpp` | `btree/include/stx_btree/detail/node_layout.hpp` | `7966611592b8278c2f94e3d1d83b273a656c5949e7a1cdd2d127c1c9123cb59e` |
| `src/algorithms/stx_btree/detail/node.hpp` (the empty-leaf fault calls `requirement_failed`) | `btree/include/stx_btree/detail/node.hpp` | `59b9128c7b472c5d823171b689b52e6efef4cb41d52c083c9dbfac81bdc09433` |
| `src/algorithms/stx_btree/detail/node_stack.hpp` | `btree/include/stx_btree/detail/node_stack.hpp` | `ebdb097951d07597d12fbeb0971474f3d80d0113c805740e7763c156cbe69837` |
| `src/algorithms/stx_btree/detail/root_page.hpp` | `btree/include/stx_btree/detail/root_page.hpp` | `3fd3fcc81778acf81e9bc9fff1f2e488a035d1ef72ba0e94f5fd651ad76e6d32` |
| `src/algorithms/stx_btree/detail/tree_algorithms.hpp` | `btree/include/stx_btree/detail/tree_algorithms.hpp` | `9885b89fd8c757e66ba5785a8b0be7e6b50115eac806bb4c6920fee2f836e26a` |
| `src/algorithms/stx_btree/detail/tree_walk.hpp` | `btree/include/stx_btree/detail/tree_walk.hpp` | `a780c970259fb436fb1b5780d19cdd0074adad9a025b070cd015083ba05ccf16` |
| `src/algorithms/stx_btree/detail/latch.hpp` (spins yield through `stxlib::yield_thread`; since moved to deprecated_code) | `btree/include/stx_btree/detail/latch.hpp` | `da1043072930651c4d28bb8aa9e13163ca3f88c74a558045052f814bd78a3943` |
| `src/algorithms/stx_btree/detail/latched_tree.hpp` (guarded: not instantiable until adapted; since moved to deprecated_code) | `btree/include/stx_btree/detail/latched_tree.hpp` | `2598aeea11a5a5d6dea4b5ddbbc7000043584b0b42c506e568ccb0963d53e67e` |
| `src/algorithms/stx_btree/detail/batch.hpp` (its `LatchedBatch` since moved to deprecated_code) | `btree/include/stx_btree/detail/batch.hpp` | `6008ad6c7006fdb485af4a48fae28bac18ca8274f45e7bfd33de48e197bf3904` |
| `src/algorithms/stx_btree/detail/unsync_tree.hpp` (refuses an insertion it has no page for) | `btree/include/stx_btree/detail/unsync_tree.hpp` | `ab0621b94129a488853106030e4bdb486e388804fcbcb4be6d9441dd29cbcfa1` |
| `src/algorithms/stx_btree/inline_key.hpp` | `btree/include/stx_btree/inline_key.hpp` | `0a9cfca23e44f5e3884584791e215ab14518e0690d9096007e9ac93619d98e0a` |
| `src/algorithms/stx_btree/unsync_map.hpp` (`out_of_memory()`) | `btree/include/stx_btree/unsync_map.hpp` | `96a39f913bcf8c257c95e3d323c9cf2818ebf2c58d5a20462d876015ddd08a54` |
| `src/algorithms/stx_btree/pooled_page_allocator.hpp` (rewritten at the ownership and failure points) | `btree/include/stx_btree/pooled_page_allocator.hpp` | `b7730067f3c95cdde921078261e35151e09817ee7fdcdb095e0dc95408163e3c` |
| `tests/stx_btree/unsync_map_test.cpp` | `btree/tests/unsync_map_test.cpp` | `76a3f55e7a2f091c93455d392622178c3f7257d286cb25b913daca7b5a7f7a9f` |
| `tests/stx_btree/tree_invariants.hpp` | `btree/tests/tree_invariants.hpp` | `43a4940562842dd10ab6f67f6cdcc2a161c0410dffafd89c36134945936e1823` |
| `tests/stx_btree/btree_test_support.hpp` (now the whole file; modular marks on the key makers' mixing) | `btree/tests/test_support.hpp` | `f5a8ae4d3704175d7e3b09e4913bc180a22e5da15b351f522e71a0da99ef7bab` |
| `tools/math/sincos_minimum_remainder.cpp` | `tools/sincos_minimum_remainder.cpp` | `f593c2d7c102c9858f01b7ef70aa27a6ad9ff2c5f2303a527691cbc54b4d27a5` |

Still in stx_auxlib, for the next batch: the synchronized map and the
latched tree's adaptation, the optimal search trees, their weights and
packing, and their tests.

### Batch 3c10: stx_btree's shared ordered map, from `b6e330a`

The second part of the rest of stx_btree (the coordinator's direction on
the owner's M1). Same licence, namespace and privacy as batch 3c6.
`bbtree_map.hpp` is new here, and the latched tree carried in batch 3c7 is
adapted, so its static assertion goes. A page the allocator refuses makes
the insertion refuse with nothing changed (the split's pages are reserved
first, as before; the first root page is refused unless another thread's
root is published meanwhile). stx_auxlib threw std::bad_alloc instead. The
refusal comes back in the call's own result, because threads share the
map and a flag on it would race:
- the insert policies gain `refused()`;
- try_insert, update_or_insert and get_or_insert return `Insertion`
  (inserted, present, refused) where stx_auxlib returned bool or nothing;
- insert and insert_many return `Replacement` (outcome and old value)
  where stx_auxlib returned the optional old value.

The tests run as before, with each write's result checked against
refusal. `shared_refusals` is new: it covers refused first pages and
splits through try_insert, insert, get_or_insert and insert_many. The
ThreadSanitizer suppressions and the no-inlining rule are stx_auxlib's.

Every file of this batch, with `detail/latch.hpp` and `LatchedBatch` from
`detail/batch.hpp`, has since moved to deprecated_code by the owner's
decision Q6 of 2026-12-01: the thread-shared map leaves the stx_btree audit.
The rows below record what came in.

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `src/algorithms/stx_btree/bbtree_map.hpp` (adapted, as its header says) | `btree/include/stx_btree/bbtree_map.hpp` | `0c6185f9bff7bd6bf85ca53e2be5ace7f56b645991e026f934287fd8c2735ff3` |
| `src/algorithms/stx_btree/detail/latched_tree.hpp` (adapted in this batch, as its header says) | `btree/include/stx_btree/detail/latched_tree.hpp` | `2598aeea11a5a5d6dea4b5ddbbc7000043584b0b42c506e568ccb0963d53e67e` |
| `tests/stx_btree/bbtree_map_test.cpp` | `btree/tests/bbtree_map_test.cpp` | `e2be42021152b7fe1a3234a1a380bd0023382b839c4e247f967940c33d463e8b` |
| `tests/stx_btree/stress_test.cpp` | `btree/tests/stress_test.cpp` | `e601bdf4b892f2a918630e52b14958107c778e1f0408fe8e98c0ed85342d1e05` |
| `tests/stx_btree/tsan_btree_suppressions.txt` | `tests/tsan_btree_suppressions.txt` | `d455959551bf51d966d8cb359b1a196db274d767ce52507bcbb7d075c86bf1d8` |

### Batch 3c11: stx_btree's optimal binary search trees, from `b6e330a`

The third part of the rest of stx_btree. The coordinator chose option 1:
a full port onto STXlib storage with OperationResult builders. Same licence,
namespace and privacy as batch 3c6. Changes:
- `std::vector` becomes `detail::Array`, a new movable growable array on
  memory::allocate that reports failure;
- the weights become borrowed Views;
- every construction returns `OperationResult<SearchTree>`: invalid_argument where
  stx_auxlib threw std::invalid_argument, out_of_memory where std::vector
  would have thrown std::bad_alloc. Nothing fails fast (survey D8 is open);
- the shape checks (`is_search_tree`, `cost`) return Results, and
  `from_parents` returns false on exhaustion;
- the two assertions become STXLIB_REQUIRE.

The algorithms, their order of operations and their results are
stx_auxlib's. The test's references and instances are unchanged; it keeps
its weights in std::vector and passes views.

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `src/algorithms/stx_btree/detail/array.hpp` (new, STXlib's own) | none | none |
| `src/algorithms/stx_btree/search_weights.hpp` (adapted, as its header says) | `btree/include/stx_btree/search_weights.hpp` | `06845d9f9ad2359b3f2ea17aeaaa6d36b33356e0e75a70b700af4122e5625dc4` |
| `src/algorithms/stx_btree/optimal_tree.hpp` (adapted, as its header says) | `btree/include/stx_btree/optimal_tree.hpp` | `fa58184ab4873f6586b50e559f5bdcf949ecee0f7c7800ec5621733ceca8d068` |
| `tests/stx_btree/optimal_tree_test.cpp` | `btree/tests/optimal_tree_test.cpp` | `35c28e3e98a36ac90898244d6c2cd57e1d0a55fbc5b37e227d86eb668038104e` |

### Batch 3c12: stx_btree's tree packing and static optimal map, from `b6e330a`

The fourth part of the rest of stx_btree, on batch 3c11's storage and
Results (coordinator's option 1). Same licence, namespace and privacy as
batch 3c6. Changes:
- `std::vector` becomes `detail::Array` in the packing and the map's nodes;
  the map's entries live in one block from memory::allocate holding
  constructed entries (`detail::OwnedEntries`), so Key and Value must move
  without throwing;
- `TreePacker::pack` and `ColdSubtreeLayout::relayout` return false on
  exhaustion, with the output passed by reference;
- `OptimalMap::build` returns `OperationResult<OptimalMap>`: invalid_argument where
  stx_auxlib threw std::invalid_argument, the tree construction's own
  failure passed on, out_of_memory where std::vector would have thrown
  std::bad_alloc. Nothing fails fast (survey D8 is open);
- build takes the keys and values as caller storage (MutableView) and
  moves them only after every allocation has succeeded, so a refused or
  failed build leaves them unchanged; stx_auxlib took std::vector by value;
- find_many and node_order_entries use View and MutableView in place of
  std::span;
- the assertions become STXLIB_REQUIRE.

The packing, the layout, the node format and the searches are stx_auxlib's.
The test's references and instances are unchanged; each build moves from a
fresh copy of the keys and values, and the rejection check also checks that
a refused build leaves std::string keys untouched. `docs/OPTIMAL_TREES.md`
is not carried.

| STXlib file | stx_auxlib file (at `b6e330a`) | Source SHA-256 |
|---|---|---|
| `src/algorithms/stx_btree/detail/tree_packing.hpp` (adapted, as its header says) | `btree/include/stx_btree/detail/tree_packing.hpp` | `472b4f323235324a99e71bf2510f24153c7ab1684b995d5625e597c25a067582` |
| `src/algorithms/stx_btree/optimal_map.hpp` (adapted, as its header says) | `btree/include/stx_btree/optimal_map.hpp` | `e0d43916c27e4623aa7a1a3ecc2cf15e55913f578e3a602565b1ed4f6a224140` |
| `tests/stx_btree/optimal_map_test.cpp` | `btree/tests/optimal_map_test.cpp` | `1bcc43d7e6a0be86b4cbccf3d814d9511fe6fdd8c7a5d034e967d079e029b033` |

### Batch 3c8: no subnormals in the math (STXlib's own change)

Owner decision 2026-11-13 (notes `decisions/2026-11-13-locals-float-mutability.md`,
"Subnormals"): STXlib's numeric code neither accepts nor produces
subnormal values. Nothing is ported in this batch. The kernels, tables and
constants of batch 3c5 are unchanged; so are the functions of
`dispatch.cpp`, which now sit in namespace `stxlib::math::unflushed`.
`src/algorithms/math/flush.cpp` is new: it defines the public functions of
`math.hpp`, reading every subnormal argument as zero of its sign and
returning a subnormal result as zero of its sign. The flush works on the
bits; the floating-point environment is never set. `math.hpp` states the
rule in its shared contract and lists each function's subnormal outcomes.
In `tests/math_tests.cpp`:
- the checks carried from stx_auxlib call the unflushed functions, so their
  frozen hashes and measurements still describe stx_auxlib's bits;
- in the subnormal regions (exp's, pow's and hypot's subnormal results,
  log's subnormal arguments) they verify the flush instead of measuring ulp;
- `flush_rule()` and `public_special_values()` are new. They check the
  public functions against the unflushed ones bit for bit.

### Batch 3c9: no subnormals in text and random (STXlib's own change)

Owner decision D1 = 1 (2026-11-13, notes
`decisions/2026-11-13-locals-float-mutability.md`). Nothing is ported in
this batch.
- `src/core/subnormal.hpp` (new) holds the flush on the bits.
  `src/algorithms/math/flush.cpp` (batch 3c8) now uses it; its behaviour
  is unchanged.
- In `src/algorithms/numeric_text.cpp`:
  - parsing returns zero of the text's sign for every real below the
    smallest normal;
  - hosts that report underflow as out_of_range are recognised from the
    text's magnitude (`below_one`), so out_of_range now means overflow
    only, whereas stx_auxlib reported underflow below the subnormal range
    as out_of_range;
  - formatting reads a subnormal as zero of its sign.
- In `src/algorithms/random.cpp`, `scale_into` flushes its bounds and its
  result.
- The contracts in `numeric_text.hpp` and `random.hpp` state the rule. The
  tests change with it.

### Batch float_exact: the exact floating-point primitives (STXlib's own)

Owner decisions F3 = 1 and F4 = 1 (2026-11-13). `src/core/float_exact.hpp`
is new and private: two_sum, fast_two_sum, split, two_product (fused and
Dekker forms, the same bits), Shewchuk's expansions, Kahan and Neumaier
sums, and orient2d and incircle in float and double. It is written for
STXlib from the literature the header cites:
- Knuth (two_sum);
- Dekker (fast_two_sum, the split and the product);
- Shewchuk 1997 (the expansion algorithms, and the stage-A error bounds of
  orient2d and incircle);
- Kahan and Neumaier (compensated summation).

No source code is copied. Shewchuk's `predicates.c` was not downloaded,
and his intermediate adaptive stages are not taken.

The double forms of two_sum, fast_two_sum, split and two_product are
stx_auxlib's math kernels' operations, moved from
`src/algorithms/math/kernel_support.hpp`; its forms now forward to the raw
forms, so the math's bits are unchanged. `src/core/float_discipline.hpp`
(the compile-time guards for rules 1 and 5) and
`proofs/esbmc/float_exact_float.cpp` are new.

### Batch reduction order: fixed-order reductions and the bit identity (STXlib's own)

Owner decisions F1 = 1 and F5 = 1 (2026-11-13). New and STXlib's own:
`src/core/float_reduce.hpp` (the F5 shape, the fixed 4096-term chunks, the
pool forms), `tests/float_reduce_tests.cpp`, `tests/bit_identity.cpp`,
`tests/bit_identity_expected.txt` (every item unfrozen) and
`tools/compare_bit_identity.py`. Changed: `include/stxlib/thread_pool.hpp`
(the reduction rule in the contract), `CMakeLists.txt` (the floating-point
options on every target, the configure-time flag check, the new tests),
`.github/workflows/ci.yml` (each job prints its bit-identity lines). No
code is copied from anywhere; no STXlib result changes (the math, text and
random code is untouched; the new options were already on every target
that computes in floating point).

### pow(double): the kernel's y range, and the first freeze (STXlib's own change, 2026-11-13)

The bit identity's first M4 and CI runs (main `5aaedf7`) found
math.pow.double differing between the fused and Dekker product forms.
`src/algorithms/math/pow.cpp` passed every finite y to its kernel, and for
x = 1 with |y| > 2^996 the Dekker split of y overflowed: the Dekker form
returned NaN, the fused one 1. Now the kernel takes only
2^-80 <= |y| < 2^64, where every exact product is in range for both forms
(pow.cpp's head says why); larger |y| is decided as infinite y is, and
smaller |y| gives 1 (NaN for negative x). Results change only in the
Dekker form (and on hosts without FMA), for x = 1 or -1 with
|y| > 2^996, from NaN to 1; the fused form's results are unchanged.
`tests/math_tests.cpp` gains `pow_kernel_y_range()`.
`tests/bit_identity_expected.txt` is frozen from the M4's library-build
output of `5aaedf7` (`integration/dev/logs/bit-m4-plain-1113-130811.log`,
via `compare_bit_identity.py --freeze`), on the expectation that the fix
leaves the fused form's results unchanged. The integrator's freeze from the
fixed build (`bit_identity_freeze.sh`) must reproduce the file exactly.

### Lossless child arguments and the path bound (STXlib's own change, 2026-11-13)

Two follow-ups of D13 a (`decisions/2026-11-13-d13-files-paths.md`: no
real file is unreachable because of its name). `ChildRequest`'s program and
arguments become `PathText` (`include/stxlib/children.hpp`): a Path's text
is passed as is, and `src/hosted/posix/children_posix.cpp` writes each
POSIX escape (U+DC80..U+DCFF, U+DC3A, U+DC5C) as its byte and refuses any
other surrogate (invalid_argument, HostCode::invalid_value);
`src/hosted/windows/children_windows.cpp` writes the text's UTF-16, lone
surrogates included. The POSIX conversion is deliberately not
`wtf8::unescape_posix`: that one's canonical check refuses a raw ':' or
'\', which plain argument text holds. `reveal_in_file_manager`
(`src/core/desktop.cpp`, `src/hosted/*/desktop_*.cpp`,
`include/stxlib/desktop.hpp`) no longer refuses a path that is not valid
Unicode (stx_auxlib had no such paths). `maximum_path_bytes`
(`include/stxlib/path.hpp`) rises from stx_auxlib's 4,096 to 98,304 (3 x
32,768), so that a Windows path of 32,767 units and a fully escaped POSIX
path at PATH_MAX are not too_long. Tests: `tests/children_tests.cpp`
(`lossless_arguments`, the `hex` child mode), `tests/path_tests.cpp`
(`longest_host_names`).

### The A2 swap-in: GUI.Forms' frames, release frames, the reporter contract (STXlib's own change, 2026-11-13)

For GUI.Forms' swap-in onto STXlib's shadowing (notes
`planning/stages/A2-swap-in.md`, which lists the API and GUI.Forms'
contract items it answers). `include/stxlib/shadow.hpp`: frames become
`ShadowFrameRecord` (120 bytes: kind, flags, two u64 numbers, sequence, a
48-byte subject and a 32-byte name, copied at the push and cut at a whole
UTF-8 sequence), pushed from a `GateFrame` (now defined here, with kind,
texts and sequence) or a `ShadowFrameText`; `enter_shadow_frame` and
`leave_shadow_frame` (GUI.Forms' ShadowFrameCall); `read_shadow_stack`
with a dropped counter. Frames, the throw-site capture, the records'
ShadowReference and park_shadow/restore_shadow work in every build; the
native trace, the exception type and the recent ring stay
development-only (S5 = 1; the coordinator accepted GUI.Forms' request,
since release builds of GUI.Forms record frames today).
`include/stxlib/gate.hpp`: every gate takes a GateFrame;
`invoke_callback_classified`; the classifier's once-per-exception
guarantee, which is the message sink (A2-2 = 1). `include/stxlib/fail_fast.hpp`
and `src/core/fail_fast.cpp`: the reporter contract, checked in
development builds; the report writes frames with their kinds and texts,
and leaves out an empty trace. `src/state/state.hpp`: layout 8. Tests in
`tests/shadow_tests.cpp`, `tests/two_module_tests.cpp` (with
`two_module_library.*`), `tests/gate_no_exceptions_tests.cpp`,
`tests/gate_tests.cpp`, `tests/death_tests.cpp` and their CMake cases.

### stx_minmallocpp: STXlib's own allocator, derived from mimalloc v3 (2026-11-15)

`src/state/stx_minmallocpp/` and `src/hosted/{posix,windows}/minmallocpp_os_*.cpp`
are STXlib's own code, written new on the owner's order of 2026-11-15: an
allocator inspired by and derived from mimalloc v3, with many features of
its own (its NOTICE lists them). No source line of mimalloc is copied.
What is taken is architecture, with its source named:
- from mimalloc v3 (v3.6.1, <https://github.com/microsoft/mimalloc>, MIT,
  Copyright (c) 2018-2025 Microsoft Corporation, Daan Leijen; vendored under
  `third_party/mimalloc/` until 2026-11-15, no longer): thread heaps, pages
  of one block size, the separation of the owner's frees from other threads'
  frees, the rule that a full page is abandoned and claimed again by a later
  free, arenas cut into 64 KiB slices, and an address map consulted without
  touching the address. The seat's design note lists what is kept and what
  is reformulated;
- the two-level segregated index of free slice runs is TLSF (Masmano,
  Ripoll, Crespo and Real, "TLSF: a new dynamic memory allocator for
  real-time systems", ECRTS 2004), implemented from the paper's
  description; no TLSF source was read or copied.
By the owner's decision of 2026-11-15 (notes
`decisions/2026-11-15-stx-minmallocpp.md`) stx_minmallocpp carries
mimalloc's MIT notice and credits its design origin:
`src/state/stx_minmallocpp/NOTICE`, whose licence text is mimalloc
v3.6.1's `LICENSE` unchanged (Git blob
`53315ebee557ac22f3396ea1781df0440c26bb15`, SHA-256
`82ade5d7d9b029044b5fbbc326207fc47c2d44ee4dd71e8a559c36d728217de9`, as
pinned while it was vendored).

### stxlib::glyphs, the font reader: after ttf-parser and Skrifa (2026-11-15)

`include/stxlib/font_file.hpp` and `src/algorithms/glyphs/font_file.cpp`,
`font_truetype.cpp`, `font_cff.cpp` and `font_reader.hpp` are first party: a
conversion to house-style C++ of the design of two projects, ordered by the
owner on 2026-11-15 (the font stack that replaces FreeType; the references
are the ones the design names).

- ttf-parser 0.25.1 (<https://github.com/harfbuzz/ttf-parser>, MIT OR
  Apache-2.0): the table directory, the face's numbers, the character
  maps, advances, glyf's simple glyphs, CFF's indexes, dictionaries and
  charstring operators.
- Skrifa 0.50.0 and read-fonts 0.47.0
  (<https://github.com/googlefonts/fontations>, MIT OR Apache-2.0):
  composite glyphs in whole numbers, the outline placed by its left side
  bearing, scaled loading, and CFF coordinates in whole font units.

The sources were read from the crates as published on crates.io, fetched
with the owner's approval on 2026-11-15 into the seat's read-only research
directory (not in this tree):

| Crate | Bytes | SHA-256 |
|---|---|---|
| `ttf-parser-0.25.1.crate` | 201,121 | `d2df906b07856748fa3f6e0ad0cbaa047052d4a7dd609e231c4f72cee8c36f31` |
| `skrifa-0.50.0.crate` | 350,239 | `e85ba678a6023a063d0a78c8770f1c166674ef46af13523d05eff67430f79dfe` |
| `read-fonts-0.47.0.crate` | 938,260 | `a39d2f8f681030a7bcbbcf3e8568775ac2393afd51401a2e2133ee89e3953897` |
| `font-types-0.12.7.crate` | 33,312 | `835ae9d781464a79026cde387f9cbc650c9a4909d7cf7e658b127e3c35d2f35d` |

They are taken under the MIT licence; `src/algorithms/glyphs/NOTICE`
carries both notices and is installed as `glyphs-NOTICE`. Nothing of
either is compiled or linked. The reader departs from them where it must
be whole numbers on every host (ttf-parser works in floating point) and
states its own limits; the source says so at the place. FreeType 2.14.2 is
not a source of this code: it is what the seat compares results with.

### stxlib::glyphs, the hinter: after Skrifa's auto-hinter (2026-11-15)

`include/stxlib/glyph_hinter.hpp` and `src/algorithms/glyphs/hinter.hpp`,
`hinter.cpp`, `hinter_outline.cpp`, `hinter_segments.cpp`, `hinter_edges.cpp`,
`hinter_metrics.cpp`, `hinter_fit.cpp` and `hinter_align.cpp` are first
party: a conversion to house-style C++ of the auto-hinter of Skrifa 0.50.0
(`src/outline/autohint/`; the crate and its hash are in the table above),
ordered by the owner on 2026-11-15 as part of the font stack that replaces
FreeType. Skrifa's auto-hinter follows FreeType's (the autofit module) place
by place; the conversion was made from Skrifa's source, taken under the MIT licence,
and `src/algorithms/glyphs/NOTICE` carries Skrifa's notice.

`src/algorithms/glyphs/hinter_tables.inc` (61 scripts, 213 blue zone
strings, 91 styles, 433 character ranges) is generated by
`tools/gen_hinter_tables.py` from Skrifa's
`generated/generated_autohint_styles.rs`, which the generator refuses
unless its SHA-256 is
`94268a720cd802ac02b74eae0d955f62427f2a10409a5536a724ef1494151982`. The
generator needs the crate unpacked beside it only when the table is made
again; nothing is fetched by the build.

The care for accents is after FreeType itself, by the owner's choice on
2026-11-15 (Skrifa 0.50.0 has not this step, which FreeType added in 2.14):
`src/algorithms/glyphs/hinter_accents.cpp`, the check in `hinter_fit.cpp`
that a serif edge is a real serif, and `hinter_adjust.inc` are a conversion
to house style of FreeType 2.14.2's `src/autofit/afadjust.c` and of the
parts of `src/autofit/aflatin.c` that use it, taken under the FreeType
Project License (FTL), whose text `NOTICE` carries unchanged with the
credit it asks for. None of FreeType's files is in this tree, and nothing
of FreeType is compiled or linked. `hinter_adjust.inc` (935 characters and
what is done for each; which blue zones are the bottoms of capitals and of
small letters) is generated by `tools/gen_hinter_adjust.py`, which refuses
its inputs unless their SHA-256 are:

| File of FreeType 2.14.2 | SHA-256 |
|---|---|
| `src/autofit/afadjust.c` | `4d16e3aa397e7932294e57d0512d9afb2a1326340ff3936e13584dadeb5ce393` |
| `src/autofit/afblue.dat` | `3704627872df9e0a3be5eed72474ad8436992d665248082b34460eb59828b132` |

The files were read from the FreeType 2.14.2 source the seat already holds
as its test oracle (GUI.Forms' pin). Where FreeType does other than it says
it means, this does as FreeType does, and says so at the place: the table
is searched by halving though one entry (Q) is out of order, so Q gets
nothing; a character marked "no height check" has no accent moved at all;
a tilde under a letter is not itself set aside; and what "along the edge"
is measured in when a serif is checked. The reason is the purpose: the
outline GUI.Forms shows today.

What it is held to. The seat compares every glyph of the 37 fonts GUI.Forms
bundles, at seven sizes and in both modes (412,244 glyph sizes a mode), with
FreeType 2.14.2's auto-hinter loaded the way GUI.Forms loads it (no HarfBuzz
in autofit): every point of every outline and every advance is the same
number. The font the hinter's own test draws is the same too.

One script in Skrifa's table, Nyiakeng Puachue Hmong, is not in FreeType
2.14.2's: a font of that script is hinted by Skrifa's table, not as FreeType
2.14.2 would.

### stxlib::glyphs, the shaper: after harfrust (2026-11-16)

`include/stxlib/glyph_shape.hpp` and, in `src/algorithms/glyphs/`,
`glyph_shape.cpp`, `layout_tables`, `shape_buffer`, `shape_digest.hpp`,
`shape_unicode`, `shape_plan`, `shape_apply` and `shape_text` are first
party: a conversion to house-style C++ of harfrust 0.16.0
(<https://github.com/harfbuzz/harfrust>, MIT), the Rust port of HarfBuzz,
ordered by the owner on 2026-11-16 as the shaper of the font stack that
replaces FreeType and HarfBuzz in GUI.Forms ("we will port their shaper").
The crate was downloaded from crates.io with the owner's approval on
2026-11-16 into the seat's research folder and is not in this tree:

| File | Bytes | SHA-256 |
|---|---|---|
| `harfrust-0.16.0.crate` | 396,373 | `741c9cd8fb2f39c393366b9cf13e8c31ad6adbbd9d817f0a18fe47cff36a3cca` |

What was converted: the buffer (`src/buffer.rs`), the plan and its map of
features (`src/ot/map.rs`, `src/planner.rs`, the script tags of
`src/tag.rs`), the applying of lookups (`src/ot/apply.rs`,
`src/ot/layout.rs`, `src/ot/lookup/`, `src/ot/gpos/`), normalisation and
the fallbacks (`src/normalize.rs`, `src/fallback.rs`), the sequence of a
shaping (`src/shape.rs`), the Hebrew and Hangul shapers
(`src/ot/shaper/hebrew.rs`, `hangul.rs`), the digest of a set of glyphs
(`src/set_digest.rs`) and the character data (`src/unicode/`). What was
not, by the owner's decision of 2026-11-16 or because nothing here uses
it: the shapers for Arabic, the Indic scripts, Khmer, Myanmar and Thai and
the "universal" one, Apple's layout tables, variations, vertical text, the
table of language names, the forms of the layout tables for more than
65,535 glyphs. The layout tables themselves are read by this library's own
reader (`layout_tables.cpp`), written from the OpenType specification:
harfrust reads them through the read-fonts crate, which was not converted
for this.

`src/algorithms/glyphs/shape_unicode.inc` is generated by
`tools/gen_shape_unicode.py` from five of harfrust's files, which it
refuses unless their SHA-256 are the ones written in it; the values are
the Unicode Character Database's, version 18.0, as harfrust's generated
tables have them (Unicode License v3; the notice is with
`third_party/unicode-18.0.0/`).

HarfBuzz 14.6.0 is the measure (GUI.Forms' pinned copy, read on this
workspace; its `COPYING`, "Old MIT", SHA-256
`ba8f810f2455c2f08e2d56bb49b72f37fcf68f1f4fade38977cfd7372050ad64`). Where
harfrust and HarfBuzz differ in arithmetic the shaper does as HarfBuzz
does, and those rules were read from HarfBuzz's source: a real number is
rounded by adding a half in single precision and rounding down
(`hb-algs.hh`); a fallback space and the gap of a mark placed without the
font's help are parts of the font's scale, not of its units scaled
(`hb-ot-shape-fallback.cc`); the places glyphs attach at are each scaled in
single precision and then subtracted (`OT/Layout/GPOS/`); an advance is
taken as FreeType gives it to HarfBuzz (`hb-ft.cc`). `NOTICE` carries both
notices. Nothing of HarfBuzz or harfrust is compiled or linked.

Measured in the seat (not a test of this repository: HarfBuzz and FreeType
are not in the tree) against HarfBuzz 14.6.0 with a FreeType 2.14.2 font,
set up as GUI.Forms sets it up (unhinted, cluster level monotone graphemes,
direction given, script guessed, no features): on the 37 bundled faces at
four sizes, in both directions, 2,213,160 runs of the scripts shaped, every
glyph, cluster, advance and offset equal.

### stxlib::glyphs, turned text: after stx_conv's line cell (2026-11-16)

`src/algorithms/glyphs/turn_lattice.hpp` and `turn_lattice.cpp` (the surface
of a glyph's mask, by which lightly fitted text is turned) are first party:
a conversion to house-style C++, in whole numbers, of one function of
stx_conv, the owner's CONV resampler (malkuth-software/stx, `stx_conv/`,
last changed at `2da6cbc`; the same licence as STXlib's, by the same
holder). Read from the GUI.Forms workspace's clone.

| stx_conv file | SHA-256 | What was taken |
|---|---|---|
| `src/detail/surface_kernel.hpp` | `32a87f33a0801a2c84a23aa8259d3826aa1ea6c8cc3802d10210918904702952` | `compile_cell`, `node_jet` (the interior jet only), `capacity_threshold` |

What was converted is the cell of a line away from any end, without the
bubble term (the owner, 2026-11-16: the bubble is not needed here): a
glyph's mask stands in nothing, so no cell of it is at an end. stx_conv
works in binary64; here every number is a whole number of 14400ths of its
input's unit, in which the cell's divisions (by 12, 20, 5, 4, 3 and 2) are
exact, so the cell is stx_conv's to the last digit and not to a rounding.
The neighbouring cells' end currents, which stx_conv works out again at a
seam, are the cell's own away from one, and are taken so. Not converted:
the seams and end closures, the bubble, the derivative, `Surface`, the
stream and warp kernels and everything else of stx_conv.

STXlib's own, not stx_conv's: the lattice (the cell applied along a mask's
rows and then down the columns of what the rows gave, kept as whole numbers
of 32nds of a level, where stx_conv's `Surface` works the second direction
anew for every point asked); the weights and the reading of a turned pixel;
the turned mask's box. The rules are at the head of `turn_lattice.hpp`.

The expected numbers of `tests/glyph_turn_tests.cpp` come from
`tools/turn_lattice_oracle.py`, which is stx_conv's formula as its source
has it, in exact fractions, and shares nothing with the conversion.
Measured in the seat against stx_conv's own compiled `compile_cell` (not a
test of this repository: stx_conv is not in the tree), in binary64, on
four bundled faces at five sizes from 11 to 32 pixels: of 4,097,030
controls, 520 differ, each by one 32nd of a level (stx_conv's are binary64
values rounded to a 32nd; these are the exact values rounded).
Nothing of stx_conv is compiled or linked.

### stxlib::conv::Surface: stx_conv's plot surface (2026-11-29)

`src/algorithms/conv/surface_kernel.hpp` and `surface.cpp`, with the
`Surface` section of `include/stxlib/conv.hpp`, are first party: a
restatement in STXlib's rules of stx_conv's 2D surface (malkuth-software/stx,
`stx_conv/`, at `7d6eef6`, last changed at `be99d4b`; the same licence as
STXlib's, by the same holder), made so GUI.Forms' Plot3DView and stx's
stx_raster3d could leave stx_conv with their pictures unchanged (STXC J9).

| stx_conv file | SHA-256 | What was taken |
|---|---|---|
| `src/detail/surface_kernel.hpp` | `32a87f33a0801a2c84a23aa8259d3826aa1ea6c8cc3802d10210918904702952` | all of it: the jets, the seams, the end closures, the bubble limiters, the cell and its evaluation |
| `src/surface.cpp` | `70fee415dc27aa9313a391de9b196f0648b910f876e1394c23761717ff978d8e` | all of it: the shape checks, the compile and the evaluations |
| `include/stx_conv/surface.hpp` | `3768031dfb38f2bb28d7e369c9fe6bb13f72b24cc927eb42ffdb254696159936` | the shape, the sample and the class, in STXlib's types |

The formulas are the same and in the same order, so every value and both
derivatives are the same bits (stx's `stx_raster3d_surface_parity` compares
them); std::floor, isfinite and fabs became exact equivalents, std::span a
reference to an array, and the status codes STXlib's `OperationResult`.

The bubble. The owner's note on moving consumers to stxlib::conv
(2026-11-23) set the condition: "The bubble stays out until something truly
needs it." The coordinator (2026-11-29), applying that condition, judged
Plot3DView to meet it: its height surfaces use the continuous bubble, and
dropping it would change the plots. So `Surface` carries the three bubble
modes of stx_conv. The owner has not ruled on this case. The bubble flag of
the image `Field` stays refused: no image path needs it.

### pow(double): the reciprocal grid (STXlib's own change, 2026-11-22)

Today's pow(double) kernel (`src/algorithms/math/pow.cpp`, `pow_positive`)
is replaced. The owner approved the faster pow on 2026-11-18 from a study
made outside this repository (projects' Codex outputs of that day:
`stxlib-pow-grid.patch`, an opt-in experiment against `b78906e`, and
`pow-investigation.md`). Owner ruling: such math is never folded as
written. The kernel here is a reimplementation in the house style with the
study's code as the reference: the same mathematics (a 1024-cell
reciprocal grid that makes the logarithm's reduction exact without an
exact product, a shorter logarithm polynomial, one rounded exp argument),
now the default instead of a switch, taking subnormal bases by exact
scaling instead of the old kernel, with the table's facts checked at
compile time. New: `src/algorithms/math/pow_grid_table1024.hpp` (24 KiB)
from `tools/math/gen_pow_grid_table.py` (Python's decimal module; the
written table equals the study's, cell for cell) and the error budget
`tools/math/pow_grid_certificate.py` (0.509424 ulp for normal results,
within the stated 0.51; the study's own budget script gave the same). The
study measured 8.57 against 10.96 ns per call on the M4 and 0.501712 ulp
at worst against MPFR over 2.45 million pairs; neither is remeasured here
(nothing on this branch has been compiled).

Results change: pow(double) on today's path, and pow(float) wherever its
accurate fallback rounds today's double result. `math.pow.double` and
`math.pow.float` in `tests/bit_identity_expected.txt` and the today and
float-only pow hashes in `tests/math_tests.cpp` are unfrozen for the
integrator's freezing run; `pow_ulp_limit` tightens from 0.576 to 0.51.
The log2-table kernel and its table are removed.

### Half-turn trigonometry and cosine losses (STXlib's own, 2026-11-22)

`sincospi`, `sinpi`, `cospi`, `sincpi`, `cosm1` and `cosm1pi`
(`include/stxlib/math.hpp`, `src/algorithms/math/half_turn.cpp`), in both
precisions. The reference is a study made outside this repository
(branch `codex/pi-trig-and-interval-study`, `f341b2c`), reimplemented in
the house style, not folded: the half-turn cells are built at compile time
from `sincos_table256.hpp` (the study generated them with a script), the
lattice facts that make the head exact are checked by `static_assert` and
by `tools/math/half_turn_certificate.py`, the phase is reduced modulo 2 in
whole numbers from 2^44 (the study called the host's `nearbyint`), and the
float functions round the double result once (the study had a separate
float kernel in the public fronts). The study's normalized `sinc`, which
duplicated `sincpi`, is left out. `sinc_radians` (sin(x) / x) was in the
first adoption and was removed by the owner on 2026-11-22: sin(x) / x is
`sincpi(x / pi)`, with pi and the quotient rounded to double (an argument
error of about 1.4 * 2^-53, relative), and its two frozen bit-identity
lines went with it. The study's Gaussian interval mass was
rejected by the owner (a 140 KiB table, subnormals) and is not part of
this change. The reference values in `tests/math_completion_tests.cpp` are
the study's, rounded from MPFR 4.2.2; MPFR is not used here. No existing
result changes; the new bit-identity items are unfrozen until the
integrator's first freezing run.

### Sine and cosine in degrees (STXlib's own, 2026-11-22)

`sincosd` (`include/stxlib/math.hpp`, `src/algorithms/math/half_turn.cpp`),
in both precisions, added for GUI.Forms, whose own deterministic
`engine_sine_cosine_degrees` (GUI.Forms `src/core/engine/engine_math/`,
removed by the same change on its side) it replaces. The contract keeps
what GUI.Forms relied on: every multiple of 90 degrees exact and every zero
+0. The implementation is new, not a fold of GUI.Forms': the reduction to
the nearest quarter turn is exact without the host's `fmod` (integer
arithmetic from 2^53), and the rest goes through the half-turn kernel as a
double-double number of half-turns, where GUI.Forms rounded it to radians
once and used a Taylor kernel. Infinities and NaN give NaN (GUI.Forms gave
sine 0 and cosine 1). No existing result changes; `math.sincosd.double`
and `math.sincosd.float` in `tests/bit_identity_expected.txt` are unfrozen
until the integrator's freezing run.

### stx_fft: BFFT's kernels, from `edf5f01` (first party, MIT; 2026-11-22)

BFFT (falseywinchnet/bfft, the owner's own real FFT library) at
`edf5f0134290d4cc368c50a77cc19040882beb48`, on the owner's direction of
2026-11-22 (projects `tracks/stxlib/stx_fft.md`). Three modes, each its own
kernel: plain (the DIF kernel), shifted (BODFT, its paired radix-4
butterflies kept exactly) and dip (the DIP kernel, float64 only as in
BFFT). The dip mode and `dip.inc` were deleted on 2026-11-28 (owner,
projects `desks/coordinator/roadmap/STXC_AUDIT_LEDGER.md` B7 N2: "we can
delete it- its available in bfft already"; STXC C4). On 2026-12-01 the
owner had BODFT removed: the shifted mode is the in-house PSFT's shifted
walk at every size, and `bodft.inc` and BODFT's plan code are deleted, so
nothing of `src/detail/bodft_kernel.hpp` or `src/bodft.cpp` is copied;
BFFT's BODFT is the shifted mode's test oracle only. The kernel text is BFFT's after a mechanical transform: fused
multiply-adds spelled out (A1 rule 1, so every SIMD tier gives the scalar
tier's values), BFFT's vector macros as `lanes.inc` functions, the
compile-time tier replaced by one compilation per run-time tier. The tables
moved into the plan and every twiddle is recomputed from `sincospi` and
`cospi`; BFFT's sin/cos tables and code are not copied. Left out of the DIF
kernel: the native output order, the fused scatter codelets, the schedules
and the magnitude/phase front end (the residue engine BFFT uses for its
float32 forward, its large float64 forward and both inverses runs at every
size). `src/algorithms/fft/NOTICE.md` carries BFFT's licence and the file
map.

| STXlib file | BFFT file (at `edf5f01`) | Source SHA-256 |
|---|---|---|
| `src/algorithms/fft/dif.inc` | `src/detail/bruun_dif_kernel.hpp` | `30ac06593d895f2861a7b97582e13751f3938ff2a977fe03a4208e190e702421` |
| `src/algorithms/fft/lanes.inc` | `src/detail/bruun_simd_backend.hpp` | `5786c268c7bbda85f0f0b81873ef337b8d88a62dd46b884db41055f35a769da7` |
| `src/algorithms/fft/plan.cpp` | `src/bfft.cpp` (the plan) | `275d4d63e90870ec0ea8f9bf5f73c7364cc16942f4872b321b4c266d674d250a` |
| `include/stxlib/fft.hpp` | `include/bfft/bfft.hpp`, `include/bfft/bodft.hpp` (the interface's meaning, not its text) | `e40d5c82715c5747ad008e6f4059b1a1680005c4c1de8ebfe189f23b34f33ed1`, `46546cedfa60e095812783e18ab0a89c89e6da41863322fb93dfcf19a07cedb6` |
| `src/algorithms/fft/NOTICE.md` | `LICENSE` (quoted verbatim) | `a03d30bb4f88439a5403d76cf44ef66a818d85327312cf20f9bf42f95b970cf5` |

## stxlib::json (first party, 2026-12-05)

`include/stxlib/json_tape.hpp`, `include/stxlib/json.hpp` and
`src/algorithms/json/` are original first-party C++ written against RFC 8259
(JSON), RFC 3629 and Unicode 15 table 3-7 (UTF-8), and IEEE 754 (binary64
rounding). The reader core was first written as stx_json in the stx
repository and moved here (the owner, 2026-12-05: the core in STXlib beside
`stxlib::xml`, stx_json its standard-typed package); `JsonWriter` and the
document's query names are those of stx_mcp's former reader
(`src/mcp/json.cpp`, which the core replaced).

The double reader (`src/algorithms/json/number.cpp`) follows published
algorithms, implemented from the papers; no source of another library is
copied:
- W. D. Clinger, "How to Read Floating Point Numbers Accurately" (1990): the
  exact fast path for short significands and small powers of ten;
- D. Lemire, "Number Parsing at a Gigabyte per Second", Software: Practice
  and Experience 51(8), 2021, and N. Mushtak and D. Lemire, "Fast Number
  Parsing Without Fallback", 2023: the 128-bit power-of-five step. Its table,
  `src/algorithms/json/pow5_table.inc`, is generated by
  `tools/generate_json_pow5_table.py` with exact integer arithmetic, by the
  construction the papers give (the same values as fast_float's table,
  MIT/Apache-2.0, which was not copied);
- the exact fallback is plain big-integer long division.

## stxlib::audio (2026-12-13)

`include/stxlib/audio.hpp`, `src/audio/` and the hosted audio modules
(`src/hosted/linux/audio_alsa_linux.cpp`, `src/hosted/macos/audio_coreaudio_macos.cpp`,
`src/hosted/windows/audio_wasapi_windows.cpp`, `src/hosted/emscripten/audio_web_emscripten.cpp`,
`src/hosted/freebsd/audio_oss_freebsd.cpp`, `src/hosted/haiku/audio_haiku.cpp`,
`src/hosted/posix/audio_priority_posix.cpp`) are MIT. Their parts and sources:

- **Derived from miniaudio** 0.11.26 (public domain under the Unlicense, or
  MIT No Attribution, at the user's choice; taken as MIT-0; repository revision `877ea4a7c2601c7b0f2a44e83dfac42e6470fea6`,
  `miniaudio.h` SHA-256
  `6b376c7fbb1352ba1e0e432ab66069b335ea9405e45cb6c30b97ef0f3c9c3e0e`,
  `LICENSE` SHA-256
  `457f1b500e0adf6bc059edddfa78a2f62012e7c3bb43476c20e0bd23b25ba0eb`): the
  device model (a device thread per stream that asks the program for fixed
  blocks), the sample conversions and channel mapping in
  `src/audio/samples.cpp`, the per-host device-loss and default-change
  handling the classifiers in `src/audio/machine.cpp` encode, and each
  backend's sequence of host calls (WASAPI's shared event-driven client,
  CoreAudio's AUHAL units and property listeners, OSS's ioctls, the Web
  Audio worklet). Rewritten in STXlib's types and edges; no text is copied.
  MIT-0 asks for no notice; this entry records the derivation.
- **The resampler** (`src/audio/resampler.cpp`, `resampler.hpp`,
  `resampler_control.h`, `proofs/cbmc/audio_resampler/`) is first-party,
  ported from the accepted research version (2026-12-06) with its proofs.
  Its design functions use `stxlib::math`.
- **The PulseAudio native protocol** (`src/audio/pulse_wire.cpp`,
  `pulse_session.cpp`, `pulse_backend.cpp`) is first-party, written from the
  protocol as PulseAudio v17.0 defines it (`src/pulsecore/tagstruct.c`,
  `pstream.c`, `native-common.h`, `protocol-native.c`; LGPL-2.1, revision
  `1f020889c9aa44ea0f63d7222e8c2b62c3f45f68`). The command numbers, tags and
  field orders are the protocol's interface; no PulseAudio or libpulse code
  is copied or linked, and libpulse is not loaded.
- **Kernel ALSA** (`audio_alsa_linux.cpp`) uses the kernel's UAPI header
  `<sound/asound.h>` (Linux-syscall-note) for the PCM ioctls; alsa-lib is
  neither copied nor loaded.
- **WASAPI's COM interfaces** are declared by hand in vtable order from
  Microsoft's documented interfaces (`mmdeviceapi.h`, `audioclient.h`); the
  GUIDs are the documented interface and class identifiers.
- `tests/audio_pulse_tests.cpp`'s sessions are written byte by byte from the
  same protocol definition, not recorded from libpulse.

## Third party

### mimalloc (removed, 2026-11-15)

`third_party/mimalloc/` (mimalloc v3.6.1, MIT, with STXlib's patch series in
`third_party/mimalloc-patches/`) and its check, `tools/check_mimalloc_patches.py`,
are removed: the owner dropped the C mimalloc on 2026-11-15 (notes
`decisions/2026-11-15-gui-forms-priority.md`). Its pins, hashes and patch
table are in this file's history before that change. stx_minmallocpp
(above) keeps mimalloc's notice in its own `NOTICE`.

### threadpool_atomic_fast, the pool's C reference (batch 3c)

`src/core/thread_pool.cpp` ports, through stx_auxlib, the owner's
`threadpool_atomic_fast` (MIT, Joshuah Rainstar;
`tests/reference/LICENSE-threadpool_atomic_fast.txt`). Its C original is
kept unchanged as the conformance test's reference, copied from stx_auxlib
`b6e330a` `tests/reference/`; each SHA-256 below equals both the copied
file's and the one stx_auxlib's PROVENANCE.md records. GUI.Forms took the
files from `falseywinchnet/backend`
(`orchestrator/third_party/threadpool_atomic_fast`, revision
`6eb51f84260984b4b293156ed7fefb057267bce5`) and renamed the symbols to the
`gui_forms_atomic_pool_` prefix; the reference keeps those names.

| File | SHA-256 |
|---|---|
| `tests/reference/atomic_pool.c` | `b1282195e93177305d7cfd7f1bdd14586ee325fe02c186128cc0a5b5def5d91d` |
| `tests/reference/atomic_pool.h` | `0dc5257334c940cf6080e26321cbb995fb562031f2d81aec92ac8b0892190fc4` |
| `tests/reference/LICENSE-threadpool_atomic_fast.txt` | `7ffa68e2ff116c26c79f75985354b28cb59148efacaff60ceaa5da8795333ad1` |

### IANA tzdata 2026f (batch 3b)

`third_party/tzdata/` holds the files of IANA's time zone database release
2026f that STXlib compiles (owner decision D12 = a): the ten data files zic
reads by default (tzdata's Makefile: `africa antarctica asia australasia
europe northamerica southamerica etcetera factory backward`; `backzone` and
the leap-second files are not used), `version` and `LICENSE`. Public
domain (`LICENSE`: "all files in the tz code and data ... are in the
public domain", the BSD exceptions naming code files not copied here).
The archive `tzdata2026f.tar.gz` (483,310 bytes, SHA-256
`01b4a91cec5167ed48c11e8ab78f2048cead78ce94b0cafcad0ae8c5a3044d3d`) and its
signature `tzdata2026f.tar.gz.asc` were downloaded by the coordinator from
IANA with the owner's approval on 2026-11-13, into the workspace's
read-only `research/tzdata-2026f/`; the signature has not been checked (no
gpg on the machine). Copied unmodified on 2026-11-13: each file's SHA-256
below equals that of the same member extracted from the archive
(`tar -xOzf`, compared with `shasum -a 256`).

| File (under `third_party/tzdata/`) | SHA-256 |
|---|---|
| `LICENSE` | `0613408568889f5739e5ae252b722a2659c02002839ad970a63dc5e9174b27cf` |
| `africa` | `f2851d4be4a4925cbdc9d56e10d780bccadb89d6ffb9aed78c3e35f97c200aed` |
| `antarctica` | `e410ad71c9450828c592d21419301d41ac79ce50159fd0ac2d6c5031cb6bdfe6` |
| `asia` | `02b69728085f6b0c999da70de2f1f9a2d8952b533a450d53bb41e03eb7d0e92e` |
| `australasia` | `846ba455578e3e0f9eb850f05be3cc06d02ff51bbe4b726f755be9dc765f16c9` |
| `backward` | `b8296b9ef1ece72d813878132c0f17e2c52b26af6004eeb9c37d049b64cd9401` |
| `etcetera` | `7281f095b42c13c4ae36b8bcba884e81dbb38127221fc1d9805c4dbf852487db` |
| `europe` | `fec11bf6c6bd0619a8777bbdaa2ecd184fde291cb4b97efa87d334c7145ba3c2` |
| `factory` | `ae2ec1d36dabf79a69cb7dd4fb6fd9168d05fc8cfd31aee2dd19e4f18beb9885` |
| `northamerica` | `da7366f6e0862ed15cb787dd056dca3a255df2ec50d19ff0a9f54eeb1562083a` |
| `southamerica` | `df4f2ae71a6980a76038f51bfc4cdaaca9af5ba8799df0b5bc73283db68c8cd6` |
| `version` | `9f9a9e6bfd18cd6a0a4d65764931072577edcbb731981a068ef52bba6615b1de` |

Generated from it (first party, not third-party code):
`src/zones/zone_data.inc` by `tools/tzcompile.py` and
`tests/zone_vectors.inc` by `tools/tzvectors.py`, both written for STXlib
in batch 3b from the tzdata source format as zic(8) documents it; no zic
or tzcode source is copied. Taking a later release: `tools/TZDATA_POLICY.md`.

### Unicode 18.0.0 CaseFolding.txt (M2 C7)

`third_party/unicode-18.0.0/CaseFolding.txt` is the Unicode Character
Database's case folding file, version 18.0.0 (its header: "Date:
2026-02-03, 23:09:45 GMT"), from
<https://www.unicode.org/Public/18.0.0/ucd/CaseFolding.txt>. Downloaded by
the coordinator with the owner's approval on 2026-11-15 (notes
decisions/2026-11-15-roadmap-choices.md, choice 9) into the workspace's
read-only `research/unicode-18.0.0/`, and copied here unmodified on
2026-11-15: 88,776 bytes, SHA-256 equal to the download's.

Licence: the Unicode License v3 (SPDX `Unicode-3.0`;
<https://www.unicode.org/license.txt>). It asks that its copyright and
permission notice appear with all copies of the Data Files, so
`third_party/unicode-18.0.0/LICENSE` holds that notice. No separate
download was made for it: it is lines 1 to 40 of the `LICENSE` of the ICU
79.1 package already installed on the workspace's laptop (Homebrew's
`icu4c@79/79.1/LICENSE`, whose first section is the Unicode License v3,
"Copyright © 1991-2026 Unicode, Inc."), the notice alone, without ICU's
third-party sections.

| File (under `third_party/unicode-18.0.0/`) | SHA-256 |
|---|---|
| `CaseFolding.txt` | `a004797658a457bec4dc11683e39f69249ea3b595b752dbea6721c4c9f587b0d` |
| `LICENSE` | `d9a52140f486a859a52aad5a4574d11358028b24e5df81ea3f9a20a6dbcf8583` |

Generated from it (first party): `src/algorithms/case_folding_table.inc` by
`tools/gen_case_folding.py`, which refuses an input with another hash and
keeps the 1,501 C and 32 S mappings (simple case folding; F and T are not
used). The CTest check `stxlib_case_folding_table` regenerates the table
and compares. Taking a later Unicode version: replace the file, change the
pin in the generator (hash and counts), here, and the version constants in
`include/stxlib/case_folding.hpp`, then regenerate.

### stxlib::markdown: MD4C's design, and three reference files

`src/algorithms/markdown/` and `include/stxlib/markdown.hpp` are first
party: a conversion to house-style C++ of the design of MD4C 0.6.0 (commit
`7fc1815a5eeba2af7d6120a76202bf59f3b6e6e4`, <https://github.com/mity/md4c>,
MIT), ordered by the owner on 2026-11-15. MD4C's source was read from the
stx package's unmodified vendored copy; none of it is in this repository.
`src/algorithms/markdown/NOTICE` carries MD4C's notice. Where the reader
departs from MD4C on purpose, the source says so at the place.

Three files were downloaded on 2026-11-15 with the owner's approval of the
same day, and are here unmodified:

| File | Source | Bytes | SHA-256 |
|---|---|---|---|
| `third_party/unicode-18.0.0/UnicodeData.txt` | <https://www.unicode.org/Public/18.0.0/ucd/UnicodeData.txt> | 2,243,593 | `0736451de439ae7baf1425136617da495e09ee5afbe6e394374db7009ea08950` |
| `third_party/whatwg-entities/entities.json` | <https://html.spec.whatwg.org/entities.json> | 145,897 | `d741d877ac77c4194c4ad526b5b4a19aef8dfe411ab840a466891cdbb9f362e6` |
| `third_party/commonmark-0.31.2/spec.txt` | <https://spec.commonmark.org/0.31.2/spec.txt> | 204,857 | `bfef4ddc97276b6ab6c2a28ace48478e35b1c50e60cde9f517ab8ab030aa3b82` |

The two `LICENSE` files beside `entities.json` and `spec.txt` are first
party (notices written here, 2026-11-15).

Licences.
- `UnicodeData.txt`: the Unicode License v3, as `CaseFolding.txt` beside it
  (`third_party/unicode-18.0.0/LICENSE`, installed as `unicode-LICENSE`).
- `entities.json`: part of the WHATWG HTML Standard. The standard's
  statement, read at
  <https://html.spec.whatwg.org/multipage/acknowledgements.html> on
  2026-11-15: Creative Commons Attribution 4.0, and for portions
  incorporated into source code the BSD 3-Clause License instead.
  `third_party/whatwg-entities/LICENSE` carries the statement, the
  attribution and the BSD 3-Clause text for the generated table, and is
  installed as `whatwg-entities-LICENSE`. The BSD text was written out
  from the licence's standard wording, not downloaded.
- `spec.txt`: the CommonMark Spec, version 0.31.2 (2024-01-28), by John
  MacFarlane, Creative Commons Attribution-ShareAlike 4.0 International.
  The file as published does not state its licence; the specification's
  page does (<https://spec.commonmark.org/0.31.2/>, read 2026-11-15):
  "CommonMark Spec by John MacFarlane is licensed under a Creative Commons
  Attribution-ShareAlike 4.0 International License."
  `third_party/commonmark-0.31.2/LICENSE` carries the attribution, the
  licence's name and address, and what the file is used for. The licence's
  full text is not copied here: the licence admits its address in place of
  its text (section 3(a)(1)(C)), and no download was made for it. The owner
  decided on 2026-11-15 that the text stays in the repository, attributed
  (notes `decisions/2026-11-15-font-digester-and-spec-text.md`). It is
  test data only: `tests/markdown_tests.cpp` reads its examples; it is
  compiled into nothing and installed nowhere, and STXlib's own code is not
  adapted from it and keeps STXlib's licence.

Generated (first party) by `tools/gen_markdown_tables.py`, which checks the
properties the reader relies on before it writes:
`src/algorithms/markdown/unicode_classes.inc` (general category Zs, 16 code
points; P and S, 9,588 code points in 355 ranges) and
`entities_table.inc` (the 2,125 names written with their semicolon).
Label matching's full case folding is `fold_case_full` of
`include/stxlib/case_folding.hpp`, whose table of the 105 F mappings
(`src/algorithms/case_folding_full_table.inc`) `tools/gen_case_folding.py`
now writes and checks beside the simple one, from the same pinned file. The
CTest check `stxlib_markdown_tables` regenerates and compares. Taking a
later version of an input: replace the file, update this table, regenerate.

### stxlib::textlayout: UAX #9, UAX #14 and UAX #24 after the specifications (2026-11-16)

`include/stxlib/textlayout.hpp` and `src/algorithms/textlayout/` are first
party: the Unicode Bidirectional Algorithm (UAX #9), the Line Breaking
Algorithm (UAX #14) and script runs (UAX #24) at Unicode 18.0.0, written
from the specifications and the Unicode data files, ordered on 2026-11-16
to replace SheenBidi (bidi and its script locator) and libunibreak (line
breaking). Both were read only as oracles, from stx_text's vendored copies
(SheenBidi 2.9.0, commit `829d99918adf05761e9f35611dc13e76e6810f80`;
libunibreak 8.0); none of their code is here. Where an oracle and the
specification differ, the specification wins; every difference found is
listed in `docs/TEXTLAYOUT.md`.

Eleven files were downloaded on 2026-11-16 with the owner's approval of the
same day, from <https://www.unicode.org/Public/18.0.0/ucd/>, unmodified:

| File | Where | Bytes | SHA-256 |
|---|---|---|---|
| `BidiBrackets.txt` | `third_party/unicode-18.0.0/` | 8,992 | `4b3b62e4a14b84ee752808c810c602534921c09a4a1bf78cfbee566d66c125b3` |
| `BidiMirroring.txt` | `third_party/unicode-18.0.0/` | 27,294 | `cd54810ebf52f0e61a730c8b9cb25975de6c85f6d788a559b416afd548923fd6` |
| `extracted/DerivedBidiClass.txt` | `third_party/unicode-18.0.0/DerivedBidiClass.txt` | 176,412 | `d9e23222522551348ea1ccfbb4f62efbf98982afb95840f8959c08ed992c5607` |
| `LineBreak.txt` | `third_party/unicode-18.0.0/` | 266,206 | `ae8cf1970c73f3f1a12d77852df96c4b2b1723ca8b388e36bb5739250c6849de` |
| `EastAsianWidth.txt` | `third_party/unicode-18.0.0/` | 204,705 | `a0cf29eacd00cfcaec4381c6b7c281685f18dbb4e7ff82b4076ccb342ca839aa` |
| `emoji/emoji-data.txt` | `third_party/unicode-18.0.0/emoji-data.txt` | 108,719 | `80d00f8e616a0ef27fd6b8de3b758c06383b5d917e2977709578e68baf733bf1` |
| `Scripts.txt` | `third_party/unicode-18.0.0/` | 196,089 | `0071fd81b6aeae25f6e8bce8efec3066a6476a91b49bdb2f52dc76e817862a6a` |
| `ScriptExtensions.txt` | `third_party/unicode-18.0.0/` | 21,145 | `5c9d34a922f687726f2a8bcf57d49f905987e51f1b21b58c95a00fbe255cec23` |
| `BidiTest.txt` | off the repository (below) | 7,959,988 | `9af2f882a4ab50912e388f069a673b94eacd82fa6d07d20a3ff7f3c759e905aa` |
| `BidiCharacterTest.txt` | off the repository (below) | 6,880,771 | `045b24d2c8ab066951bd32fe8c6b4de34647f72b5b1c7df0265f24ab53573e01` |
| `auxiliary/LineBreakTest.txt` | off the repository (below) | 3,178,750 | `fd9ff9eca411080085b41471bba79ae19d9db2e16924f9770b8509f1affd3f95` |

Licence: the Unicode License v3, as the other files of the directory
(`third_party/unicode-18.0.0/LICENSE`, installed as `unicode-LICENSE`).
The three test files are conformance data only and are not committed: they
are kept at `/Volumes/Storage/stxlib_workers/unicode-18.0.0/` on the M4
and read through the CMake cache variable `STXLIB_UNICODE_TEST_DATA`; each
conformance test says plainly when its file is absent.

Generated (first party) by `tools/gen_textlayout_tables.py`, each of its
nine inputs pinned by hash: `src/algorithms/textlayout/textlayout_tables.inc`,
one record per code point and the tables of the rules.
- Bidi_Class comes from `DerivedBidiClass.txt` (every code point, the
  unassigned defaults included), and the generator stops unless
  `UnicodeData.txt` field 4 agrees at every code point it lists.
  Bidi_Mirrored comes from `UnicodeData.txt` field 9, singleton canonical
  decompositions (bracket equivalence) from field 5, brackets from
  `BidiBrackets.txt`, mirroring glyphs from `BidiMirroring.txt`.
- Line_Break comes from `LineBreak.txt`, resolved by rule LB1 with
  General_Category from `UnicodeData.txt`; East_Asian_Width from
  `EastAsianWidth.txt`; Extended_Pictographic from `emoji-data.txt`.
- The line-break automaton is built by the generator from its own
  statement of the rules LB2 to LB31 (the rule chain), which it can run
  over `LineBreakTest.txt` (`--line-break-test`). The same chain is
  written again in C++ (`src/algorithms/textlayout/line_break_chain.hpp`),
  and the test proves the committed automaton equal to it.
- Script comes from `Scripts.txt` and Script_Extensions from
  `ScriptExtensions.txt`. The four-letter ISO 15924 codes of the scripts
  are written in the generator (the file that lists them,
  `PropertyValueAliases.txt`, was not among the approved downloads); the
  generator stops unless every code `ScriptExtensions.txt` uses is among
  them and every character it lists has its own script in its set, which
  confirms the codes of the scripts that file names; the comparison with
  SheenBidi's tags (`tests/textlayout_bench.cpp`) covers the scripts both
  know.
  Of the scripts with characters in `Scripts.txt`, 74 have codes that
  `ScriptExtensions.txt` does not use; those SheenBidi does not know
  (among them Jurc, Seal and the other scripts new since its data) are
  confirmed by no file and rest on the author's reading of ISO 15924.
The CTest check `stxlib_textlayout_tables` regenerates and compares.

The text of UAX #14 for Unicode 18.0.0 was not downloaded. The rules were
written from the published algorithm as the author knows it (revision 55,
Unicode 17.0.0) and brought to 18.0.0 by `LineBreakTest.txt` of 18.0.0,
which the chain passes case for case; `docs/TEXTLAYOUT.md` names the one
rule this changed. That rule's 18.0.0 form (LB12a no longer excepting BA)
is therefore inferred from the conformance file and unconfirmed against
the text of UAX #14 18.0.0.

### libc++ 22.1.8's `__config_site` for the Windows target (2026-11-30)

`tools/windows_libcxx/__config_site` (Apache-2.0 WITH LLVM-exception; its
LLVM notice is kept) is Homebrew llvm@22 22.1.8's
`include/c++/v1/__config_site` (SHA-256
`3ac5af56abfebec68f3ddc02f17f2312687441a5c3e0b11a450ef51480902413`), the file
libc++'s CMake writes from `__config_site.in`, with four values set as
`build_libcxx.sh`'s configuration sets them: `_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS`
defined, `_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS 0`, `_LIBCPP_NO_VCRUNTIME`
defined, and `_LIBCPP_PSTL_BACKEND_STD_THREAD` in place of
`_LIBCPP_PSTL_BACKEND_LIBDISPATCH` (`tools/windows_libcxx/README.md`). Used
only to compile the Windows sources with `-fsyntax-only` on a Mac.

## Windows API metadata (third party, MIT OR Apache-2.0)

`src/hosted/windows/api/` (except the hand-written `stxwin_*.h`) is
generated by `tools/windows_api_headers/generate.py` from microsoft/windows-rs
`metadata/win32/*.rdl` at commit `d9b5a0692301c66509eb830e41cf38c997373f8d`,
`metadata` tree `eccf781af24e1b98c0c227f9866f93e36cdb479b` (licence blobs
`license-mit` `9e841e7a26e4eb057b24511e7b92d42b257a80e5`,
`license-apache-2.0` `b5ed4ecec27b39347f6f6c081cf6c512f62bca0a`). The
metadata itself is not vendored: the generator reads a local checkout named
in `tools/windows_api_headers/PIN.json`, and `generate.py --check` proves the
committed output is the generator's at that pin. CI's `windows-api-headers`
job fetches `metadata/` at that commit, checks its tree hash and runs the
check. Attribution:
`src/hosted/windows/api/NOTICE`.
