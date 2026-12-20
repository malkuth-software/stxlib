// One SIMD tier of the resampler's kernels (resampler_kernels.hpp).
// resampler_kernels_scalar.cpp, _v128.cpp and _avx2.cpp each define
// STXLIB_AUDIO_LEVEL (0 scalar, 1 SSE2 or NEON, 2 AVX2) and
// STXLIB_AUDIO_VARIANT (the namespace), then include this file, which
// compiles the kernels for that tier and defines its table.
//
// The avx2 tier's code is compiled for that target through an attribute
// pushed after the last #include and popped at the end (stx_fft's
// variant.inc does the same): no header is inside it, so no out-of-line
// copy of shared inline code can carry AVX instructions into a lower tier.
//
// Each tier has two lane policies: Wide (the tier's widest vector) and
// Narrow (four lanes). The kernels run groups of Wide vectors and finish
// with Narrow ones, so a count that is a multiple of four frames always
// ends exactly. At the scalar and vector128 tiers the two are the same.
//
// Floating point: no fused multiply-add appears here; the multiply and
// the add are separate operations in the order the reference states, and
// the build has contraction off. The only other operations are bit
// operations (the quiet floor) and shuffles, which are exact.

#if !defined(STXLIB_AUDIO_LEVEL) || !defined(STXLIB_AUDIO_VARIANT)
#error "resampler_kernels.inc needs STXLIB_AUDIO_LEVEL and STXLIB_AUDIO_VARIANT"
#endif

#include "audio/resampler_kernels.hpp"

#include "stxlib/types.hpp"

#if STXLIB_AUDIO_LEVEL >= 1
#if defined(__x86_64__) || defined(_M_X64)
#define STXLIB_AUDIO_X86 1
#include <emmintrin.h>
#if STXLIB_AUDIO_LEVEL >= 2
#include <immintrin.h>
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#define STXLIB_AUDIO_NEON 1
#include <arm_neon.h>
#else
#error "STXLIB_AUDIO_LEVEL >= 1 needs x86-64 or arm64"
#endif
#endif

#if STXLIB_AUDIO_LEVEL >= 2 && defined(__clang__)
#define STXLIB_AUDIO_TARGET_PUSH \
    _Pragma("clang attribute push(__attribute__((target(\"avx2\"))), apply_to = function)")
#define STXLIB_AUDIO_TARGET_POP _Pragma("clang attribute pop")
#else
#define STXLIB_AUDIO_TARGET_PUSH
#define STXLIB_AUDIO_TARGET_POP
#endif

#if defined(STXLIB_AUDIO_LANE_CHECK)
#define STXLIB_AUDIO_ACCESS(address, floats, is_store) \
    ::stxlib::audio::detail::lane_access((address), static_cast<usize>(floats), (is_store))
#else
#define STXLIB_AUDIO_ACCESS(address, floats, is_store) static_cast<void>(0)
#endif

STXLIB_AUDIO_TARGET_PUSH

