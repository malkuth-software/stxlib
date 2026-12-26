// stxlib::audio's resampler against its accepted error bounds (the
// resampler's acceptance, 2026-12-06: the measurements of the research
// fork's rs_any3 and rs_metrics3, repeated here in STXlib's harness on the
// port in src/audio/resampler.cpp).
//
// The class of defect: any change to the design, the kernels, the clock or
// the FIFOs that loses accuracy, drops or invents frames, or breaks the
// proved invariants shows here as a bound missed on some rate pair. Every
// pair the acceptance measured is run, with the acceptance's method:
//   - stereo, two tones per run (one per channel) at three placements in
//     the pass band, fed in pseudo-random calls of 1 to 900 frames, then
//     flushed; the output against the ideal sine delayed by the latency;
//     worst error at or below -109 dB (accepted: -109.8 dB worst);
//   - a tone between the output and the input Nyquist (downsampling): its
//     output at or below -126 dB (accepted: -126.7 dB worst);
//   - the frame count: what the input and the latency predict, to within a
//     frame;
//   - at 1 kHz, SNR by least-squares fit at or above 132 dB on the 44.1 and
//     48 kHz family (accepted: 132 to 140 dB);
//   - passband: within 0.1 dB to 20 kHz on 44.1 <-> 48 kHz (accepted);
//   - chunking: the same input in one call and in random calls gives the
//     same output, sample for sample (the kernels are exact, no fused
//     arithmetic: house style A1);
//   - the clock: set_ratio within +-1000 ppm (the duplex drift control's
//     range) keeps the frame count on the new ratio and the error bound;
//   - the SIMD tiers: every tier the machine runs gives the scalar tier's
//     bits on every pair, mono and stereo (resampler_kernels.hpp);
//   - stereo: each channel of a stereo run is the mono run of it, bit for
//     bit (the interleaved FIFOs and the two-channel kernels);
//   - the quiet floor: no output is subnormal, whatever the input.
//
// And the whole-buffer conversion (convert_rate, the mixer's clip at the
// device rate), on every pair of the six device rates: the class of defect
// is a clip converted to the wrong length, shifted (the delay left in, or
// removed twice), or damaged, and an argument the contract refuses taken.
// The length is exactly converted_frames; two tones, one per channel, match
// the ideal sine at the delay's whole-frame residue to -90 dB away from the
// clip's two edges; refusals leave the output untouched.

#include "audio/resampler.hpp"
#include "stxlib/audio.hpp"
#include "stxlib/simd.hpp"

#include "shard.hpp"
#include "test_support.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using stxlib::audio::detail::Resampler;
using stxlib::audio::detail::ResamplerConfig;
using stxlib::audio::detail::ResamplerRefusal;

constexpr double pi = 3.14159265358979323846;
constexpr double phase = 0.3;

double decibels(const double value) {
    const double floor_value = value > 1e-300 ? value : 1e-300;
    return 20.0 * std::log10(floor_value);
}

// Widen the product before reducing the recurrence modulo 2^32.
u32 advance_generator(const u32 state) {
    const u64 next = static_cast<u64>(state) * 1664525U + 1013904223U;
    const u32 result = static_cast<u32>(next);
    return result;
}

// A 32-bit linear congruential generator: deterministic call sizes.
struct Calls final {
    u32 state{11U};
    usize next(const usize limit) {
        state = advance_generator(state);
        const usize result = 1U + static_cast<usize>(state >> 8U) % limit;
        return result;
    }
};

struct Pair final {
    double input;
    double output;
};

// The sixteen pairs of the acceptance (rs_any3.cpp).
constexpr Pair pairs[] = {{44100, 48000},  {48000, 44100},  {96000, 48000}, {96000, 44100},
                          {192000, 44100}, {192000, 48000}, {88200, 44000}, {44100, 192000},
                          {48000, 32000},  {48000, 16000},  {8000, 48000},  {8000, 192000},
                          {192000, 8000},  {44100, 44100},  {44100, 22050}, {11025, 44100}};

