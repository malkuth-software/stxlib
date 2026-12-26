// One SIMD tier of stx_fft's kernels. kernels_scalar.cpp, kernels_v128.cpp,
// and kernels_avx2_fma.cpp each define
// STXLIB_FFT_LEVEL (BFFT's BRUUN_LEVEL: 0 scalar, 1 SSE2, NEON or wasm
// SIMD128, 2 AVX2) and STXLIB_FFT_VARIANT (the namespace), then include this
// file, which compiles the plain mode's two classic kernels for that tier
// (DIF, DIT) into namespace stxlib::fft::detail::STXLIB_FFT_VARIANT and
// defines its Kernels table (plan_state.hpp).
//
// The vector128 tier has two forms. The intrinsics form is the
// architecture's own (SSE2, NEON or wasm SIMD128). kernels_v128.cpp also
// instantiates classic.inc over portable lanes in a separate namespace.
// Both give the same bits, except a NaN's sign and payload (lanes.inc).
//
// The avx2_fma tier's code is compiled for that target through an attribute
// pushed after the last #include of a header and popped at the end, as the
// math's variant.hpp does: no standard or STXlib header is inside it, so no
// out-of-line copy of shared inline code can carry AVX instructions into a
// lower tier. The .inc files included inside it hold only this directory's
// kernel definitions, all with internal linkage.
//
// Floating point: no fused multiply-add appears anywhere here (the
// transform described in dif.inc spelled BFFT's out), and the build has
// contraction off, so every tier rounds each output as the scalar tier does.
// The one exception is never a plan's: stxlib_fft_bench compiles this file
// a fourth time with STXLIB_FFT_FUSED (tests/fft_fused_kernels.cpp), where
// lanes.inc fuses each vector multiply into the add or subtract that takes
// it, to measure what the rule costs.

#if !defined(STXLIB_FFT_LEVEL) || !defined(STXLIB_FFT_VARIANT)
#error "variant.inc needs STXLIB_FFT_LEVEL and STXLIB_FFT_VARIANT"
#endif

#include "plan_state.hpp"

#include "stxlib/types.hpp"

#include <bit>
#include <cstddef>

#if STXLIB_FFT_LEVEL >= 1
#if defined(__x86_64__) || defined(_M_X64)
#define STXLIB_FFT_X86 1
#include <emmintrin.h>
#if STXLIB_FFT_LEVEL >= 2
#include <immintrin.h>
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#define STXLIB_FFT_NEON 1
#include <arm_neon.h>
#elif defined(__wasm_simd128__) && STXLIB_FFT_LEVEL == 1
// WebAssembly SIMD128 (Clang defines __wasm_simd128__ under -msimd128):
// f64x2 and f32x4 arithmetic is IEEE 754 correctly rounded with no fused
// multiply-add, so each lane computes what SSE2's lane computes.
#include <wasm_simd128.h>
#else
#error "STXLIB_FFT_LEVEL >= 1 needs x86-64, arm64 or wasm SIMD128 (vector128 only)"
#endif
#endif

#if STXLIB_FFT_LEVEL >= 2
#if defined(__clang__)
#define STXLIB_FFT_TARGET_PUSH \
    _Pragma("clang attribute push(__attribute__((target(\"avx2,fma\"))), apply_to = function)")
#define STXLIB_FFT_TARGET_POP _Pragma("clang attribute pop")
#else
// MSVC compiles AVX2 intrinsics in any function.
#define STXLIB_FFT_TARGET_PUSH
#define STXLIB_FFT_TARGET_POP
#endif
#else
#define STXLIB_FFT_TARGET_PUSH
#define STXLIB_FFT_TARGET_POP
#endif

// BFFT's BRUUN_ALWAYS_INLINE.
#if defined(__GNUC__) || defined(__clang__)
#define STXLIB_FFT_INLINE inline __attribute__((always_inline))
#else
#define STXLIB_FFT_INLINE __forceinline
#endif

STXLIB_FFT_TARGET_PUSH

namespace stxlib::fft::detail::STXLIB_FFT_VARIANT {

namespace {

#include "lanes.inc"

} // namespace

#include "classic.inc"

} // namespace stxlib::fft::detail::STXLIB_FFT_VARIANT

STXLIB_FFT_TARGET_POP
