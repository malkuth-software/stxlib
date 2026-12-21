// The OSS backend (FreeBSD's sound(4)). Rulings: it must compile; it is
// written to run, unproven on a host here.
//
// Host facts (FreeBSD's sound(4), pcm(4) and <sys/soundcard.h> as
// published; the OSS 4 programmer's guide for the shared ioctls; miniaudio
// 0.11 (MIT-0) used the same calls, the derivation PROVENANCE.md records):
//   - /dev/dsp is the default unit (hw.snd.default_unit), /dev/dsp<N> a
//     unit; one descriptor per direction (O_WRONLY or O_RDONLY), and the
//     kernel's vchans mix several programs (shared mode);
//   - SNDCTL_DSP_SETFMT, SNDCTL_DSP_CHANNELS and SNDCTL_DSP_SPEED each set
//     a value and answer the one granted; SNDCTL_DSP_SETFRAGMENT asks for
//     (count << 16) | log2(bytes) before the first transfer;
//   - write and read move interleaved frames; on a non-blocking descriptor
//     they answer EAGAIN when full or empty, and poll waits;
//     SNDCTL_DSP_GETODELAY gives the queued bytes;
//   - SNDCTL_SYSINFO and SNDCTL_AUDIOINFO list the units (numaudios,
//     oss_audioinfo's name, devnode and caps PCM_CAP_OUTPUT/PCM_CAP_INPUT);
//   - a detached device (a USB unit unplugged) answers ENXIO or ENODEV or
//     EBADF, which classify_oss_errno reads as the device's loss.

#include "audio/backend.hpp"

#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"

#include "core/host_failure.hpp"

#include <cerrno>
#include <cstring>

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/soundcard.h>
#include <unistd.h>

