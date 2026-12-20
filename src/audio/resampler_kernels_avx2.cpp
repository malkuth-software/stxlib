// The resampler's avx2_fma tier: AVX2 on x86-64, eight lanes, compiled for
// that target through resampler_kernels.inc's attribute and run only when
// simd::selected_level() is avx2_fma. It uses no fused multiply-add (the
// tier's name is simd.hpp's). Empty elsewhere.

#include "audio/resampler_kernels.hpp"

#if defined(STXLIB_AUDIO_TIER_AVX2)
#define STXLIB_AUDIO_LEVEL 2
#define STXLIB_AUDIO_VARIANT resampler_avx2
#include "audio/resampler_kernels.inc"
#undef STXLIB_AUDIO_LEVEL
#undef STXLIB_AUDIO_VARIANT
#endif
