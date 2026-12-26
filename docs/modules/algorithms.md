# Other algorithms

Headers: `hash.hpp`, `crc32c.hpp`, `math.hpp`, `rounding.hpp`, `simd.hpp`,
`heap.hpp`, `calendar.hpp`, `precedence.hpp`, `voting.hpp`,
`row_height_index.hpp` (all under `include/stxlib/`). Target:
`stxlib::algorithms`. These make no host call of their own.

## BLAKE2s-256 (`hash.hpp`)

The library's cryptographic hash (RFC 7693), used by the precedence chain.
Fast in portable scalar code; identical output on every host.

## CRC-32C (`crc32c.hpp`)

The library's checksum for accidental corruption of stored data (a font
pack read back from disk). Not cryptographic: it finds damage, not
tampering. Polynomial 0x1EDC6F41 (RFC 3720); `checksum("123456789")` is
0xE3069283. Every path gives the same bits: ARMv8's CRC32C or x86-64's
SSE4.2 instruction when available, otherwise a portable slicing-by-8 path.
With `STXLIB_CRC32C_DISPATCH` off (the high-integrity build) the path is
fixed at build time and nothing is detected. Formats defined with the IEEE
CRC-32 (zlib, PNG) keep theirs.

## Math (`math.hpp`)

Owned transcendental functions in place of `<cmath>`'s, whose results
differ between C libraries: sincos, tan, the inverse trigonometric
functions, exp, logarithms, pow, hypot, cbrt, the hyperbolic functions,
half-turn sine and cosine, and sinc.

- The same bits on every architecture and compiler: the definitions compile
  only with STXlib's flags, which switch contraction off, so a consumer's
  fused multiply-add flags never reach them.
- Accuracy is stated per function, measured against double-double
  references.
- No subnormals: a subnormal argument is read as zero of its sign, and a
  result that would be subnormal is returned as zero of its sign.

## Rounding (`rounding.hpp`)

Rounding a floating-point value to an integer with a stated result for
every input, in place of `lround`, `llround`, `lrint` and the cast, whose
results outside the target's range or for NaN are unspecified or undefined
and differ by architecture. Every rule is named; the floating-point
environment is neither read nor changed; `errno` is never written;
out-of-range and NaN are states of the result, with a saturated reading
for callers that want one. Everything is `constexpr`.

## SIMD level (`simd.hpp`)

The instruction-set tier kernels run at, chosen once per process and shared
by every module: a scalar reference, one 128-bit tier (SSE2 on x86-64, NEON
on arm64, wasm SIMD128 in an Emscripten build that enables it) and AVX2 with
FMA. Selection is fixed at the first call to `selected_level()`. Every
variant of a kernel gives the scalar reference's bits, or stays within the
bound its design certifies; forced levels let tests run every variant on one
machine.

Beside the level, the path chooses which form of a kernel runs at it:
`autovectorized`, portable code the compiler vectorizes on every target (the
default), or `intrinsics`, the hand-written SSE2, NEON, wasm SIMD128 or AVX2
code. The CMake cache entry `STX_SIMD_DEFAULT_PATH` sets the build's default,
and stx_skia takes the same entry. The environment variable `STX_SIMD_PATH`
or a `request_path()` before the first selection replaces it, and the choice
is fixed once per process, as the level is. A family states the forms it
compiled in an `Offer`, and `select_variant` names the one it runs
(`variant_for` gives the rule: the path comes before the width, and a family
without an autovectorized form runs its intrinsics). Both forms give the same
bits, or stay within a bound the family documents.

The classic FFT uses the portable 128-bit kernels under Clang on the
autovectorized path, including at AVX2. Its intrinsic path can use AVX2.
The PSFT keeps fused 128-bit arithmetic whenever the machine and level
admit it, regardless of path. Elsewhere the autovectorized path runs
the exact portable walk. Hosted JSON resolves its scanner once per read
and the audio resampler keeps its kernel table from construction.

## Deterministic heap (`heap.hpp`)

A binary heap and `PriorityQueue` whose removal order is a function of the
operations alone: every entry carries an insertion sequence that breaks
ties, earlier first. Use it where replay matters (schedulers, timer queues,
event ordering, path search). `stable_heap_push` and `stable_heap_pop` work
over the caller's storage; `PriorityQueue` owns its entries in a `Vector`.

## Calendar (`calendar.hpp`)

Calendar arithmetic and ISO 8601 text over `CivilTime`, in place of
`gmtime`, `mktime`, `timegm`, `strftime` and `std::put_time`; host-free.
Civil times from 1677-09-21 to 2262-04-11 convert (signed 64-bit
nanoseconds from 1970); leap second 60 is refused. Time zones are in
`local_time.hpp` ([platform services](platform.md)).

## Precedence chain (`precedence.hpp`)

Proof that something was recorded before something else, by one holder,
with hash functions only. The holder keeps a 32-byte seed and an epoch
number; `advance` closes an epoch and ratchets the seed so no past epoch can
be signed again; `record` commits a digest to the current epoch; anyone with
the chain's anchor can `verify` a certificate and check that one epoch
`precedes` another. It does not prove that time passed between epochs.

## Preference Ranked Voting (`voting.hpp`)

The PRV 1.0 counting rule, for any choice among ranked options: validation,
expansion of incomplete ballots by inference from agreeing ballots,
elimination rounds, and bracketing above a threshold of candidates. Tests
check 420 elections against the reference's outcomes.

## Row height index (`row_height_index.hpp`)

The heights of a list of rows for virtualized views, in 1/64 logical units,
each estimated, measured or approximate. The offset of a row, the row at an
offset and a row's extent each take O(log n); cursors step in O(1)
amortized. A measured row takes 4 bytes; a run of estimated rows one 8-byte
entry, and `coarsen` turns detail a view no longer needs into such runs
while keeping every offset outside the range unchanged bit for bit. GUI.Forms'
virtual lists, tree lists and data grids index their rows with it.

## Related pages

[FFT](fft.md), [CONV](conv.md), [maps](maps.md), [random](random.md) and
[numeric text](numeric-text.md) are algorithms too, with pages of their
own.
