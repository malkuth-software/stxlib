// The resampler's kernels for one SIMD tier (resampler_kernels.hpp).
// resampler_kernels_scalar.cpp, _v128.cpp and _avx2.cpp each open the
// tier's namespace (resampler_scalar, resampler_v128, resampler_avx2),
// define `tier_level` and the lane policies Narrow and Wide in an unnamed
// namespace inside it (resampler_lanes_*.inc), then include this file,
// which compiles the kernels for those policies and defines the tier's
// table. The tier sources include every header first.
//
// The avx2 tier's code is compiled for that target through an attribute
// its source pushes after the last header and pops at the end (stx_fft's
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

namespace {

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
                lane_touch(sample, 1, false);
                gathered[l] = *sample;
            }
            const V row = Narrow::load_local(View<float>(gathered).data());
            accumulator = Narrow::add(accumulator, Narrow::multiply(weights[r], row));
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
                lane_touch(frame, 2, false);
                gathered[2 * l] = frame[0];
                gathered[2 * l + 1] = frame[1];
            }
            const float* const row = View<float>(gathered).data();
            first = Narrow::add(first, Narrow::multiply(Narrow::duplicate_low(weights[r]), Narrow::load_local(row)));
            second =
                Narrow::add(second, Narrow::multiply(Narrow::duplicate_high(weights[r]), Narrow::load_local(row + 4)));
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
    .level = tier_level,
};