namespace stxlib::audio::detail::STXLIB_AUDIO_VARIANT {

namespace {

constexpr u32 magnitude_mask = 0x7FFFFFFFU;

// ---- lane policies ----

#if STXLIB_AUDIO_LEVEL == 0

// Four plain lanes, one operation per lane: the reference.
struct Narrow final {
    struct V final {
        float lane[4];
    };
    static constexpr i32 lanes = 4;
    static V load_local(const float* const p) noexcept { return V{{p[0], p[1], p[2], p[3]}}; }
    static V load(const float* const p) noexcept {
        STXLIB_AUDIO_ACCESS(p, 4, false);
        return load_local(p);
    }
    static void store(float* const p, const V a) noexcept {
        STXLIB_AUDIO_ACCESS(p, 4, true);
        for (i32 l = 0; l < 4; ++l) p[l] = a.lane[l];
    }
    static V zero() noexcept { return V{{0.0F, 0.0F, 0.0F, 0.0F}}; }
    static V splat(const float x) noexcept { return V{{x, x, x, x}}; }
    static V add(const V a, const V b) noexcept {
        V result{};
        for (i32 l = 0; l < 4; ++l) result.lane[l] = a.lane[l] + b.lane[l];
        return result;
    }
    static V multiply(const V a, const V b) noexcept {
        V result{};
        for (i32 l = 0; l < 4; ++l) result.lane[l] = a.lane[l] * b.lane[l];
        return result;
    }
    // a0 b0 a1 b1 a2 b2 a3 b3 (one channel: frames alternate).
    static void store_zip1(float* const p, const V a, const V b) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, true);
        for (i32 l = 0; l < 4; ++l) {
            p[2 * l] = a.lane[l];
            p[2 * l + 1] = b.lane[l];
        }
    }
    // a0 a1 b0 b1 a2 a3 b2 b3 (two channels: frame pairs alternate).
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, true);
        p[0] = a.lane[0];
        p[1] = a.lane[1];
        p[2] = b.lane[0];
        p[3] = b.lane[1];
        p[4] = a.lane[2];
        p[5] = a.lane[3];
        p[6] = b.lane[2];
        p[7] = b.lane[3];
    }
    static void load_unzip1(const float* const p, V& even, V& odd) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, false);
        for (i32 l = 0; l < 4; ++l) {
            even.lane[l] = p[2 * l];
            odd.lane[l] = p[2 * l + 1];
        }
    }
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, false);
        even = V{{p[0], p[1], p[4], p[5]}};
        odd = V{{p[2], p[3], p[6], p[7]}};
    }
    static V duplicate_low(const V a) noexcept { return V{{a.lane[0], a.lane[0], a.lane[1], a.lane[1]}}; }
    static V duplicate_high(const V a) noexcept { return V{{a.lane[2], a.lane[2], a.lane[3], a.lane[3]}}; }
    static V floored(const V a, const u32 floor_bits) noexcept {
        V result{};
        for (i32 l = 0; l < 4; ++l) {
            u32 bits = __builtin_bit_cast(u32, a.lane[l]);
            if ((bits & magnitude_mask) < floor_bits) bits &= ~magnitude_mask;
            result.lane[l] = __builtin_bit_cast(float, bits);
        }
        return result;
    }
};
using Wide = Narrow;

#elif defined(STXLIB_AUDIO_NEON)

struct Narrow final {
    struct V final {
        float32x4_t lanes;
    };
    static constexpr i32 lanes = 4;
    static V load_local(const float* const p) noexcept { return V{vld1q_f32(p)}; }
    static V load(const float* const p) noexcept {
        STXLIB_AUDIO_ACCESS(p, 4, false);
        return V{vld1q_f32(p)};
    }
    static void store(float* const p, const V a) noexcept {
        STXLIB_AUDIO_ACCESS(p, 4, true);
        vst1q_f32(p, a.lanes);
    }
    static V zero() noexcept { return V{vdupq_n_f32(0.0F)}; }
    static V splat(const float x) noexcept { return V{vdupq_n_f32(x)}; }
    static V add(const V a, const V b) noexcept { return V{vaddq_f32(a.lanes, b.lanes)}; }
    static V multiply(const V a, const V b) noexcept { return V{vmulq_f32(a.lanes, b.lanes)}; }
    static void store_zip1(float* const p, const V a, const V b) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, true);
        vst1q_f32(p, vzip1q_f32(a.lanes, b.lanes));
        vst1q_f32(p + 4, vzip2q_f32(a.lanes, b.lanes));
    }
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, true);
        const float64x2_t a2 = vreinterpretq_f64_f32(a.lanes);
        const float64x2_t b2 = vreinterpretq_f64_f32(b.lanes);
        vst1q_f32(p, vreinterpretq_f32_f64(vzip1q_f64(a2, b2)));
        vst1q_f32(p + 4, vreinterpretq_f32_f64(vzip2q_f64(a2, b2)));
    }
    static void load_unzip1(const float* const p, V& even, V& odd) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, false);
        const float32x4_t x = vld1q_f32(p);
        const float32x4_t y = vld1q_f32(p + 4);
        even.lanes = vuzp1q_f32(x, y);
        odd.lanes = vuzp2q_f32(x, y);
    }
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, false);
        const float64x2_t x = vreinterpretq_f64_f32(vld1q_f32(p));
        const float64x2_t y = vreinterpretq_f64_f32(vld1q_f32(p + 4));
        even.lanes = vreinterpretq_f32_f64(vuzp1q_f64(x, y));
        odd.lanes = vreinterpretq_f32_f64(vuzp2q_f64(x, y));
    }
    static V duplicate_low(const V a) noexcept { return V{vzip1q_f32(a.lanes, a.lanes)}; }
    static V duplicate_high(const V a) noexcept { return V{vzip2q_f32(a.lanes, a.lanes)}; }
    static V floored(const V a, const u32 floor_bits) noexcept {
        const uint32x4_t bits = vreinterpretq_u32_f32(a.lanes);
        const uint32x4_t mask = vdupq_n_u32(magnitude_mask);
        const uint32x4_t small = vcltq_u32(vandq_u32(bits, mask), vdupq_n_u32(floor_bits));
        return V{vreinterpretq_f32_u32(vbicq_u32(bits, vandq_u32(small, mask)))};
    }
};
using Wide = Narrow;