bool make(const double input, const double output, const u32 channels, Resampler& resampler) {
    ResamplerConfig config{};
    config.channels = channels;
    config.input_rate = input;
    config.output_rate = output;
    const ResamplerRefusal refusal = Resampler::create(config, resampler);
    return refusal == ResamplerRefusal::none;
}

// Feeds `input` in random calls, flushes, returns the output.
std::vector<float> convert(Resampler& resampler, const std::vector<float>& input, const u32 channels, const double ratio,
                           const bool random_calls) {
    const usize frames = input.size() / channels;
    std::vector<float> output(channels * (static_cast<usize>(static_cast<double>(frames) / ratio) + 400000U));
    const usize capacity = output.size() / channels;
    Calls calls{};
    usize position = 0;
    usize produced = 0;
    while (position < frames) {
        usize count = random_calls ? calls.next(900) : frames - position;
        if (position + count > frames) count = frames - position;
        usize used = 0;
        produced += resampler.process(input.data() + channels * position, count, output.data() + channels * produced,
                                      capacity - produced, used);
        position += used;
        if (used == 0 && produced == capacity) break;
    }
    for (;;) {
        const usize flushed = resampler.flush(output.data() + channels * produced, capacity - produced);
        if (flushed == 0) break;
        produced += flushed;
    }
    output.resize(produced * channels);
    return output;
}

// The acceptance's tone run on one pair.
void tones_within_bounds(const Pair& pair) {
    const double input_rate = pair.input;
    const double output_rate = pair.output;
    const double ratio = input_rate / output_rate;
    const double band = (input_rate < output_rate ? input_rate : output_rate) / 2.0;
    const double pass = 20000.0 < 0.907 * band ? 20000.0 : 0.907 * band;
    Resampler resampler;
    CHECK(make(input_rate, output_rate, 2, resampler));
    if (!resampler.ready()) return;
    const usize frames = static_cast<usize>(input_rate * 1.5) & ~static_cast<usize>(1);
    const double placements[3][2] = {{0.02, 1.0}, {0.5, 0.75}, {0.25, 0.95}};
    double worst = 0.0;
    for (const double(&placement)[2] : placements) {
        const double left_hz = placement[0] * pass;
        const double right_hz = placement[1] * pass;
        std::vector<float> input(2 * frames);
        for (usize index = 0; index < frames; ++index) {
            input[2 * index] = static_cast<float>(std::sin(2.0 * pi * left_hz / input_rate * static_cast<double>(index) + phase));
            input[2 * index + 1] =
                static_cast<float>(std::sin(2.0 * pi * right_hz / input_rate * static_cast<double>(index) + phase));
        }
        resampler.reset();
        const std::vector<float> output = convert(resampler, input, 2, ratio, true);
        CHECK(resampler.ended());
        CHECK(resampler.invariant());
        const double latency = resampler.latency_in();
        const usize produced = output.size() / 2;
        const usize expected = static_cast<usize>(std::ceil((static_cast<double>(frames) + latency) / ratio));
        CHECK(produced + 1 >= expected && produced <= expected + 1);
        const usize first = static_cast<usize>((2.0 * latency + 2000.0) / ratio) + 16U;
        const usize last = static_cast<usize>((static_cast<double>(frames) - latency - 2000.0) / ratio);
        for (usize k = first; k < last && k < produced; ++k) {
            const double t = static_cast<double>(k) * ratio - latency;
            const double left = std::fabs(output[2 * k] - std::sin(2.0 * pi * left_hz / input_rate * t + phase));
            const double right = std::fabs(output[2 * k + 1] - std::sin(2.0 * pi * right_hz / input_rate * t + phase));
            if (left > worst) worst = left;
            if (right > worst) worst = right;
        }
    }
    const bool tones_ok = decibels(worst) <= -109.0;
    if (!tones_ok) std::fprintf(stderr, "  %g -> %g: tones %.1f dB\n", input_rate, output_rate, decibels(worst));
    CHECK(tones_ok);
    // A tone the output cannot hold.
    if (output_rate < input_rate) {
        const double hz = output_rate / 2.0 + 0.35 * (input_rate / 2.0 - output_rate / 2.0);
        std::vector<float> input(2 * frames);
        for (usize index = 0; index < frames; ++index) {
            const float value = static_cast<float>(std::sin(2.0 * pi * hz / input_rate * static_cast<double>(index) + phase));
            input[2 * index] = value;
            input[2 * index + 1] = value;
        }
        resampler.reset();
        const std::vector<float> output = convert(resampler, input, 2, ratio, false);
        const double latency = resampler.latency_in();
        const usize produced = output.size() / 2;
        double peak = 0.0;
        const usize first = static_cast<usize>((2.0 * latency + 2000.0) / ratio) + 16U;
        const usize margin = static_cast<usize>((latency + 2000.0) / ratio);
        for (usize k = first; k + margin < produced; ++k) {
            const double value = std::fabs(output[2 * k]);
            if (value > peak) peak = value;
        }
        const bool above_ok = decibels(peak) <= -126.0;
        if (!above_ok) std::fprintf(stderr, "  %g -> %g: above %.1f dB\n", input_rate, output_rate, decibels(peak));
        CHECK(above_ok);
    }
}

