// stx_fft's vector128 tier (BFFT's BRUUN_LEVEL 1) in its intrinsics form:
// SSE2 on x86-64, NEON on arm64, SIMD128 on wasm built with -msimd128, each
// the architecture's 128-bit baseline. Empty elsewhere. The same tier's
// autovectorized form is kernels_autovec128.cpp.

#include "plan_state.hpp"

#if defined(STXLIB_FFT_TIER_V128)
#define STXLIB_FFT_LEVEL 1
#define STXLIB_FFT_VARIANT v128
#include "variant.inc"
#endif