#elif defined(STXLIB_AUDIO_X86)

struct Narrow final {
    struct V final {
        __m128 lanes;
    };
    static constexpr i32 lanes = 4;
    static V load_local(const float* const p) noexcept { return V{_mm_loadu_ps(p)}; }
    static V load(const float* const p) noexcept {
        STXLIB_AUDIO_ACCESS(p, 4, false);
        return V{_mm_loadu_ps(p)};
    }
    static void store(float* const p, const V a) noexcept {
        STXLIB_AUDIO_ACCESS(p, 4, true);
        _mm_storeu_ps(p, a.lanes);
    }
    static V zero() noexcept { return V{_mm_setzero_ps()}; }
    static V splat(const float x) noexcept { return V{_mm_set1_ps(x)}; }
    static V add(const V a, const V b) noexcept { return V{_mm_add_ps(a.lanes, b.lanes)}; }
    static V multiply(const V a, const V b) noexcept { return V{_mm_mul_ps(a.lanes, b.lanes)}; }
    static void store_zip1(float* const p, const V a, const V b) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, true);
        _mm_storeu_ps(p, _mm_unpacklo_ps(a.lanes, b.lanes));
        _mm_storeu_ps(p + 4, _mm_unpackhi_ps(a.lanes, b.lanes));
    }
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, true);
        _mm_storeu_ps(p, _mm_movelh_ps(a.lanes, b.lanes));
        _mm_storeu_ps(p + 4, _mm_movehl_ps(b.lanes, a.lanes));
    }
    static void load_unzip1(const float* const p, V& even, V& odd) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, false);
        const __m128 x = _mm_loadu_ps(p);
        const __m128 y = _mm_loadu_ps(p + 4);
        even.lanes = _mm_shuffle_ps(x, y, 0x88);
        odd.lanes = _mm_shuffle_ps(x, y, 0xDD);
    }
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, false);
        const __m128 x = _mm_loadu_ps(p);
        const __m128 y = _mm_loadu_ps(p + 4);
        even.lanes = _mm_movelh_ps(x, y);
        odd.lanes = _mm_movehl_ps(y, x);
    }
    static V duplicate_low(const V a) noexcept { return V{_mm_unpacklo_ps(a.lanes, a.lanes)}; }
    static V duplicate_high(const V a) noexcept { return V{_mm_unpackhi_ps(a.lanes, a.lanes)}; }
    static V floored(const V a, const u32 floor_bits) noexcept {
        const __m128i bits = _mm_castps_si128(a.lanes);
        const __m128i mask = _mm_set1_epi32(static_cast<int>(magnitude_mask));
        // Both sides are below 2^31, so the signed compare is the unsigned one.
        const __m128i small = _mm_cmplt_epi32(_mm_and_si128(bits, mask), _mm_set1_epi32(static_cast<int>(floor_bits)));
        return V{_mm_castsi128_ps(_mm_andnot_si128(_mm_and_si128(small, mask), bits))};
    }
};

