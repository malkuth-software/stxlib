// The ALSA backend: the kernel's PCM interface directly, with no
// libasound (rulings). Linux, glibc and musl alike.
//
// Host facts (the kernel's include/uapi/sound/asound.h, protocol 2.0.x;
// Documentation/sound/designs/ and sound/core/pcm_native.c as published,
// unconfirmed at a pin):
//   - a PCM is /dev/snd/pcmC<card>D<device>p (playback) or ...c (capture);
//     a card's control device /dev/snd/controlC<card> enumerates its PCMs
//     (SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, SNDRV_CTL_IOCTL_PCM_INFO) and names
//     the card (SNDRV_CTL_IOCTL_CARD_INFO);
//   - hardware parameters are a set of masks (access, format, subformat)
//     and intervals (channels, rate, period and buffer sizes) refined by
//     SNDRV_PCM_IOCTL_HW_REFINE and fixed by SNDRV_PCM_IOCTL_HW_PARAMS,
//     which chooses the first value of every interval still open except
//     the buffer size, where it takes the largest (snd_pcm_hw_params_choose);
//   - SNDRV_PCM_IOCTL_WRITEI_FRAMES and READI_FRAMES move interleaved
//     frames (struct snd_xferi); on a non-blocking descriptor they answer
//     -EAGAIN when the buffer is full or empty, and poll waits for room;
//   - an underrun or overrun answers -EPIPE (recovered with PREPARE), a
//     suspend -ESTRPIPE (RESUME, then PREPARE), an unplugged device
//     -ENODEV, a disconnected PCM -EBADFD;
//   - playback starts by itself when start_threshold frames are queued;
//     capture needs SNDRV_PCM_IOCTL_START after PREPARE.
//
// "default" is alsa-lib's configuration, which we do not read: the default
// device here is the first card's first PCM of the direction. A
// default-following stream that loses its device reopens on the first PCM
// that answers.
//
// Threads: the device thread is a STXlib Thread; it polls the PCMs and an
// eventfd that stop() signals.

#include "audio/backend.hpp"

#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"

#include "core/host_failure.hpp"

#include <cerrno>
#include <ctime>

#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <sound/asound.h>

