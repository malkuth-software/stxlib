// Whole-buffer rate conversion (audio.hpp, convert_rate): the streams'
// resampler run once over a recorded sound.
//
// The resampler delays its input by latency_in() input frames, so its first
// latency_in() / ratio output frames are the filters filling; they are read
// into a small scratch and dropped, and the flush then gives the tail they
// pushed out. The output is exactly converted_frames frames: a flush that
// ends a frame short (the delay's rounding) leaves silence in the last one.

#include "stxlib/audio.hpp"

#include "audio/resampler.hpp"

namespace stxlib::audio {

namespace {

OperationStatus invalid(const TextView field) noexcept {
    const ErrorRecord record = ErrorRecord::make(ErrorKind::invalid_argument, "stxlib.audio.convert_rate",
                                                 ErrorDetail{.message = field});
    return OperationStatus::failure(record);
}

OperationStatus exhausted() noexcept {
    const ErrorRecord record = ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.audio.convert_rate");
    return OperationStatus::failure(record);
}

bool rate_admitted(const u32 rate) noexcept { return rate >= minimum_rate && rate <= maximum_rate; }

// Frames of filter fill read and dropped per call.
constexpr usize scratch_frames = 256;

} // namespace

u64 converted_frames_t::operator()(const u64 frames, const u32 input_rate, const u32 output_rate) const noexcept {
    if (!rate_admitted(input_rate) || !rate_admitted(output_rate)) return 0;
    // maximum_rate < 2^18, so frames below 2^45 keep the product inside 64 bits.
    constexpr u64 largest_frames = static_cast<u64>(1) << 45U;
    if (frames >= largest_frames) return 0;
    const u64 product = frames * output_rate;
    const u64 result = (product + input_rate - 1U) / input_rate;
    return result;
}

OperationStatus convert_rate_t::operator()(const View<float> input, const u32 channels, const u32 input_rate,
                                           const u32 output_rate, const MutableView<float> output) const noexcept {
    if (channels == 0 || channels > maximum_channels) return invalid("channels");
    if (!rate_admitted(input_rate)) return invalid("input rate");
    if (!rate_admitted(output_rate)) return invalid("output rate");
    if (input.count() % channels != 0) return invalid("input frames");
    const usize frames = input.count() / channels;
    const u64 wanted = converted_frames(frames, input_rate, output_rate);
    if (frames != 0 && wanted == 0) return invalid("input frames");
    if (output.count() / channels < wanted) return invalid("output capacity");
    const usize wanted_frames = static_cast<usize>(wanted);
    if (input_rate == output_rate) {
        const usize samples = frames * channels;
        for (usize index = 0; index < samples; ++index) output[index] = input[index];
        return OperationStatus::success();
    }

    detail::Resampler resampler;
    const detail::ResamplerConfig config{.channels = channels,
                                         .input_rate = static_cast<double>(input_rate),
                                         .output_rate = static_cast<double>(output_rate)};
    const detail::ResamplerRefusal refusal = detail::Resampler::create(config, resampler);
    if (refusal == detail::ResamplerRefusal::out_of_memory) return exhausted();
    if (refusal != detail::ResamplerRefusal::none) return invalid("rate pair");

    // The delay in output frames, rounded to the nearest frame.
    const double ratio = static_cast<double>(input_rate) / static_cast<double>(output_rate);
    const double delay = resampler.latency_in() / ratio + 0.5;
    usize skip = delay > 0.0 ? static_cast<usize>(delay) : 0;

    float scratch[scratch_frames * maximum_channels];
    const float* const source = input.data();
    float* const destination = output.data();
    usize position = 0;
    usize written = 0;
    while (written < wanted_frames) {
        float* target = destination + written * channels;
        usize capacity = wanted_frames - written;
        if (skip != 0) {
            target = MutableView<float>(scratch).data();
            capacity = skip < scratch_frames ? skip : scratch_frames;
        }
        usize produced = 0;
        if (position < frames) {
            usize used = 0;
            produced = resampler.process(source + position * channels, frames - position, target, capacity, used);
            position += used;
        } else {
            produced = resampler.flush(target, capacity);
            if (produced == 0) break;
        }
        if (skip != 0) {
            skip -= produced;
        } else {
            written += produced;
        }
    }
    // The flush ended before the last frame (the delay's rounding): silence.
    const usize total = wanted_frames * channels;
    for (usize index = written * channels; index < total; ++index) destination[index] = 0.0F;
    return OperationStatus::success();
}

} // namespace stxlib::audio
