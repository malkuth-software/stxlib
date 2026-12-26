#pragma once

// stxlib::audio's fractional resampler: the accepted design (owner,
// 2026-12-06; research fork's resample3.hpp, first party, MIT), ported to
// STXlib's vocabulary.
//
// Chain, for one or two channels of 32-bit float at any rate pair from
// 1 kHz to 768 kHz within 64x either way:
//   [input] -> halving stages (while the input is at least twice the
//   output) -> four x2 stages (the first sharp: nothing above the lower
//   Nyquist passes) -> [x16] -> the CONV* linear kernel read at a
//   fixed-point clock position -> one half-band decimator for a lower
//   output rate -> [output].
//
// Filters are closed form, no Remez: a half-band whose derivative in
// cos(w) is one Chebyshev polynomial of the second kind (Zahradnik and
// Vlcek's almost-equiripple form), and a low-pass made by composing it with
// w -> beta * w + alpha. Linear throughout: no admission, no bubble, no
// click handling.
//
// Integrity (no runtime guards): every count, extent and position comes
// from resampler_control.h, which CBMC proves for every state and degree
// (proofs/cbmc/audio_resampler/). FIFO storage is exactly hist + cap
// floats, the two numbers the proofs use. Not machine-proved: that create()
// sizes each FIFO from the stage that reads it, and the caller's pointer
// contract (in holds `frames` frames, out holds `capacity` frames).
//
// Changes from the accepted source:
// - Buffer<float> and Buffer<double> instead of std::vector; create()
//   reports exhaustion as ResamplerRefusal::out_of_memory without
//   exceptions (STXC-EXC: the edge is the refusal);
// - the design functions use stxlib::math (cospi for every cos(pi x), and
//   cos, acos, acosh, sin, sinh, log10) instead of <cmath>;
// - one arithmetic, the exact one (the accepted source's RS_UNFUSED):
//   multiply then add, never a fused multiply-add;
// - the kernels are tiered (resampler_kernels.hpp): scalar, vector128
//   (SSE2, NEON, wasm SIMD128) and avx2_fma (AVX2, eight lanes), chosen
//   once at create() from the process's SIMD level and path;
//   every tier gives the scalar tier's bits;
// - stereo is real: a FIFO holds interleaved frames, and each kernel call
//   filters both channels in one pass (each tap loaded once), so a stereo
//   output is bit for bit two mono outputs;
// - the symmetric taps are folded: the x2 stages and the decimators add the
//   two samples a tap meets, then multiply once; a half-band decimator's
//   odd phase is its centre alone (the 48 -> 44.1 kHz decimator multiplied
//   every zero of it);
// - the quiet floor: no value below 2^-40 in magnitude is kept, so no
//   subnormal arises (resampler_kernels.hpp; CODE_STYLE_APPENDIX.md, A1
//   rule 4).
//
// The proofs count frames; a FIFO's storage is channels * (hist + cap)
// floats and every float offset is channels times a proved frame offset
// plus the channel, so the proofs carry over by that scaling. The kernels'
// actual loads and stores are recorded against the proved extents by
// tests/audio_resampler_extents_tests.cpp (the accepted source's
// rs_extents.cpp, link 2 of its PROOF3).
//
// Thread: one thread at a time; no allocation, lock or system call after
// create().

#include "stxlib/buffer.hpp"
#include "stxlib/simd.hpp"
#include "stxlib/types.hpp"

#include "audio/resampler_control.h"
#include "audio/resampler_kernels.hpp"

namespace stxlib::audio::detail {

enum class ResamplerRefusal : u8 {
    none = 0,
    channels = 1,            // not 1 or 2
    rate = 2,                // outside 1 kHz .. 768 kHz
    ratio = 3,               // more than 64x either way
    pass_band = 4,           // outside 100 Hz .. 384 kHz
    target = 5,              // stop-band target outside -150 .. -40 dB
    design_out_of_reach = 6, // no degree up to RS_NMAX meets the target
    out_of_memory = 7,
};

struct ResamplerConfig final {
    u32 channels{2};
    double input_rate{48000.0};
    double output_rate{48000.0};
    double pass_hz{20000.0};
    double target_db{-124.0};
};

// A x2 interpolating stage of degree n: reads x[-(2n+1) .. k-1], writes
// u[0 .. 2k-1].
struct UpStage final {
    i32 degree{0};
    i32 taps{0}; // degree + 1 even-phase taps
    Buffer<float> even{};
    Buffer<float> odd{};
    float centre{0.0F};
    bool full{false}; // the odd phase has taps besides the centre