#if STXLIB_AUDIO_LEVEL >= 2
struct Wide final {
    struct V final {
        __m256 lanes;
    };
    static constexpr i32 lanes = 8;
    static V load(const float* const p) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, false);
        return V{_mm256_loadu_ps(p)};
    }
    static void store(float* const p, const V a) noexcept {
        STXLIB_AUDIO_ACCESS(p, 8, true);
        _mm256_storeu_ps(p, a.lanes);
    }
    static V zero() noexcept { return V{_mm256_setzero_ps()}; }
    static V splat(const float x) noexcept { return V{_mm256_set1_ps(x)}; }
    static V add(const V a, const V b) noexcept { return V{_mm256_add_ps(a.lanes, b.lanes)}; }
    static V multiply(const V a, const V b) noexcept { return V{_mm256_mul_ps(a.lanes, b.lanes)}; }
    // a0 b0 .. a7 b7 (16 floats).
    static void store_zip1(float* const p, const V a, const V b) noexcept {
        STXLIB_AUDIO_ACCESS(p, 16, true);
        const __m256 low = _mm256_unpacklo_ps(a.lanes, b.lanes);  // a0 b0 a1 b1 | a4 b4 a5 b5
        const __m256 high = _mm256_unpackhi_ps(a.lanes, b.lanes); // a2 b2 a3 b3 | a6 b6 a7 b7
        _mm256_storeu_ps(p, _mm256_permute2f128_ps(low, high, 0x20));
        _mm256_storeu_ps(p + 8, _mm256_permute2f128_ps(low, high, 0x31));
    }
    // Frame pairs: A0 B0 A1 B1 A2 B2 A3 B3, each two floats.
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        STXLIB_AUDIO_ACCESS(p, 16, true);
        const __m256d a2 = _mm256_castps_pd(a.lanes);
        const __m256d b2 = _mm256_castps_pd(b.lanes);
        const __m256d low = _mm256_unpacklo_pd(a2, b2);  // A0 B0 | A2 B2
        const __m256d high = _mm256_unpackhi_pd(a2, b2); // A1 B1 | A3 B3
        _mm256_storeu_ps(p, _mm256_castpd_ps(_mm256_permute2f128_pd(low, high, 0x20)));
        _mm256_storeu_ps(p + 8, _mm256_castpd_ps(_mm256_permute2f128_pd(low, high, 0x31)));
    }
    static void load_unzip1(const float* const p, V& even, V& odd) noexcept {
        STXLIB_AUDIO_ACCESS(p, 16, false);
        const __m256 x = _mm256_loadu_ps(p);
        const __m256 y = _mm256_loadu_ps(p + 8);
        // Per half: x0 x2 y0 y2 | x4 x6 y4 y6; then the 64-bit quarters in order 0 2 1 3.
        const __m256d e = _mm256_castps_pd(_mm256_shuffle_ps(x, y, 0x88));
        const __m256d o = _mm256_castps_pd(_mm256_shuffle_ps(x, y, 0xDD));
        even.lanes = _mm256_castpd_ps(_mm256_permute4x64_pd(e, 0xD8));
        odd.lanes = _mm256_castpd_ps(_mm256_permute4x64_pd(o, 0xD8));
    }
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        STXLIB_AUDIO_ACCESS(p, 16, false);
        const __m256d x = _mm256_castps_pd(_mm256_loadu_ps(p));
        const __m256d y = _mm256_castps_pd(_mm256_loadu_ps(p + 8));
        // X0 Y0 | X2 Y2 and X1 Y1 | X3 Y3, then quarters 0 2 1 3.
        even.lanes = _mm256_castpd_ps(_mm256_permute4x64_pd(_mm256_unpacklo_pd(x, y), 0xD8));
        odd.lanes = _mm256_castpd_ps(_mm256_permute4x64_pd(_mm256_unpackhi_pd(x, y), 0xD8));
    }
    static V floored(const V a, const u32 floor_bits) noexcept {
        const __m256i bits = _mm256_castps_si256(a.lanes);
        const __m256i mask = _mm256_set1_epi32(static_cast<int>(magnitude_mask));
        const __m256i small =
            _mm256_cmpgt_epi32(_mm256_set1_epi32(static_cast<int>(floor_bits)), _mm256_and_si256(bits, mask));
        return V{_mm256_castsi256_ps(_mm256_andnot_si256(_mm256_and_si256(small, mask), bits))};
    }
};
#else
using Wide = Narrow;
#endif

