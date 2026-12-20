#pragma once

// stxlib::audio: device streams, devices and blocking I/O for GUI.Forms'
// in-house audio (the owner's rulings, interview 2026-12-06). It replaces
// miniaudio and PortAudio under the membrane; GUIForms::Audio wraps it in
// std types and runs headless (no GUI.Forms Application needed). The design
// study is the projects' audio DISMANTLE note; the rulings it follows:
//
// - Layers. (a) Stream: a device stream that calls the program on an audio
//   thread (below). (b) BlockingStream: blocking read and write on (a).
//   (c) the present mixer (clips, sounds, volume, pitch, looping, seeking)
//   sits on (b) in GUI.Forms and is not part of this header.
// - Full duplex from the start: one Stream may play and capture; the
//   program sees input and output in the same call.
// - Shared mode always. One consistent shared latency; no exclusive mode.
// - Latency is a control issue, not a mode: `buffering` (default 100 ms)
//   is a ceiling of inventory the stream may hold to keep its rate while
//   the machine is busy (as LivePacing's inventory does), not a fixed
//   delay; StreamFacts reports what the device granted.
// - Device formats: PCM s16, s24 (packed or in 32 bits), s32 and f32, one
//   or two channels, 44.1 to 192 kHz. The program always works in
//   interleaved 32-bit float at its own rate; conversion to the device's
//   format and rate is ours (the accepted fractional resampler).
// - No network audio; no system audio library loaded on Linux.
//
// Backends: PulseAudio's native protocol spoken by us over STXlib's local
// sockets (io.hpp), which serves PulseAudio and PipeWire (pipewire-pulse),
// then the kernel's ALSA interface directly (no libpulse, no libasound);
// WASAPI (shared, event-driven) on Windows; CoreAudio's AUHAL on macOS;
// Web Audio (an AudioWorklet reading a shared ring) under Emscripten; OSS on
// FreeBSD; the Haiku Media Kit. The null backend paces a stream on the
// interval clock with no device (tests, headless rendering).
//
// The audio thread. Where the host lets us (Pulse, ALSA, WASAPI, OSS, Web,
// null) the program's callback runs on an STXlib Thread that the stream
// owns, raised to the host's audio priority where the host has one. Where
// the host owns the real-time thread (CoreAudio's HAL thread) the callback
// runs there, since a hand-off would add a period of latency. Either way:
// one thread at a time, never a UI thread, and the callback must not block,
// allocate, take locks shared with other threads, or longjmp.
//
// Device loss. Every backend reports the loss of its device (unplugged,
// invalidated, the sound server gone, the stream killed) to one state
// machine (StreamState). A stream that follows the default device moves to
// the new default where the host names one and reports device_changed; a
// stream on a named device becomes lost: its callback is no longer called,
// start() fails, and the program closes it or opens another.
//
// No platform or std type crosses this header; handles are the backends'
// own.

#include "stxlib/clocks.hpp"
#include "stxlib/result.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::audio {

inline constexpr u32 minimum_rate = 44100;
inline constexpr u32 maximum_rate = 192000;
inline constexpr u32 maximum_channels = 2;
// The largest block a callback is given, and the largest fixed block a
// program may ask for.
inline constexpr u32 maximum_block_frames = 8192;
inline constexpr i64 default_buffering_milliseconds = 100;
// The smallest and largest inventory ceiling a stream accepts.
inline constexpr i64 minimum_buffering_milliseconds = 5;
inline constexpr i64 maximum_buffering_milliseconds = 2000;

enum class SampleFormat : u8 {
    s16 = 0,        // signed 16-bit little-endian
    s24_packed = 1, // signed 24-bit little-endian in 3 bytes
    s24_in_32 = 2,  // signed 24-bit in the low 3 bytes of a 32-bit little-endian word
    s32 = 3,        // signed 32-bit little-endian
    f32 = 4,        // IEEE 754 binary32 little-endian
};

// Bytes of one sample; 0 for a value outside the set.
struct sample_bytes_t final {
    [[nodiscard]] u32 operator()(SampleFormat format) const noexcept;
};
inline constexpr sample_bytes_t sample_bytes{};
struct sample_format_name_t final {
    [[nodiscard]] TextView operator()(SampleFormat format) const noexcept;
};
inline constexpr sample_format_name_t sample_format_name{};