    [[nodiscard]] UpTaps taps_view() const noexcept;
};

// A /2 decimating stage of degree n: y[m] = sum_k h[k] v[2m - k]. Reads
// v[-(4n+2) .. 2k-1], writes y[0 .. k-1].
struct DecimatorStage final {
    i32 degree{0};
    i32 far{0}; // 2 * degree + 1
    Buffer<float> even{}; // even[q] = h[2q], q = 0 .. far
    Buffer<float> odd{};  // odd[q] = h[2q - 1], odd[0] = 0
    float centre{0.0F};   // h[2 degree + 1] = odd[degree + 1]
    bool full{false};     // the odd phase has taps besides the centre (not a half-band)

    [[nodiscard]] DecimatorTaps taps_view() const noexcept;
};

class Resampler final {
public:
    static constexpr i32 maximum_halving_stages = 6;
    static constexpr i32 maximum_fifos = maximum_halving_stages + 7;

    Resampler() noexcept = default;
    Resampler(const Resampler&) = delete;
    Resampler& operator=(const Resampler&) = delete;
    Resampler(Resampler&& other) noexcept;
    Resampler& operator=(Resampler&& other) noexcept;
    ~Resampler() = default;

    // Designs the chain, with the kernels of simd::selected_level(). On a
    // refusal `result` is left empty (not ready).
    [[nodiscard]] static ResamplerRefusal create(const ResamplerConfig& config, Resampler& result) noexcept;
    // The same with the kernels of `tier` (or the highest tier below it
    // this build has), for tests that compare the tiers in one process.
    // Requirement: the machine runs `tier` (simd::hardware_level()).
    [[nodiscard]] static ResamplerRefusal create_at(const ResamplerConfig& config, simd::Level tier,
                                                    Resampler& result) noexcept;

    // Compare forms within one process without changing the process path.
    [[nodiscard]] static ResamplerRefusal create_at(const ResamplerConfig& config, simd::Level tier,
                                                    simd::Path path, Resampler& result) noexcept;

    [[nodiscard]] bool ready() const noexcept { return ready_; }
    [[nodiscard]] bool ended() const noexcept { return ended_; }
    [[nodiscard]] u32 channels() const noexcept { return channels_; }
    // The tier the kernels run at.
    [[nodiscard]] simd::Level level() const noexcept;

    // Retunes the read step between calls: input frames per output frame,
    // clamped to [nominal / 2, 2 * nominal] (the AWDL clock model's epoch
    // slewing drives it). False, unchanged, before create or for a ratio
    // that is not positive or above 1e6.
    bool set_ratio(double input_per_output) noexcept;
    [[nodiscard]] double ratio() const noexcept { return ratio_; }
    [[nodiscard]] double nominal_ratio() const noexcept { return nominal_ratio_; }
    // The chain's delay in input frames.
    [[nodiscard]] double latency_in() const noexcept;
    // Taps of stage i in chain order (halving, x2, decimator); 0 past the
    // last.
    [[nodiscard]] i32 stage_taps(i32 index) const noexcept;

    // Empties every FIFO and the read position; the design stays.
    void reset() noexcept;

    // Consumes up to `frames` interleaved input frames and writes at most
    // `capacity` interleaved output frames; returns the frames written and
    // sets `used` to the frames consumed. With both non-zero it consumes or
    // writes at least one frame. `in` and `out` must not overlap. Input
    // values below the quiet floor are read as zero of their sign.
    usize process(const float* in, usize frames, float* out, usize capacity, usize& used) noexcept;
    // After the last input: writes what the delay still holds. Returns 0
    // once ended() (or when capacity is 0).
    usize flush(float* out, usize capacity) noexcept;

    // The proved invariants hold (for tests).
    [[nodiscard]] bool invariant() const noexcept;

private:
    __extension__ typedef __int128 Fixed128;

    float* read_pointer(i32 fifo) noexcept;
    float* write_pointer(i32 fifo) noexcept;
    void consume(i32 fifo, i32 count) noexcept;
    bool add_fifo(i32 history, i32 capacity) noexcept;
    usize run(const float* in, usize frames, float* out, usize capacity, usize& used, bool flushing) noexcept;

    const ResamplerKernels* kernels_{nullptr};
    bool ready_{false};
    bool down_{false};
    bool ended_{false};
    u32 channels_{0};
    i32 halving_{0};
    i32 fifo_count_{0};
    DecimatorStage halving_stages_[maximum_halving_stages]{};
    UpStage up_stages_[4]{};
    DecimatorStage down_stage_{};
    double delay_in_{0.0};
    double delay_out_{0.0};
    double halving_delay_{0.0};
    double nominal_ratio_{1.0};
    double ratio_{1.0};
    double step_low_{16.0};
    double step_high_{16.0};
    rs_reader reader_{0, 16, 0, 0};
    Fixed128 source_next_{0};
    Fixed128 ratio_fixed_{0};
    i64 frames_in_{0};
    rs_fifo fifos_[maximum_fifos]{};
    // FIFO i: channels * (hist + cap) floats, frames interleaved.
    Buffer<float> storage_[maximum_fifos];
};

} // namespace stxlib::audio::detail
