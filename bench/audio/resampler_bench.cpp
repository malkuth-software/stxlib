// A benchmark of stxlib::audio's resampler (src/audio/resampler.hpp) at
// each SIMD tier this machine runs. Not a test: it checks nothing and is
// not registered with ctest. The integrator runs it on the M4 (and any
// x86-64 host for the avx2_fma tier) and records the rows.
//
// For each rate pair (44.1 <-> 48 kHz, 96 -> 48 and 192 -> 44.1 kHz, 48 kHz
// through), channel count (1, 2) and tier:
//   - the time to convert ten seconds of a stereo tone with noise in calls
//     of 480 frames (the streams' period), best of five, after a warm-up;
//   - the real-time factor (audio seconds per CPU second) and nanoseconds
//     per output frame;
//   - for stereo, the ratio to two mono runs: the gain of filtering both
//     channels in one pass.
// One row per run on stdout, tab-separated, then a header-free summary
// line per pair of the scalar tier against the best tier.
//
// Usage: stxlib_audio_resampler_bench [seconds]   (default 10)

#include "audio/resampler.hpp"

#include "stxlib/simd.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using stxlib::u32;
using stxlib::usize;
using stxlib::audio::detail::Resampler;
using stxlib::audio::detail::ResamplerConfig;
using stxlib::audio::detail::ResamplerRefusal;
using stxlib::simd::Level;

struct Pair final {
    double input;
    double output;
};

std::vector<float> signal(const usize frames, const u32 channels) {
    std::vector<float> result(static_cast<usize>(channels) * frames);
    u32 state = 1U;
    for (usize index = 0; index < frames; ++index) {
        for (u32 channel = 0; channel < channels; ++channel) {
            state = state * 1664525U + 1013904223U;
            const double noise = static_cast<double>(state >> 8U) / 16777216.0 - 0.5;
            const double tone = std::sin(0.0571 * static_cast<double>(index) * (1.0 + 0.3 * channel));
            result[static_cast<usize>(channels) * index + channel] = static_cast<float>(0.7 * tone + 0.05 * noise);
        }
    }
    return result;
}

// Seconds to convert `input` in 480-frame calls; output frames in `made`.
double run_once(Resampler& resampler, const std::vector<float>& input, const u32 channels, usize& made) {
    resampler.reset();
    const usize frames = input.size() / channels;
    std::vector<float> out(static_cast<usize>(channels) * 16384U);
    made = 0;
    const auto start = std::chrono::steady_clock::now();
    usize position = 0;
    while (position < frames) {
        usize count = frames - position < 480U ? frames - position : 480U;
        while (count != 0) {
            usize used = 0;
            made += resampler.process(input.data() + channels * position, count, out.data(), 16384U, used);
            position += used;
            count -= used;
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(stop - start).count();
    return seconds;
}

double best_of_five(Resampler& resampler, const std::vector<float>& input, const u32 channels, usize& made) {
    static_cast<void>(run_once(resampler, input, channels, made)); // warm-up
    double best = 1e300;
    for (int round = 0; round < 5; ++round) {
        const double seconds = run_once(resampler, input, channels, made);
        if (seconds < best) best = seconds;
    }
    return best;
}

const char* tier_name(const Level level) {
    switch (level) {
    case Level::scalar:
        return "scalar";
    case Level::vector128:
        return "vector128";
    case Level::avx2_fma:
        return "avx2";
    }
    return "?";
}

} // namespace

int main(const int argument_count, char** const arguments) {
    double audio_seconds = 10.0;
    if (argument_count > 1) audio_seconds = std::atof(arguments[1]);
    if (!(audio_seconds > 0.0)) audio_seconds = 10.0;
    const Pair pairs[] = {{44100, 48000}, {48000, 44100}, {96000, 48000}, {192000, 44100}, {48000, 48000}};
    const Level top = stxlib::simd::hardware_level();
    std::printf("pair\tchannels\ttier\tseconds\trealtime\tns_per_frame\tstereo_vs_two_mono\n");
    for (const Pair& pair : pairs) {
        const usize frames = static_cast<usize>(pair.input * audio_seconds);
        double mono_seconds[3] = {0.0, 0.0, 0.0};
        double scalar_stereo = 0.0;
        double best_stereo = 1e300;
        const char* best_name = "scalar";
        for (u32 channels = 1; channels <= 2; ++channels) {
            const std::vector<float> input = signal(frames, channels);
            for (const Level tier : {Level::scalar, Level::vector128, Level::avx2_fma}) {
                if (static_cast<u32>(tier) > static_cast<u32>(top)) continue;
                ResamplerConfig config{};
                config.channels = channels;
                config.input_rate = pair.input;
                config.output_rate = pair.output;
                Resampler resampler;
                if (Resampler::create_at(config, tier, resampler) != ResamplerRefusal::none) {
                    std::printf("%g->%g\t%u\t%s\trefused\n", pair.input, pair.output, channels, tier_name(tier));
                    continue;
                }
                usize made = 0;
                const double seconds = best_of_five(resampler, input, channels, made);
                const double realtime = audio_seconds / seconds;
                const double per_frame = made == 0 ? 0.0 : seconds * 1e9 / static_cast<double>(made);
                const u32 index = static_cast<u32>(tier);
                if (channels == 1) {
                    mono_seconds[index] = seconds;
                    std::printf("%g->%g\t1\t%s\t%.4f\t%.1f\t%.2f\t-\n", pair.input, pair.output, tier_name(resampler.level()),
                                seconds, realtime, per_frame);
                } else {
                    const double versus = mono_seconds[index] > 0.0 ? seconds / (2.0 * mono_seconds[index]) : 0.0;
                    std::printf("%g->%g\t2\t%s\t%.4f\t%.1f\t%.2f\t%.3f\n", pair.input, pair.output, tier_name(resampler.level()),
                                seconds, realtime, per_frame, versus);
                    if (tier == Level::scalar) scalar_stereo = seconds;
                    if (seconds < best_stereo) {
                        best_stereo = seconds;
                        best_name = tier_name(resampler.level());
                    }
                }
            }
        }
        if (scalar_stereo > 0.0 && best_stereo < 1e300) {
            std::printf("# %g->%g stereo: %s is %.2fx the scalar tier\n", pair.input, pair.output, best_name,
                        scalar_stereo / best_stereo);
        }
    }
    return 0;
}