// A least-squares fit of one tone at `cycles` per output frame over the
// steady part of a mono run (rs_metrics3.cpp's fit).
struct Fit final {
    double amplitude;
    double residual_rms;
};

Fit fit_tone(const std::vector<float>& output, const double cycles, const double latency, const double ratio,
             const usize input_frames) {
    const usize first = static_cast<usize>((2.0 * latency + 3000.0) / ratio) + 64U;
    const usize last = static_cast<usize>((static_cast<double>(input_frames) - 2.0 * latency - 3000.0) / ratio);
    const double w = 2.0 * pi * cycles;
    double ss = 0.0;
    double sc = 0.0;
    double cc = 0.0;
    double ys = 0.0;
    double yc = 0.0;
    for (usize k = first; k < last && k < output.size(); ++k) {
        const double s = std::sin(w * static_cast<double>(k));
        const double c = std::cos(w * static_cast<double>(k));
        ss += s * s;
        sc += s * c;
        cc += c * c;
        ys += output[k] * s;
        yc += output[k] * c;
    }
    const double det = ss * cc - sc * sc;
    const double a = (ys * cc - yc * sc) / det;
    const double b = (yc * ss - ys * sc) / det;
    double energy = 0.0;
    usize count = 0;
    for (usize k = first; k < last && k < output.size(); ++k) {
        const double e = output[k] - a * std::sin(w * static_cast<double>(k)) - b * std::cos(w * static_cast<double>(k));
        energy += e * e;
        ++count;
    }
    const Fit result{std::sqrt(a * a + b * b), std::sqrt(energy / static_cast<double>(count == 0 ? 1 : count))};
    return result;
}

std::vector<float> mono_tone(const double rate, const double hz, const usize frames, const double amplitude) {
    std::vector<float> result(frames);
    for (usize index = 0; index < frames; ++index) {
        result[index] = static_cast<float>(amplitude * std::sin(2.0 * pi * hz / rate * static_cast<double>(index) + phase));
    }
    return result;
}

void snr_of(const double input_rate, const double output_rate) {
    const double ratio = input_rate / output_rate;
    const usize frames = static_cast<usize>(input_rate * 1.2) + 40000U;
    Resampler resampler;
    CHECK(make(input_rate, output_rate, 1, resampler));
    if (!resampler.ready()) return;
    const std::vector<float> output = convert(resampler, mono_tone(input_rate, 1000.0, frames, 0.9), 1, ratio, false);
    const Fit fit = fit_tone(output, 1000.0 / output_rate, resampler.latency_in(), ratio, frames);
    const double snr = decibels(fit.amplitude / std::sqrt(2.0) / fit.residual_rms);
    const bool snr_ok = snr >= 132.0;
    if (!snr_ok) std::fprintf(stderr, "  %g -> %g: SNR %.1f dB\n", input_rate, output_rate, snr);
    CHECK(snr_ok);
}

