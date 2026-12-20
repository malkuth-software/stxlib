// The resampler's scalar tier: plain lanes on every target, the reference
// every other tier matches bit for bit (resampler_kernels.hpp). Also the
// table resampler_kernels_for() picks from.

#include "audio/resampler_kernels.hpp"

#define STXLIB_AUDIO_LEVEL 0
#define STXLIB_AUDIO_VARIANT resampler_scalar
#include "audio/resampler_kernels.inc"
#undef STXLIB_AUDIO_LEVEL
#undef STXLIB_AUDIO_VARIANT

namespace stxlib::audio::detail {

const ResamplerKernels& resampler_kernels_for(const simd::Level level) noexcept {
#if defined(STXLIB_AUDIO_TIER_AVX2)
    if (level == simd::Level::avx2_fma) return resampler_avx2::kernels;
#endif
#if defined(STXLIB_AUDIO_TIER_V128)
    if (level == simd::Level::avx2_fma || level == simd::Level::vector128) return resampler_v128::kernels;
#endif
    static_cast<void>(level);
    return resampler_scalar::kernels;
}

} // namespace stxlib::audio::detail
