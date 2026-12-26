// The resampler kernels' loads and stores against the extents the CBMC
// proofs use (src/audio/resampler_control.h; link 2 of the accepted
// source's PROOF3, its rs_extents.cpp, here for STXlib's kernels).
//
// The proofs show that every count the resampler hands a kernel keeps the
// kernel's stated extent inside the FIFO's storage. This test closes the
// other half: the kernels touch exactly those extents and nothing else.
// It compiles the kernel tiers with STXLIB_AUDIO_LANE_CHECK, which reports
// every vector load and store (resampler_kernels.inc), and runs each
// kernel on sampled degrees and counts, mono and stereo, at every tier the
// machine runs. For each run the lowest and highest float touched must be
// the stated extent's ends exactly, in frames times channels:
//   - x2 stage, degree n, k frames: reads frames [-(2n+1), k-1], writes
//     [0, 2k-1];
//   - /2 stage, degree n, k output frames: reads [-(4n+2), 2k-1], writes
//     [0, k-1];
//   - read, cells c[0..3]: reads [c - 2, c + 3] for each lane's cell,
//     writes the four frames.
// The class of defect: a kernel (a tier, a tail, a fold) that reads or
// writes outside what the proofs bound, which would make the proofs
// silently not about the code.
//
// Not linked with stxlib_audio: the tiers are compiled into this program
// (CMakeLists.txt) with the check on.

#include "audio/resampler_control.h"
#include "audio/resampler_kernels.hpp"

#include "stxlib/simd.hpp"

#include "test_support.hpp"

#include <cstdio>
#include <algorithm>
#include <vector>

namespace stxlib::audio::detail {

namespace {

struct Record final {
    const float* base{nullptr};
    usize floats{0};
    // Offsets from base, in floats; reads and writes apart.
    long long read_low{0};
    long long read_high{0};
    long long write_low{0};
    long long write_high{0};
    bool any_read{false};
    bool any_write{false};
    bool outside{false};
};

Record record{};

} // namespace

void lane_access(const float* const address, const usize floats, const bool store) noexcept {
    const long long low = static_cast<long long>(address - record.base);
    const long long high = low + static_cast<long long>(floats) - 1;
    if (low < 0 || high >= static_cast<long long>(record.floats)) record.outside = true;
    if (store) {
        if (!record.any_write || low < record.write_low) record.write_low = low;
        if (!record.any_write || high > record.write_high) record.write_high = high;
        record.any_write = true;
    } else {
        if (!record.any_read || low < record.read_low) record.read_low = low;
        if (!record.any_read || high > record.read_high) record.read_high = high;
        record.any_read = true;
    }
}

} // namespace stxlib::audio::detail

