// The resampler kernels' NEON lane policy (resampler_kernels.inc): one
// 128-bit vector of four lanes. Included by resampler_kernels_v128.cpp on
// arm64, inside its tier's namespace.

struct Narrow final {
    struct V final {
        float32x4_t lanes;
    };
    static constexpr i32 lanes = 4;
    static V load_local(const float* const p) noexcept { return V{vld1q_f32(p)}; }
    static V load(const float* const p) noexcept {
        lane_touch(p, 4, false);
        return V{vld1q_f32(p)};
    }
    static void store(float* const p, const V a) noexcept {
        lane_touch(p, 4, true);
        vst1q_f32(p, a.lanes);
    }
    static V zero() noexcept { return V{vdupq_n_f32(0.0F)}; }
    static V splat(const float x) noexcept { return V{vdupq_n_f32(x)}; }
    static V add(const V a, const V b) noexcept { return V{vaddq_f32(a.lanes, b.lanes)}; }
    static V multiply(const V a, const V b) noexcept { return V{vmulq_f32(a.lanes, b.lanes)}; }
    static void store_zip1(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 8, true);
        vst1q_f32(p, vzip1q_f32(a.lanes, b.lanes));
        vst1q_f32(p + 4, vzip2q_f32(a.lanes, b.lanes));
    }
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 8, true);
        const float64x2_t a2 = vreinterpretq_f64_f32(a.lanes);
        const float64x2_t b2 = vreinterpretq_f64_f32(b.lanes);
        vst1q_f32(p, vreinterpretq_f32_f64(vzip1q_f64(a2, b2)));
        vst1q_f32(p + 4, vreinterpretq_f32_f64(vzip2q_f64(a2, b2)));
    }
    static void load_unzip1(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 8, false);
        const float32x4_t x = vld1q_f32(p);
        const float32x4_t y = vld1q_f32(p + 4);
        even.lanes = vuzp1q_f32(x, y);
        odd.lanes = vuzp2q_f32(x, y);
    }
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 8, false);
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
