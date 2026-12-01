# stx_fft: provenance

The kernels in this directory are copied from BFFT, the owner's own real
FFT library (falseywinchnet/bfft, MIT), at commit
`edf5f0134290d4cc368c50a77cc19040882beb48` (2026-11-13), on the owner's
direction of 2026-11-22 (projects `tracks/stxlib/stx_fft.md`): copy, do not
change BFFT; three modes, each its own kernel. On 2026-11-22 the owner
asked for BFFT's speed: the rest of the DIF engine and the DIT kernel came
over then (branch `claude/fft-speed`). On 2026-11-28 the dip mode and its
kernel (`dip.inc`, from `src/detail/bruun_dip_kernel.hpp`) were deleted
(owner: it is available in BFFT already; STXC C4). On 2026-12-01 the
owner asked for the shifted mode in the PSFT's form: it runs the shifted
walk (`walk_plan.cpp`, "The shifted walk"; in-house, no BFFT text). Later
that day the owner had BODFT removed: `bodft.inc`, its tables and its plan
code are deleted, the shifted walk covers every size from N = 2 ("The
shifted walk's small sizes"), and nothing of BODFT is copied any more. BFFT's BODFT stays the shifted mode's oracle in
`tests/fft_bfft_oracle_tests.cpp`, compiled from a BFFT checkout.

| STXlib file | BFFT file (at `edf5f01`) | What came over |
|---|---|---|
| `dif.inc` | `src/detail/bruun_dif_kernel.hpp` | the streaming kernels, the residue engine for both precisions, the float64 fused-scatter forward into the native order with BFFT's two-phase policy, and the op schedules; vector128 bodies of the float64 residue codelets added (BFFT has AVX2 and the scalar ladder only) |
| `dit.inc` | `src/detail/bruun_dit_kernel.hpp` | the mirrored-lane walk in the normalised basis (BFFT's live `forward_simd`, `inverse_simd` and the float32 forms), run at every tier |
| `lanes.inc` | `src/detail/bruun_simd_backend.hpp` | the vector macros as functions, without the fused ones (the benchmark-only fused variant restores them), and scalar V2/V4F lanes for DIT at the scalar tier |
| `plan.cpp` | the DIF and DIT kernels' table construction, `src/bfft.cpp` | index tables, permutations, the native order and the schedules copied (BFFT's lambdas as functions); every twiddle recomputed with STXlib's `sincospi`/`cospi` |

The kernel text was carried by a mechanical transform (kept outside the
repository with the port's notes): fused multiply-adds spelled as the
multiply and the add or subtract, BFFT's vector macros renamed to
`lanes.inc`'s functions, `BRUUN_LEVEL` to `STXLIB_FFT_LEVEL`. BFFT's
internal names (`N`, `C`, `TW`, `cell_fwd_ip`, ...) are kept inside the
kernels so a diff against BFFT reads; STXlib's names are at the interface
(`include/stxlib/fft.hpp`, `plan_state.hpp`). The plain mode runs DIF or DIT per
size and tier (`plan.cpp`, the engine policy) where BFFT picks one at build
time. Not copied: BFFT's sin/cos tables and code
(`generated/bruun_sincos_table256.hpp`, `bruun_phase_slope_tables.hpp`),
DIT's raw-basis scalar walk, the native-order and magnitude/phase public
interfaces, and everything outside the copied kernels.

BFFT's licence (its `LICENSE` at `edf5f01`, verbatim):

    MIT License

    Copyright (c) 2026 joshuah.rainstar@gmail.com

    Permission is hereby granted, free of charge, to any person obtaining a copy
    of this software and associated documentation files (the "Software"), to deal
    in the Software without restriction, including without limitation the rights
    to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
    copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all
    copies or substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
    IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
    FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
    LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
    OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
    SOFTWARE.
