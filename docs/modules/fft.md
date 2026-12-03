# FFT

Header: `include/stxlib/fft.hpp`. Namespace: `stxlib::fft`. Tests:
`tests/fft_tests.cpp`, `tests/fft_walk_tests.cpp`,
`tests/fft_bfft_oracle_tests.cpp`, `tests/fft_checked_lanes_tests.cpp`.

Real fast Fourier transforms of power-of-two size, in float64 (`Plan64`) and
float32 (`Plan32`). A plan is made once per size, mode and precision, owns
its tables and workspace, and transforms any number of signals of that
size.

## When to use it

- Spectra of real signals: audio, vibration, filters, convolution by
  multiplication.
- The odd-frequency spectrum (bins halfway between the ordinary ones), for
  modified DCT-style transforms: the shifted mode.
- Several threads transforming with one plan: the `*_with_work` calls.

## Modes

Both modes run on the PSFT, the progressively self-sorting Fourier
transform: radix-4 and radix-2 passes over real storage whose later stages
write each result where it belongs, so no reordering pass follows.

| Mode | Spectrum | Sizes | Bins |
|---|---|---|---|
| `plain` | `X[k] = sum x[n] e^(-2 pi i k n / N)`, k = 0 .. N/2; `X[0]` and `X[N/2]` real | N >= 4 (the PSFT from N = 16; a small kernel below) | N/2 + 1 |
| `shifted` | `H[k] = sum x[n] e^(-2 pi i (k + 1/2) n / N)`, k = 0 .. N/2 - 1; the rest is `H[N-1-k] = conj H[k]` | N >= 2 | N/2 |

The shifted mode needs no modulation of the input: its walk starts from the
roots of `z^N = -1` instead of `z^N = 1`.

## Guarantees

- **Scale.** No transform divides by N; `irfft` undoes `rfft` in exact
  arithmetic for every mode, so `irfft(rfft(x)) = x`.
- **Floating point.** No contraction. The PSFT has two builds of one source:
  the exact build (no fused multiply-add) at the lower tier, and the fused
  build at the upper tier (NEON, or 128-bit SSE with FMA3), which fuses only
  the products the source marks. Each build gives the same bits on every
  machine that runs it; the two differ from each other within rounding. The
  other kernels compute the scalar tier's value on every SIMD tier. Accuracy
  is measured against a long-double DFT and stated in `proofs/REPORT.md`.
- **Subnormals.** A subnormal input is read as zero of its sign (the
  caller's input is not changed); a subnormal result is returned as zero.
- **Memory.** `Plan64::bytes(size, mode)` and `Plan32::bytes` give the heap
  bytes a plan would hold, before making it: its state, tables and own
  workspace, exactly as `make` asks the allocator for them. The figure
  depends on the size, mode, precision and this machine's first-level data
  cache, so it is computed, never a constant. Transforms allocate nothing.
- **Threads.** `rfft`, `irfft` and `magnitude` use the plan's own workspace:
  one thread at a time. In the plain mode, `rfft_with_work`,
  `irfft_with_work` and `magnitude_with_work` take the caller's workspace
  (`work_size()` reals) and change nothing in the plan, so any number of
  threads may run them on one plan.
- **Failure.** `make` fails with `invalid_argument` for a size that is not
  a power of two or below the mode's minimum, `limit_exceeded` above
  `max_size` (2^30), and `out_of_memory`. A transform fails with
  `invalid_argument`, writing nothing, for the empty plan, wrong counts or
  overlapping input and output; `magnitude` fails with `unsupported` outside
  the plain mode.

## Example

```cpp
#include <stxlib/fft.hpp>

stxlib::OperationResult<stxlib::fft::Plan64> made = stxlib::fft::Plan64::make(4096, stxlib::fft::Mode::plain);
if (made.failed()) return;
stxlib::fft::Plan64 plan = static_cast<stxlib::OperationResult<stxlib::fft::Plan64>&&>(made).take_value();
// samples: 4096 doubles; spectrum: plan.bins() == 2049 Complex64 values.
const stxlib::OperationStatus done = plan.rfft(samples.view(), spectrum.mutable_view());
```

To budget memory before committing to a size:

```cpp
stxlib::OperationResult<stxlib::usize> needed = stxlib::fft::Plan64::bytes(1 << 20, stxlib::fft::Mode::plain);
```

## Limits

- Power-of-two sizes only, up to 2^30.
- Real input only; there is no complex-to-complex transform.
- `magnitude` and the caller-workspace calls are plain mode only.
- The PSFT uses no vector wider than 128 bits on any tier.
