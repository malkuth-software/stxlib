// stx_fft's vector128 tier (BFFT's BRUUN_LEVEL 1) in its autovectorized
// form: kernels_v128.cpp's kernels on lanes.inc's portable vector extensions
// (STXLIB_FFT_VEC), which the compiler lowers to SSE2 on x86-64, NEON on
// arm64 and SIMD128 on wasm. Its bits are the intrinsics form's, except a
// NaN's sign and payload (lanes.inc). Empty where the build has no vector128
// tier or the compiler is not Clang.

#include "plan_state.hpp"

#if defined(STXLIB_FFT_TIER_AUTOVEC128)
#define STXLIB_FFT_LEVEL 1
#define STXLIB_FFT_VARIANT autovec128
#define STXLIB_FFT_VEC 1
#include "variant.inc"
#endif