namespace stxlib::audio::detail {

namespace {

constexpr usize device_thread_stack = 262144;
constexpr int maximum_cards = 32;
constexpr usize path_capacity = 64;

// ---- descriptors ----

int open_retrying(const char* const path, const int flags) noexcept {
    int fd = ::open(path, flags | O_CLOEXEC);
    while (fd < 0 && errno == EINTR) fd = ::open(path, flags | O_CLOEXEC);
    return fd;
}

// The ioctl's answer: 0, or the errno it failed with.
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

// ---- names ----

usize append_text(char* const out, usize at, const char* const text) noexcept {
    for (usize index = 0; text[index] != '\0' && at + 1 < path_capacity; ++index) {
        out[at] = text[index];
        ++at;
    }
    out[at] = '\0';
    return at;
}

usize append_number(char* const out, usize at, int value) noexcept {
    char digits[12]{};
    usize count = 0;
    if (value < 0) value = 0;
    do {
        digits[count] = static_cast<char>('0' + value % 10);
        value /= 10;
        ++count;
    } while (value != 0 && count < sizeof(digits));
    while (count > 0 && at + 1 < path_capacity) {
        --count;
        out[at] = digits[count];
        ++at;
    }
    out[at] = '\0';
    return at;
}

void pcm_path(const int card, const int device, const Direction direction, char* const out) noexcept {
    usize at = append_text(out, 0, "/dev/snd/pcmC");
    at = append_number(out, at, card);
    at = append_text(out, at, "D");
    at = append_number(out, at, device);
    static_cast<void>(append_text(out, at, direction == Direction::playback ? "p" : "c"));
}

void control_path(const int card, char* const out) noexcept {
    const usize at = append_text(out, 0, "/dev/snd/controlC");
    static_cast<void>(append_number(out, at, card));
}

// "hw:<card>,<device>"
void device_id(const int card, const int device, char* const out) noexcept {
    usize at = append_text(out, 0, "hw:");
    at = append_number(out, at, card);
    at = append_text(out, at, ",");
    static_cast<void>(append_number(out, at, device));
}

bool parse_device_id(const TextView id, int& card, int& device) noexcept {
    const char* const text = id.data();
    const usize count = id.count();
    if (count < 6 || text[0] != 'h' || text[1] != 'w' || text[2] != ':') return false;
    usize at = 3;
    int values[2] = {0, 0};
    for (int part = 0; part < 2; ++part) {
        usize digits = 0;
        while (at < count && text[at] >= '0' && text[at] <= '9' && digits < 4) {
            values[part] = values[part] * 10 + (text[at] - '0');
            ++at;
            ++digits;
        }
        if (digits == 0) return false;
        if (part == 0) {
            if (at >= count || text[at] != ',') return false;
            ++at;
        }
    }
    if (at != count) return false;
    card = values[0];
    device = values[1];
    return true;
}

// Text the kernel gives (NUL-terminated within `capacity`), kept if UTF-8.
DeviceText kernel_text(const unsigned char* const bytes, const usize capacity) noexcept {
    usize count = 0;
    while (count < capacity && bytes[count] != 0) ++count;
    const OperationResult<TextView> checked = validate_utf8(reinterpret_cast<const char*>(bytes), count);
    if (checked.failed()) return DeviceText();
    return DeviceText::of(*checked.value());
}

// ---- hardware parameters ----

snd_mask* mask_of(snd_pcm_hw_params& params, const int parameter) noexcept {
    return &params.masks[parameter - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

snd_interval* interval_of(snd_pcm_hw_params& params, const int parameter) noexcept {
    return &params.intervals[parameter - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

// Every value allowed (alsa-lib's snd_pcm_hw_params_any, by hand).
void params_any(snd_pcm_hw_params& params) noexcept {
    __builtin_memset(&params, 0, sizeof(params));
    for (int parameter = SNDRV_PCM_HW_PARAM_FIRST_MASK; parameter <= SNDRV_PCM_HW_PARAM_LAST_MASK; ++parameter) {
        snd_mask& mask = *mask_of(params, parameter);
        for (unsigned int& word : mask.bits) word = 0xFFFFFFFFU;
    }
    for (int parameter = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; parameter <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL;
         ++parameter) {
        snd_interval& interval = *interval_of(params, parameter);
        interval.min = 0;
        interval.max = 0xFFFFFFFFU;
    }
    params.rmask = 0xFFFFFFFFU;
    params.cmask = 0;
    params.info = 0xFFFFFFFFU;
}

void mask_only(snd_pcm_hw_params& params, const int parameter, const unsigned int value) noexcept {
    snd_mask& mask = *mask_of(params, parameter);
    for (unsigned int& word : mask.bits) word = 0;
    mask.bits[value >> 5U] = 1U << (value & 31U);
    params.rmask |= 1U << static_cast<unsigned int>(parameter);
}

void interval_range(snd_pcm_hw_params& params, const int parameter, const unsigned int low,
                    const unsigned int high) noexcept {
    snd_interval& interval = *interval_of(params, parameter);
    interval.min = low;
    interval.max = high;
    interval.openmin = 0;
    interval.openmax = 0;
    interval.integer = 1;
    interval.empty = 0;
    params.rmask |= 1U << static_cast<unsigned int>(parameter);
}

unsigned int format_code(const SampleFormat format) noexcept {
    switch (format) {
    case SampleFormat::s16:
        return static_cast<unsigned int>(SNDRV_PCM_FORMAT_S16_LE);
    case SampleFormat::s24_packed:
        return static_cast<unsigned int>(SNDRV_PCM_FORMAT_S24_3LE);
    case SampleFormat::s24_in_32:
        return static_cast<unsigned int>(SNDRV_PCM_FORMAT_S24_LE);
    case SampleFormat::s32:
        return static_cast<unsigned int>(SNDRV_PCM_FORMAT_S32_LE);
    case SampleFormat::f32:
        return static_cast<unsigned int>(SNDRV_PCM_FORMAT_FLOAT_LE);
    }
    return static_cast<unsigned int>(SNDRV_PCM_FORMAT_S16_LE);
}

// One open PCM and what it was granted.
struct Pcm final {
    int fd{-1};
    Direction direction{Direction::playback};
    int card{0};
    int device{0};
    DeviceFormat format{};
    u32 buffer_frames{0};
    u32 frame_bytes{0};
    Buffer<Byte> bytes{};
    // The software parameters set, and the inventory level avail_min was
    // set for (playback: POLLOUT once the queue falls a period below it).
    snd_pcm_sw_params software{};
    u32 woken_at_level{0};
};

// Opens the PCM and negotiates: the formats in our order of preference
// (f32, s32, s24 in 32, s24 packed, s16), the program's channel count then
// the other one, the program's rate then the device's nearest; a period of
// about a quarter of the buffering, a buffer of about the buffering.
// Returns 0 or the errno that ended it.
int open_pcm(Pcm& pcm, const int card, const int device, const Direction direction, const u32 rate,
             const u32 channels, const Duration buffering) noexcept {
    char path[path_capacity]{};
    pcm_path(card, device, direction, path);
    const int fd = open_retrying(path, O_RDWR | O_NONBLOCK);
    if (fd < 0) return errno;
    pcm.fd = fd;
    pcm.card = card;
    pcm.device = device;
    pcm.direction = direction;
    int version = 0;
    if (control(fd, SNDRV_PCM_IOCTL_PVERSION, &version) != 0) {
        close_fd(pcm.fd);
        return EINVAL;
    }
    // Tell the kernel which protocol we speak (2.0.14 and later accept it;
    // older ones answer ENOTTY, which is fine).
    int user_version = SNDRV_PCM_VERSION;
    static_cast<void>(control(fd, SNDRV_PCM_IOCTL_USER_PVERSION, &user_version));

    const SampleFormat formats[] = {SampleFormat::f32, SampleFormat::s32, SampleFormat::s24_in_32,
                                    SampleFormat::s24_packed, SampleFormat::s16};
    const u32 channel_choices[2] = {channels, channels == 1 ? 2U : 1U};
    snd_pcm_hw_params params{};
    bool found = false;
    SampleFormat chosen_format = SampleFormat::s16;
    u32 chosen_channels = channels;
    for (const SampleFormat format : formats) {
        for (const u32 choice : channel_choices) {
            params_any(params);
            mask_only(params, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
            mask_only(params, SNDRV_PCM_HW_PARAM_FORMAT, format_code(format));
            mask_only(params, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
            interval_range(params, SNDRV_PCM_HW_PARAM_CHANNELS, choice, choice);
            if (control(fd, SNDRV_PCM_IOCTL_HW_REFINE, &params) == 0) {
                found = true;
                chosen_format = format;
                chosen_channels = choice;
                break;
            }
        }
        if (found) break;
    }
    if (!found) {
        close_fd(pcm.fd);
        return EINVAL;
    }
    // The rate: ours if the device has it, else the nearest in our range.
    snd_pcm_hw_params refined = params;
    interval_range(refined, SNDRV_PCM_HW_PARAM_RATE, rate, rate);
    if (control(fd, SNDRV_PCM_IOCTL_HW_REFINE, &refined) != 0) {
        refined = params;
        const snd_interval& rates = *interval_of(refined, SNDRV_PCM_HW_PARAM_RATE);
        unsigned int low = rates.min < minimum_rate ? minimum_rate : rates.min;
        unsigned int high = rates.max > maximum_rate ? maximum_rate : rates.max;
        if (low > high) {
            close_fd(pcm.fd);
            return EINVAL;
        }
        // Nearest to ours within what the device offers.
        unsigned int target = rate < low ? low : (rate > high ? high : rate);
        interval_range(refined, SNDRV_PCM_HW_PARAM_RATE, target, high);
        if (control(fd, SNDRV_PCM_IOCTL_HW_REFINE, &refined) != 0) {
            interval_range(refined, SNDRV_PCM_HW_PARAM_RATE, low, target);
            if (control(fd, SNDRV_PCM_IOCTL_HW_REFINE, &refined) != 0) {
                close_fd(pcm.fd);
                return EINVAL;
            }
        }
    }
    params = refined;
    // Buffer: as near the buffering (the inventory's ceiling) as the device
    // allows; period: about 10 ms, the inventory's step.
    const snd_interval& granted_rate = *interval_of(params, SNDRV_PCM_HW_PARAM_RATE);
    const u64 device_rate = granted_rate.min;
    const u64 buffer_target = static_cast<u64>(buffering.count_milliseconds()) * device_rate / 1000U;
    const u64 ten_ms = device_rate / 100U;
    const unsigned int period_target = static_cast<unsigned int>(ten_ms < 64U ? 64U : ten_ms);
    snd_pcm_hw_params sized = params;
    interval_range(sized, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period_target / 2U, period_target * 2U);
    interval_range(sized, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, static_cast<unsigned int>(buffer_target / 2U),
                   static_cast<unsigned int>(buffer_target));
    if (control(fd, SNDRV_PCM_IOCTL_HW_REFINE, &sized) == 0) params = sized;
    const int set = control(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &params);
    if (set != 0) {
        close_fd(pcm.fd);
        return set;
    }
    const u32 period = (*interval_of(params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)).min;
    const u32 buffer = (*interval_of(params, SNDRV_PCM_HW_PARAM_BUFFER_SIZE)).min;
    const u32 granted = (*interval_of(params, SNDRV_PCM_HW_PARAM_RATE)).min;
    // Software parameters: wake when a period is free (capture: full; the
    // playback wake follows the inventory, AlsaBackend::follow_level),
    // start playback once two periods are queued (the inventory's floor),
    // stop at an underrun.
    snd_pcm_sw_params software{};
    software.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    software.period_step = 1;
    software.avail_min = period;
    software.start_threshold = direction == Direction::playback ? (2U * period < buffer ? 2U * period : buffer) : 1U;
    software.stop_threshold = buffer;
    software.silence_threshold = 0;
    software.silence_size = 0;
    software.proto = SNDRV_PCM_VERSION;
    const int sw = control(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &software);
    if (sw != 0) {
        close_fd(pcm.fd);
        return sw;
    }
    pcm.format.rate = granted;
    pcm.format.channels = chosen_channels;
    pcm.format.format = chosen_format;
    pcm.format.period_frames = period > maximum_device_frames ? maximum_device_frames : period;
    // The kernel does not say the converter's or the codec's delay; the
    // queue is the inventory, which the engine adds. Capture waits a
    // period.
    pcm.format.latency =
        direction == Direction::playback
            ? Duration()
            : Duration::nanoseconds(static_cast<i64>(static_cast<u64>(period) * 1000000000ULL / (granted == 0 ? 1U : granted)));
    pcm.format.queue_frames = direction == Direction::playback ? buffer : 0U;
    pcm.buffer_frames = buffer;
    pcm.software = software;
    pcm.woken_at_level = 0;
    pcm.frame_bytes = sample_bytes(chosen_format) * chosen_channels;
    OperationResult<Buffer<Byte>> made =
        Buffer<Byte>::allocate_zeroed(static_cast<usize>(pcm.format.period_frames) * pcm.frame_bytes);
    if (made.failed()) {
        close_fd(pcm.fd);
        return ENOMEM;
    }
    pcm.bytes = static_cast<OperationResult<Buffer<Byte>>&&>(made).take_value();
    const int prepared = control(fd, SNDRV_PCM_IOCTL_PREPARE, nullptr);
    if (prepared != 0) {
        close_fd(pcm.fd);
        return prepared;
    }
    return 0;
}

// The first PCM of the direction that opens, card by card.
int open_first(Pcm& pcm, const Direction direction, const u32 rate, const u32 channels,
               const Duration buffering) noexcept {
    int last = ENOENT;
    for (int card = 0; card < maximum_cards; ++card) {
        char path[path_capacity]{};
        control_path(card, path);
        const int control_fd = open_retrying(path, O_RDONLY);
        if (control_fd < 0) continue;
        int device = -1;
        for (;;) {
            if (control(control_fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &device) != 0 || device < 0) break;
            last = open_pcm(pcm, card, device, direction, rate, channels, buffering);
            if (last == 0) {
                static_cast<void>(::close(control_fd));
                return 0;
            }
        }
        static_cast<void>(::close(control_fd));
    }
    return last;
}

OperationStatus open_failure(const int error) noexcept {
    if (error == ENOENT || error == ENODEV || error == ENXIO) {
        return host_failure::failed(ErrorKind::not_found, "stxlib.audio.alsa.open", HostCode::none,
                                    ForeignCode::of(ForeignFamily::posix_errno, error));
    }
    if (error == EBUSY) {
        return host_failure::failed(ErrorKind::limit_exceeded, "stxlib.audio.alsa.open", HostCode::busy,
                                    ForeignCode::of(ForeignFamily::posix_errno, error));
    }
    if (error == EACCES || error == EPERM) {
        return host_failure::failed(ErrorKind::permission_denied, "stxlib.audio.alsa.open", HostCode::none,
                                    ForeignCode::of(ForeignFamily::posix_errno, error));
    }
    if (error == ENOMEM) return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.alsa.open", HostCode::none);
    return host_failure::failed(ErrorKind::foreign_failure, "stxlib.audio.alsa.open", HostCode::none,
                                ForeignCode::of(ForeignFamily::posix_errno, error));
}

} // namespace

class AlsaBackend final : public DeviceBackend {
public:
    AlsaBackend() noexcept = default;
    ~AlsaBackend() override;
    AlsaBackend(const AlsaBackend&) = delete;
    AlsaBackend& operator=(const AlsaBackend&) = delete;
    AlsaBackend(AlsaBackend&&) = delete;
    AlsaBackend& operator=(AlsaBackend&&) = delete;

    [[nodiscard]] Backend kind() const noexcept override { return Backend::alsa; }
    [[nodiscard]] OperationStatus open(Engine& engine) noexcept override;
    [[nodiscard]] OperationStatus start() noexcept override;
    [[nodiscard]] OperationStatus stop() noexcept override;
    void close() noexcept override;

private:
    static void run(const StopSignal& stop, void* context) noexcept;
    [[nodiscard]] int open_direction(Pcm& pcm, Direction direction) noexcept;
    // Feeds an errno from the PCM to the machine; true while the stream can
    // go on with this PCM.
    bool handle_error(Pcm& pcm, int error) noexcept;
    void act(const Transition& taken, Pcm& pcm) noexcept;
    bool write_period(Pcm& pcm) noexcept;
    bool write_frames(Pcm& pcm, u32 frames, const DeviceTiming& timing) noexcept;
    void follow_level(Pcm& pcm) noexcept;
    bool read_available(Pcm& pcm) noexcept;

    Engine* engine_{nullptr};
    Pcm output_{};
    Pcm input_{};
    int wake_fd_{-1};
    Thread thread_{};
    bool thread_running_{false};
    bool lost_{false};
};

AlsaBackend::~AlsaBackend() { close(); }

int AlsaBackend::open_direction(Pcm& pcm, const Direction direction) noexcept {
    Engine& engine = *engine_;
    const u32 channels = direction == Direction::playback ? engine.output_channels() : engine.input_channels();
    const DeviceText& named = direction == Direction::playback ? engine.output_device() : engine.input_device();
    if (named.empty()) return open_first(pcm, direction, engine.rate(), channels, engine.buffering());
    int card = 0;
    int device = 0;
    if (!parse_device_id(named.view(), card, device)) return ENOENT;
    return open_pcm(pcm, card, device, direction, engine.rate(), channels, engine.buffering());
}

OperationStatus AlsaBackend::open(Engine& engine) noexcept {
    engine_ = &engine;
    engine.set_backend(Backend::alsa);
    if (engine.wants_output()) {
        const int error = open_direction(output_, Direction::playback);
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
        const int error = open_direction(input_, Direction::capture);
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
    wake_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake_fd_ < 0) {
        const int error = errno;
        close();
        return open_failure(error);
    }
    return OperationStatus::success();
}

OperationStatus AlsaBackend::start() noexcept {
    if (thread_running_) return OperationStatus::success();
    if (lost_) return host_failure::failed(ErrorKind::io_failure, "stxlib.audio.alsa.start", HostCode::stream_closed);
    if (input_.fd >= 0) {
        const int error = control(input_.fd, SNDRV_PCM_IOCTL_START, nullptr);
        if (error != 0 && error != EBADFD) return open_failure(error);
    }
    u64 drained = 0;
    // stxc-wait: peer the eventfd is non-blocking (EFD_NONBLOCK): never blocks
    static_cast<void>(::read(wake_fd_, &drained, sizeof(drained)));
    OperationResult<Thread> started = Thread::start(&AlsaBackend::run, this, device_thread_stack);
    if (started.failed()) return started.status();
    thread_ = static_cast<OperationResult<Thread>&&>(started).take_value();
    thread_running_ = true;
    return OperationStatus::success();
}

OperationStatus AlsaBackend::stop() noexcept {
    if (!thread_running_) return OperationStatus::success();
    thread_.request_stop();
    const u64 one = 1;
    // stxc-wait: peer the eventfd is non-blocking (EFD_NONBLOCK): never blocks
    static_cast<void>(::write(wake_fd_, &one, sizeof(one)));
    // stxc-wait: join stop then join: request_stop() and the eventfd write just above end the thread's poll
    static_cast<void>(thread_.join());
    thread_running_ = false;
    // Drop what is queued and make the PCMs ready for the next start.
    if (output_.fd >= 0) {
        static_cast<void>(control(output_.fd, SNDRV_PCM_IOCTL_DROP, nullptr));
        static_cast<void>(control(output_.fd, SNDRV_PCM_IOCTL_PREPARE, nullptr));
    }
    if (input_.fd >= 0) {
        static_cast<void>(control(input_.fd, SNDRV_PCM_IOCTL_DROP, nullptr));
        static_cast<void>(control(input_.fd, SNDRV_PCM_IOCTL_PREPARE, nullptr));
    }
    return OperationStatus::success();
}

void AlsaBackend::close() noexcept {
    static_cast<void>(stop());
    close_fd(output_.fd);
    close_fd(input_.fd);
    close_fd(wake_fd_);
    output_.bytes = Buffer<Byte>();
    input_.bytes = Buffer<Byte>();
}

void AlsaBackend::act(const Transition& taken, Pcm& pcm) noexcept {
    Engine& engine = *engine_;
    switch (taken.action) {
    case MachineAction::reroute: {
        close_fd(pcm.fd);
        const u32 channels = pcm.direction == Direction::playback ? engine.output_channels() : engine.input_channels();
        Pcm fresh{};
        const int error = open_first(fresh, pcm.direction, engine.rate(), channels, engine.buffering());
        // The new device must keep the granted format: the engine's scratch
        // and resampler were made for it.
        if (error != 0 || fresh.format.rate != pcm.format.rate || fresh.format.channels != pcm.format.channels ||
            fresh.format.format != pcm.format.format) {
            close_fd(fresh.fd);
            act(engine.apply(MachineInput::reroute_failed, pcm.direction), pcm);
            return;
        }
        pcm.fd = fresh.fd;
        pcm.card = fresh.card;
        pcm.device = fresh.device;
        pcm.buffer_frames = fresh.buffer_frames;
        pcm.software = fresh.software;
        pcm.woken_at_level = 0;
        if (pcm.direction == Direction::capture) static_cast<void>(control(pcm.fd, SNDRV_PCM_IOCTL_START, nullptr));
        engine.rerouted(pcm.direction);
        return;
    }
    case MachineAction::report_lost:
    case MachineAction::report_failure:
        lost_ = true;
        return;
    case MachineAction::none:
    case MachineAction::ignored:
    case MachineAction::refuse:
    case MachineAction::start_device:
    case MachineAction::drain_device:
    case MachineAction::stop_device:
    case MachineAction::report_changed:
        return;
    }
}

bool AlsaBackend::handle_error(Pcm& pcm, const int error) noexcept {
    Engine& engine = *engine_;
    const Classification classification = classify_alsa_errno(error);
    if (classification.kind == Classified::none) return true;
    if (classification.kind == Classified::recover) {
        if (error == EPIPE) {
            if (pcm.direction == Direction::playback) {
                engine.note_output_underflow();
            } else {
                engine.note_input_overflow();
            }
        }
        if (error == ESTRPIPE) {
            // Resume answers EAGAIN until the hardware is back; PREPARE
            // then restarts it from silence.
            for (int tries = 0; tries < 100; ++tries) {
                const int resumed = control(pcm.fd, SNDRV_PCM_IOCTL_RESUME, nullptr);
                if (resumed != EAGAIN) break;
                sleep_for(Duration::milliseconds(10));
            }
        }
        if (error == EPIPE || error == ESTRPIPE) {
            const int prepared = control(pcm.fd, SNDRV_PCM_IOCTL_PREPARE, nullptr);
            if (prepared != 0) return handle_error(pcm, prepared);
            if (pcm.direction == Direction::capture) static_cast<void>(control(pcm.fd, SNDRV_PCM_IOCTL_START, nullptr));
        }
        return true;
    }
    if (classification.input == MachineInput::backend_failure) {
        engine.record_failure(host_failure::record(ErrorKind::io_failure, "stxlib.audio.alsa.transfer", HostCode::none,
                                                   ForeignCode::of(ForeignFamily::posix_errno, error)));
    }
    act(engine.apply(classification.input, pcm.direction), pcm);
    return !lost_ && pcm.fd >= 0;
}

// Playback wakes (POLLOUT) when the buffer has avail_min frames free; set
// it so that is when the queue has fallen a period below the inventory's
// level. Redone when the level moves; SW_PARAMS is allowed in any state
// past setup.
void AlsaBackend::follow_level(Pcm& pcm) noexcept {
    Engine& engine = *engine_;
    const u32 level = engine.output_level();
    if (level == pcm.woken_at_level) return;
    const u32 period = pcm.format.period_frames;
    const u32 queued_at_wake = level > period ? level - period : 0;
    const u32 free_at_wake = pcm.buffer_frames > queued_at_wake ? pcm.buffer_frames - queued_at_wake : period;
    snd_pcm_sw_params software = pcm.software;
    software.avail_min = free_at_wake < period ? period : free_at_wake;
    if (control(pcm.fd, SNDRV_PCM_IOCTL_SW_PARAMS, &software) == 0) {
        pcm.software = software;
        pcm.woken_at_level = level;
    }
}

// Tops the queue up to the inventory's level, a period at a time; false
// when the PCM is gone.
bool AlsaBackend::write_period(Pcm& pcm) noexcept {
    Engine& engine = *engine_;
    snd_pcm_sframes_t delay = 0;
    DeviceTiming timing{};
    timing.now = IntervalTime::now();
    u32 queued = 0;
    if (control(pcm.fd, SNDRV_PCM_IOCTL_DELAY, &delay) == 0 && delay > 0) {
        timing.delay = Duration::nanoseconds(static_cast<i64>(delay) * 1000000000LL / pcm.format.rate);
        queued = static_cast<u32>(delay);
    }
    u32 wanted = engine.output_wanted(queued);
    if (wanted == 0 && pcm.woken_at_level != engine.output_level()) {
        // The wake could not follow the level (SW_PARAMS refused), so
        // POLLOUT is ready while the queue is above it: pace by half a
        // period instead of spinning.
        follow_level(pcm);
        if (pcm.woken_at_level != engine.output_level()) {
            sleep_for(Duration::nanoseconds(static_cast<i64>(pcm.format.period_frames) * 500000000LL /
                                            (pcm.format.rate == 0 ? 1 : pcm.format.rate)));
        }
        return true;
    }
    // One chunk at most the scratch's period (a reroute keeps the first
    // device's period).
    const u32 chunk_limit = static_cast<u32>(pcm.bytes.count() / pcm.frame_bytes);
    while (wanted != 0) {
        const u32 frames = wanted < chunk_limit ? wanted : chunk_limit;
        if (!write_frames(pcm, frames, timing)) return false;
        wanted -= frames;
    }
    follow_level(pcm);
    return true;
}

// Renders `frames` and writes them; false when the PCM is gone.
bool AlsaBackend::write_frames(Pcm& pcm, const u32 frames, const DeviceTiming& timing) noexcept {
    Engine& engine = *engine_;
    engine.render(pcm.bytes.mutable_view().data(), frames, timing);
    u32 written = 0;
    while (written < frames) {
        snd_xferi transfer{};
        transfer.buf = pcm.bytes.mutable_view().data() + static_cast<usize>(written) * pcm.frame_bytes;
        transfer.frames = frames - written;
        const int error = control(pcm.fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &transfer);
        if (error == 0) {
            written += static_cast<u32>(transfer.result);
            continue;
        }
        if (error == EAGAIN) {
            pollfd wait[2] = {{pcm.fd, POLLOUT, 0}, {wake_fd_, POLLIN, 0}};
            const int ready = ::poll(wait, 2, 1000);
            if (ready > 0 && (wait[1].revents & POLLIN) != 0) return true; // stop() is waiting
            if (ready > 0 && (wait[0].revents & (POLLERR | POLLNVAL)) != 0 && (wait[0].revents & POLLOUT) == 0) {
                return handle_error(pcm, ENODEV);
            }
            continue;
        }
        return handle_error(pcm, error);
    }
    return true;
}

// Reads what the capture PCM holds; false when it is gone.
bool AlsaBackend::read_available(Pcm& pcm) noexcept {
    Engine& engine = *engine_;
    for (;;) {
        snd_xferi transfer{};
        transfer.buf = pcm.bytes.mutable_view().data();
        transfer.frames = pcm.format.period_frames;
        const int error = control(pcm.fd, SNDRV_PCM_IOCTL_READI_FRAMES, &transfer);
        if (error == EAGAIN) return true;
        if (error != 0) return handle_error(pcm, error);
        if (transfer.result <= 0) return true;
        DeviceTiming timing{};
        timing.now = IntervalTime::now();
        engine.capture(pcm.bytes.view().data(), static_cast<u32>(transfer.result), timing);
    }
}

void AlsaBackend::run(const StopSignal& stop, void* const context) noexcept {
    AlsaBackend& backend = *static_cast<AlsaBackend*>(context);
    Engine& engine = *backend.engine_;
    const DeviceFormat& paced = backend.output_.fd >= 0 ? backend.output_.format : backend.input_.format;
    raise_audio_thread_priority(
        Duration::nanoseconds(static_cast<i64>(paced.period_frames) * 1000000000LL / (paced.rate == 0 ? 1 : paced.rate)));
    while (!stop.requested() && !backend.lost_) {
        pollfd wait[3]{};
        nfds_t count = 0;
        if (backend.output_.fd >= 0) {
            wait[count] = pollfd{backend.output_.fd, POLLOUT, 0};
            ++count;
        }
        if (backend.input_.fd >= 0) {
            wait[count] = pollfd{backend.input_.fd, POLLIN, 0};
            ++count;
        }
        wait[count] = pollfd{backend.wake_fd_, POLLIN, 0};
        ++count;
        const int ready = ::poll(wait, count, 1000);
        if (ready < 0 && errno != EINTR) break;
        if (stop.requested()) break;
        // Input first, so a duplex block sees this period's input.
        if (backend.input_.fd >= 0 && !backend.read_available(backend.input_)) break;
        if (backend.output_.fd >= 0) {
            // Each wake tops the queue up to the inventory's level (the
            // first fills it; avail_min wakes us a period below it).
            if (!backend.write_period(backend.output_)) break;
        }
        engine.deliver_notices();
    }
    engine.deliver_notices();
}

OperationResult<Unique<DeviceBackend>> make_alsa_backend() noexcept {
    OperationResult<Unique<AlsaBackend>> made = Unique<AlsaBackend>::make();
    if (made.failed()) {
        const OperationStatus status = made.status();
        return OperationResult<Unique<DeviceBackend>>::failure(*status.error());
    }
    Unique<DeviceBackend> result = static_cast<OperationResult<Unique<AlsaBackend>>&&>(made).take_value();
    return OperationResult<Unique<DeviceBackend>>::success(static_cast<Unique<DeviceBackend>&&>(result));
}

OperationStatus list_alsa_devices(DeviceList& devices) noexcept {
    bool any_card = false;
    bool first_playback = true;
    bool first_capture = true;
    for (int card = 0; card < maximum_cards; ++card) {
        char path[path_capacity]{};
        control_path(card, path);
        const int control_fd = open_retrying(path, O_RDONLY);
        if (control_fd < 0) continue;
        any_card = true;
        snd_ctl_card_info card_info{};
        static_cast<void>(control(control_fd, SNDRV_CTL_IOCTL_CARD_INFO, &card_info));
        int device = -1;
        for (;;) {
            if (control(control_fd, SNDRV_CTL_IOCTL_PCM_NEXT_DEVICE, &device) != 0 || device < 0) break;
            for (int stream = 0; stream < 2; ++stream) {
                snd_pcm_info info{};
                info.device = static_cast<unsigned int>(device);
                info.subdevice = 0;
                info.stream = stream == 0 ? SNDRV_PCM_STREAM_PLAYBACK : SNDRV_PCM_STREAM_CAPTURE;
                if (control(control_fd, SNDRV_CTL_IOCTL_PCM_INFO, &info) != 0) continue;
                const Direction direction = stream == 0 ? Direction::playback : Direction::capture;
                char id[path_capacity]{};
                device_id(card, device, id);
                DeviceInfo entry{};
                const OperationResult<TextView> id_text = validate_utf8(id, __builtin_strlen(id));
                if (id_text.failed()) continue;
                entry.id = DeviceText::of(*id_text.value());
                entry.name = kernel_text(info.name, sizeof(info.name));
                if (entry.name.empty()) entry.name = kernel_text(card_info.name, sizeof(card_info.name));
                entry.backend = Backend::alsa;
                entry.direction = direction;
                bool& first = direction == Direction::playback ? first_playback : first_capture;
                entry.is_default = first;
                first = false;
                entry.channels = maximum_channels;
                entry.rate = 0;
                devices.append(entry);
            }
        }
        static_cast<void>(::close(control_fd));
    }
    if (!any_card) return host_failure::failed(ErrorKind::not_found, "stxlib.audio.alsa.list", HostCode::none);
    return OperationStatus::success();
}

} // namespace stxlib::audio::detail
