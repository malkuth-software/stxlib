// stxlib_audio_probe: stxlib::audio on a real host, for people. The
// integrator runs it on each machine (the M4, the NUC, RAVEN, Shadow) and
// listens; it checks nothing itself. Public API only (audio.hpp).
//
//   stxlib_audio_probe [--backend NAME] [list | tone | duplex | all]
//
//   list    every device the backend offers, defaults marked
//   tone    two seconds of 440 Hz on the default output (callback stream),
//           then two seconds of 660 Hz through a BlockingStream
//   duplex  three seconds captured and played back a second later (one
//           duplex stream), then the capture alone for one second
//   all     (the default) list, tone, duplex
//
// After each stream it prints the stream's facts (backend, formats,
// periods, inventory, latency) and counters (blocks, underflows, overflows,
// the inventory's moves, losses and changes). NAME is one of automatic,
// null, pulse, alsa, wasapi, core_audio, web_audio, oss, haiku.

#include "stxlib/audio.hpp"
#include "stxlib/clocks.hpp"
#include "stxlib/error.hpp"
#include "stxlib/threads.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using stxlib::Duration;
using stxlib::ErrorRecord;
using stxlib::MutableView;
using stxlib::OperationResult;
using stxlib::OperationStatus;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using stxlib::View;
namespace audio = stxlib::audio;

constexpr double two_pi = 6.283185307179586;

void print_text(const stxlib::TextView text) { std::fwrite(text.data(), 1, text.count(), stdout); }

void print_record(const char* const what, const ErrorRecord& record) {
    std::printf("%s: failed, ", what);
    print_text(stxlib::error_kind_name(record.kind()));
    if (!record.message().empty()) {
        std::printf(" (");
        print_text(record.message());
        std::printf(")");
    }
    const stxlib::ForeignCode foreign = record.foreign();
    if (foreign.present()) {
        std::printf(", foreign family %u code %lld", static_cast<unsigned>(foreign.family()),
                    static_cast<long long>(foreign.value()));
    }
    std::printf("\n");
}

double milliseconds(const Duration duration) { return static_cast<double>(duration.count_nanoseconds()) / 1.0e6; }

void print_facts(const audio::StreamFacts& facts) {
    std::printf("  backend ");
    print_text(audio::backend_name(facts.backend));
    std::printf("\n");
    if (facts.output_rate != 0) {
        std::printf("  output: %u Hz, %u ch, ", facts.output_rate, facts.output_channels);
        print_text(audio::sample_format_name(facts.output_format));
        std::printf(", period %u, inventory %u of %u frames, latency %.2f ms\n", facts.output_period_frames,
                    facts.output_inventory_frames, facts.output_inventory_ceiling, milliseconds(facts.output_latency));
    }
    if (facts.input_rate != 0) {
        std::printf("  input: %u Hz, %u ch, ", facts.input_rate, facts.input_channels);
        print_text(audio::sample_format_name(facts.input_format));
        std::printf(", period %u, inventory %u of %u frames, latency %.2f ms\n", facts.input_period_frames,
                    facts.input_inventory_frames, facts.input_inventory_ceiling, milliseconds(facts.input_latency));
    }
}

void print_counters(const audio::StreamCounters& counters) {
    std::printf("  blocks %llu, frames %llu\n", static_cast<unsigned long long>(counters.blocks),
                static_cast<unsigned long long>(counters.frames));
    std::printf("  output underflows %llu, input overflows %llu, input underflows %llu\n",
                static_cast<unsigned long long>(counters.output_underflows),
                static_cast<unsigned long long>(counters.input_overflows),
                static_cast<unsigned long long>(counters.input_underflows));
    std::printf("  inventory: output +%llu -%llu, input +%llu -%llu\n",
                static_cast<unsigned long long>(counters.output_inventory_raises),
                static_cast<unsigned long long>(counters.output_inventory_lowers),
                static_cast<unsigned long long>(counters.input_inventory_raises),
                static_cast<unsigned long long>(counters.input_inventory_lowers));
    std::printf("  blocking: output short %llu, input dropped %llu; losses %llu, changes %llu\n",
                static_cast<unsigned long long>(counters.blocking_output_short),
                static_cast<unsigned long long>(counters.blocking_input_dropped),
                static_cast<unsigned long long>(counters.device_losses),
                static_cast<unsigned long long>(counters.device_changes));
}

