# Modules

Every public module has a page: see [module pages](modules/index.md).

## Platform layer

stx_auxlib's hosted services, ported module by module from stx_auxlib
`b6e330a` (PROVENANCE.md). Each is a `Capability` (`capabilities.hpp`);
`capability_supported` answers per build and host, and a capability whose
module has not landed yet is reported unsupported.

| Module | Header | State |
|---|---|---|
| console | `console.hpp` | batch 2a |
| environment | `environment.hpp` | batch 2a |
| clocks | `clocks.hpp` | batch 2a; batch 3b (D12 a: IntervalTime and ElapsedTime, the interval and elapsed clocks) |
| entropy | `entropy.hpp` | batch 2a |
| exit tasks | `process.hpp` | batch 2a |
| raw terminal | `terminal.hpp` | batch 2a |
| process events | `events.hpp` | batch 2a |
| paths, files | `path.hpp`, `files.hpp` | batch 2b; batch 2b2 (D13 a: lossless names, durability levels, atomic replace) |
| desktop, child processes | `desktop.hpp`, `children.hpp` | batch 2b |
| threads, thread pool | `threads.hpp`, `thread_pool.hpp` | batch 2c; batch 3a (D11 b: 4 MiB stacks, guard pages, lock checks, predicate waits); the reduction rule (F5, fixed chunks) |
| time zones, local time zone | `local_time.hpp` | batch 2c; batch 3b (D12 a: IANA tzdata 2026f compiled in, the host names the zone; `tools/tzcompile.py`, `tools/TZDATA_POLICY.md`) |

Process-wide state of these modules (locks, the console's read-ahead, the
exit-task table, the event watch, the raw-terminal flag) lives in
`stxlib_state`, so a program built from several modules shares it.

## Algorithms

stxlib::algorithms (`stxlib::algorithms` in CMake) holds the host-free
algorithms, ported from stx_auxlib `b6e330a`: they use the boundary's
vocabulary and services and make no host call of their own.

| Module | Header | State |
|---|---|---|
| BLAKE2s-256 | `hash.hpp` | batch 3c |
| random (ChaCha12, xoshiro256++, distributions, shuffle) | `random.hpp` | batch 3c |
| SIMD level (detection, one selection per process) | `simd.hpp` | batch 3c |
| numeric text (locale-free formatting into caller storage, parsing, scanning) | `numeric_text.hpp` | batch 3c2 |
| calendar (civil arithmetic, weekdays, ISO 8601 text) | `calendar.hpp` | batch 3c2 |
| simple Unicode case folding (Unicode 18.0.0, C and S mappings; fold, measure, compare) | `case_folding.hpp` | M2 C7 |
| precedence chain (hash-only proof of recording order) | `precedence.hpp` | batch 3c3 |
| Preference Ranked Voting | `voting.hpp` | batch 3c4 |
| math (sincos, tan, inverse trigonometric, exp, logarithms, pow, hypot, cbrt, hyperbolic, half-turn sine and cosine, sinc, cosine losses; the same bits on every target; no subnormals in or out) | `math.hpp` | batch 3c5; subnormal rule batch 3c8; half-turn functions and the reciprocal-grid pow 2026-11-22 |
| row height index (stx_btree's sequence tree behind a compiled facade: offsets, rows at offsets, cursors) | `row_height_index.hpp` | batch 3c6 |
| ordered maps (stx_btree's single-threaded B-tree behind compiled facades: a key to a slot the index assigns, u64 keys in numeric order and text keys in byte order, walks by one descent a step; typed maps whose values never move; audited in `proofs/stx_btree_graph.md`) | `ordered_map.hpp` | batch 3c7; 2026-12-01 |
| hash maps (an in-house two-level table: a fixed first level of segments by floor(log2), one cell split an insertion, a full cell's extra entries in the ordered map, so every operation is bounded for every set of keys; u64 and text keys; typed maps whose values never move) | `hash_map.hpp` | 2026-12-01 |
| stx_fft (real FFTs of power-of-two size: plain and half-bin-shifted, both on the in-house PSFT walk (plain from N = 16 with BFFT's DIF below, shifted at every size); float64 and float32; the PSFT has an exact build, which gives the scalar values, and a fused build at the upper tier (NEON, or SSE with FMA3), which differs from it within rounding; the other kernels give the scalar values on every tier) | `fft.hpp` | 2026-11-22 |
| XML (a bounded reader into a flat document, strict or an explicit bounded lenient mode for SVG; a streaming writer with a compact mixed-content form; moved from GUI.Forms). Fixed-memory reading and writing, with no allocation after set-up, for hardened builds ([XML.md](XML.md)) | `xml.hpp` | 1.0.7 (J8) |

Later modules have their own headers in `include/stxlib/` and are not in
these tables yet: among them `glyph_face.hpp` and the other glyph headers,
`textlayout.hpp` ([TEXTLAYOUT.md](TEXTLAYOUT.md)), `markdown.hpp`,
`conv.hpp`, `json.hpp` and `mcp.hpp`.
