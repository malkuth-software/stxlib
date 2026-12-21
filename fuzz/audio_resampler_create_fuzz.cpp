// stxlib::audio's resampler under arbitrary creation arguments (the
// accepted source's fuzz_create3, ported). The first 33 bytes are the
// input rate, the output rate, the pass band and the target (doubles of any
// bits) and the channel count; with the count byte's top bit set they pick
// near-real values instead (common rates a little off, pass bands and
// targets in range), so the designs themselves are explored. Any broken
// promise traps:
//   - create returns or refuses, and ready() is true exactly when it
//     returned none;
//   - a created instance runs: six process calls of 700 frames each move
//     frames, write at most their capacity, read at most their input, and
//     keep the proved invariants;
//   - the selected tier and the scalar tier refuse alike and give the same
//     bits.
//
// Build and standalone run as audio_resampler_stream_fuzz.cpp.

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

constexpr usize call_bound = 8192;

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* const data, const std::size_t size) {
    if (size < 33) return 0;
    ResamplerConfig config{};
    std::memcpy(&config.input_rate, data, 8);
    std::memcpy(&config.output_rate, data + 8, 8);
    std::memcpy(&config.pass_hz, data + 16, 8);
    std::memcpy(&config.target_db, data + 24, 8);
    config.channels = static_cast<u32>(static_cast<std::int8_t>(data[32]));
    if ((data[32] & 0x80U) != 0) {
        const double rates[14] = {8000, 11025, 16000, 22050, 32000, 44100, 48000, 96000, 192000, 384000, 1000, 768000, 47999, 44101};
        config.input_rate = rates[data[0] % 14] * (1.0 + (data[1] % 5 - 2) * 1e-4);
        config.output_rate = rates[data[8] % 14] * (1.0 + (data[9] % 5 - 2) * 1e-4);
        config.pass_hz = 500.0 * (1.0 + data[16]);
        config.target_db = -40.0 - data[24] % 111;
        config.channels = 1U + (data[32] & 1U);
    }
    Resampler resampler;
    Resampler reference;
    const ResamplerRefusal why = Resampler::create(config, resampler);
    const ResamplerRefusal reference_why = Resampler::create_at(config, stxlib::simd::Level::scalar, reference);
    require((why == ResamplerRefusal::none) == resampler.ready());
    require(why == reference_why);
    if (!resampler.ready()) return 0;
    const usize channels = resampler.channels();
    const std::vector<float> in(700 * 2, 0.25F);
    std::vector<float> out((call_bound + 64) * 2);
    std::vector<float> expected((call_bound + 64) * 2);
    for (int round = 0; round < 6; ++round) {
        usize used = 0;
        usize reference_used = 0;
        const usize got = resampler.process(in.data(), 700, out.data(), call_bound + 64, used);
        const usize want = reference.process(in.data(), 700, expected.data(), call_bound + 64, reference_used);
        require(got <= call_bound + 64 && used <= 700);
        require(used != 0 || got != 0);
        require(got == want && used == reference_used);
        require(std::memcmp(out.data(), expected.data(), got * channels * sizeof(float)) == 0);
        require(resampler.invariant());
    }
    return 0;
}

#if defined(STXLIB_AUDIO_FUZZ_STANDALONE)
#include "shard.hpp"

// `--shard K/N` runs the inputs whose round is K modulo N (tests/shard.hpp):
// every part draws the whole stream, so the N parts run exactly the inputs
// of the whole, sized per sanitizer in CMakeLists.txt.
int main(const int argument_count, char** const arguments) {
    stxlib_tests::Shard shard{};
    if (!stxlib_tests::shard_from_arguments(argument_count, arguments, shard)) {
        std::fprintf(stderr, "%s: --shard takes K/N with K < N\n", "stxlib_audio_resampler_create_fuzz_standalone");
        return 2;
    }
    usize ran = 0;
    std::uint64_t state = 0xD1B54A32D192ED03U;
    std::uint8_t input[40]{};
    for (int round = 0; round < 150; ++round) {
        for (std::uint8_t& value : input) {
            state ^= state << 13U;
            state ^= state >> 7U;
            state ^= state << 17U;
            value = static_cast<std::uint8_t>(state >> 24U);
        }
        // Most rounds explore real designs; the rest arbitrary bits.
        if (round % 4 != 0) input[32] = static_cast<std::uint8_t>(input[32] | 0x80U);
        if (!shard.owns(static_cast<unsigned long long>(round))) continue;
        ++ran;
        static_cast<void>(LLVMFuzzerTestOneInput(input, sizeof(input)));
    }
    std::printf("stxlib_audio_resampler_create_fuzz_standalone: %zu of 150 inputs\n", ran);
    return 0;
}
#endif