void passband_at(const double input_rate, const double output_rate, const double hz) {
    const double ratio = input_rate / output_rate;
    const usize short_frames = static_cast<usize>(input_rate * 0.5) + 40000U;
    Resampler resampler;
    CHECK(make(input_rate, output_rate, 1, resampler));
    if (!resampler.ready()) return;
    const std::vector<float> output = convert(resampler, mono_tone(input_rate, hz, short_frames, 0.9), 1, ratio, false);
    const Fit fit = fit_tone(output, hz / output_rate, resampler.latency_in(), ratio, short_frames);
    const double gain = decibels(fit.amplitude / 0.9);
    const bool flat = gain > -0.1 && gain < 0.1;
    if (!flat) std::fprintf(stderr, "  %g -> %g: %g Hz at %+.4f dB\n", input_rate, output_rate, hz, gain);
    CHECK(flat);
}

// The SNR, then 20 kHz and the band below it in steps of 2 kHz, each a case
// (`--shard K/N`, tests/shard.hpp).
void snr_and_passband(const double input_rate, const double output_rate, const bool passband) {
    if (stxlib_tests::next_case()) snr_of(input_rate, output_rate);
    if (!passband) return;
    for (double hz = 2000.0; hz <= 20000.0; hz += 2000.0) {
        if (stxlib_tests::next_case()) passband_at(input_rate, output_rate, hz);
    }
}

// The same input in one call and in random calls: the same samples.
void chunking_is_exact(const double input_rate, const double output_rate) {
    const double ratio = input_rate / output_rate;
    const usize frames = static_cast<usize>(input_rate * 0.25);
    std::vector<float> input(2 * frames);
    for (usize index = 0; index < frames; ++index) {
        input[2 * index] = static_cast<float>(std::sin(0.013 * static_cast<double>(index)));
        input[2 * index + 1] = static_cast<float>(std::cos(0.029 * static_cast<double>(index)));
    }
    Resampler whole;
    Resampler pieces;
    CHECK(make(input_rate, output_rate, 2, whole));
    CHECK(make(input_rate, output_rate, 2, pieces));
    if (!whole.ready() || !pieces.ready()) return;
    const std::vector<float> one = convert(whole, input, 2, ratio, false);
    const std::vector<float> many = convert(pieces, input, 2, ratio, true);
    CHECK(one.size() == many.size());
    bool same = one.size() == many.size();
    for (usize index = 0; same && index < one.size(); ++index) same = one[index] == many[index];
    CHECK(same);
}

// The clock: a ratio retuned within the drift control's range keeps the
// tone bound and produces frames at the new ratio.
void retuned_ratio(const double input_rate, const double output_rate) {
    const double nominal = input_rate / output_rate;
    const double offsets[] = {-1.0e-3, -2.5e-4, 2.5e-4, 1.0e-3};
    for (const double offset : offsets) {
        Resampler resampler;
        CHECK(make(input_rate, output_rate, 1, resampler));
        if (!resampler.ready()) return;
        const double ratio = nominal * (1.0 + offset);
        CHECK(resampler.set_ratio(ratio));
        const usize frames = static_cast<usize>(input_rate) + 40000U;
        const double hz = 1000.0;
        const std::vector<float> input = mono_tone(input_rate, hz, frames, 0.9);
        const std::vector<float> output = convert(resampler, input, 1, ratio, true);
        CHECK(resampler.invariant());
        const double latency = resampler.latency_in();
        const usize expected = static_cast<usize>(std::ceil((static_cast<double>(frames) + latency) / ratio));
        CHECK(output.size() + 2 >= expected && output.size() <= expected + 2);
        // The output reads the input at `ratio` per frame: a 1 kHz input
        // tone is at hz * ratio / input_rate cycles per output frame.
        const Fit fit = fit_tone(output, hz * ratio / input_rate, latency, ratio, frames);
        const double error = decibels(fit.residual_rms);
        const bool clean = error <= -115.0;
        if (!clean) std::fprintf(stderr, "  %g -> %g at %+g: residual %.1f dB\n", input_rate, output_rate, offset, error);
        CHECK(clean);
    }
}