bool backend_of(const char* const name, audio::Backend& backend) {
    const audio::Backend all[] = {audio::Backend::automatic, audio::Backend::null,      audio::Backend::pulse,
                                  audio::Backend::alsa,      audio::Backend::wasapi,    audio::Backend::core_audio,
                                  audio::Backend::web_audio, audio::Backend::oss,       audio::Backend::haiku};
    for (const audio::Backend candidate : all) {
        const stxlib::TextView text = audio::backend_name(candidate);
        if (text.count() == std::strlen(name) && std::memcmp(text.data(), name, text.count()) == 0) {
            backend = candidate;
            return true;
        }
    }
    return false;
}

void list(const audio::Backend backend) {
    audio::DeviceList devices;
    const OperationStatus listed = audio::list_devices(backend, devices);
    std::printf("devices:\n");
    if (listed.failed()) {
        print_record("list_devices", *listed.error());
        return;
    }
    for (usize index = 0; index < devices.count(); ++index) {
        const audio::DeviceInfo& device = devices[index];
        std::printf("  %s %s ", device.is_default ? "*" : " ",
                    device.direction == audio::Direction::playback ? "out" : "in ");
        print_text(device.name.view());
        std::printf("  [");
        print_text(device.id.view());
        std::printf("] %u ch, %u Hz\n", device.channels, device.rate);
    }
    if (devices.truncated()) std::printf("  (more devices than the list holds)\n");
}

struct Tone final {
    double phase{0.0};
    double step{0.0};
    u32 channels{2};
};

audio::BlockAnswer play_tone(void* const context, const audio::Block& block, const View<float> input,
                             const MutableView<float> output) noexcept {
    Tone& tone = *static_cast<Tone*>(context);
    static_cast<void>(input);
    for (u32 frame = 0; frame < block.frames; ++frame) {
        const float sample = static_cast<float>(0.2 * std::sin(tone.phase));
        tone.phase += tone.step;
        if (tone.phase > two_pi) tone.phase -= two_pi;
        for (u32 channel = 0; channel < tone.channels; ++channel) output.data()[frame * tone.channels + channel] = sample;
    }
    return audio::BlockAnswer::carry_on;
}

void tone(const audio::Backend backend) {
    std::printf("tone: 440 Hz, callback stream\n");
    audio::StreamConfig config{};
    config.backend = backend;
    config.application_name = "stxlib_audio_probe";
    Tone state{};
    state.step = two_pi * 440.0 / static_cast<double>(config.rate);
    const audio::StreamCallbacks callbacks{.context = &state, .process = &play_tone};
    {
        OperationResult<audio::Stream> opened = audio::Stream::open(config, callbacks);
        if (opened.failed()) {
            print_record("Stream::open", *opened.error());
        } else {
            audio::Stream& stream = *opened.value();
            print_facts(stream.facts());
            const OperationStatus started = stream.start();
            if (started.failed()) print_record("start", *started.error());
            stxlib::sleep_for(Duration::seconds(2));
            print_facts(stream.facts());
            static_cast<void>(stream.stop());
            print_counters(stream.counters());
        }
    }
    std::printf("tone: 660 Hz, BlockingStream\n");
    OperationResult<audio::BlockingStream> opened = audio::BlockingStream::open(config);
    if (opened.failed()) {
        print_record("BlockingStream::open", *opened.error());
        return;
    }
    audio::BlockingStream& stream = *opened.value();
    const OperationStatus started = stream.start();
    if (started.failed()) print_record("start", *started.error());
    std::vector<float> frames(2U * config.rate * 2U);
    double phase = 0.0;
    for (usize frame = 0; frame < frames.size() / 2U; ++frame) {
        const float sample = static_cast<float>(0.2 * std::sin(phase));
        phase += two_pi * 660.0 / static_cast<double>(config.rate);
        frames[2U * frame] = sample;
        frames[2U * frame + 1U] = sample;
    }
    const OperationResult<usize> wrote = stream.write(View<float>(frames.data(), frames.size()), Duration::seconds(5));
    if (wrote.failed()) {
        print_record("write", *wrote.error());
    } else {
        std::printf("  wrote %zu frames\n", *wrote.value());
    }
    print_facts(stream.facts());
    static_cast<void>(stream.stop());
    print_counters(stream.counters());
}

