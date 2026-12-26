// The resampler's scalar tier: plain lanes on every target, the reference
// every other tier matches bit for bit (resampler_kernels.hpp). Also the
// table resampler_kernels_for() picks from.

#include "audio/resampler_kernels.hpp"

#include "stxlib/simd.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::audio::detail::resampler_scalar {

constexpr simd::Level tier_level = simd::Level::scalar;

namespace {
#include "audio/resampler_lanes_scalar.inc"
} // namespace

#include "audio/resampler_kernels.inc"

} // namespace stxlib::audio::detail::resampler_scalar

namespace stxlib::audio::detail {

const ResamplerKernels& resampler_kernels_for(const simd::Level level) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (level == simd::Level::avx2_fma) return resampler_avx2::kernels;
#endif
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || defined(__wasm_simd128__)
    if (level == simd::Level::avx2_fma || level == simd::Level::vector128) return resampler_v128::kernels;
#endif
    static_cast<void>(level);
    return resampler_scalar::kernels;
}

} // namespace stxlib::audio::detail