// A noisy, loud and quiet input: a tone, white noise from the generator,
// and stretches near and below the quiet floor (2^-40) and subnormal, so
// the tiers meet every path (the quiet floor, both phases, every tail).
std::vector<float> hard_input(const usize frames, const u32 channels) {
    std::vector<float> input(static_cast<usize>(channels) * frames);
    u32 state = 7U;
    for (usize index = 0; index < frames; ++index) {
        for (u32 channel = 0; channel < channels; ++channel) {
            state = advance_generator(state);
            const double noise = static_cast<double>(state >> 8U) / 16777216.0 - 0.5;
            double value = 0.6 * std::sin(0.0137 * static_cast<double>(index) * (1.0 + channel)) + 0.3 * noise;
            const usize stretch = (index / 997U) % 4U;
            if (stretch == 1U) value *= 1.0e-12; // about 2^-40
            if (stretch == 2U) value *= 1.0e-40; // subnormal floats
            input[static_cast<usize>(channels) * index + channel] = static_cast<float>(value);
        }
    }
    return input;
}

bool same_bits(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size()) return false;
    for (usize index = 0; index < a.size(); ++index) {
        u32 x = 0;
        u32 y = 0;
        std::memcpy(&x, &a[index], sizeof(x));
        std::memcpy(&y, &b[index], sizeof(y));
        if (x != y) return false;
    }
    return true;
}

// The class: a SIMD tier that differs from the scalar reference in any bit
// (an operation reordered, a fused multiply-add, a lane shuffled wrong, a
// tail mishandled). Every tier this machine runs, on every rate pair of
// the acceptance, mono and stereo, in random calls.
void tiers_bit_identical() {
    const stxlib::simd::Level top = stxlib::simd::hardware_level();
    const stxlib::simd::Level tiers[3] = {stxlib::simd::Level::scalar, stxlib::simd::Level::vector128,
                                          stxlib::simd::Level::avx2_fma};
    constexpr stxlib::simd::Path paths[] = {stxlib::simd::Path::intrinsics, stxlib::simd::Path::autovectorized};
    for (const Pair& pair : pairs) {
        for (u32 channels = 1; channels <= 2; ++channels) {
            // Each rate pair and channel count is a case (`--shard K/N`).
            if (!stxlib_tests::next_case()) continue;
            ResamplerConfig config{};
            config.channels = channels;
            config.input_rate = pair.input;
            config.output_rate = pair.output;
            const std::vector<float> input = hard_input(static_cast<usize>(pair.input * 0.2), channels);
            Resampler reference;
            CHECK(Resampler::create_at(config, stxlib::simd::Level::scalar, reference) == ResamplerRefusal::none);
            if (!reference.ready()) continue;
            const std::vector<float> expected = convert(reference, input, channels, pair.input / pair.output, true);
            for (const stxlib::simd::Level tier : tiers) {
                if (static_cast<u32>(tier) > static_cast<u32>(top) || tier == stxlib::simd::Level::scalar) continue;
                for (const stxlib::simd::Path path : paths) {
                    Resampler tiered{};
                    CHECK(Resampler::create_at(config, tier, path, tiered) == ResamplerRefusal::none);
                    if (!tiered.ready()) continue;
                    const std::vector<float> got = convert(tiered, input, channels, pair.input / pair.output, true);
                    const bool same = same_bits(expected, got);
                    if (!same) {
                        std::fprintf(stderr, "  tier %u path %u differs on %g -> %g, %u channels\n",
                                     static_cast<u32>(tiered.level()), static_cast<u32>(path), pair.input,
                                     pair.output, channels);
                    }
                    CHECK(same);
                }
            }
        }
    }
}

