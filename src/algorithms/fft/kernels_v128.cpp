// Both forms of the vector128 tier use the same level-1 DIF and DIT
// kernels. variant.inc provides the baseline instructions and the level's
// inlining policy. Only the lane definitions vary between the forms.

#include "plan_state.hpp"

#if defined(STXLIB_FFT_TIER_V128)
#define STXLIB_FFT_LEVEL 1
#define STXLIB_FFT_VARIANT v128
#include "variant.inc"

#if defined(__clang__)
namespace stxlib::fft::detail::autovec128 {

namespace {
#include "lanes_autovec.inc"
} // namespace

#include "classic.inc"

} // namespace stxlib::fft::detail::autovec128
#endif
#endif