namespace stxlib::audio::detail {

namespace {

// The length of a fixed field's text: up to its first NUL, or the whole
// field (oss_audioinfo's devnode and name need not end in one).
usize bounded_length(const char* const field, const usize capacity) noexcept {
    const void* const end = std::memchr(field, '\0', capacity);
    return end == nullptr ? capacity : static_cast<usize>(static_cast<const char*>(end) - field);
}

constexpr usize device_thread_stack = 262144;
constexpr usize path_capacity = 64;

int control(const int fd, const unsigned long request, void* const argument) noexcept {
    for (;;) {
        if (::ioctl(fd, request, argument) == 0) return 0;
        if (errno != EINTR) return errno;
    }
}

void close_fd(int& fd) noexcept {
    if (fd >= 0) static_cast<void>(::close(fd));
    fd = -1;
}

struct Unit final {
    int fd{-1};
    Direction direction{Direction::playback};
    DeviceFormat format{};
    u32 frame_bytes{0};
    Buffer<Byte> bytes{};
    // Playback: filled once; found empty since (one underflow per spell).
    bool primed{false};
    bool dry{false};
};

// The device path: the id as given (an OSS devnode such as /dev/dsp1), or
// /dev/dsp for the default.
bool path_of(const DeviceText& id, char* const out) noexcept {
    const TextView text = id.empty() ? TextView("/dev/dsp") : id.view();
    if (text.count() + 1 > path_capacity || text.count() < 5 || __builtin_memcmp(text.data(), "/dev/", 5) != 0) {
        return false;
    }
    __builtin_memcpy(out, text.data(), text.count());
    out[text.count()] = '\0';
    return true;
}

int open_unit(Unit& unit, const DeviceText& id, const Direction direction, const u32 rate, const u32 channels,
              const Duration buffering) noexcept {
    char path[path_capacity]{};
    if (!path_of(id, path)) return ENOENT;
    const int mode = direction == Direction::playback ? O_WRONLY : O_RDONLY;
    int fd = ::open(path, mode | O_NONBLOCK | O_CLOEXEC);
    while (fd < 0 && errno == EINTR) fd = ::open(path, mode | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return errno;
    unit.fd = fd;
    unit.direction = direction;
    // The fragment request comes before the format (sound(4)): fragments
    // of about 10 ms (the period, the inventory's step; a power of two
    // bytes, the nearest below one and a half periods), as many as the
    // buffering (the inventory's ceiling) holds.
    const u64 frame_wanted = 4U * channels;
    const u64 period_bytes = static_cast<u64>(rate) / 100U * frame_wanted;
    int log2_bytes = 8;
    while (log2_bytes < 16 && (static_cast<u64>(1) << static_cast<u32>(log2_bytes + 1)) * 2U <= period_bytes * 3U) {
        ++log2_bytes;
    }
    const u64 total_wanted = static_cast<u64>(buffering.count_milliseconds()) * rate / 1000U * frame_wanted;
    u64 count = total_wanted >> static_cast<u32>(log2_bytes);
    if (count < 2) count = 2;
    if (count > 0x7FFF) count = 0x7FFF;
    int fragments = static_cast<int>((count << 16U) | static_cast<u64>(log2_bytes));
    static_cast<void>(control(fd, SNDCTL_DSP_SETFRAGMENT, &fragments));
    const int formats[3] = {AFMT_S32_LE, AFMT_S24_LE, AFMT_S16_LE};
    const SampleFormat ours[3] = {SampleFormat::s32, SampleFormat::s24_packed, SampleFormat::s16};
    SampleFormat chosen = SampleFormat::s16;
    bool found = false;
    for (int index = 0; index < 3; ++index) {
        int format = formats[index];
        if (control(fd, SNDCTL_DSP_SETFMT, &format) == 0 && format == formats[index]) {
            chosen = ours[index];
            found = true;
            break;
        }
    }
    if (!found) {
        close_fd(unit.fd);
        return EINVAL;
    }
    int granted_channels = static_cast<int>(channels);
    if (control(fd, SNDCTL_DSP_CHANNELS, &granted_channels) != 0 || granted_channels < 1 ||
        granted_channels > static_cast<int>(maximum_channels)) {
        close_fd(unit.fd);
        return EINVAL;
    }
    int granted_rate = static_cast<int>(rate);
    if (control(fd, SNDCTL_DSP_SPEED, &granted_rate) != 0 || granted_rate < static_cast<int>(minimum_rate) ||
        granted_rate > static_cast<int>(maximum_rate)) {
        close_fd(unit.fd);
        return EINVAL;
    }
    unit.format.rate = static_cast<u32>(granted_rate);
    unit.format.channels = static_cast<u32>(granted_channels);
    unit.format.format = chosen;
    unit.frame_bytes = sample_bytes(chosen) * unit.format.channels;
    audio_buf_info space{};
    const unsigned long space_request = direction == Direction::playback ? SNDCTL_DSP_GETOSPACE : SNDCTL_DSP_GETISPACE;
    u32 fragment_bytes = 1U << static_cast<u32>(log2_bytes);
    u32 total_bytes = fragment_bytes * 4U;
    if (control(fd, space_request, &space) == 0 && space.fragsize > 0) {
        fragment_bytes = static_cast<u32>(space.fragsize);
        total_bytes = static_cast<u32>(space.fragstotal > 0 ? space.fragstotal * space.fragsize : space.fragsize);
    }
    u32 period = fragment_bytes / unit.frame_bytes;
    if (period == 0) period = 64;
    if (period > maximum_device_frames) period = maximum_device_frames;
    unit.format.period_frames = period;
    // Playback's queue is the inventory, which the engine adds; capture
    // waits a fragment.
    unit.format.latency =
        direction == Direction::playback
            ? Duration()
            : Duration::nanoseconds(static_cast<i64>(period) * 1000000000LL / static_cast<i64>(unit.format.rate));
    unit.format.queue_frames = direction == Direction::playback ? total_bytes / unit.frame_bytes : 0U;
    unit.primed = false;
    unit.dry = false;
    OperationResult<Buffer<Byte>> made = Buffer<Byte>::allocate_zeroed(static_cast<usize>(period) * unit.frame_bytes);
    if (made.failed()) {
        close_fd(unit.fd);
        return ENOMEM;
    }
    unit.bytes = static_cast<OperationResult<Buffer<Byte>>&&>(made).take_value();
    return 0;
}

OperationStatus open_failure(const int error) noexcept {
    const ForeignCode code = ForeignCode::of(ForeignFamily::posix_errno, error);
    if (error == ENOENT || error == ENXIO || error == ENODEV) {
        return host_failure::failed(ErrorKind::not_found, "stxlib.audio.oss.open", HostCode::none, code);
    }
    if (error == EBUSY) return host_failure::failed(ErrorKind::limit_exceeded, "stxlib.audio.oss.open", HostCode::busy, code);
    if (error == EACCES || error == EPERM) {
        return host_failure::failed(ErrorKind::permission_denied, "stxlib.audio.oss.open", HostCode::none, code);
    }
    if (error == ENOMEM) return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.oss.open", HostCode::none);
    return host_failure::failed(ErrorKind::foreign_failure, "stxlib.audio.oss.open", HostCode::none, code);
}

} // namespace

class OssBackend final : public DeviceBackend {
public:
    OssBackend() noexcept = default;
    ~OssBackend() override;

