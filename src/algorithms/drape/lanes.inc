// stxlib::drape's lane vocabulary for one SIMD tier: ScalarLanes (one float) always, and Lanes,
// the tier's group (scalar: one; vector128: NEON float32x4_t, SSE2 __m128 or wasm v128_t;
// avx2_fma: __m256). add, sub and mul are correctly rounded IEEE binary32 in every tier; upper
// is std::max's compare-select (upper(a, b) = a < b ? b : a), and flush replaces a subnormal by
// zero of its sign on the bits (src/core/subnormal.hpp), so the tiers agree bit for bit on
// finite operands, signed zeros included. Included only by variant.inc, inside the tier's
// namespace and target attribute.

struct ScalarLanes final {
    using Value = float;
    static constexpr std::size_t width = 1U;
    static STXLIB_DRAPE_INLINE Value load(const float* p) noexcept { return *p; }
    static STXLIB_DRAPE_INLINE void store(float* p, Value a) noexcept { *p = a; }
    static STXLIB_DRAPE_INLINE Value set(float x) noexcept { return x; }
    static STXLIB_DRAPE_INLINE Value add(Value a, Value b) noexcept { return a + b; }
    static STXLIB_DRAPE_INLINE Value sub(Value a, Value b) noexcept { return a - b; }
    static STXLIB_DRAPE_INLINE Value mul(Value a, Value b) noexcept { return a * b; }
    static STXLIB_DRAPE_INLINE Value upper(Value a, Value b) noexcept { return a < b ? b : a; }
    static STXLIB_DRAPE_INLINE Value flush(Value a) noexcept { return stxlib::detail::flush_subnormal(a); }
};

