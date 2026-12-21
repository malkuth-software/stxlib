// The resampler kernels' AVX2 lane policy (resampler_kernels.inc): one
// 256-bit vector of eight lanes, the avx2_fma tier's Wide policy (its
// Narrow is resampler_lanes_sse2.inc's). Included by
// resampler_kernels_avx2.cpp inside its tier's namespace and its target
// attribute.

struct Wide final {
    struct V final {
        __m256 lanes;
    };
    static constexpr i32 lanes = 8;
    static V load(const float* const p) noexcept {
        lane_touch(p, 8, false);
        return V{_mm256_loadu_ps(p)};
    }
    static void store(float* const p, const V a) noexcept {
        lane_touch(p, 8, true);
        _mm256_storeu_ps(p, a.lanes);
    }
    static V zero() noexcept { return V{_mm256_setzero_ps()}; }
    static V splat(const float x) noexcept { return V{_mm256_set1_ps(x)}; }
    static V add(const V a, const V b) noexcept { return V{_mm256_add_ps(a.lanes, b.lanes)}; }
    static V multiply(const V a, const V b) noexcept { return V{_mm256_mul_ps(a.lanes, b.lanes)}; }
    // a0 b0 .. a7 b7 (16 floats).
    static void store_zip1(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 16, true);
        const __m256 low = _mm256_unpacklo_ps(a.lanes, b.lanes);  // a0 b0 a1 b1 | a4 b4 a5 b5
        const __m256 high = _mm256_unpackhi_ps(a.lanes, b.lanes); // a2 b2 a3 b3 | a6 b6 a7 b7
        _mm256_storeu_ps(p, _mm256_permute2f128_ps(low, high, 0x20));
        _mm256_storeu_ps(p + 8, _mm256_permute2f128_ps(low, high, 0x31));
    }
    // Frame pairs: A0 B0 A1 B1 A2 B2 A3 B3, each two floats.
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 16, true);
        const __m256d a2 = _mm256_castps_pd(a.lanes);
        const __m256d b2 = _mm256_castps_pd(b.lanes);
        const __m256d low = _mm256_unpacklo_pd(a2, b2);  // A0 B0 | A2 B2
        const __m256d high = _mm256_unpackhi_pd(a2, b2); // A1 B1 | A3 B3
        _mm256_storeu_ps(p, _mm256_castpd_ps(_mm256_permute2f128_pd(low, high, 0x20)));
        _mm256_storeu_ps(p + 8, _mm256_castpd_ps(_mm256_permute2f128_pd(low, high, 0x31)));
    }
    static void load_unzip1(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 16, false);
        const __m256 x = _mm256_loadu_ps(p);
        const __m256 y = _mm256_loadu_ps(p + 8);
        // Per half: x0 x2 y0 y2 | x4 x6 y4 y6; then the 64-bit quarters in order 0 2 1 3.
        const __m256d e = _mm256_castps_pd(_mm256_shuffle_ps(x, y, 0x88));
        const __m256d o = _mm256_castps_pd(_mm256_shuffle_ps(x, y, 0xDD));
        even.lanes = _mm256_castpd_ps(_mm256_permute4x64_pd(e, 0xD8));
        odd.lanes = _mm256_castpd_ps(_mm256_permute4x64_pd(o, 0xD8));
    }
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 16, false);
        const __m256d x = _mm256_castps_pd(_mm256_loadu_ps(p));
        const __m256d y = _mm256_castps_pd(_mm256_loadu_ps(p + 8));
        // X0 Y0 | X2 Y2 and X1 Y1 | X3 Y3, then quarters 0 2 1 3.
        even.lanes = _mm256_castpd_ps(_mm256_permute4x64_pd(_mm256_unpacklo_pd(x, y), 0xD8));
        odd.lanes = _mm256_castpd_ps(_mm256_permute4x64_pd(_mm256_unpackhi_pd(x, y), 0xD8));
    }
    static V floored(const V a, const u32 floor_bits) noexcept {
        const __m256i bits = _mm256_castps_si256(a.lanes);
        const __m256i mask = _mm256_set1_epi32(static_cast<i32>(magnitude_mask));
        const __m256i small =
            _mm256_cmpgt_epi32(_mm256_set1_epi32(static_cast<i32>(floor_bits)), _mm256_and_si256(bits, mask));
        return V{_mm256_castsi256_ps(_mm256_andnot_si256(_mm256_and_si256(small, mask), bits))};
    }
};
