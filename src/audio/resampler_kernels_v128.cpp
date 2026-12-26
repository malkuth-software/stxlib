// The resampler's vector128 tier in intrinsics: SSE2 on x86-64, NEON on
// arm64, SIMD128 on wasm, each the build's baseline (resampler_kernels.hpp).
// Empty elsewhere. Its autovectorized form is resampler_kernels_scalar.cpp's.

#include "audio/resampler_kernels.hpp"

#include "stxlib/simd.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || defined(__wasm_simd128__)

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
#else
#include <arm_neon.h>
#endif

namespace stxlib::audio::detail::resampler_v128 {

constexpr simd::Level tier_level = simd::Level::vector128;

namespace {
#if defined(__x86_64__) || defined(_M_X64)
#include "audio/resampler_lanes_sse2.inc"
#elif defined(__wasm_simd128__)
#include "audio/resampler_lanes_wasm.inc"
#else
#include "audio/resampler_lanes_neon.inc"
#endif
using Wide = Narrow;
} // namespace

#include "audio/resampler_kernels.inc"

} // namespace stxlib::audio::detail::resampler_v128

#endif
