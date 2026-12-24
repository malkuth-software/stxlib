// stxlib::audio's resampler under hostile call sequences (the accepted
// source's fuzz_stream3, ported to the STXlib resampler; the port has no
// chunk bound or fault word, so the properties are stated on what it has).
// Each input picks one of sixteen prepared instances (eight rate pairs,
// mono and stereo) and drives it with resets, flushes, ratio changes (any
// bits, NaN and infinities included, and relative steps) and process calls
// of any size and capacity over any float bits. A second instance of the
// same design at the scalar tier takes the same calls. Any broken promise
// traps:
//   - process writes at most its capacity and reads at most its input;
//     with both non-zero it moves at least one frame unless ended;
//   - a flush loop with room ends the stream (ended()), and never writes
//     past its capacity;
//   - the proved invariants hold after every call;
//   - the selected tier and the scalar tier give the same counts and the
//     same bits (resampler_kernels.hpp), a NaN matching any NaN (its
//     payload is the hardware's and the operand order's, see same_bits).
//
// Build: STXLIB_AUDIO_FUZZ=ON with Clang (-fsanitize=fuzzer); see
// CMakeLists.txt. With STXLIB_AUDIO_FUZZ_STANDALONE the same entry runs
// from a main of its own over a fixed stream of pseudo-random inputs
// (ctest stxlib_audio_resampler_stream_fuzz_standalone).

#include "audio/resampler.hpp"

#include "stxlib/simd.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <source_location>
#include <vector>

namespace {

using stxlib::u32;
using stxlib::usize;
using stxlib::audio::detail::Resampler;
using stxlib::audio::detail::ResamplerConfig;
using stxlib::audio::detail::ResamplerRefusal;

// A broken promise: the line that caught it, then a trap.
void require(const bool condition, const std::source_location where = std::source_location::current()) {
    if (condition) return;
    std::fprintf(stderr, "%s:%u: promise broken\n", where.file_name(), static_cast<unsigned>(where.line()));
    std::abort();
}

constexpr usize prototypes = 16;

struct Pair final {
    Resampler selected;
    Resampler scalar;
};

// The prototypes, each made on its first input: a process that runs only
// some prototypes' inputs (the standalone's parts) designs only their
// filters, which are most of a part's cost on the web.
Pair& prototype(const usize index) {
    static Pair pairs[prototypes];
    static bool made[prototypes]{};
    if (made[index]) return pairs[index];
    const double rates[8][2] = {{44100, 48000}, {48000, 44100}, {192000, 8000},  {8000, 384000},
                                {96000, 44100}, {48000, 32000}, {44100, 44100}, {384000, 12000}};
    ResamplerConfig config{};
    config.channels = 1U + static_cast<u32>(index & 1U);
    config.input_rate = rates[index / 2][0];
    config.output_rate = rates[index / 2][1];
    require(Resampler::create(config, pairs[index].selected) == ResamplerRefusal::none);
    require(Resampler::create_at(config, stxlib::simd::Level::scalar, pairs[index].scalar) == ResamplerRefusal::none);
    made[index] = true;
    return pairs[index];
}

bool is_nan_bits(const u32 bits) {
    const bool nan = (bits & 0x7F800000U) == 0x7F800000U && (bits & 0x007FFFFFU) != 0;
    return nan;
}

// The same bits, except that any NaN matches any NaN. The input is any
// float bits, so NaNs reach the filters; IEEE 754 leaves which operand's
// payload (and sign) a NaN result carries to the hardware and to the
// operand order, which the tiers do not share (a vector multiply takes the
// tap first, the reference the sample, and the compiler may commute either).
// Every non-NaN value is still compared bit for bit.
bool same_bits(const std::vector<float>& a, const std::vector<float>& b, const usize floats) {
    for (usize index = 0; index < floats; ++index) {
        u32 left = 0;
        u32 right = 0;
        std::memcpy(&left, &a[index], sizeof(left));
        std::memcpy(&right, &b[index], sizeof(right));
        if (left == right) continue;
        if (is_nan_bits(left) && is_nan_bits(right)) continue;
        return false;
    }
    return true;
}

// The output FIFO's capacity bounds one call's output: a capacity at or
// above it shows every frame the call has.
constexpr usize call_bound = 8192;

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* const data, const std::size_t size) {
    if (size < 2) return 0;
    const usize pick = data[0] % prototypes;
    Pair& pair = prototype(pick);
    Resampler& resampler = pair.selected;
    Resampler& reference = pair.scalar;
    const usize channels = resampler.channels();
    // Each input starts fresh at the nominal ratio.
    resampler.reset();
    reference.reset();
    require(resampler.set_ratio(resampler.nominal_ratio()));
    require(reference.set_ratio(reference.nominal_ratio()));
    usize at = 1;
    const auto byte = [&]() -> u32 { return at < size ? data[at++] : 0U; };
    const auto word = [&]() -> u32 {
        const u32 low = byte();
        return low | (byte() << 8U);
    };
    while (at < size) {
        const u32 op = byte();
        if (op < 8) {
            resampler.reset();
            reference.reset();
        } else if (op < 16) {
            const usize capacity = (op & 1U) != 0 ? word() % (call_bound + 2) : call_bound + word();
            std::vector<float> out(capacity * channels + 1);
            std::vector<float> expected(capacity * channels + 1);
            usize got = 0;
            usize guard = 0;
            do {
                got = resampler.flush(out.data(), capacity);
                const usize want = reference.flush(expected.data(), capacity);
                require(got <= capacity);
                require(got == want);
                require(same_bits(out, expected, got * channels));
            } while (got != 0 && ++guard < 100000);
            if (capacity > 0) require(resampler.ended());
        } else if (op < 40) {
            std::uint64_t bits = 0;
            for (u32 index = 0; index < 8; ++index) bits |= static_cast<std::uint64_t>(byte()) << (8U * index);
            double ratio = 0.0;
            std::memcpy(&ratio, &bits, sizeof(ratio));
            require(resampler.set_ratio(ratio) == reference.set_ratio(ratio));
        } else if (op < 56) {
            const double ratio = resampler.ratio() * (0.5 + static_cast<double>(word()) / 32768.0);
            require(resampler.set_ratio(ratio) == reference.set_ratio(ratio));
        } else {
            const usize frames = (op & 1U) != 0 ? byte() : word() % 3000U;
            const usize capacity = (op & 2U) != 0 ? word() % (call_bound + 2) : call_bound + word() % 6000U;
            std::vector<float> in(frames * channels + 1);
            for (usize index = 0; index < frames * channels; ++index) {
                u32 bits = byte();
                bits |= bits << 8U;
                bits |= byte() << 16U | byte() << 24U;
                std::memcpy(&in[index], &bits, sizeof(bits));
            }
            std::vector<float> out(capacity * channels + 1);
            std::vector<float> expected(capacity * channels + 1);
            usize used = 0;
            usize reference_used = 0;
            const usize got = resampler.process(in.data(), frames, out.data(), capacity, used);
            const usize want = reference.process(in.data(), frames, expected.data(), capacity, reference_used);
            require(got <= capacity && used <= frames);
            if (capacity > 0 && frames > 0 && !resampler.ended()) require(used != 0 || got != 0);
            require(got == want && used == reference_used);
            require(same_bits(out, expected, got * channels));
        }
        require(resampler.invariant());
        require(reference.invariant());
        require(resampler.ended() == reference.ended());
    }
    return 0;
}