#endif

// ---- the x2 stage ----

template <typename L, i32 S>
void store_pair(float* const p, const typename L::V even, const typename L::V odd) noexcept {
    if constexpr (S == 1) {
        L::store_zip1(p, even, odd);
    } else {
        L::store_zip2(p, even, odd);
    }
}

template <typename L, i32 S>
void load_pair(const float* const p, typename L::V& even, typename L::V& odd) noexcept {
    if constexpr (S == 1) {
        L::load_unzip1(p, even, odd);
    } else {
        L::load_unzip2(p, even, odd);
    }
}

// G vectors of input frames from x (the block's first frame) to their 2G
// vectors of output at u. Even phase: sum over q = 0 .. n of
// even[q] * (x[-q] + x[-(2n+1-q)]); odd phase: centre * x[-n], plus, when
// full, sum over q = 0 .. n-1 of odd[q] * (x[-q] + x[-(2n-q)]). Frame
// offsets; each vector holds lanes / S frames, so vector g starts g * lanes
// floats on.
template <typename L, i32 S, i32 G>
void up_block(const UpTaps& taps, const float* const x, float* const u) noexcept {
    using V = typename L::V;
    constexpr i32 lanes = L::lanes;
    const i32 n = taps.degree;
    const i32 far = 2 * n + 1;
    V even[G];
    V odd[G];
    for (i32 g = 0; g < G; ++g) even[g] = L::zero();
    for (i32 q = 0; q <= n; ++q) {
        const V k = L::splat(taps.even[q]);
        const float* const near_samples = x - S * q;
        const float* const far_samples = x - S * (far - q);
        for (i32 g = 0; g < G; ++g) {
            const V pair = L::add(L::load(near_samples + g * lanes), L::load(far_samples + g * lanes));
            even[g] = L::add(even[g], L::multiply(k, pair));
        }
    }
    const V centre = L::splat(taps.centre);
    for (i32 g = 0; g < G; ++g) odd[g] = L::multiply(centre, L::load(x - S * n + g * lanes));
    if (taps.full) {
        for (i32 q = 0; q < n; ++q) {
            const V k = L::splat(taps.odd[q]);
            const float* const near_samples = x - S * q;
            const float* const far_samples = x - S * (2 * n - q);
            for (i32 g = 0; g < G; ++g) {
                const V pair = L::add(L::load(near_samples + g * lanes), L::load(far_samples + g * lanes));
                odd[g] = L::add(odd[g], L::multiply(k, pair));
            }
        }
    }
    for (i32 g = 0; g < G; ++g) {
        store_pair<L, S>(u + 2 * g * lanes, L::floored(even[g], quiet_sample_bits),
                         L::floored(odd[g], quiet_sample_bits));
    }
}

template <i32 S>
void up_kernel(const UpTaps& taps, const float* const x, const i32 k, float* const u) noexcept {
    constexpr i32 wide_frames = Wide::lanes / S;
    constexpr i32 narrow_frames = Narrow::lanes / S;
    i32 j = 0;
    for (; j + 4 * wide_frames <= k; j += 4 * wide_frames) up_block<Wide, S, 4>(taps, x + S * j, u + 2 * S * j);
    for (; j + wide_frames <= k; j += wide_frames) up_block<Wide, S, 1>(taps, x + S * j, u + 2 * S * j);
    // k is a multiple of 4 frames, and narrow_frames (4 or 2) divides it.
    for (; j < k; j += narrow_frames) up_block<Narrow, S, 1>(taps, x + S * j, u + 2 * S * j);
}