// Captured input goes out a second later: a delay line of one second.
struct Echo final {
    std::vector<float> line;
    usize at{0};
};

audio::BlockAnswer echo(void* const context, const audio::Block& block, const View<float> input,
                        const MutableView<float> output) noexcept {
    Echo& state = *static_cast<Echo*>(context);
    const usize samples = static_cast<usize>(block.frames) * 2U;
    for (usize index = 0; index < samples; ++index) {
        output.data()[index] = state.line[state.at];
        state.line[state.at] = index < input.count() ? input.data()[index] : 0.0F;
        state.at = state.at + 1U == state.line.size() ? 0U : state.at + 1U;
    }
    return audio::BlockAnswer::carry_on;
}

audio::BlockAnswer meter(void* const context, const audio::Block& block, const View<float> input,
                         const MutableView<float> output) noexcept {
    double& peak = *static_cast<double*>(context);
    static_cast<void>(block);
    static_cast<void>(output);
    for (usize index = 0; index < input.count(); ++index) {
        const double value = std::fabs(static_cast<double>(input.data()[index]));
        if (value > peak) peak = value;
    }
    return audio::BlockAnswer::carry_on;
}

void duplex(const audio::Backend backend) {
    std::printf("duplex: capture played back one second later, three seconds\n");
    audio::StreamConfig config{};
    config.backend = backend;
    config.input_channels = 2;
    config.application_name = "stxlib_audio_probe";
    {
        Echo state{};
        state.line.assign(2U * config.rate, 0.0F);
        const audio::StreamCallbacks callbacks{.context = &state, .process = &echo};
        OperationResult<audio::Stream> opened = audio::Stream::open(config, callbacks);
        if (opened.failed()) {
            print_record("Stream::open", *opened.error());
        } else {
            audio::Stream& stream = *opened.value();
            const OperationStatus started = stream.start();
            if (started.failed()) print_record("start", *started.error());
            stxlib::sleep_for(Duration::seconds(3));
            print_facts(stream.facts());
            static_cast<void>(stream.abort());
            print_counters(stream.counters());
        }
    }
    std::printf("capture only: one second, peak level\n");
    config.output_channels = 0;
    double peak = 0.0;
    const audio::StreamCallbacks callbacks{.context = &peak, .process = &meter};
    OperationResult<audio::Stream> opened = audio::Stream::open(config, callbacks);
    if (opened.failed()) {
        print_record("Stream::open", *opened.error());
        return;
    }
    audio::Stream& stream = *opened.value();
    const OperationStatus started = stream.start();
    if (started.failed()) print_record("start", *started.error());
    stxlib::sleep_for(Duration::seconds(1));
    static_cast<void>(stream.abort());
    print_facts(stream.facts());
    print_counters(stream.counters());
    std::printf("  peak %.4f (%.1f dBFS)\n", peak, peak > 0.0 ? 20.0 * std::log10(peak) : -999.0);
}

} // namespace

int main(const int argument_count, char** const arguments) {
    audio::Backend backend = audio::Backend::automatic;
    const char* mode = "all";
    for (int index = 1; index < argument_count; ++index) {
        if (std::strcmp(arguments[index], "--backend") == 0 && index + 1 < argument_count) {
            if (!backend_of(arguments[index + 1], backend)) {
                std::fprintf(stderr, "unknown backend %s\n", arguments[index + 1]);
                return 2;
            }
            ++index;
        } else {
            mode = arguments[index];
        }
    }
    const bool all = std::strcmp(mode, "all") == 0;
    if (all || std::strcmp(mode, "list") == 0) list(backend);
    if (all || std::strcmp(mode, "tone") == 0) tone(backend);
    if (all || std::strcmp(mode, "duplex") == 0) duplex(backend);
    if (!all && std::strcmp(mode, "list") != 0 && std::strcmp(mode, "tone") != 0 && std::strcmp(mode, "duplex") != 0) {
        std::fprintf(stderr, "usage: stxlib_audio_probe [--backend NAME] [list | tone | duplex | all]\n");
        return 2;
    }
    return 0;
}