namespace {

using stxlib::i32;
using stxlib::usize;
using stxlib::audio::detail::DecimatorTaps;
using stxlib::audio::detail::record;
using stxlib::audio::detail::Record;
using stxlib::audio::detail::ResamplerKernels;
using stxlib::audio::detail::UpTaps;

// One storage for input and output, so a stray access is seen against
// both: input frames [0, input_frames), output after a gap.
struct Arena final {
    std::vector<float> floats;
    usize input_offset{0};  // floats before the input's frame 0
    usize output_offset{0}; // floats before the output's frame 0
};

void reset(const Arena& arena) {
    record = Record{};
    record.base = arena.floats.data();
    record.floats = arena.floats.size();
}

const i32 degrees[] = {1, 2, 3, 4, 5, 7, 8, 13, 31, 64, 127, 512, 1000, 4096};
const i32 counts[] = {4, 8, 12, 16, 20, 28, 32, 36, 60, 64};

void up_extents(const ResamplerKernels& kernels, const i32 channels) {
    for (const i32 n : degrees) {
        std::vector<float> even(static_cast<usize>(n) + 1);
        std::fill(even.begin(), even.end(), 0.25F);
        std::vector<float> odd(static_cast<usize>(n));
        std::fill(odd.begin(), odd.end(), 0.125F);
        for (const bool full : {false, true}) {
            const UpTaps taps{even.data(), odd.data(), 0.5F, n, full};
            for (const i32 k : counts) {
                const usize history = static_cast<usize>(rs_hist_up(n));
                Arena arena{};
                arena.input_offset = history * static_cast<usize>(channels);
                const usize input_end = arena.input_offset + static_cast<usize>(k) * static_cast<usize>(channels);
                arena.output_offset = input_end + 64;
                arena.floats.resize(arena.output_offset + 2U * static_cast<usize>(k) * static_cast<usize>(channels) + 64U);
                reset(arena);
                kernels.up[channels - 1](taps, arena.floats.data() + arena.input_offset, k,
                                         arena.floats.data() + arena.output_offset);
                const long long c = channels;
                const long long in = static_cast<long long>(arena.input_offset);
                const long long out = static_cast<long long>(arena.output_offset);
                CHECK(!record.outside);
                CHECK(record.read_low == in + c * rs_up_read_lo(n));
                CHECK(record.read_high == in + c * (rs_up_read_hi(k) + 1) - 1);
                CHECK(record.write_low == out);
                CHECK(record.write_high == out + c * (rs_up_write_hi(k) + 1) - 1);
            }
        }
    }
}

void decimate_extents(const ResamplerKernels& kernels, const i32 channels) {
    for (const i32 n : degrees) {
        const usize far = 2U * static_cast<usize>(n) + 1U;
        std::vector<float> even(far + 1U);
        std::fill(even.begin(), even.end(), 0.25F);
        std::vector<float> odd(far + 1U);
        std::fill(odd.begin(), odd.end(), 0.125F);
        odd[0] = 0.0F;
        for (const bool full : {false, true}) {
            const DecimatorTaps taps{even.data(), odd.data(), odd[static_cast<usize>(n) + 1U], n, full};
            for (const i32 k : counts) {
                const usize history = static_cast<usize>(rs_hist_dec(n));
                Arena arena{};
                arena.input_offset = history * static_cast<usize>(channels);
                const usize input_end = arena.input_offset + 2U * static_cast<usize>(k) * static_cast<usize>(channels);
                arena.output_offset = input_end + 64;
                arena.floats.resize(arena.output_offset + static_cast<usize>(k) * static_cast<usize>(channels) + 64U);
                reset(arena);
                kernels.decimate[channels - 1](taps, arena.floats.data() + arena.input_offset, k,
                                               arena.floats.data() + arena.output_offset);
                const long long c = channels;
                const long long in = static_cast<long long>(arena.input_offset);
                const long long out = static_cast<long long>(arena.output_offset);
                CHECK(!record.outside);
                CHECK(record.read_low == in + c * rs_dec_read_lo(n));
                CHECK(record.read_high == in + c * (rs_dec_read_hi(k) + 1) - 1);
                CHECK(record.write_low == out);
                CHECK(record.write_high == out + c * (rs_dec_write_hi(k) + 1) - 1);
            }
        }
    }
}

void read_extents(const ResamplerKernels& kernels, const i32 channels) {
    // Cells as the reader plans them: non-decreasing, steps up to the
    // largest whole step.
    const i32 plans[][4] = {{2, 2, 2, 2}, {2, 3, 4, 5}, {2, 7, 19, 40}, {5, 5, 6, 30}, {2, 42, 82, 122}};
    for (const i32 (&cells)[4] : plans) {
        const i32 history = RS_HIST_READ;
        const i32 last = cells[3] + 3;
        Arena arena{};
        arena.input_offset = static_cast<usize>(history) * static_cast<usize>(channels);
        arena.output_offset = arena.input_offset + static_cast<usize>(last + 1) * static_cast<usize>(channels) + 64U;
        arena.floats.resize(arena.output_offset + 4U * static_cast<usize>(channels) + 64U);
        const float fractions[4] = {0.0F, 0.25F, 0.5F, 0.999F};
        reset(arena);
        kernels.read[channels - 1](arena.floats.data() + arena.input_offset, cells, fractions,
                                   arena.floats.data() + arena.output_offset);
        const long long c = channels;
        const long long in = static_cast<long long>(arena.input_offset);
        const long long out = static_cast<long long>(arena.output_offset);
        CHECK(!record.outside);
        CHECK(record.read_low == in + c * (cells[0] - 2));
        CHECK(record.read_high == in + c * (cells[3] + 3 + 1) - 1);
        CHECK(record.write_low == out);
        CHECK(record.write_high == out + 4 * c - 1);
    }
}

} // namespace

int main() {
    const stxlib::simd::Level top = stxlib::simd::hardware_level();
    const stxlib::simd::Level tiers[3] = {stxlib::simd::Level::scalar, stxlib::simd::Level::vector128,
                                          stxlib::simd::Level::avx2_fma};
    for (const stxlib::simd::Level tier : tiers) {
        if (static_cast<unsigned>(tier) > static_cast<unsigned>(top)) continue;
        constexpr stxlib::simd::Path paths[] = {stxlib::simd::Path::intrinsics, stxlib::simd::Path::autovectorized};
        for (const stxlib::simd::Path path : paths) {
            const ResamplerKernels& kernels = stxlib::audio::detail::resampler_kernels_for(tier, path);
            CHECK(kernels.level == tier);
            for (i32 channels = 1; channels <= 2; ++channels) {
                up_extents(kernels, channels);
                decimate_extents(kernels, channels);
                read_extents(kernels, channels);
            }
        }
#if defined(__clang__)
        if (tier != stxlib::simd::Level::scalar) {
            const ResamplerKernels& native = stxlib::audio::detail::resampler_kernels_for(tier, paths[0]);
            const ResamplerKernels& portable = stxlib::audio::detail::resampler_kernels_for(tier, paths[1]);
            CHECK(&native != &portable);
        }
#endif
    }
    return stxlib_tests::finish("stxlib_audio_resampler_extents_tests");
}