enum class Backend : u8 {
    automatic = 0, // the host's order: Linux tries pulse, then alsa
    null = 1,
    pulse = 2,
    alsa = 3,
    wasapi = 4,
    core_audio = 5,
    web_audio = 6,
    oss = 7,
    haiku = 8,
};

struct backend_name_t final {
    [[nodiscard]] TextView operator()(Backend backend) const noexcept;
};
inline constexpr backend_name_t backend_name{};
// Whether this build has the backend's code (it may still find no server
// or device at run time). automatic and null are always true.
struct backend_built_t final {
    [[nodiscard]] bool operator()(Backend backend) const noexcept;
};
inline constexpr backend_built_t backend_built{};

enum class Direction : u8 {
    playback = 0,
    capture = 1,
};

inline constexpr usize device_text_capacity = 256;

// A device's identity or name: UTF-8, cut at a whole sequence to
// device_text_capacity bytes. A fixed value: no allocation.
class DeviceText final {
public:
    constexpr DeviceText() noexcept = default;
    // Copies `text`, cut at the last whole UTF-8 sequence that fits; text
    // that is not UTF-8 is cut before its first invalid byte.
    [[nodiscard]] static DeviceText of(TextView text) noexcept;

    [[nodiscard]] TextView view() const& noexcept;
    TextView view() const&& = delete;
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    [[nodiscard]] bool equals(TextView text) const noexcept;

private:
    char bytes_[device_text_capacity]{};
    u16 count_{0};
};

struct DeviceInfo final {
    // Stable for the backend while the device exists: the Pulse sink or
    // source name, ALSA "hw:<card>,<device>", the WASAPI endpoint id, the
    // CoreAudio device UID, the OSS device path. A stream opened by id
    // stays on that device.
    DeviceText id{};
    // For people (the description the host gives).
    DeviceText name{};
    Backend backend{Backend::null};
    Direction direction{Direction::playback};
    bool is_default{false};
    // At most maximum_channels: a device with more is offered as stereo.
    u32 channels{0};
    // The device's own rate where the host says, else 0.
    u32 rate{0};
};

inline constexpr usize maximum_devices = 64;

// A snapshot of the devices one backend offers. Fixed storage.
class DeviceList final {
public:
    [[nodiscard]] usize count() const noexcept { return count_; }
    // Requirement: index < count().
    [[nodiscard]] const DeviceInfo& operator[](usize index) const& noexcept;
    const DeviceInfo& operator[](usize index) const&& = delete;
    // More devices existed than maximum_devices; the rest were left out.
    [[nodiscard]] bool truncated() const noexcept { return truncated_; }

    // For backends: appends, or marks the list truncated when full.
    void append(const DeviceInfo& device) noexcept;
    void clear() noexcept;

private:
    DeviceInfo devices_[maximum_devices]{};
    usize count_{0};
    bool truncated_{false};
};

// The devices of `backend` (automatic: the backend a stream would open).
// Fills `devices` (cleared first). Failures: unsupported when the backend
// is not built; not_found when no server or device answers (Pulse: no
// socket; ALSA: no card); foreign_failure with the host's code.
struct list_devices_t final {
    [[nodiscard]] OperationStatus operator()(Backend backend, DeviceList& devices) const noexcept;
};
inline constexpr list_devices_t list_devices{};

// ---- whole-buffer rate conversion ----

// A recorded sound converted to another rate once, with the streams' own
// resampler: GUI.Forms' present mixer runs at the device's rate and converts
// each clip when it is loaded and when the device's rate changes, never per
// block. Rates are minimum_rate to maximum_rate, channels 1 or 2.

// The frames convert_rate writes for `frames` input frames:
// ceil(frames * output_rate / input_rate). 0 for a rate outside the limits
// or a count whose product does not fit.
struct converted_frames_t final {
    [[nodiscard]] u64 operator()(u64 frames, u32 input_rate, u32 output_rate) const noexcept;
};
inline constexpr converted_frames_t converted_frames{};

