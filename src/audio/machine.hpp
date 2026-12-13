#pragma once

// The stream state machine every backend reports to (audio.hpp, "Device
// loss"), and each backend's map from its host's signals to the machine's
// inputs. Pure: no host call, no allocation, no clock; the maps take the
// host's codes as numbers, so tests/audio_machine_tests.cpp runs every
// backend's map on every host. The hosted modules check their numbers
// against the host's headers (static_assert) where they include them.
//
// One table (step) for every state and input: the house style's state
// machine with one fallback (an input a state does not name changes
// nothing, and the action says why). Loss is terminal for a stream on a
// named device; a default-following stream is moved (reroute) instead.

#include "stxlib/audio.hpp"
#include "stxlib/types.hpp"

namespace stxlib::audio::detail {

enum class MachineInput : u8 {
    start = 0,          // the program asked to start
    stop = 1,           // the program asked to stop after the queued output
    abort = 2,          // the program asked to stop now
    program_drain = 3,  // the callback answered drain
    program_abort = 4,  // the callback answered abort
    drained = 5,        // the queued output has played
    device_lost = 6,    // the device went away (unplugged, invalidated, killed)
    server_lost = 7,    // the sound server or the host's audio service went away
    default_changed = 8, // the host's default device changed
    device_moved = 9,   // the host moved the stream to another device itself (Pulse)
    reroute_failed = 10, // a reroute found no device to open
    backend_failure = 11, // a failure that is not a loss
};

inline constexpr u32 machine_input_count = 12;

enum class MachineAction : u8 {
    none = 0,           // nothing to do
    ignored = 1,        // the input means nothing in this state (a late answer, a repeat)
    refuse = 2,         // the request is refused: invalid_state
    start_device = 3,
    drain_device = 4,   // stop asking the program; play the queue out
    stop_device = 5,
    reroute = 6,        // reopen on the new default; then reroute_failed or nothing
    report_lost = 7,    // stop the device; notice device_lost or server_lost
    report_changed = 8, // notice device_changed; the device is already the new one
    report_failure = 9, // stop the device; the stream's record says why
};

struct Transition final {
    StreamState next{StreamState::stopped};
    MachineAction action{MachineAction::none};
};

// The one table. `follows_default` is true for a direction opened on the
// default device.
[[nodiscard]] Transition step(StreamState state, MachineInput input, bool follows_default) noexcept;

// True in the states whose callback runs.
[[nodiscard]] constexpr bool calls_program(const StreamState state) noexcept {
    return state == StreamState::running;
}

// True in the states the stream never leaves.
[[nodiscard]] constexpr bool terminal(const StreamState state) noexcept {
    return state == StreamState::lost || state == StreamState::failed;
}

// ---- the backends' signals ----
//
// What a backend may see go wrong, by the host's own name. classify_*
// gives the machine input, or recover when the backend handles it in place
// (an xrun, a suspend, a full buffer), or none for a code that is not a
// failure.

enum class Classified : u8 {
    none = 0,    // not a failure
    recover = 1, // handled in place by the backend (xrun, suspend, retry)
    input = 2,   // feed `input` to the machine
};

struct Classification final {
    Classified kind{Classified::none};
    MachineInput input{MachineInput::backend_failure};
};

// PulseAudio native protocol (pulse_wire.hpp): what a client sees.
enum class PulseSignal : u8 {
    socket_ended = 0,      // the connection closed or failed
    protocol_violation = 1, // a frame we cannot read
    stream_killed = 2,     // PLAYBACK_STREAM_KILLED or RECORD_STREAM_KILLED
    stream_moved = 3,      // PLAYBACK_STREAM_MOVED or RECORD_STREAM_MOVED
    stream_suspended = 4,  // *_STREAM_SUSPENDED: the device sleeps; not a loss
    device_removed = 5,    // SUBSCRIBE_EVENT: our sink or source was removed
    server_changed = 6,    // SUBSCRIBE_EVENT server change: the default may differ
    underflow = 7,
    overflow = 8,
    error_reply = 9,       // a request answered with PA_COMMAND_ERROR
};
inline constexpr u32 pulse_signal_count = 10;
[[nodiscard]] Classification classify_pulse(PulseSignal signal) noexcept;

// The kernel's ALSA interface: errno values as Linux numbers them
// (asm-generic/errno-base.h and errno.h), and the PCM's disconnected state.
namespace linux_errno {
inline constexpr i32 eio = 5;
inline constexpr i32 enxio = 6;
inline constexpr i32 eagain = 11;
inline constexpr i32 ebusy = 16;
inline constexpr i32 enodev = 19;
inline constexpr i32 einval = 22;
inline constexpr i32 epipe = 32;
inline constexpr i32 ebadfd = 77;
inline constexpr i32 estrpipe = 86;
inline constexpr i32 eintr = 4;
} // namespace linux_errno
// SNDRV_PCM_STATE_DISCONNECTED (include/uapi/sound/asound.h).
inline constexpr i32 alsa_state_disconnected = 8;
[[nodiscard]] Classification classify_alsa_errno(i32 error) noexcept;
[[nodiscard]] Classification classify_alsa_state(i32 pcm_state) noexcept;

// WASAPI: HRESULTs from audioclient.h, and the endpoint notifications
// (IMMNotificationClient).
namespace wasapi_code {
inline constexpr u32 s_ok = 0x00000000U;
inline constexpr u32 device_invalidated = 0x88890004U;    // AUDCLNT_E_DEVICE_INVALIDATED
inline constexpr u32 buffer_too_large = 0x88890006U;      // AUDCLNT_E_BUFFER_TOO_LARGE
inline constexpr u32 endpoint_create_failed = 0x8889000FU; // AUDCLNT_E_ENDPOINT_CREATE_FAILED
inline constexpr u32 service_not_running = 0x88890010U;   // AUDCLNT_E_SERVICE_NOT_RUNNING
inline constexpr u32 resources_invalidated = 0x88890026U; // AUDCLNT_E_RESOURCES_INVALIDATED
inline constexpr u32 device_in_use = 0x8889000AU;         // AUDCLNT_E_DEVICE_IN_USE
inline constexpr u32 not_found = 0x80070490U;             // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
} // namespace wasapi_code
enum class WasapiSignal : u8 {
    device_state_inactive = 0, // OnDeviceStateChanged: not DEVICE_STATE_ACTIVE
    device_removed = 1,        // OnDeviceRemoved
    default_changed = 2,       // OnDefaultDeviceChanged for our role and flow
};
inline constexpr u32 wasapi_signal_count = 3;
[[nodiscard]] Classification classify_wasapi_result(u32 hresult) noexcept;
[[nodiscard]] Classification classify_wasapi_signal(WasapiSignal signal) noexcept;

// CoreAudio: OSStatus codes (AudioHardwareBase.h) and property listeners.
namespace core_audio_code {
inline constexpr i32 no_error = 0;
inline constexpr i32 not_running = 0x73746F70;   // kAudioHardwareNotRunningError 'stop'
inline constexpr i32 bad_device = 0x21646576;    // kAudioHardwareBadDeviceError '!dev'
inline constexpr i32 bad_object = 0x216F626A;    // kAudioHardwareBadObjectError '!obj'
inline constexpr i32 illegal_operation = 0x6E6F7065; // kAudioHardwareIllegalOperationError 'nope'
inline constexpr i32 instance_invalidated = -66749; // kAudioComponentErr_InstanceInvalidated
} // namespace core_audio_code
enum class CoreAudioSignal : u8 {
    device_not_alive = 0,  // kAudioDevicePropertyDeviceIsAlive became 0
    default_changed = 1,   // kAudioHardwarePropertyDefaultOutputDevice or ...InputDevice
    unit_stopped = 2,      // kAudioOutputUnitProperty_IsRunning became 0 unasked
    service_restarted = 3, // kAudioHardwarePropertyServiceRestarted (coreaudiod)
};
inline constexpr u32 core_audio_signal_count = 4;
[[nodiscard]] Classification classify_core_audio_status(i32 status) noexcept;
[[nodiscard]] Classification classify_core_audio_signal(CoreAudioSignal signal) noexcept;

// Web Audio: the AudioContext's and the capture track's events.
enum class WebAudioSignal : u8 {
    context_closed = 0,      // AudioContext.state became "closed"
    context_interrupted = 1, // "interrupted" or "suspended" by the page or the system
    sink_changed = 2,        // sinkchange, or devicechange while following the default
    capture_ended = 3,       // the capture MediaStreamTrack ended
    worklet_failed = 4,      // the processor's processorerror
};
inline constexpr u32 web_audio_signal_count = 5;
[[nodiscard]] Classification classify_web_audio(WebAudioSignal signal) noexcept;

// OSS on FreeBSD: errno values as FreeBSD numbers them (sys/errno.h).
namespace freebsd_errno {
inline constexpr i32 eio = 5;
inline constexpr i32 enxio = 6;
inline constexpr i32 ebadf = 9;
inline constexpr i32 eagain = 35;
inline constexpr i32 ebusy = 16;
inline constexpr i32 enodev = 19;
inline constexpr i32 eintr = 4;
} // namespace freebsd_errno
[[nodiscard]] Classification classify_oss_errno(i32 error) noexcept;

// Haiku's Media Kit: what a BSoundPlayer client sees.
enum class HaikuSignal : u8 {
    server_quit = 0,     // B_MEDIA_SERVER_QUIT: the media server died
    node_stopped = 1,    // the output node stopped unasked
    format_changed = 2,  // the output's format no longer matches ours
    default_changed = 3, // the default output node changed
};
inline constexpr u32 haiku_signal_count = 4;
[[nodiscard]] Classification classify_haiku(HaikuSignal signal) noexcept;

} // namespace stxlib::audio::detail
