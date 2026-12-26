// The resampler's portable tiers, all compiled from code with no intrinsic
// (resampler_kernels.hpp): the scalar tier, plain lanes on every target and
// the reference every other tier matches bit for bit; and the
// autovectorized forms of the vector128 and avx2_fma tiers, whose lanes are
// Clang vectors the compiler lowers to the target's own
// (resampler_lanes_autovec.inc). Also resampler_kernels_for(), which picks
// a table.
//
// The autovectorized avx2_fma tier is compiled for that target through the
// attribute pushed around it, as resampler_kernels_avx2.cpp is: no header
// is inside it, and nothing after it depends on the target.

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

#if defined(__clang__) &&                                                                                              \
    (defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || defined(__wasm_simd128__))

namespace stxlib::audio::detail::resampler_autovec128 {

constexpr simd::Level tier_level = simd::Level::vector128;

namespace {
#include "audio/resampler_lanes_autovec.inc"
using Wide = Narrow;
} // namespace

#include "audio/resampler_kernels.inc"

} // namespace stxlib::audio::detail::resampler_autovec128

#endif

#if defined(__clang__) && (defined(__x86_64__) || defined(_M_X64))

#pragma clang attribute push(__attribute__((target("avx2"))), apply_to = function)

namespace stxlib::audio::detail::resampler_autovec_avx2 {

constexpr simd::Level tier_level = simd::Level::avx2_fma;

namespace {
#include "audio/resampler_lanes_autovec.inc"
using Wide = Lanes<8>;
} // namespace

#include "audio/resampler_kernels.inc"

} // namespace stxlib::audio::detail::resampler_autovec_avx2

#pragma clang attribute pop

#endif

namespace stxlib::audio::detail {

namespace {

// The forms this build compiles, as resampler_kernels.hpp lists them.
simd::Offer resampler_offer() noexcept {
    simd::Offer offer{};
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || defined(__wasm_simd128__)
    offer.intrinsics128 = true;
#if defined(__clang__)
    offer.autovectorized128 = true;
#endif
#endif
#if defined(__x86_64__) || defined(_M_X64)
    offer.intrinsics_avx2_fma = true;
#if defined(__clang__)
    offer.autovectorized_avx2_fma = true;
#endif
#endif
    return offer;
}

} // namespace

const ResamplerKernels& resampler_kernels_for(const simd::Level level, const simd::Path path) noexcept {
    const simd::Variant variant = simd::variant_for(level, path, resampler_offer());
#if defined(__x86_64__) || defined(_M_X64)
    if (variant == simd::Variant::intrinsics_avx2_fma) return resampler_avx2::kernels;
#endif
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || defined(__wasm_simd128__)
    if (variant == simd::Variant::intrinsics128) return resampler_v128::kernels;
#endif
#if defined(__clang__) &&                                                                                              \
    (defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || defined(__wasm_simd128__))
    if (variant == simd::Variant::autovectorized128) return resampler_autovec128::kernels;
#endif
#if defined(__clang__) && (defined(__x86_64__) || defined(_M_X64))
    if (variant == simd::Variant::autovectorized_avx2_fma) return resampler_autovec_avx2::kernels;
#endif
    return resampler_scalar::kernels;
}

const ResamplerKernels& resampler_kernels_for(const simd::Level level) noexcept {
    const ResamplerKernels& kernels = resampler_kernels_for(level, simd::selected_path());
    return kernels;
}

} // namespace stxlib::audio::detail