// ---- the /2 stage ----

// G vectors of output frames at y from the input at v (input frame 2m for
// output frame m). U(q) is the pair loaded at input frame 2(m - q): its
// even lanes are v[2(m+l) - 2q], its odd lanes v[2(m+l) - 2q + 1]. The
// even phase pairs q with 2n+1-q (q = 0 .. n), the odd phase q with
// 2n+2-q (q = 1 .. n) and leaves q = n+1, the centre, alone: the far load
// of one turn holds the odd sample the next turn pairs.
template <typename L, i32 S, i32 G>
void decimate_block(const DecimatorTaps& taps, const float* const v, float* const y) noexcept {
    using V = typename L::V;
    constexpr i32 lanes = L::lanes;
    const i32 n = taps.degree;
    const i32 far = 2 * n + 1;
    V even[G];
    V odd[G];
    V carry[G];
    for (i32 g = 0; g < G; ++g) {
        even[g] = L::zero();
        odd[g] = L::zero();
        carry[g] = L::zero();
    }
    for (i32 q = 0; q <= n; ++q) {
        const V ke = L::splat(taps.even[q]);
        const float* const near_pairs = v - 2 * S * q;
        const float* const far_pairs = v - 2 * S * (far - q);
        for (i32 g = 0; g < G; ++g) {
            V near_even{};
            V near_odd{};
            V far_even{};
            V far_odd{};
            load_pair<L, S>(near_pairs + 2 * g * lanes, near_even, near_odd);
            load_pair<L, S>(far_pairs + 2 * g * lanes, far_even, far_odd);
            even[g] = L::add(even[g], L::multiply(ke, L::add(near_even, far_even)));
            if (taps.full && q != 0) {
                const V ko = L::splat(taps.odd[q]);
                odd[g] = L::add(odd[g], L::multiply(ko, L::add(near_odd, carry[g])));
            }
            carry[g] = far_odd;
        }
    }
    const V centre = L::splat(taps.centre);
    for (i32 g = 0; g < G; ++g) {
        odd[g] = L::add(odd[g], L::multiply(centre, carry[g]));
        L::store(y + g * lanes, L::floored(L::add(even[g], odd[g]), quiet_sample_bits));
    }
}

template <i32 S>
void decimate_kernel(const DecimatorTaps& taps, const float* const v, const i32 k, float* const y) noexcept {
    constexpr i32 wide_frames = Wide::lanes / S;
    constexpr i32 narrow_frames = Narrow::lanes / S;
    i32 m = 0;
    for (; m + 2 * wide_frames <= k; m += 2 * wide_frames) decimate_block<Wide, S, 2>(taps, v + 2 * S * m, y + S * m);
    for (; m + wide_frames <= k; m += wide_frames) decimate_block<Wide, S, 1>(taps, v + 2 * S * m, y + S * m);
    for (; m < k; m += narrow_frames) decimate_block<Narrow, S, 1>(taps, v + 2 * S * m, y + S * m);
}

// ---- the read ----

// The CONV* kernel s_t's weight r as a polynomial in t (Horner):
// c0 + t (c1 + t (c2 + t (c3 + t (c4 + t c5)))), each step c + p * t.
Narrow::V weight(const Narrow::V t, const float c0, const float c1, const float c2, const float c3, const float c4,
                 const float c5) noexcept {
    Narrow::V p = Narrow::splat(c5);
    p = Narrow::add(Narrow::splat(c4), Narrow::multiply(p, t));
    p = Narrow::add(Narrow::splat(c3), Narrow::multiply(p, t));
    p = Narrow::add(Narrow::splat(c2), Narrow::multiply(p, t));
    p = Narrow::add(Narrow::splat(c1), Narrow::multiply(p, t));
    const Narrow::V result = Narrow::add(Narrow::splat(c0), Narrow::multiply(p, t));
    return Narrow::floored(result, quiet_weight_bits);
}

