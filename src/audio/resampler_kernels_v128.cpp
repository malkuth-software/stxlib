// The resampler's vector128 tier: SSE2 on x86-64, NEON on arm64, both the
// architecture's baseline (resampler_kernels.hpp). Empty elsewhere.

#include "audio/resampler_kernels.hpp"

#if defined(STXLIB_AUDIO_TIER_V128)
#define STXLIB_AUDIO_LEVEL 1
#define STXLIB_AUDIO_VARIANT resampler_v128
#include "audio/resampler_kernels.inc"
#undef STXLIB_AUDIO_LEVEL
#undef STXLIB_AUDIO_VARIANT
#endif
