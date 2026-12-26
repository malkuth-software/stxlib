#pragma once

// The resampler's kernels (resampler.hpp), one table per SIMD tier and
// form (stxlib/simd.hpp): scalar, plain lanes everywhere (the reference);
// vector128, in intrinsics SSE2 on x86-64, NEON on arm64 and SIMD128 on
// wasm; avx2_fma, in intrinsics AVX2 on x86-64 (eight lanes; compiled for
// that target by an attribute, never by a command-line -mavx2). Under Clang
// each vector tier also has an autovectorized form, portable code with no
// intrinsic (resampler_lanes_autovec.inc): four lanes on every vector128
// target, eight under the avx2 attribute on x86-64. The path
// (simd::selected_path) chooses the form; autovectorized is the default.
//
// Bit identity. Every kernel computes each output value by the same
// operations in the same order on every tier: a lane is one output, the
// taps are applied one after the other, the multiply and the add are
// separate operations (no fused multiply-add, and the build has
// contraction off: CODE_STYLE_APPENDIX.md, A1 rules 1 and 6). A tier or a
// form only changes how many outputs are computed side by side. So every
// tier and form gives the scalar tier's bits, and tests/audio_resampler_tests.cpp compares them
// on one machine. A NaN is the one exception: which operand's payload and
// sign a NaN result carries is the hardware's choice and the operand
// order's (IEEE 754 leaves it open, and a compiler may commute an add), so
// a tier gives a NaN wherever the scalar tier does, not always its bits
// (fuzz/audio_resampler_stream_fuzz.cpp compares NaNs as a class).
//
// Layout. A FIFO holds `channels` interleaved floats per frame (S = 1 or
// 2). The kernels take frame counts and frame offsets from
// resampler_control.h; float offsets are S times them, plus the channel.
// One kernel call serves both channels of a stereo stream: a vector holds
// 4 / S frames of 128 bits (8 / S of 256), every tap is loaded once for
// both channels, and the channels are never split apart.
//
// Folding. Every filter here is symmetric. The x2 stages and the
// decimators add the two samples a tap meets before multiplying (one
// multiply per tap pair instead of two). A half-band decimator's odd phase
// is its centre tap alone, which is applied once.
//
// The quiet floor. A FIFO never holds a subnormal: every value a kernel
// stores, and every input frame, is replaced by zero of its sign when its
// magnitude is below 2^-40 (-240 dBFS); taps and read weights below 2^-60
// are zero. Then every product is zero or at least 2^-100 in magnitude, so
// a multiple of 2^-123, and every sum of such products is zero or a
// multiple of 2^-123 too: no subnormal arises anywhere (A1 rule 4), in
// software, on the values (rule 3).
//
// Extents. Each kernel touches exactly the frames resampler_control.h
// states for its count (the CBMC proofs). With STXLIB_AUDIO_LANE_CHECK
// defined every load and store reports its floats to lane_access(), which
// tests/audio_resampler_extents_tests.cpp defines to record them.

#include "stxlib/simd.hpp"
#include "stxlib/types.hpp"

namespace stxlib::audio::detail {

// The floors, as the bits of a float's magnitude: 2^-40 and 2^-60.
inline constexpr u32 quiet_sample_bits = 0x2B800000U;
inline constexpr u32 quiet_weight_bits = 0x21800000U;
// A float's magnitude bits.
inline constexpr u32 magnitude_mask = 0x7FFFFFFFU;

// A x2 stage's taps (borrowed from its UpStage; valid while the resampler
// lives). even: degree + 1 taps; odd: degree taps (read only when full).
struct UpTaps final {
    const float* even{nullptr};
    const float* odd{nullptr};
    float centre{0.0F};
    i32 degree{0};
    bool full{false};
};

// A /2 stage's taps: even[q] = h[2q] for q = 0 .. 2 degree + 1; odd[q] =
// h[2q - 1] for q = 1 .. 2 degree + 1 (read only when full); centre =
// h[2 degree + 1], the odd phase's middle.
struct DecimatorTaps final {
    const float* even{nullptr};
    const float* odd{nullptr};
    float centre{0.0F};
    i32 degree{0};
    bool full{false};
};

struct ResamplerKernels final {
    // [S - 1]: one channel, two channels.
    // k input frames (a multiple of 4) to 2k: reads x[-(2n+1) .. k-1],
    // writes u[0 .. 2k-1] (frames).
    void (*up[2])(const UpTaps& taps, const float* x, i32 k, float* u) noexcept;
    // 2k input frames to k (k a multiple of 4): reads v[-(4n+2) .. 2k-1],
    // writes y[0 .. k-1].
    void (*decimate[2])(const DecimatorTaps& taps, const float* v, i32 k, float* y) noexcept;
    // Four reads at cell[l] + fraction[l]: reads u[cell[l] - 2 .. cell[l] +
    // 3], writes out[0 .. 3] (frames).
    void (*read[2])(const float* u, const i32* cell, const float* fraction, float* out) noexcept;
    // Replaces every value below the quiet floor by zero of its sign
    // (`floats` floats).
    void (*quiet)(float* values, usize floats) noexcept;
    simd::Level level{simd::Level::scalar};
};

// The tables this build compiles: scalar everywhere; vector128 in
// intrinsics on x86-64, arm64 and wasm SIMD128; avx2_fma in intrinsics on
// x86-64; under Clang, the autovectorized vector128 wherever the intrinsics
// one exists and the autovectorized avx2_fma on x86-64. The tier sources
// and resampler_kernels_for() test the same macros.
namespace resampler_scalar {
extern const ResamplerKernels kernels;
} // namespace resampler_scalar
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || defined(__wasm_simd128__)
namespace resampler_v128 {
extern const ResamplerKernels kernels;
} // namespace resampler_v128
#endif
#if defined(__x86_64__) || defined(_M_X64)
namespace resampler_avx2 {
extern const ResamplerKernels kernels;
} // namespace resampler_avx2
#endif
#if defined(__clang__) &&                                                                                              \
    (defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64) || defined(__wasm_simd128__))
namespace resampler_autovec128 {
extern const ResamplerKernels kernels;
} // namespace resampler_autovec128
#endif
#if defined(__clang__) && (defined(__x86_64__) || defined(_M_X64))
namespace resampler_autovec_avx2 {
extern const ResamplerKernels kernels;
} // namespace resampler_autovec_avx2
#endif

// The kernels simd::variant_for(level, path, offer) names, where the offer
// is the tables above: the form `path` asks for at `level`, or at the
// highest tier below it this build has. The caller makes sure the machine
// runs `level` (simd::hardware_level).
[[nodiscard]] const ResamplerKernels& resampler_kernels_for(simd::Level level, simd::Path path) noexcept;

// The same on the process's path, simd::selected_path().
[[nodiscard]] const ResamplerKernels& resampler_kernels_for(simd::Level level) noexcept;

#if defined(STXLIB_AUDIO_LANE_CHECK)
// Defined by the extents test: every load (store false) and store (true)
// of `floats` floats at `address`.
void lane_access(const float* address, usize floats, bool store) noexcept;
#endif

// What every kernel calls on each load and store: lane_access() with
// STXLIB_AUDIO_LANE_CHECK, nothing otherwise (an empty inline call).
// Outside the avx2 tier's target attribute, so callable from every tier.
inline void lane_touch(const float* const address, const usize floats, const bool store) noexcept {
#if defined(STXLIB_AUDIO_LANE_CHECK)
    lane_access(address, floats, store);
#else
    static_cast<void>(address);
    static_cast<void>(floats);
    static_cast<void>(store);
#endif
}

} // namespace stxlib::audio::detail
