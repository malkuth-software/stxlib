// The Haiku backend: BSoundPlayer from the Media Kit (libmedia), playback
// only. Rulings: it must compile.
//
// The Haiku family's audio backend (CMakeLists.txt, STXLIB_AUDIO_SOURCES;
// linked with libmedia and libbe), written to the Media Kit's headers as
// published (media/SoundPlayer.h, media/MediaDefs.h). Capture
// (BMediaRecorder) is not written: a capture stream on Haiku is refused
// with unsupported.
//
// Host facts:
//   - BSoundPlayer(format, name, play, notifier, cookie) makes a producer
//     node connected to the system mixer (shared); InitCheck says whether
//     the media server answered;
//   - the play hook runs on the node's own real-time thread (the Media
//     Kit's, as CoreAudio's I/O thread is the HAL's) with a buffer of the
//     format's buffer_size bytes to fill;
//   - the notifier hears B_STARTED, B_STOPPED and B_SOUNDS_RECOVERED; a
//     B_STOPPED we did not ask for is the node's loss.

#include "audio/backend.hpp"

#include "core/host_failure.hpp"

#if defined(__HAIKU__)

#include <media/MediaDefs.h>
#include <media/SoundPlayer.h>

namespace stxlib::audio::detail {

// The Media Kit declares no constructor noexcept, and the owned vocabulary constructs only through
// non-throwing ones: the player is held in a member whose constructor is (this file is built with
// -fno-exceptions, as all of stxlib::audio).
struct HaikuPlayer final {
    HaikuPlayer(media_raw_audio_format* const format, const char* const name,
                void (*const play)(void*, void*, size_t, const media_raw_audio_format&),
                void (*const notifier)(void*, BSoundPlayer::sound_player_notification, ...),
                void* const cookie) noexcept
        : sound(format, name, play, notifier, cookie) {}

    BSoundPlayer sound;
};

void raise_audio_thread_priority(const Duration period) noexcept { static_cast<void>(period); }

class HaikuBackend final : public DeviceBackend {
public:
    HaikuBackend() noexcept = default;
    ~HaikuBackend() override;

    [[nodiscard]] Backend kind() const noexcept override { return Backend::haiku; }
    [[nodiscard]] OperationStatus open(Engine& engine) noexcept override;
    [[nodiscard]] OperationStatus start() noexcept override;
    [[nodiscard]] OperationStatus stop() noexcept override;
    void close() noexcept override;

private:
    static void play(void* cookie, void* buffer, size_t size, const media_raw_audio_format& format);
    static void notified(void* cookie, BSoundPlayer::sound_player_notification what, ...);

