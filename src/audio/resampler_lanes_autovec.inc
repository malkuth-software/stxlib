// The resampler kernels' autovectorized lane policy (resampler_kernels.inc):
// portable code with no intrinsic. Lanes<N> holds N floats as one Clang
// vector (ext_vector_type), which the compiler lowers to the target's own
// vectors: SSE2 or AVX on x86-64, NEON on arm64, SIMD128 on wasm. Each
// operation is the scalar policy's, lane for lane: an IEEE add or multiply
// (contraction is off, so never fused), a shuffle, or bit operations.
// Lanes<4> is the Narrow policy of both autovectorized tiers; Lanes<8> is
// the autovectorized avx2_fma tier's Wide, compiled under its attribute.
// Included by resampler_kernels_scalar.cpp inside each tier's namespace.

template <i32 N>
struct Lanes final {
    static_assert(N == 4 || N == 8);
    using Floats = float __attribute__((ext_vector_type(N)));
    using Words = i32 __attribute__((ext_vector_type(N)));
    struct V final {
        Floats lanes;
    };
    static constexpr i32 lanes = N;
    static V load_local(const float* const p) noexcept {
        V result{};
        __builtin_memcpy(&result.lanes, p, sizeof(Floats));
        return result;
    }
    static V load(const float* const p) noexcept {
        lane_touch(p, N, false);
        return load_local(p);
    }
    static void store(float* const p, const V a) noexcept {
        lane_touch(p, N, true);
        __builtin_memcpy(p, &a.lanes, sizeof(Floats));
    }
    static V zero() noexcept { return V{Floats(0.0F)}; }
    static V splat(const float x) noexcept { return V{Floats(x)}; }
    static V add(const V a, const V b) noexcept { return V{a.lanes + b.lanes}; }
    static V multiply(const V a, const V b) noexcept { return V{a.lanes * b.lanes}; }
    // a0 b0 a1 b1 .. (one channel: frames alternate).
    static void store_zip1(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 2 * N, true);
        if constexpr (N == 4) {
            const Floats low = __builtin_shufflevector(a.lanes, b.lanes, 0, 4, 1, 5);
            const Floats high = __builtin_shufflevector(a.lanes, b.lanes, 2, 6, 3, 7);
            __builtin_memcpy(p, &low, sizeof(Floats));
            __builtin_memcpy(p + N, &high, sizeof(Floats));
        } else {
            const Floats low = __builtin_shufflevector(a.lanes, b.lanes, 0, 8, 1, 9, 2, 10, 3, 11);
            const Floats high = __builtin_shufflevector(a.lanes, b.lanes, 4, 12, 5, 13, 6, 14, 7, 15);
            __builtin_memcpy(p, &low, sizeof(Floats));
            __builtin_memcpy(p + N, &high, sizeof(Floats));
        }
    }
    // a0 a1 b0 b1 a2 a3 b2 b3 .. (two channels: frame pairs alternate).
    static void store_zip2(float* const p, const V a, const V b) noexcept {
        lane_touch(p, 2 * N, true);
        if constexpr (N == 4) {
            const Floats low = __builtin_shufflevector(a.lanes, b.lanes, 0, 1, 4, 5);
            const Floats high = __builtin_shufflevector(a.lanes, b.lanes, 2, 3, 6, 7);
            __builtin_memcpy(p, &low, sizeof(Floats));
            __builtin_memcpy(p + N, &high, sizeof(Floats));
        } else {
            const Floats low = __builtin_shufflevector(a.lanes, b.lanes, 0, 1, 8, 9, 2, 3, 10, 11);
            const Floats high = __builtin_shufflevector(a.lanes, b.lanes, 4, 5, 12, 13, 6, 7, 14, 15);
            __builtin_memcpy(p, &low, sizeof(Floats));
            __builtin_memcpy(p + N, &high, sizeof(Floats));
        }
    }
    static void load_unzip1(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 2 * N, false);
        const Floats x = load_local(p).lanes;
        const Floats y = load_local(p + N).lanes;
        if constexpr (N == 4) {
            even.lanes = __builtin_shufflevector(x, y, 0, 2, 4, 6);
            odd.lanes = __builtin_shufflevector(x, y, 1, 3, 5, 7);
        } else {
            even.lanes = __builtin_shufflevector(x, y, 0, 2, 4, 6, 8, 10, 12, 14);
            odd.lanes = __builtin_shufflevector(x, y, 1, 3, 5, 7, 9, 11, 13, 15);
        }
    }
    // Frame pairs: even takes pairs 0, 2, .., odd takes pairs 1, 3, ...
    static void load_unzip2(const float* const p, V& even, V& odd) noexcept {
        lane_touch(p, 2 * N, false);
        const Floats x = load_local(p).lanes;
        const Floats y = load_local(p + N).lanes;
        if constexpr (N == 4) {
            even.lanes = __builtin_shufflevector(x, y, 0, 1, 4, 5);
            odd.lanes = __builtin_shufflevector(x, y, 2, 3, 6, 7);
        } else {
            even.lanes = __builtin_shufflevector(x, y, 0, 1, 4, 5, 8, 9, 12, 13);
            odd.lanes = __builtin_shufflevector(x, y, 2, 3, 6, 7, 10, 11, 14, 15);
        }
    }
    // Four lanes only (the read kernel's).
    static V duplicate_low(const V a) noexcept { return V{__builtin_shufflevector(a.lanes, a.lanes, 0, 0, 1, 1)}; }
    static V duplicate_high(const V a) noexcept { return V{__builtin_shufflevector(a.lanes, a.lanes, 2, 2, 3, 3)}; }
    static V floored(const V a, const u32 floor_bits) noexcept {
        const Words bits = __builtin_bit_cast(Words, a.lanes);
        const Words mask = Words(static_cast<i32>(magnitude_mask));
        // Both sides are below 2^31, so the signed compare is the unsigned
        // one; a lane of `small` is all ones or zero.
        const Words small = (bits & mask) < Words(static_cast<i32>(floor_bits));
        return V{__builtin_bit_cast(Floats, bits & ~(small & mask))};
    }
};
using Narrow = Lanes<4>;