// Converts `input` (interleaved frames of `channels` channels at
// `input_rate`) into the first converted_frames(...) * channels samples of
// `output` (at `output_rate`), aligned: output frame k is the input's sound
// at k / output_rate seconds to within half an output frame (the
// resampler's delay removed in whole frames), and the tail the delay still
// held is flushed into it. Equal rates copy. `input` and
// `output` must not overlap. The resampler's design and FIFOs are
// allocated for the call and freed before it returns.
// Failures, `output` unchanged: invalid_argument (channels, a rate outside
// the limits, an input that is not whole frames, an output shorter than
// converted_frames(...) * channels), with the field in the message;
// out_of_memory.
struct convert_rate_t final {
    [[nodiscard]] OperationStatus operator()(View<float> input, u32 channels, u32 input_rate, u32 output_rate,
                                             MutableView<float> output) const noexcept;
};
inline constexpr convert_rate_t convert_rate{};

// ---- layer (a): the device stream ----

// What the program is asked to do in one call.
struct Block final {
    u32 frames{0};
    // Program-rate frames handed out before this block.
    u64 position{0};
    // When the block was asked for, on the interval clock.
    IntervalTime now{};
    // Estimates on the interval clock: when this block's first output frame
    // will be heard, and when its first input frame was captured. Equal to
    // `now` where the backend cannot say.
    IntervalTime output_time{};
    IntervalTime input_time{};
    // Since the previous block: the device played silence for lack of
    // output; input frames were dropped (the inventory was full); input was
    // missing and silence stands in for it.
    bool output_underflow{false};
    bool input_overflow{false};
    bool input_underflow{false};
};

enum class BlockAnswer : u8 {
    carry_on = 0,
    drain = 1, // this was the last block: play what is queued, then stop
    abort = 2, // stop now; queued output is dropped
};

enum class StreamState : u8 {
    stopped = 0,  // open, not running (after open, stop, drain or abort)
    running = 1,
    draining = 2, // the program answered drain; queued output still playing
    lost = 3,     // the device or the server is gone; the callback is no longer called
    failed = 4,   // the backend failed in a way that is not a loss (an error record says why)
};

struct stream_state_name_t final {
    [[nodiscard]] TextView operator()(StreamState state) const noexcept;
};
inline constexpr stream_state_name_t stream_state_name{};

enum class NoticeKind : u8 {
    state_changed = 0,
    device_lost = 1,    // the stream's device went away (state lost)
    device_changed = 2, // a default-following stream moved to the new default
    server_lost = 3,    // the sound server closed the connection (state lost)
};

struct StreamNotice final {
    NoticeKind kind{NoticeKind::state_changed};
    StreamState state{StreamState::stopped};
    Direction direction{Direction::playback};
};

// The program's side of a stream: a non-owning delegate (house style,
// section 5). Both run on the audio thread: process for each block, changed
// between blocks. Either may be null (a null process plays silence).
struct StreamCallbacks final {
    void* context{nullptr};
    // `input` holds frames * input_channels interleaved samples (empty
    // without input); `output` holds frames * output_channels, zeroed
    // before the call. Both are valid only during the call.
    BlockAnswer (*process)(void* context, const Block& block, View<float> input,
                           MutableView<float> output) noexcept{nullptr};
    void (*changed)(void* context, const StreamNotice& notice) noexcept{nullptr};
};

struct StreamConfig final {
    // The program's rate and channel counts. 0 output channels opens a
    // capture-only stream; 0 input channels a playback-only one.
    u32 rate{48000};
    u32 output_channels{2};
    u32 input_channels{0};
    // Frames per call: 0 lets the device choose per call (at most
    // maximum_block_frames); otherwise every call has exactly this many.
    u32 block_frames{0};
    // The inventory ceiling.
    Duration buffering{Duration::milliseconds(default_buffering_milliseconds)};
    // Empty: the default device, followed when it changes.
    TextView output_device{};
    TextView input_device{};
    Backend backend{Backend::automatic};
    // Shown by sound servers that list clients (Pulse's application.name).
    TextView application_name{};
};

// What the device granted, fixed once the stream is open.
struct StreamFacts final {
    Backend backend{Backend::null};
    u32 output_rate{0};
    u32 input_rate{0};
    SampleFormat output_format{SampleFormat::f32};
    SampleFormat input_format{SampleFormat::f32};
    u32 output_channels{0};
    u32 input_channels{0};
    // Device latency plus our own buffering, each way.
    Duration output_latency{};
    Duration input_latency{};
};