    [[nodiscard]] Backend kind() const noexcept override { return Backend::oss; }
    [[nodiscard]] OperationStatus open(Engine& engine) noexcept override;
    [[nodiscard]] OperationStatus start() noexcept override;
    [[nodiscard]] OperationStatus stop() noexcept override;
    void close() noexcept override;

private:
    static void run(const StopSignal& stop, void* context) noexcept;
    bool handle_error(Unit& unit, int error) noexcept;
    bool write_period(Unit& unit) noexcept;
    bool write_frames(Unit& unit, u32 frames, const DeviceTiming& timing) noexcept;
    bool read_available(Unit& unit) noexcept;

    Engine* engine_{nullptr};
    Unit output_{};
    Unit input_{};
    int wake_[2]{-1, -1};
    Thread thread_{};
    bool thread_running_{false};
    bool lost_{false};
};

OssBackend::~OssBackend() { close(); }

OperationStatus OssBackend::open(Engine& engine) noexcept {
    engine_ = &engine;
    engine.set_backend(Backend::oss);
    if (engine.wants_output()) {
        const int error = open_unit(output_, engine.output_device(), Direction::playback, engine.rate(),
                                    engine.output_channels(), engine.buffering());
        if (error != 0) {
            close();
            return open_failure(error);
        }
        const OperationResult<AdmittedFormat> admitted = engine.admit(output_.format);
        const OperationStatus prepared = admitted.failed() ? admitted.status() : engine.prepare_output(*admitted.value());
        if (prepared.failed()) {
            close();
            return prepared;
        }
    }
    if (engine.wants_input()) {
        const int error = open_unit(input_, engine.input_device(), Direction::capture, engine.rate(),
                                    engine.input_channels(), engine.buffering());
        if (error != 0) {
            close();
            return open_failure(error);
        }
        const OperationResult<AdmittedFormat> admitted = engine.admit(input_.format);
        const OperationStatus prepared = admitted.failed() ? admitted.status() : engine.prepare_input(*admitted.value());
        if (prepared.failed()) {
            close();
            return prepared;
        }
    }
    if (::pipe2(wake_, O_CLOEXEC | O_NONBLOCK) != 0) {
        const int error = errno;
        close();
        return open_failure(error);
    }
    return OperationStatus::success();
}

OperationStatus OssBackend::start() noexcept {
    if (thread_running_) return OperationStatus::success();
    if (lost_) return host_failure::failed(ErrorKind::io_failure, "stxlib.audio.oss.start", HostCode::stream_closed);
    OperationResult<Thread> started = Thread::start(&OssBackend::run, this, device_thread_stack);
    if (started.failed()) return started.status();
    thread_ = static_cast<OperationResult<Thread>&&>(started).take_value();
    thread_running_ = true;
    return OperationStatus::success();
}

OperationStatus OssBackend::stop() noexcept {
    if (!thread_running_) return OperationStatus::success();
    thread_.request_stop();
    const Byte one = 1;
    // stxc-wait: peer the wake pipe is non-blocking (pipe2 O_NONBLOCK): never blocks
    static_cast<void>(::write(wake_[1], &one, 1));
    // stxc-wait: join stop then join: request_stop() and the wake pipe's byte just above end the thread's poll
    static_cast<void>(thread_.join());
    thread_running_ = false;
    Byte drained[16]{};
    // stxc-wait: peer the wake pipe is non-blocking (pipe2 O_NONBLOCK): the drain ends at EAGAIN
    while (::read(wake_[0], drained, sizeof(drained)) > 0) {
    }
    // Drop what is queued.
    if (output_.fd >= 0) static_cast<void>(control(output_.fd, SNDCTL_DSP_HALT_OUTPUT, nullptr));
    if (input_.fd >= 0) static_cast<void>(control(input_.fd, SNDCTL_DSP_HALT_INPUT, nullptr));
    return OperationStatus::success();
}

void OssBackend::close() noexcept {
    static_cast<void>(stop());
    close_fd(output_.fd);
    close_fd(input_.fd);
    close_fd(wake_[0]);
    close_fd(wake_[1]);
    output_.bytes = Buffer<Byte>();
    input_.bytes = Buffer<Byte>();
}

bool OssBackend::handle_error(Unit& unit, const int error) noexcept {
    Engine& engine = *engine_;
    const Classification classification = classify_oss_errno(error);
    if (classification.kind != Classified::input) return true;
    if (classification.input == MachineInput::backend_failure) {
        engine.record_failure(host_failure::record(ErrorKind::io_failure, "stxlib.audio.oss.transfer", HostCode::none,
                                                   ForeignCode::of(ForeignFamily::posix_errno, error)));
    }
    const Transition taken = engine.apply(classification.input, unit.direction);
    if (taken.action == MachineAction::reroute) {
        // The default unit again: sound(4) points /dev/dsp at the new
        // default when the old one goes.
        Unit fresh{};
        const u32 channels = unit.direction == Direction::playback ? engine.output_channels() : engine.input_channels();
        const int reopened = open_unit(fresh, DeviceText(), unit.direction, engine.rate(), channels, engine.buffering());
        if (reopened != 0 || fresh.format.rate != unit.format.rate || fresh.format.channels != unit.format.channels ||
            fresh.format.format != unit.format.format) {
            close_fd(fresh.fd);
            const Transition failed = engine.apply(MachineInput::reroute_failed, unit.direction);
            if (failed.action == MachineAction::report_lost) lost_ = true;
            return false;
        }
        close_fd(unit.fd);
        unit.fd = fresh.fd;
        fresh.fd = -1;
        engine.rerouted(unit.direction);
        return true;
    }
    if (taken.action == MachineAction::report_lost || taken.action == MachineAction::report_failure) lost_ = true;
    return !lost_;
}

// Tops the queue up to the inventory's level, a period at a time; false
// when the unit is gone.
bool OssBackend::write_period(Unit& unit) noexcept {
    Engine& engine = *engine_;
    int queued = 0;
    DeviceTiming timing{};
    timing.now = IntervalTime::now();
    u32 queued_frames = 0;
    if (control(unit.fd, SNDCTL_DSP_GETODELAY, &queued) == 0 && queued > 0) {
        queued_frames = static_cast<u32>(queued) / unit.frame_bytes;
        timing.delay =
            Duration::nanoseconds(static_cast<i64>(queued_frames) * 1000000000LL / static_cast<i64>(unit.format.rate));
    }
    // An empty queue after the first fill is an underrun (once a spell).
    if (unit.primed && queued_frames == 0) {
        if (!unit.dry) engine.note_output_underflow();
        unit.dry = true;
    } else if (queued_frames >= unit.format.period_frames) {
        unit.dry = false;
    }
    u32 wanted = engine.output_wanted(queued_frames);
    while (wanted != 0) {
        const u32 frames = wanted < unit.format.period_frames ? wanted : unit.format.period_frames;
        if (!write_frames(unit, frames, timing)) return false;
        wanted -= frames;
        unit.primed = true;
    }
    return true;
}

bool OssBackend::write_frames(Unit& unit, const u32 frames, const DeviceTiming& timing) noexcept {
    Engine& engine = *engine_;
    engine.render(unit.bytes.mutable_view().data(), frames, timing);
    const usize total = static_cast<usize>(frames) * unit.frame_bytes;
    usize written = 0;
    while (written < total) {
        // stxc-wait: peer the unit is opened O_NONBLOCK: EAGAIN waits in the bounded poll below, which the wake pipe ends
        const ssize_t wrote = ::write(unit.fd, unit.bytes.view().data() + written, total - written);
        if (wrote > 0) {
            written += static_cast<usize>(wrote);
            continue;
        }
        const int error = wrote < 0 ? errno : EIO;
        if (error == EINTR) continue;
        if (error == EAGAIN) {
            pollfd wait[2] = {{unit.fd, POLLOUT, 0}, {wake_[0], POLLIN, 0}};
            const int ready = ::poll(wait, 2, 1000);
            if (ready > 0 && (wait[1].revents & POLLIN) != 0) return true;
            continue;
        }
        return handle_error(unit, error);
    }
    return true;
}

bool OssBackend::read_available(Unit& unit) noexcept {
    Engine& engine = *engine_;
    for (;;) {
        // stxc-wait: peer the unit is opened O_NONBLOCK: the read returns EAGAIN when nothing is captured
        const ssize_t got = ::read(unit.fd, unit.bytes.mutable_view().data(), unit.bytes.count());
        if (got < 0) {
            const int error = errno;
            if (error == EAGAIN) return true;
            if (error == EINTR) continue;
            return handle_error(unit, error);
        }
        if (got == 0) return handle_error(unit, ENXIO);
        DeviceTiming timing{};
        timing.now = IntervalTime::now();
        engine.capture(unit.bytes.view().data(), static_cast<u32>(static_cast<usize>(got) / unit.frame_bytes), timing);
    }
}

void OssBackend::run(const StopSignal& stop, void* const context) noexcept {
    OssBackend& backend = *static_cast<OssBackend*>(context);
    Engine& engine = *backend.engine_;
    const DeviceFormat& paced = backend.output_.fd >= 0 ? backend.output_.format : backend.input_.format;
    raise_audio_thread_priority(
        Duration::nanoseconds(static_cast<i64>(paced.period_frames) * 1000000000LL / (paced.rate == 0 ? 1 : paced.rate)));
    // Playback is paced by a period's timeout, not POLLOUT: the queue holds
    // only the inventory's level, so the device always has room and POLLOUT
    // would never wait.
    int timeout_ms = 1000;
    if (backend.output_.fd >= 0) {
        const u64 rate = backend.output_.format.rate == 0 ? 1 : backend.output_.format.rate;
        timeout_ms = static_cast<int>(static_cast<u64>(backend.output_.format.period_frames) * 1000U / rate);
        if (timeout_ms < 1) timeout_ms = 1;
    }
    while (!stop.requested() && !backend.lost_) {
        pollfd wait[2]{};
        nfds_t count = 0;
        if (backend.input_.fd >= 0) {
            wait[count] = pollfd{backend.input_.fd, POLLIN, 0};
            ++count;
        }
        wait[count] = pollfd{backend.wake_[0], POLLIN, 0};
        ++count;
        const int ready = ::poll(wait, count, timeout_ms);
        if (ready < 0 && errno != EINTR) break;
        if (stop.requested()) break;
        if (backend.input_.fd >= 0 && !backend.read_available(backend.input_)) break;
        if (backend.output_.fd >= 0 && !backend.write_period(backend.output_)) break;
        engine.deliver_notices();
    }
    engine.deliver_notices();
}

OperationResult<Unique<DeviceBackend>> make_oss_backend() noexcept {
    OperationResult<Unique<OssBackend>> made = Unique<OssBackend>::make();
    if (made.failed()) {
        const OperationStatus status = made.status();
        return OperationResult<Unique<DeviceBackend>>::failure(*status.error());
    }
    Unique<DeviceBackend> result = static_cast<OperationResult<Unique<OssBackend>>&&>(made).take_value();
    return OperationResult<Unique<DeviceBackend>>::success(static_cast<Unique<DeviceBackend>&&>(result));
}

OperationStatus list_oss_devices(DeviceList& devices) noexcept {
    int mixer = ::open("/dev/mixer", O_RDONLY | O_CLOEXEC);
    while (mixer < 0 && errno == EINTR) mixer = ::open("/dev/mixer", O_RDONLY | O_CLOEXEC);
    if (mixer < 0) return open_failure(errno);
    oss_sysinfo system{};
    if (control(mixer, SNDCTL_SYSINFO, &system) != 0) {
        static_cast<void>(::close(mixer));
        return host_failure::failed(ErrorKind::not_found, "stxlib.audio.oss.list", HostCode::none);
    }
    bool first_output = true;
    bool first_input = true;
    for (int index = 0; index < system.numaudios; ++index) {
        oss_audioinfo info{};
        info.dev = index;
        if (control(mixer, SNDCTL_AUDIOINFO, &info) != 0) continue;
        const usize node_count = bounded_length(info.devnode, sizeof(info.devnode));
        const usize name_count = bounded_length(info.name, sizeof(info.name));
        const OperationResult<TextView> node = validate_utf8(info.devnode, node_count);
        const OperationResult<TextView> name = validate_utf8(info.name, name_count);
        if (node.failed()) continue;
        for (int side = 0; side < 2; ++side) {
            const int capability = side == 0 ? PCM_CAP_OUTPUT : PCM_CAP_INPUT;
            if ((info.caps & capability) == 0) continue;
            DeviceInfo entry{};
            entry.id = DeviceText::of(*node.value());
            entry.name = name.succeeded() ? DeviceText::of(*name.value()) : entry.id;
            entry.backend = Backend::oss;
            entry.direction = side == 0 ? Direction::playback : Direction::capture;
            bool& first = side == 0 ? first_output : first_input;
            entry.is_default = first;
            first = false;
            entry.channels = maximum_channels;
            devices.append(entry);
        }
    }
    static_cast<void>(::close(mixer));
    return OperationStatus::success();
}

} // namespace stxlib::audio::detail
