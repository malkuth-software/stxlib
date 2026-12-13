// The stream state machine and the backends' signal maps (machine.hpp).

#include "audio/machine.hpp"

namespace stxlib::audio::detail {

namespace {

constexpr Transition to(const StreamState next, const MachineAction action) noexcept {
    const Transition result{next, action};
    return result;
}

// A lost device: a default-following direction is moved to the new
// default, a named one is lost.
constexpr Transition on_loss(const StreamState state, const bool follows_default) noexcept {
    if (follows_default) return to(state, MachineAction::reroute);
    return to(StreamState::lost, MachineAction::report_lost);
}

Transition from_stopped(const MachineInput input, const bool follows_default) noexcept {
    switch (input) {
    case MachineInput::start:
        return to(StreamState::running, MachineAction::start_device);
    case MachineInput::stop:
    case MachineInput::abort:
        return to(StreamState::stopped, MachineAction::none);
    // No callback runs while stopped: a late answer or a late drain is
    // ignored.
    case MachineInput::program_drain:
    case MachineInput::program_abort:
    case MachineInput::drained:
        return to(StreamState::stopped, MachineAction::ignored);
    case MachineInput::device_lost:
        return on_loss(StreamState::stopped, follows_default);
    case MachineInput::server_lost:
        return to(StreamState::lost, MachineAction::report_lost);
    case MachineInput::default_changed:
        if (follows_default) return to(StreamState::stopped, MachineAction::reroute);
        return to(StreamState::stopped, MachineAction::ignored);
    case MachineInput::device_moved:
        return to(StreamState::stopped, MachineAction::report_changed);
    case MachineInput::reroute_failed:
        return to(StreamState::lost, MachineAction::report_lost);
    case MachineInput::backend_failure:
        return to(StreamState::failed, MachineAction::report_failure);
    }
    return to(StreamState::stopped, MachineAction::ignored);
}

Transition from_running(const MachineInput input, const bool follows_default) noexcept {
    switch (input) {
    case MachineInput::start:
        return to(StreamState::running, MachineAction::none);
    case MachineInput::stop:
    case MachineInput::program_drain:
        return to(StreamState::draining, MachineAction::drain_device);
    case MachineInput::abort:
    case MachineInput::program_abort:
        return to(StreamState::stopped, MachineAction::stop_device);
    // Only a drain finishes draining; a running stream has not begun one.
    case MachineInput::drained:
        return to(StreamState::running, MachineAction::ignored);
    case MachineInput::device_lost:
        return on_loss(StreamState::running, follows_default);
    case MachineInput::server_lost:
        return to(StreamState::lost, MachineAction::report_lost);
    case MachineInput::default_changed:
        if (follows_default) return to(StreamState::running, MachineAction::reroute);
        return to(StreamState::running, MachineAction::ignored);
    case MachineInput::device_moved:
        return to(StreamState::running, MachineAction::report_changed);
    case MachineInput::reroute_failed:
        return to(StreamState::lost, MachineAction::report_lost);
    case MachineInput::backend_failure:
        return to(StreamState::failed, MachineAction::report_failure);
    }
    return to(StreamState::running, MachineAction::ignored);
}

Transition from_draining(const MachineInput input, const bool follows_default) noexcept {
    switch (input) {
    // A drain runs to its end; start again after it.
    case MachineInput::start:
        return to(StreamState::draining, MachineAction::refuse);
    case MachineInput::stop:
    case MachineInput::program_drain:
        return to(StreamState::draining, MachineAction::none);
    case MachineInput::abort:
    case MachineInput::program_abort:
    case MachineInput::drained:
        return to(StreamState::stopped, MachineAction::stop_device);
    // The queue was on the old device: a default follower's drain ends
    // there, a named device's stream is lost.
    case MachineInput::device_lost:
        if (follows_default) return to(StreamState::stopped, MachineAction::stop_device);
        return to(StreamState::lost, MachineAction::report_lost);
    case MachineInput::server_lost:
        return to(StreamState::lost, MachineAction::report_lost);
    // The drain finishes where it began.
    case MachineInput::default_changed:
        return to(StreamState::draining, MachineAction::ignored);
    case MachineInput::device_moved:
        return to(StreamState::draining, MachineAction::report_changed);
    case MachineInput::reroute_failed:
        return to(StreamState::lost, MachineAction::report_lost);
    case MachineInput::backend_failure:
        return to(StreamState::failed, MachineAction::report_failure);
    }
    return to(StreamState::draining, MachineAction::ignored);
}

// lost and failed are never left; start is refused, the rest ignored.
Transition from_terminal(const StreamState state, const MachineInput input) noexcept {
    if (input == MachineInput::start) return to(state, MachineAction::refuse);
    return to(state, MachineAction::ignored);
}

constexpr Classification classified(const MachineInput input) noexcept {
    const Classification result{Classified::input, input};
    return result;
}

constexpr Classification recovered() noexcept {
    const Classification result{Classified::recover, MachineInput::backend_failure};
    return result;
}

constexpr Classification not_a_failure() noexcept {
    const Classification result{Classified::none, MachineInput::backend_failure};
    return result;
}

} // namespace

Transition step(const StreamState state, const MachineInput input, const bool follows_default) noexcept {
    switch (state) {
    case StreamState::stopped:
        return from_stopped(input, follows_default);
    case StreamState::running:
        return from_running(input, follows_default);
    case StreamState::draining:
        return from_draining(input, follows_default);
    case StreamState::lost:
    case StreamState::failed:
        return from_terminal(state, input);
    }
    // A state outside the set: the stream is treated as failed.
    return to(StreamState::failed, MachineAction::report_failure);
}

Classification classify_pulse(const PulseSignal signal) noexcept {
    switch (signal) {
    case PulseSignal::socket_ended:
    case PulseSignal::protocol_violation:
        return classified(MachineInput::server_lost);
    case PulseSignal::stream_killed:
    case PulseSignal::device_removed:
        return classified(MachineInput::device_lost);
    case PulseSignal::stream_moved:
        return classified(MachineInput::device_moved);
    case PulseSignal::server_changed:
        return classified(MachineInput::default_changed);
    // The server keeps the stream; the device wakes on the next write.
    case PulseSignal::stream_suspended:
    case PulseSignal::underflow:
    case PulseSignal::overflow:
        return recovered();
    case PulseSignal::error_reply:
        return classified(MachineInput::backend_failure);
    }
    return classified(MachineInput::backend_failure);
}

Classification classify_alsa_errno(const i32 error) noexcept {
    if (error == 0) return not_a_failure();
    // An xrun (EPIPE) is recovered with PREPARE; a suspend (ESTRPIPE) with
    // RESUME or PREPARE; EAGAIN and EINTR retry.
    if (error == linux_errno::epipe || error == linux_errno::estrpipe || error == linux_errno::eagain ||
        error == linux_errno::eintr) {
        return recovered();
    }
    // A USB device unplugged mid-stream answers ENODEV; a disconnected PCM
    // EBADFD; a card that went away ENXIO or EIO.
    if (error == linux_errno::enodev || error == linux_errno::ebadfd || error == linux_errno::enxio ||
        error == linux_errno::eio) {
        return classified(MachineInput::device_lost);
    }
    return classified(MachineInput::backend_failure);
}

Classification classify_alsa_state(const i32 pcm_state) noexcept {
    if (pcm_state == alsa_state_disconnected) return classified(MachineInput::device_lost);
    return not_a_failure();
}

Classification classify_wasapi_result(const u32 hresult) noexcept {
    if ((hresult & 0x80000000U) == 0) return not_a_failure();
    if (hresult == wasapi_code::buffer_too_large) return recovered();
    if (hresult == wasapi_code::device_invalidated || hresult == wasapi_code::resources_invalidated ||
        hresult == wasapi_code::endpoint_create_failed || hresult == wasapi_code::not_found) {
        return classified(MachineInput::device_lost);
    }
    if (hresult == wasapi_code::service_not_running) return classified(MachineInput::server_lost);
    return classified(MachineInput::backend_failure);
}

Classification classify_wasapi_signal(const WasapiSignal signal) noexcept {
    switch (signal) {
    case WasapiSignal::device_state_inactive:
    case WasapiSignal::device_removed:
        return classified(MachineInput::device_lost);
    case WasapiSignal::default_changed:
        return classified(MachineInput::default_changed);
    }
    return classified(MachineInput::backend_failure);
}

Classification classify_core_audio_status(const i32 status) noexcept {
    if (status == core_audio_code::no_error) return not_a_failure();
    if (status == core_audio_code::bad_device || status == core_audio_code::bad_object ||
        status == core_audio_code::instance_invalidated) {
        return classified(MachineInput::device_lost);
    }
    if (status == core_audio_code::not_running) return classified(MachineInput::server_lost);
    return classified(MachineInput::backend_failure);
}

Classification classify_core_audio_signal(const CoreAudioSignal signal) noexcept {
    switch (signal) {
    // The unit stops before the default changes when a device is unplugged
    // (miniaudio 0.11.26, l.35420): both are the loss of the device.
    case CoreAudioSignal::device_not_alive:
    case CoreAudioSignal::unit_stopped:
        return classified(MachineInput::device_lost);
    case CoreAudioSignal::default_changed:
        return classified(MachineInput::default_changed);
    case CoreAudioSignal::service_restarted:
        return classified(MachineInput::server_lost);
    }
    return classified(MachineInput::backend_failure);
}

Classification classify_web_audio(const WebAudioSignal signal) noexcept {
    switch (signal) {
    case WebAudioSignal::context_closed:
        return classified(MachineInput::server_lost);
    // The page or the system paused the context; it resumes on a gesture.
    case WebAudioSignal::context_interrupted:
        return recovered();
    case WebAudioSignal::sink_changed:
        return classified(MachineInput::default_changed);
    case WebAudioSignal::capture_ended:
        return classified(MachineInput::device_lost);
    case WebAudioSignal::worklet_failed:
        return classified(MachineInput::backend_failure);
    }
    return classified(MachineInput::backend_failure);
}

Classification classify_oss_errno(const i32 error) noexcept {
    if (error == 0) return not_a_failure();
    if (error == freebsd_errno::eagain || error == freebsd_errno::eintr) return recovered();
    if (error == freebsd_errno::enxio || error == freebsd_errno::enodev || error == freebsd_errno::eio ||
        error == freebsd_errno::ebadf) {
        return classified(MachineInput::device_lost);
    }
    return classified(MachineInput::backend_failure);
}

Classification classify_haiku(const HaikuSignal signal) noexcept {
    switch (signal) {
    case HaikuSignal::server_quit:
        return classified(MachineInput::server_lost);
    case HaikuSignal::node_stopped:
        return classified(MachineInput::device_lost);
    case HaikuSignal::format_changed:
        return classified(MachineInput::backend_failure);
    case HaikuSignal::default_changed:
        return classified(MachineInput::default_changed);
    }
    return classified(MachineInput::backend_failure);
}

} // namespace stxlib::audio::detail