    Engine* engine_{nullptr};
    Unique<HaikuPlayer> player_{};
    DeviceFormat format_{};
    bool running_{false};
    bool stopping_{false};
};

HaikuBackend::~HaikuBackend() { close(); }

void HaikuBackend::play(void* const cookie, void* const buffer, const size_t size, const media_raw_audio_format& format) {
    HaikuBackend& backend = *static_cast<HaikuBackend*>(cookie);
    static_cast<void>(format);
    const u32 frame_bytes = 4U * backend.format_.channels;
    DeviceTiming timing{};
    timing.now = IntervalTime::now();
    timing.delay = backend.format_.latency;
    (*backend.engine_).render(static_cast<Byte*>(buffer), static_cast<u32>(size / frame_bytes), timing);
    (*backend.engine_).deliver_notices();
}

void HaikuBackend::notified(void* const cookie, const BSoundPlayer::sound_player_notification what, ...) {
    HaikuBackend& backend = *static_cast<HaikuBackend*>(cookie);
    if (what != BSoundPlayer::B_STOPPED || backend.stopping_ || backend.engine_ == nullptr) return;
    const Classification classification = classify_haiku(HaikuSignal::node_stopped);
    if (classification.kind != Classified::input) return;
    const Transition taken = (*backend.engine_).apply(classification.input, Direction::playback);
    // The mixer is the only output: a reroute is a new player on it.
    if (taken.action == MachineAction::reroute) {
        const status_t restarted = (*backend.player_).sound.Start();
        if (restarted == B_OK) {
            (*backend.engine_).rerouted(Direction::playback);
        } else {
            static_cast<void>((*backend.engine_).apply(MachineInput::reroute_failed, Direction::playback));
        }
    }
}

OperationStatus HaikuBackend::open(Engine& engine) noexcept {
    engine_ = &engine;
    engine.set_backend(Backend::haiku);
    if (engine.wants_input()) {
        return host_failure::failed(ErrorKind::unsupported, "stxlib.audio.haiku.open", HostCode::none);
    }
    media_raw_audio_format format = media_raw_audio_format::wildcard;
    format.frame_rate = static_cast<float>(engine.rate());
    format.channel_count = engine.output_channels();
    format.format = media_raw_audio_format::B_AUDIO_FLOAT;
    format.byte_order = B_MEDIA_LITTLE_ENDIAN;
    const u64 period = static_cast<u64>(engine.buffering().count_milliseconds()) * engine.rate() / 4000U;
    format.buffer_size = static_cast<size_t>(period * 4U * engine.output_channels());
    OperationResult<Unique<HaikuPlayer>> made =
        Unique<HaikuPlayer>::make(&format, "STXlib", &HaikuBackend::play, &HaikuBackend::notified, this);
    if (made.failed()) return made.status();
    player_ = static_cast<OperationResult<Unique<HaikuPlayer>>&&>(made).take_value();
    if ((*player_).sound.InitCheck() != B_OK) {
        close();
        return host_failure::failed(ErrorKind::not_found, "stxlib.audio.haiku.open", HostCode::none);
    }
    const media_raw_audio_format granted = (*player_).sound.Format();
    format_.rate = static_cast<u32>(granted.frame_rate + 0.5F);
    format_.channels = granted.channel_count;
    format_.format = SampleFormat::f32;
    format_.period_frames = static_cast<u32>(granted.buffer_size / (4U * (granted.channel_count == 0 ? 1U : granted.channel_count)));
    format_.latency = Duration::nanoseconds(static_cast<i64>((*player_).sound.Latency()) * 1000);
    if (granted.format != media_raw_audio_format::B_AUDIO_FLOAT || format_.channels == 0 ||
        format_.channels > maximum_channels) {
        close();
        return host_failure::failed(ErrorKind::unsupported, "stxlib.audio.haiku.open", HostCode::none);
    }
    const OperationResult<AdmittedFormat> admitted = engine.admit(format_);
    const OperationStatus prepared = admitted.failed() ? admitted.status() : engine.prepare_output(*admitted.value());
    if (prepared.failed()) {
        close();
        return prepared;
    }
    (*player_).sound.SetHasData(true);
    return OperationStatus::success();
}

OperationStatus HaikuBackend::start() noexcept {
    if (player_.empty()) return host_failure::failed(ErrorKind::disposed, "stxlib.audio.haiku.start", HostCode::none);
    if (running_) return OperationStatus::success();
    stopping_ = false;
    if ((*player_).sound.Start() != B_OK) {
        return host_failure::failed(ErrorKind::foreign_failure, "stxlib.audio.haiku.start", HostCode::none);
    }
    running_ = true;
    return OperationStatus::success();
}

// Stop(true, true) returns once the play hook has returned.
OperationStatus HaikuBackend::stop() noexcept {
    if (player_.empty() || !running_) return OperationStatus::success();
    stopping_ = true;
    (*player_).sound.Stop(true, true);
    running_ = false;
    return OperationStatus::success();
}

void HaikuBackend::close() noexcept {
    static_cast<void>(stop());
    player_ = Unique<HaikuPlayer>();
    engine_ = nullptr;
}

OperationResult<Unique<DeviceBackend>> make_haiku_backend() noexcept {
    OperationResult<Unique<HaikuBackend>> made = Unique<HaikuBackend>::make();
    if (made.failed()) {
        const OperationStatus status = made.status();
        return OperationResult<Unique<DeviceBackend>>::failure(*status.error());
    }
    Unique<DeviceBackend> result = static_cast<OperationResult<Unique<HaikuBackend>>&&>(made).take_value();
    return OperationResult<Unique<DeviceBackend>>::success(static_cast<Unique<DeviceBackend>&&>(result));
}

OperationStatus list_haiku_devices(DeviceList& devices) noexcept {
    DeviceInfo output{};
    output.id = DeviceText::of("mixer");
    output.name = DeviceText::of("System mixer");
    output.backend = Backend::haiku;
    output.direction = Direction::playback;
    output.is_default = true;
    output.channels = maximum_channels;
    devices.append(output);
    return OperationStatus::success();
}

} // namespace stxlib::audio::detail

#endif
