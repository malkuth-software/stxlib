// stxlib::audio::Resampler (audio.hpp): the streams' resampler
// (resampler.hpp) behind the membrane, for the mixer.

#include "stxlib/audio.hpp"

#include "stxlib/memory.hpp"

#include "audio/resampler.hpp"
#include "core/host_failure.hpp"

#include <new>

namespace stxlib::audio {

struct Resampler::State final {
    detail::Resampler resampler{};
};

namespace {

OperationResult<Resampler> refused(const TextView field) noexcept {
    const ErrorRecord record =
        ErrorRecord::make(ErrorKind::invalid_argument, "stxlib.audio.resampler.create", ErrorDetail{.message = field});
    return OperationResult<Resampler>::failure(record);
}

} // namespace

OperationResult<Resampler> Resampler::create(const ResamplerSetup& setup) noexcept {
    const detail::ResamplerConfig config{.channels = setup.channels,
                                         .input_rate = setup.input_rate,
                                         .output_rate = setup.output_rate,
                                         .pass_hz = setup.pass_hz,
                                         .target_db = setup.target_db};
    void* const block = memory::allocate(sizeof(State), alignof(State));
    if (block == nullptr) {
        return OperationResult<Resampler>::failure(
            ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.audio.resampler.create"));
    }
    State* const state = ::new (block) State();
    const detail::ResamplerRefusal refusal = detail::Resampler::create(config, (*state).resampler);
    if (refusal != detail::ResamplerRefusal::none) {
        (*state).~State();
        memory::release(state);
        switch (refusal) {
        case detail::ResamplerRefusal::channels:
            return refused("channels");
        case detail::ResamplerRefusal::rate:
            return refused("rate");
        case detail::ResamplerRefusal::ratio:
            return refused("ratio");
        case detail::ResamplerRefusal::pass_band:
            return refused("pass band");
        case detail::ResamplerRefusal::target:
            return refused("target");
        case detail::ResamplerRefusal::design_out_of_reach:
            return refused("design out of reach");
        case detail::ResamplerRefusal::out_of_memory:
        case detail::ResamplerRefusal::none:
            break;
        }
        return OperationResult<Resampler>::failure(
            ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.audio.resampler.create"));
    }
    Resampler result(state);
    return OperationResult<Resampler>::success(static_cast<Resampler&&>(result));
}

Resampler::~Resampler() { close(); }

Resampler& Resampler::operator=(Resampler&& other) noexcept {
    if (this != &other) {
        close();
        state_ = other.state_;
        other.state_ = nullptr;
    }
    return *this;
}

void Resampler::close() noexcept {
    if (state_ == nullptr) return;
    // Let go first, then release (termination frees nothing twice).
    State* const state = state_;
    state_ = nullptr;
    (*state).~State();
    memory::release(state);
}

u32 Resampler::channels() const noexcept {
    if (state_ == nullptr) return 0;
    return (*state_).resampler.channels();
}

usize Resampler::process(const View<float> input, const MutableView<float> output, usize& consumed) noexcept {
    consumed = 0;
    if (state_ == nullptr) return 0;
    detail::Resampler& resampler = (*state_).resampler;
    const usize channels = resampler.channels();
    const usize frames = input.count() / channels;
    const usize capacity = output.count() / channels;
    const usize result = resampler.process(input.data(), frames, output.data(), capacity, consumed);
    return result;
}

usize Resampler::flush(const MutableView<float> output) noexcept {
    if (state_ == nullptr) return 0;
    detail::Resampler& resampler = (*state_).resampler;
    const usize result = resampler.flush(output.data(), output.count() / resampler.channels());
    return result;
}

void Resampler::reset() noexcept {
    if (state_ == nullptr) return;
    (*state_).resampler.reset();
}

bool Resampler::set_ratio(const double input_per_output) noexcept {
    if (state_ == nullptr) return false;
    detail::Resampler& resampler = (*state_).resampler;
    const double nominal = resampler.nominal_ratio();
    if (!(input_per_output >= nominal / 2.0 && input_per_output <= nominal * 2.0)) return false;
    const bool result = resampler.set_ratio(input_per_output);
    return result;
}

double Resampler::latency_frames() const noexcept {
    if (state_ == nullptr) return 0.0;
    return (*state_).resampler.latency_in();
}

} // namespace stxlib::audio
