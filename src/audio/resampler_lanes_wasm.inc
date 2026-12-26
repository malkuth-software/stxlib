// The resampler kernels' wasm SIMD128 lane policy (resampler_kernels.inc):
// one 128-bit vector of four lanes, the SSE2 policy's operations one for
// one. Included by resampler_kernels_v128.cpp on wasm, inside its tier's
// namespace.

struct Narrow final {
    struct V final {
        v128_t lanes;
    };
    static constexpr i32 lanes = 4;
    static V load_local(const float* const p) noexcept { return V{wasm_v128_load(p)}; }
    static V load(const float* const p) noexcept {
        lane_touch(p, 4, false);
        return V{wasm_v128_load(p)};
    }
    static void store(float* const p, const V a) noexcept {
        lane_touch(p, 4, true);
        wasm_v128_store(p, a.lanes);
    }
    static V zero() noexcept { return V{wasm_f32x4_splat(0.0F)}; }
    static V splat(const float x) noexcept { return V{wasm_f32x4_splat(x)}; }
    static V add(const V a, const V b) noexcept { return V{wasm_f32x4_add(a.lanes, b.lanes)}; }
    static V multiply(const V a, const V b) noexcept { return V{wasm_f32x4_mul(a.lanes, b.lanes)}; }
    static void store_zip1(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 8, true);
        wasm_v128_store(p, wasm_i32x4_shuffle(a.lanes, b.lanes, 0, 4, 1, 5));
        wasm_v128_store(p + 4, wasm_i32x4_shuffle(a.lanes, b.lanes, 2, 6, 3, 7));
    }
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 8, true);
        wasm_v128_store(p, wasm_i64x2_shuffle(a.lanes, b.lanes, 0, 2));
        wasm_v128_store(p + 4, wasm_i64x2_shuffle(a.lanes, b.lanes, 1, 3));
    }
    static void load_unzip1(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 8, false);
        const v128_t x = wasm_v128_load(p);
        const v128_t y = wasm_v128_load(p + 4);
        even.lanes = wasm_i32x4_shuffle(x, y, 0, 2, 4, 6);
        odd.lanes = wasm_i32x4_shuffle(x, y, 1, 3, 5, 7);
    }
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 8, false);
        const v128_t x = wasm_v128_load(p);
        const v128_t y = wasm_v128_load(p + 4);
        even.lanes = wasm_i64x2_shuffle(x, y, 0, 2);
        odd.lanes = wasm_i64x2_shuffle(x, y, 1, 3);
    }
    static V duplicate_low(const V a) noexcept { return V{wasm_i32x4_shuffle(a.lanes, a.lanes, 0, 0, 1, 1)}; }
    static V duplicate_high(const V a) noexcept { return V{wasm_i32x4_shuffle(a.lanes, a.lanes, 2, 2, 3, 3)}; }
    static V floored(const V a, const u32 floor_bits) noexcept {
        const v128_t mask = wasm_u32x4_splat(magnitude_mask);
        // Both sides are below 2^31, so the signed compare is the unsigned one.
        const v128_t small = wasm_i32x4_lt(wasm_v128_and(a.lanes, mask), wasm_u32x4_splat(floor_bits));
        // wasm_v128_andnot(x, y) is x & ~y.
        return V{wasm_v128_andnot(a.lanes, wasm_v128_and(small, mask))};
    }
};