// value(i + t) = sum over r = -2 .. 3 of s_t[r] u[i + r], for four
// positions, each channel read at its own float (frame * S + channel).
template <i32 S>
void read_kernel(const float* const u, const i32* const cell, const float* const fraction, float* const out) noexcept {
    using V = Narrow::V;
    const V t = Narrow::load_local(fraction);
    const V weights[6] = {
        weight(t, 0.0F, 1.0F / 12, -1.0F / 24, -3.0F / 8, 13.0F / 24, -5.0F / 24),
        weight(t, 0.0F, -2.0F / 3, 2.0F / 3, 13.0F / 8, -8.0F / 3, 25.0F / 24),
        weight(t, 1.0F, 0.0F, -5.0F / 4, -35.0F / 12, 21.0F / 4, -25.0F / 12),
        weight(t, 0.0F, 2.0F / 3, 2.0F / 3, 11.0F / 4, -31.0F / 6, 25.0F / 12),
        weight(t, 0.0F, -1.0F / 12, -1.0F / 24, -11.0F / 8, 61.0F / 24, -25.0F / 24),
        weight(t, 0.0F, 0.0F, 0.0F, 7.0F / 24, -1.0F / 2, 5.0F / 24),
    };
    if constexpr (S == 1) {
        V accumulator = Narrow::zero();
        for (i32 r = 0; r < 6; ++r) {
            float gathered[4];
            for (i32 l = 0; l < 4; ++l) {
                const float* const sample = u + (cell[l] + r - 2);
                STXLIB_AUDIO_ACCESS(sample, 1, false);
                gathered[l] = *sample;
            }
            accumulator = Narrow::add(accumulator, Narrow::multiply(weights[r], Narrow::load_local(gathered)));
        }
        Narrow::store(out, Narrow::floored(accumulator, quiet_sample_bits));
    } else {
        // Frames 0 and 1 (left, right, left, right), then frames 2 and 3.
        V first = Narrow::zero();
        V second = Narrow::zero();
        for (i32 r = 0; r < 6; ++r) {
            float gathered[8];
            for (i32 l = 0; l < 4; ++l) {
                const float* const frame = u + 2 * (cell[l] + r - 2);
                STXLIB_AUDIO_ACCESS(frame, 2, false);
                gathered[2 * l] = frame[0];
                gathered[2 * l + 1] = frame[1];
            }
            first = Narrow::add(first, Narrow::multiply(Narrow::duplicate_low(weights[r]), Narrow::load_local(gathered)));
            second = Narrow::add(second,
                                 Narrow::multiply(Narrow::duplicate_high(weights[r]), Narrow::load_local(gathered + 4)));
        }
        Narrow::store(out, Narrow::floored(first, quiet_sample_bits));
        Narrow::store(out + 4, Narrow::floored(second, quiet_sample_bits));
    }
}

// ---- the quiet floor on a run of floats ----

// Bit operations only, so every tier gives the same bits by any route;
// one loop serves them all (an input copy is short beside the filters).
void quiet_kernel(float* const values, const usize floats) noexcept {
    for (usize index = 0; index < floats; ++index) {
        u32 bits = __builtin_bit_cast(u32, values[index]);
        if ((bits & magnitude_mask) < quiet_sample_bits) bits &= ~magnitude_mask;
        values[index] = __builtin_bit_cast(float, bits);
    }
}

} // namespace

const ResamplerKernels kernels = {
    .up = {&up_kernel<1>, &up_kernel<2>},
    .decimate = {&decimate_kernel<1>, &decimate_kernel<2>},
    .read = {&read_kernel<1>, &read_kernel<2>},
    .quiet = &quiet_kernel,
#if STXLIB_AUDIO_LEVEL == 0
    .level = simd::Level::scalar,
#elif STXLIB_AUDIO_LEVEL == 1
    .level = simd::Level::vector128,
#else
    .level = simd::Level::avx2_fma,
#endif
};

} // namespace stxlib::audio::detail::STXLIB_AUDIO_VARIANT

STXLIB_AUDIO_TARGET_POP

#undef STXLIB_AUDIO_ACCESS
#undef STXLIB_AUDIO_TARGET_PUSH
#undef STXLIB_AUDIO_TARGET_POP