// The class: the two channels of a stereo run interfering (a lane of one
// channel read into the other, a shared accumulator, an offset scaled by
// the wrong channel count). Each channel of a stereo run is, bit for bit,
// the mono run of that channel.
void stereo_is_two_monos(const double input_rate, const double output_rate) {
    const usize frames = static_cast<usize>(input_rate * 0.2);
    const std::vector<float> stereo_input = hard_input(frames, 2);
    std::vector<float> left_input(frames);
    std::vector<float> right_input(frames);
    for (usize index = 0; index < frames; ++index) {
        left_input[index] = stereo_input[2 * index];
        right_input[index] = stereo_input[2 * index + 1];
    }
    Resampler stereo;
    Resampler left;
    Resampler right;
    CHECK(make(input_rate, output_rate, 2, stereo));
    CHECK(make(input_rate, output_rate, 1, left));
    CHECK(make(input_rate, output_rate, 1, right));
    if (!stereo.ready() || !left.ready() || !right.ready()) return;
    const double ratio = input_rate / output_rate;
    const std::vector<float> both = convert(stereo, stereo_input, 2, ratio, true);
    const std::vector<float> one = convert(left, left_input, 1, ratio, true);
    const std::vector<float> two = convert(right, right_input, 1, ratio, true);
    CHECK(both.size() == 2 * one.size() && one.size() == two.size());
    if (both.size() != 2 * one.size() || one.size() != two.size()) return;
    std::vector<float> split_left(one.size());
    std::vector<float> split_right(one.size());
    for (usize index = 0; index < one.size(); ++index) {
        split_left[index] = both[2 * index];
        split_right[index] = both[2 * index + 1];
    }
    CHECK(same_bits(split_left, one));
    CHECK(same_bits(split_right, two));
}

// The class: a subnormal reaching a FIFO or the output (house style A1
// rule 4: none is ever made). Input full of subnormals and values just above
// them, every pair: no output value is subnormal.
void no_subnormal_output() {
    for (const Pair& pair : pairs) {
        Resampler resampler;
        CHECK(make(pair.input, pair.output, 2, resampler));
        if (!resampler.ready()) continue;
        const std::vector<float> input = hard_input(static_cast<usize>(pair.input * 0.2), 2);
        const std::vector<float> output = convert(resampler, input, 2, pair.input / pair.output, true);
        usize subnormals = 0;
        for (const float value : output) {
            if (value != 0.0F && std::fpclassify(value) == FP_SUBNORMAL) ++subnormals;
        }
        if (subnormals != 0) std::fprintf(stderr, "  %g -> %g: %zu subnormal outputs\n", pair.input, pair.output, subnormals);
        CHECK(subnormals == 0);
    }
}

} // namespace

// The delay convert_rate leaves, in output frames: the resampler's delay
// less the whole frames it drops.
double residual_delay(const u32 input_rate, const u32 output_rate) {
    Resampler resampler;
    CHECK(make(static_cast<double>(input_rate), static_cast<double>(output_rate), 2, resampler));
    const double ratio = static_cast<double>(input_rate) / static_cast<double>(output_rate);
    const double delay = resampler.latency_in() / ratio;
    const double dropped = static_cast<double>(static_cast<usize>(delay + 0.5));
    const double result = delay - dropped;
    return result;
}

