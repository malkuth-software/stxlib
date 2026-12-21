#pragma once

// The device side of a stream: one implementation per host audio system.
// The stream (stream.cpp) owns one DeviceBackend and one Engine; the
// backend owns the host objects and the device thread, and calls the
// engine's render and capture from it.
//
// Dispatch is virtual because the backend is chosen at run time (Linux:
// Pulse, then ALSA; every host: the null backend for tests). The calls
// below run on the stream owner's thread; the device thread is the
// backend's own (a STXlib Thread, or the host's callback thread where the
// host owns it: CoreAudio, Web Audio's worklet side).
//
// Contract:
//   - open negotiates each direction the engine wants, calls
//     engine.prepare_output and prepare_input with what the device
//     granted, and sets the engine's backend. Nothing runs yet.
//   - start makes the device call render and capture. A start after a
//     drain the callback asked for (the device may still run) is allowed.
//   - stop halts the device; no render or capture runs after it returns
//     success. A backend whose device thread did not acknowledge within its
//     limit returns limit_exceeded (HostCode::timed_out): the device thread
//     may still be in a call, and the stream passes that on rather than
//     wait without end (security audit 2026-12-20, R-050). The stream calls
//     it after the engine reaches stopped (after a drain) or at once
//     (abort).
//   - reroute reopens one direction on the host's current default, from
//     the thread that saw the change; false when no device answers.
//   - close releases everything; idempotent.
//   - Device loss: the backend classifies what the host says (machine.hpp)
//     and feeds the engine with engine.apply. For reroute the backend
//     calls its own reroute, then engine.rerouted or apply(reroute_failed).
//     For report_lost and report_failure it stops calling render and
//     capture (the engine also stops calling the program in those states).

#include "stxlib/audio.hpp"
#include "stxlib/result.hpp"
#include "stxlib/unique.hpp"

#include "audio/engine.hpp"

namespace stxlib::audio::detail {

class DeviceBackend {
public:
    DeviceBackend() noexcept = default;
    DeviceBackend(const DeviceBackend&) = delete;
    DeviceBackend& operator=(const DeviceBackend&) = delete;
    DeviceBackend(DeviceBackend&&) = delete;
    DeviceBackend& operator=(DeviceBackend&&) = delete;
    virtual ~DeviceBackend() = default;

    [[nodiscard]] virtual Backend kind() const noexcept = 0;
    [[nodiscard]] virtual OperationStatus open(Engine& engine) noexcept = 0;
    [[nodiscard]] virtual OperationStatus start() noexcept = 0;
    [[nodiscard]] virtual OperationStatus stop() noexcept = 0;
    virtual void close() noexcept = 0;
};

// Raises the calling thread (a device thread) to the host's real-time or
// audio class where the host allows it, for a period of `period`; does
// nothing where it does not (no rights, no such class). One definition per
// host family: src/hosted/posix/audio_priority_posix.cpp (Linux, FreeBSD,
// macOS), the WASAPI file (Windows), the Web Audio file (Emscripten).
void raise_audio_thread_priority(Duration period) noexcept;

// The backends built for this host, in the order automatic tries them.
// Fills at most `capacity`; returns the count.
usize host_backends(Backend* order, usize capacity) noexcept;

// A backend of `kind`, not open. Failures: unsupported when not built;
// out_of_memory.
[[nodiscard]] OperationResult<Unique<DeviceBackend>> make_backend(Backend kind) noexcept;
[[nodiscard]] OperationStatus list_backend_devices(Backend kind, DeviceList& devices) noexcept;

// Each backend's factory and lister, defined in its own file. A backend
// not built for this host has no definition, and host_backends and
// backend_built leave it out.
[[nodiscard]] OperationResult<Unique<DeviceBackend>> make_null_backend() noexcept;
[[nodiscard]] OperationStatus list_null_devices(DeviceList& devices) noexcept;
[[nodiscard]] OperationResult<Unique<DeviceBackend>> make_pulse_backend() noexcept;
[[nodiscard]] OperationStatus list_pulse_devices(DeviceList& devices) noexcept;
[[nodiscard]] OperationResult<Unique<DeviceBackend>> make_alsa_backend() noexcept;
[[nodiscard]] OperationStatus list_alsa_devices(DeviceList& devices) noexcept;
[[nodiscard]] OperationResult<Unique<DeviceBackend>> make_wasapi_backend() noexcept;
[[nodiscard]] OperationStatus list_wasapi_devices(DeviceList& devices) noexcept;
[[nodiscard]] OperationResult<Unique<DeviceBackend>> make_core_audio_backend() noexcept;
[[nodiscard]] OperationStatus list_core_audio_devices(DeviceList& devices) noexcept;
[[nodiscard]] OperationResult<Unique<DeviceBackend>> make_web_audio_backend() noexcept;
[[nodiscard]] OperationStatus list_web_audio_devices(DeviceList& devices) noexcept;
[[nodiscard]] OperationResult<Unique<DeviceBackend>> make_oss_backend() noexcept;
[[nodiscard]] OperationStatus list_oss_devices(DeviceList& devices) noexcept;
[[nodiscard]] OperationResult<Unique<DeviceBackend>> make_haiku_backend() noexcept;
[[nodiscard]] OperationStatus list_haiku_devices(DeviceList& devices) noexcept;

} // namespace stxlib::audio::detail
