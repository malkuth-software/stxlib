// The resampler kernels' SSE2 lane policy (resampler_kernels.inc): one
// 128-bit vector of four lanes, the Narrow policy of both x86-64 tiers.
// Included by resampler_kernels_v128.cpp and resampler_kernels_avx2.cpp on
// x86-64, inside the tier's namespace.

struct Narrow final {
    struct V final {
        __m128 lanes;
    };
    static constexpr i32 lanes = 4;
    static V load_local(const float* const p) noexcept { return V{_mm_loadu_ps(p)}; }
    static V load(const float* const p) noexcept {
        lane_touch(p, 4, false);
        return V{_mm_loadu_ps(p)};
    }
    static void store(float* const p, const V a) noexcept {
        lane_touch(p, 4, true);
        _mm_storeu_ps(p, a.lanes);
    }
    static V zero() noexcept { return V{_mm_setzero_ps()}; }
    static V splat(const float x) noexcept { return V{_mm_set1_ps(x)}; }
    static V add(const V a, const V b) noexcept { return V{_mm_add_ps(a.lanes, b.lanes)}; }
    static V multiply(const V a, const V b) noexcept { return V{_mm_mul_ps(a.lanes, b.lanes)}; }
    static void store_zip1(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 8, true);
        _mm_storeu_ps(p, _mm_unpacklo_ps(a.lanes, b.lanes));
        _mm_storeu_ps(p + 4, _mm_unpackhi_ps(a.lanes, b.lanes));
    }
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 8, true);
        _mm_storeu_ps(p, _mm_movelh_ps(a.lanes, b.lanes));
        _mm_storeu_ps(p + 4, _mm_movehl_ps(b.lanes, a.lanes));
    }
    static void load_unzip1(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 8, false);
        const __m128 x = _mm_loadu_ps(p);
        const __m128 y = _mm_loadu_ps(p + 4);
        even.lanes = _mm_shuffle_ps(x, y, 0x88);
        odd.lanes = _mm_shuffle_ps(x, y, 0xDD);
    }
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 8, false);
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