// Counters only grow.
struct StreamCounters final {
    u64 blocks{0};
    u64 frames{0};
    u64 output_underflows{0};
    u64 input_overflows{0};
    u64 input_underflows{0};
    u64 device_losses{0};
    u64 device_changes{0};
};

class Stream final {
public:
    // Opens the devices and negotiates formats; the stream is stopped.
    // Failures: invalid_argument for a config outside the limits (rate,
    // channels, block, buffering), with the field named in the message;
    // unsupported for a backend not built; not_found for a device id no
    // backend device has, or no device at all; permission_denied when the
    // host refuses (a Pulse server of another user, capture without
    // consent); limit_exceeded with HostCode::busy when the device is held;
    // out_of_memory; foreign_failure with the host's code.
    [[nodiscard]] static OperationResult<Stream> open(const StreamConfig& config,
                                                      const StreamCallbacks& callbacks) noexcept;

    Stream() noexcept = default;
    // Stops (abort) and closes; no callback runs after it returns.
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    Stream(Stream&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }
    Stream& operator=(Stream&& other) noexcept;

    [[nodiscard]] bool is_open() const noexcept { return state_ != nullptr; }

    // stopped -> running. Failures: disposed when empty; invalid_argument
    // (HostCode::invalid_state) in lost or failed; the backend's failure.
    [[nodiscard]] OperationStatus start() noexcept;
    // Plays what is queued, then stops; returns once stopped (at most the
    // buffering plus the device latency). Any state but lost and failed.
    [[nodiscard]] OperationStatus stop() noexcept;
    // Stops at once, dropping queued output. Returns once the callback is no
    // longer called.
    [[nodiscard]] OperationStatus abort() noexcept;

    // Any thread.
    [[nodiscard]] StreamState state() const noexcept;
    [[nodiscard]] StreamFacts facts() const noexcept;
    [[nodiscard]] StreamCounters counters() const noexcept;
    // The record of a failed stream; null in any other state. Borrowed from
    // the stream.
    [[nodiscard]] const ErrorRecord* failure() const& noexcept;
    const ErrorRecord* failure() const&& = delete;

    // The stream's state, defined in src/audio/stream.cpp.
    struct State;

private:
    explicit Stream(State* const state) noexcept : state_(state) {}
    void close() noexcept;

    State* state_{nullptr};
};

// ---- layer (b): blocking read and write on (a) ----

class BlockingStream final {
public:
    // As Stream::open; the stream's own callback moves frames between the
    // device and two rings of `config.buffering` each. block_frames is the
    // device side's block.
    [[nodiscard]] static OperationResult<BlockingStream> open(const StreamConfig& config) noexcept;

    BlockingStream() noexcept = default;
    ~BlockingStream();
    BlockingStream(const BlockingStream&) = delete;
    BlockingStream& operator=(const BlockingStream&) = delete;
    BlockingStream(BlockingStream&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }
    BlockingStream& operator=(BlockingStream&& other) noexcept;

    [[nodiscard]] bool is_open() const noexcept { return state_ != nullptr; }

    [[nodiscard]] OperationStatus start() noexcept;
    [[nodiscard]] OperationStatus stop() noexcept;

    // Writes interleaved frames (frames.count() / output_channels of them),
    // waiting while the ring is full, until all are queued or `timeout`
    // passes. Returns the frames queued. Fails disposed when empty, and
    // io_failure once the stream is lost or failed (frames queued before
    // that are reported by writable_frames going to 0).
    [[nodiscard]] OperationResult<usize> write(View<float> frames, Duration timeout) noexcept;
    // Reads interleaved frames into `frames`, waiting until it is full or
    // `timeout` passes. Returns the frames read.
    [[nodiscard]] OperationResult<usize> read(MutableView<float> frames, Duration timeout) noexcept;
    // Frames that can be written or read now without waiting.
    [[nodiscard]] usize writable_frames() const noexcept;
    [[nodiscard]] usize readable_frames() const noexcept;

    [[nodiscard]] StreamState state() const noexcept;
    [[nodiscard]] StreamFacts facts() const noexcept;
    [[nodiscard]] StreamCounters counters() const noexcept;

    struct State;

private:
    explicit BlockingStream(State* const state) noexcept : state_(state) {}
    void close() noexcept;

    State* state_{nullptr};
};

} // namespace stxlib::audio
