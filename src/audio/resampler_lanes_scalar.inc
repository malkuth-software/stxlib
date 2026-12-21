// The resampler kernels' scalar lane policy (resampler_kernels.inc): four
// plain lanes, the reference. Included by resampler_kernels_scalar.cpp
// inside its tier's namespace.

// Four plain lanes, one operation per lane: the reference.
struct Narrow final {
    struct V final {
        float lane[4];
    };
    static constexpr i32 lanes = 4;
    static V load_local(const float* const p) noexcept { return V{{p[0], p[1], p[2], p[3]}}; }
    static V load(const float* const p) noexcept {
        lane_touch(p, 4, false);
        return load_local(p);
    }
    static void store(float* const p, const V a) noexcept {
        lane_touch(p, 4, true);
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
        lane_touch(p, 8, true);
        for (i32 l = 0; l < 4; ++l) {
            p[2 * l] = a.lane[l];
            p[2 * l + 1] = b.lane[l];
        }
    }
    // a0 a1 b0 b1 a2 a3 b2 b3 (two channels: frame pairs alternate).
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 8, true);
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
        lane_touch(p, 8, false);
        for (i32 l = 0; l < 4; ++l) {
            even.lane[l] = p[2 * l];
            odd.lane[l] = p[2 * l + 1];
        }
    }
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 8, false);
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