#if STXLIB_DRAPE_LEVEL == 0
using Lanes = ScalarLanes;
#elif STXLIB_DRAPE_LEVEL == 1 && defined(STXLIB_DRAPE_NEON)
struct Lanes final {
    using Value = float32x4_t;
    static constexpr std::size_t width = 4U;
    static STXLIB_DRAPE_INLINE Value load(const float* p) noexcept { return vld1q_f32(p); }
    static STXLIB_DRAPE_INLINE void store(float* p, Value a) noexcept { vst1q_f32(p, a); }
    static STXLIB_DRAPE_INLINE Value set(float x) noexcept { return vdupq_n_f32(x); }
    static STXLIB_DRAPE_INLINE Value add(Value a, Value b) noexcept { return vaddq_f32(a, b); }
    static STXLIB_DRAPE_INLINE Value sub(Value a, Value b) noexcept { return vsubq_f32(a, b); }
    static STXLIB_DRAPE_INLINE Value mul(Value a, Value b) noexcept { return vmulq_f32(a, b); }
    static STXLIB_DRAPE_INLINE Value upper(Value a, Value b) noexcept { return vbslq_f32(vcltq_f32(a, b), b, a); }
    static STXLIB_DRAPE_INLINE Value flush(Value a) noexcept {
        const uint32x4_t bits = vreinterpretq_u32_f32(a);
        const uint32x4_t exponent = vandq_u32(bits, vdupq_n_u32(0x7f800000U));
        const uint32x4_t subnormal = vceqq_u32(exponent, vdupq_n_u32(0U));
        const uint32x4_t sign = vandq_u32(bits, vdupq_n_u32(0x80000000U));
        return vreinterpretq_f32_u32(vbslq_u32(subnormal, sign, bits));
    }
};
#elif STXLIB_DRAPE_LEVEL == 1 && defined(STXLIB_DRAPE_WASM)
struct Lanes final {
    using Value = v128_t;
    static constexpr std::size_t width = 4U;
    static STXLIB_DRAPE_INLINE Value load(const float* p) noexcept { return wasm_v128_load(p); }
    static STXLIB_DRAPE_INLINE void store(float* p, Value a) noexcept { wasm_v128_store(p, a); }
    static STXLIB_DRAPE_INLINE Value set(float x) noexcept { return wasm_f32x4_splat(x); }
    static STXLIB_DRAPE_INLINE Value add(Value a, Value b) noexcept { return wasm_f32x4_add(a, b); }
    static STXLIB_DRAPE_INLINE Value sub(Value a, Value b) noexcept { return wasm_f32x4_sub(a, b); }
    static STXLIB_DRAPE_INLINE Value mul(Value a, Value b) noexcept { return wasm_f32x4_mul(a, b); }
    // bitselect(x, y, m) takes x's bits where m is set: the same as NEON's vbslq.
    static STXLIB_DRAPE_INLINE Value upper(Value a, Value b) noexcept { return wasm_v128_bitselect(b, a, wasm_f32x4_lt(a, b)); }
    static STXLIB_DRAPE_INLINE Value flush(Value a) noexcept {
        const v128_t exponent = wasm_v128_and(a, wasm_i32x4_splat(0x7f800000));
        const v128_t subnormal = wasm_i32x4_eq(exponent, wasm_i32x4_splat(0));
        const v128_t sign = wasm_v128_and(a, wasm_i32x4_splat(static_cast<std::int32_t>(0x80000000U)));
        return wasm_v128_bitselect(sign, a, subnormal);
    }
};
#elif STXLIB_DRAPE_LEVEL == 1 && defined(STXLIB_DRAPE_X86)
struct Lanes final {
    using Value = __m128;
    static constexpr std::size_t width = 4U;
    static STXLIB_DRAPE_INLINE Value load(const float* p) noexcept { return _mm_loadu_ps(p); }
    static STXLIB_DRAPE_INLINE void store(float* p, Value a) noexcept { _mm_storeu_ps(p, a); }
    static STXLIB_DRAPE_INLINE Value set(float x) noexcept { return _mm_set1_ps(x); }
    static STXLIB_DRAPE_INLINE Value add(Value a, Value b) noexcept { return _mm_add_ps(a, b); }
    static STXLIB_DRAPE_INLINE Value sub(Value a, Value b) noexcept { return _mm_sub_ps(a, b); }
    static STXLIB_DRAPE_INLINE Value mul(Value a, Value b) noexcept { return _mm_mul_ps(a, b); }
    static STXLIB_DRAPE_INLINE Value upper(Value a, Value b) noexcept {
        const __m128 less = _mm_cmplt_ps(a, b);
        return _mm_or_ps(_mm_and_ps(less, b), _mm_andnot_ps(less, a));
    }
    static STXLIB_DRAPE_INLINE Value flush(Value a) noexcept {
        const __m128i bits = _mm_castps_si128(a);
        const __m128i exponent = _mm_and_si128(bits, _mm_set1_epi32(0x7f800000));
        const __m128i subnormal = _mm_cmpeq_epi32(exponent, _mm_setzero_si128());
        const __m128i sign = _mm_and_si128(bits, _mm_set1_epi32(static_cast<std::int32_t>(0x80000000U)));
        return _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(subnormal, sign), _mm_andnot_si128(subnormal, bits)));
    }
};
#elif STXLIB_DRAPE_LEVEL == 2
struct Lanes final {
    using Value = __m256;
    static constexpr std::size_t width = 8U;
    static STXLIB_DRAPE_INLINE Value load(const float* p) noexcept { return _mm256_loadu_ps(p); }
    static STXLIB_DRAPE_INLINE void store(float* p, Value a) noexcept { _mm256_storeu_ps(p, a); }
    static STXLIB_DRAPE_INLINE Value set(float x) noexcept { return _mm256_set1_ps(x); }
    static STXLIB_DRAPE_INLINE Value add(Value a, Value b) noexcept { return _mm256_add_ps(a, b); }
    static STXLIB_DRAPE_INLINE Value sub(Value a, Value b) noexcept { return _mm256_sub_ps(a, b); }
    static STXLIB_DRAPE_INLINE Value mul(Value a, Value b) noexcept { return _mm256_mul_ps(a, b); }
    // blendv takes its second operand where the mask is set.
    static STXLIB_DRAPE_INLINE Value upper(Value a, Value b) noexcept { return _mm256_blendv_ps(a, b, _mm256_cmp_ps(a, b, _CMP_LT_OQ)); }
    static STXLIB_DRAPE_INLINE Value flush(Value a) noexcept {
        const __m256i bits = _mm256_castps_si256(a);
        const __m256i exponent = _mm256_and_si256(bits, _mm256_set1_epi32(0x7f800000));
        const __m256i subnormal = _mm256_cmpeq_epi32(exponent, _mm256_setzero_si256());
        const __m256i sign = _mm256_and_si256(bits, _mm256_set1_epi32(static_cast<std::int32_t>(0x80000000U)));
        return _mm256_castsi256_ps(_mm256_blendv_epi8(bits, sign, subnormal));
    }
};
#endif