void whole_buffer_conversion(const u32 input_rate, const u32 output_rate) {
    const usize frames = input_rate / 5U;
    const double tones[2] = {1000.0, 7000.0};
    std::vector<float> input(2 * frames);
    for (usize index = 0; index < frames; ++index) {
        for (usize channel = 0; channel < 2; ++channel) {
            const double angle = 2.0 * pi * tones[channel] / static_cast<double>(input_rate) * static_cast<double>(index);
            input[2 * index + channel] = static_cast<float>(0.5 * std::sin(angle + phase));
        }
    }
    const u64 wanted = stxlib::audio::converted_frames(frames, input_rate, output_rate);
    const u64 product = static_cast<u64>(frames) * output_rate;
    CHECK(wanted == (product + input_rate - 1U) / input_rate);
    std::vector<float> output(2 * static_cast<usize>(wanted) + 2, 7.0F);
    const stxlib::View<float> source(input.data(), input.size());
    const stxlib::MutableView<float> target(output.data(), output.size());
    const stxlib::OperationStatus converted = stxlib::audio::convert_rate(source, 2, input_rate, output_rate, target);
    CHECK(converted.succeeded());
    if (!converted.succeeded()) return;
    CHECK(output[2 * static_cast<usize>(wanted)] == 7.0F && output[2 * static_cast<usize>(wanted) + 1] == 7.0F);
    const double residual = input_rate == output_rate ? 0.0 : residual_delay(input_rate, output_rate);
    // Away from the edges, where the filters ring on the clip's step.
    const usize margin = output_rate / 100U;
    double worst = 0.0;
    for (usize index = margin; index + margin < static_cast<usize>(wanted); ++index) {
        for (usize channel = 0; channel < 2; ++channel) {
            const double time = (static_cast<double>(index) - residual) / static_cast<double>(output_rate);
            const double ideal = 0.5 * std::sin(2.0 * pi * tones[channel] * time + phase);
            const double error = std::fabs(static_cast<double>(output[2 * index + channel]) - ideal);
            if (error > worst) worst = error;
        }
    }
    CHECK(decibels(worst / 0.5) <= -90.0);
}

void whole_buffer_refusals() {
    std::vector<float> input(96, 0.25F);
    std::vector<float> output(200, 7.0F);
    const stxlib::View<float> source(input.data(), input.size());
    const stxlib::MutableView<float> target(output.data(), output.size());
    const stxlib::MutableView<float> short_target(output.data(), 2 * 52 - 2);
    CHECK(stxlib::audio::convert_rate(source, 3, 48000, 48000, target).failed());
    CHECK(stxlib::audio::convert_rate(source, 0, 48000, 48000, target).failed());
    CHECK(stxlib::audio::convert_rate(source, 2, 22050, 48000, target).failed());
    CHECK(stxlib::audio::convert_rate(source, 2, 48000, 384000, target).failed());
    const stxlib::View<float> ragged(input.data(), 95);
    CHECK(stxlib::audio::convert_rate(ragged, 2, 44100, 48000, target).failed());
    // 48 frames at 44.1 -> 48 kHz are 53 frames; 51 do not hold them.
    CHECK(stxlib::audio::converted_frames(48, 44100, 48000) == 53U);
    CHECK(stxlib::audio::convert_rate(source, 2, 44100, 48000, short_target).failed());
    bool untouched = true;
    for (const float sample : output) untouched = untouched && sample == 7.0F;
    CHECK(untouched);
    CHECK(stxlib::audio::converted_frames(10, 8000, 48000) == 0U);
    CHECK(stxlib::audio::converted_frames(static_cast<u64>(1) << 50U, 48000, 44100) == 0U);
    const stxlib::View<float> empty{};
    CHECK(stxlib::audio::convert_rate(empty, 2, 44100, 48000, target).succeeded());
}