#if defined(STXLIB_AUDIO_FUZZ_STANDALONE)
#include "shard.hpp"

// `--shard K/N` runs the inputs whose prototype (the first byte modulo
// prototypes, as LLVMFuzzerTestOneInput picks it) is K modulo N
// (tests/shard.hpp): every part draws the whole stream, so the N parts run
// exactly the inputs of the whole, and a part makes only its prototypes'
// resamplers. Dealt by round, every part made all 32 (69 to 95 s a part on
// the web tree, NUC 2026-12-23, most of it those filter designs).
int main(const int argument_count, char** const arguments) {
    stxlib_tests::Shard shard{};
    if (!stxlib_tests::shard_from_arguments(argument_count, arguments, shard)) {
        std::fprintf(stderr, "%s: --shard takes K/N with K < N\n", "stxlib_audio_resampler_stream_fuzz_standalone");
        return 2;
    }
    usize ran = 0;
    std::uint64_t state = 0x9E3779B97F4A7C15U;
    std::vector<std::uint8_t> input;
    for (int round = 0; round < 3000; ++round) {
        state ^= state << 13U;
        state ^= state >> 7U;
        state ^= state << 17U;
        const usize size = 2U + static_cast<usize>(state % 600U);
        input.resize(size);
        for (usize index = 0; index < size; ++index) {
            state ^= state << 13U;
            state ^= state >> 7U;
            state ^= state << 17U;
            input[index] = static_cast<std::uint8_t>(state >> 24U);
        }
        if (!shard.owns(static_cast<unsigned long long>(input[0] % prototypes))) continue;
        ++ran;
        static_cast<void>(LLVMFuzzerTestOneInput(input.data(), input.size()));
    }
    std::printf("stxlib_audio_resampler_stream_fuzz_standalone: %zu of 3000 inputs\n", ran);
    return 0;
}
#endif
