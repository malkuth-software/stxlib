// The resampler's avx2_fma tier: AVX2 on x86-64, eight lanes, compiled for
// that target through the attribute pushed below and run only when
// simd::selected_level() is avx2_fma. It uses no fused multiply-add (the
// tier's name is simd.hpp's). Empty elsewhere.

#include "audio/resampler_kernels.hpp"

#include "stxlib/simd.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

#if defined(__x86_64__) || defined(_M_X64)

#include <emmintrin.h>
#include <immintrin.h>

#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2"))), apply_to = function)
#endif

namespace stxlib::audio::detail::resampler_avx2 {

constexpr simd::Level tier_level = simd::Level::avx2_fma;

namespace {
#include "audio/resampler_lanes_sse2.inc"
#include "audio/resampler_lanes_avx2.inc"
} // namespace

#include "audio/resampler_kernels.inc"

} // namespace stxlib::audio::detail::resampler_avx2

#if defined(__clang__)
#pragma clang attribute pop
#endif

#endif