namespace {

// The parts ctest runs side by side (STXlib CI budget: a test under a
// minute; the whole program took 170 s under TSan, 2026-12-20). With no
// argument every part runs, in this order; `--part NAME` runs one. The
// parts together run every check of the whole.
constexpr u32 device_rates[] = {44100, 48000, 88200, 96000, 176400, 192000};
constexpr usize tone_parts = 4;
constexpr usize whole_buffer_parts = 3;

void tones_part(const usize part) {
    // Pair k in part k % 4: the heavy 192 kHz pairs spread over the parts.
    for (usize index = part; index < sizeof(pairs) / sizeof(pairs[0]); index += tone_parts) tones_within_bounds(pairs[index]);
}

void whole_buffer_part(const usize part) {
    // Two input rates per part, every output rate.
    for (usize index = part; index < sizeof(device_rates) / sizeof(device_rates[0]); index += whole_buffer_parts) {
        for (const u32 output_rate : device_rates) whole_buffer_conversion(device_rates[index], output_rate);
    }
    if (part == 0) whole_buffer_refusals();
}

// Each check a case (`--shard K/N`).
void stereo_and_floor() {
    if (stxlib_tests::next_case()) stereo_is_two_monos(48000.0, 44100.0);
    if (stxlib_tests::next_case()) stereo_is_two_monos(44100.0, 48000.0);
    if (stxlib_tests::next_case()) stereo_is_two_monos(192000.0, 44100.0);
    if (stxlib_tests::next_case()) no_subnormal_output();
}

void snr_part() {
    snr_and_passband(44100.0, 48000.0, true);
    snr_and_passband(48000.0, 44100.0, true);
    snr_and_passband(48000.0, 48000.0, false);
    snr_and_passband(96000.0, 48000.0, false);
}

void chunking_and_clock() {
    chunking_is_exact(44100.0, 48000.0);
    chunking_is_exact(48000.0, 44100.0);
    chunking_is_exact(192000.0, 44100.0);
    retuned_ratio(48000.0, 48000.0);
    retuned_ratio(44100.0, 48000.0);
}

template <usize Index>
void run_tones() {
    static_assert(Index < tone_parts);
    tones_part(Index);
}

template <usize Index>
void run_whole_buffer() {
    static_assert(Index < whole_buffer_parts);
    whole_buffer_part(Index);
}

struct Part final {
    const char* name;
    void (*run)();
};

constexpr Part parts[] = {
    {"tiers", tiers_bit_identical},
    {"stereo", stereo_and_floor},
    {"tones-1", run_tones<0>},
    {"tones-2", run_tones<1>},
    {"tones-3", run_tones<2>},
    {"tones-4", run_tones<3>},
    {"snr", snr_part},
    {"chunking", chunking_and_clock},
    {"whole-1", run_whole_buffer<0>},
    {"whole-2", run_whole_buffer<1>},
    {"whole-3", run_whole_buffer<2>},
};

} // namespace

int main(const int argument_count, char** const arguments) {
    if (argument_count == 1) {
        for (const Part& part : parts) part.run();
        return stxlib_tests::finish("stxlib_audio_resampler_tests");
    }
    // `--part NAME`, and `--shard K/N` too (tests/shard.hpp, cases dealt:
    // tiers, stereo and snr deal theirs; a part with no cases would run
    // whole in every part, so CMakeLists.txt shards only those three).
    const bool sharded = argument_count == 5 && std::strcmp(arguments[3], "--shard") == 0;
    if ((argument_count == 3 || sharded) && std::strcmp(arguments[1], "--part") == 0 &&
        stxlib_tests::take_case_shard(argument_count, arguments)) {
        for (const Part& part : parts) {
            if (std::strcmp(arguments[2], part.name) != 0) continue;
            part.run();
            if (sharded) stxlib_tests::case_report("stxlib_audio_resampler_tests");
            return stxlib_tests::finish("stxlib_audio_resampler_tests");
        }
    }
    std::fprintf(stderr, "usage: stxlib_audio_resampler_tests [--part tiers|stereo|tones-1..4|snr|chunking|whole-1..3 "
                         "[--shard K/N]]\n");
    return 2;
}
