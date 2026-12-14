#pragma once

// The stream engine: what every backend drives. One per open stream.
//
// A backend's device thread calls render() for each output period and
// capture() for each input period, in the device's format and rate. The
// engine calls the program at the program's rate and channel count,
// converts between the two (samples.hpp, the resampler), keeps the
// inventory (the input ring, at most the stream's buffering), pairs duplex
// input with output, and holds the stream's state machine (machine.hpp).
//
// Threads:
//   - configure and prepare_* run on the owner's thread before the device
//     thread starts (Thread::start orders them before it);
//   - render and capture run on the device thread, one thread at a time per
//     direction; in duplex both run on the device thread, or capture on a
//     second host thread (CoreAudio with two devices), and the input ring
//     is the only state the two share (SPSC);
//   - apply, state, counters and facts are safe from any thread.
//
// Duplex drift: with input and output on different clocks the input ring
// would fill or empty. The input path always runs through a resampler in
// duplex; capture() compares the ring's fill with its target and retunes the
// read ratio within +-1000 ppm, at most 10 ppm per period (the AWDL clock
// model's slewing: no click). Fill beyond the ring's room drops input
// (input_overflow); a short ring pads with silence (input_underflow).

#include "stxlib/atomic_word.hpp"
#include "stxlib/audio.hpp"
#include "stxlib/buffer.hpp"
#include "stxlib/clocks.hpp"
#include "stxlib/result.hpp"

#include "audio/machine.hpp"
#include "audio/resampler.hpp"
#include "audio/samples.hpp"

namespace stxlib::audio::detail {

// One direction as the device granted it.
struct DeviceFormat final {
    u32 rate{48000};
    u32 channels{2};
    SampleFormat format{SampleFormat::f32};
    // The device's own latency (hardware, server, period), not ours.
    Duration latency{};
    // The most frames one render or capture call carries.
    u32 period_frames{1024};
};

// What the device thread knows at a call.
struct DeviceTiming final {
    IntervalTime now{};
    // Output: how long until the call's first frame is heard. Input: how
    // long ago its first frame was captured.
    Duration delay{};
};

// The most frames render and capture take in one call; a longer call is
// split.
inline constexpr u32 maximum_device_frames = 16384;

class Engine final {
public:
    Engine() noexcept = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    Engine(Engine&&) = delete;
    Engine& operator=(Engine&&) = delete;
    ~Engine() = default;

    // Validates and keeps the configuration (device names are copied).
    // Failures: invalid_argument with the field in the message.
    [[nodiscard]] OperationStatus configure(const StreamConfig& config, const StreamCallbacks& callbacks) noexcept;

    [[nodiscard]] bool wants_output() const noexcept { return output_channels_ != 0; }
    [[nodiscard]] bool wants_input() const noexcept { return input_channels_ != 0; }
    [[nodiscard]] u32 rate() const noexcept { return rate_; }
    [[nodiscard]] u32 output_channels() const noexcept { return output_channels_; }
    [[nodiscard]] u32 input_channels() const noexcept { return input_channels_; }
    [[nodiscard]] u32 block_frames() const noexcept { return block_frames_; }
    [[nodiscard]] Duration buffering() const noexcept { return buffering_; }
    [[nodiscard]] const DeviceText& output_device() const noexcept { return output_device_; }
    [[nodiscard]] const DeviceText& input_device() const noexcept { return input_device_; }
    [[nodiscard]] const DeviceText& application_name() const noexcept { return application_name_; }
    [[nodiscard]] bool follows_default(Direction direction) const noexcept;

    // The device side of each direction, before the device thread starts,
    // and again from the device thread after a reroute (the stream is not
    // calling the program then). Allocates the scratch and the resampler.
    // Failures: invalid_argument for a format outside the set; out_of_memory.
    [[nodiscard]] OperationStatus prepare_output(const DeviceFormat& device) noexcept;
    [[nodiscard]] OperationStatus prepare_input(const DeviceFormat& device) noexcept;
    void set_backend(Backend backend) noexcept;

    // ---- the device thread ----

    // Fills `frames` device frames at `bytes` (frames * channels *
    // sample_bytes): the program's output while running, the queue's tail
    // while draining, silence otherwise.
    void render(Byte* bytes, u32 frames, const DeviceTiming& timing) noexcept;
    // Takes `frames` captured device frames at `bytes`.
    void capture(const Byte* bytes, u32 frames, const DeviceTiming& timing) noexcept;
    // The device played silence for lack of data (an xrun the backend saw).
    void note_output_underflow() noexcept;
    void note_input_overflow() noexcept;
    // Calls the program's changed callback for each notice raised since the
    // last call. Between blocks, on the device thread.
    void deliver_notices() noexcept;

    // ---- any thread ----

    // Feeds the machine; returns the transition taken. The caller carries
    // out its action (start_device, reroute, ...); notices are queued for
    // deliver_notices.
    Transition apply(MachineInput input, Direction direction) noexcept;
    // A reroute succeeded: the direction runs on the new default.
    void rerouted(Direction direction) noexcept;
    // Records the first failure (state failed); later ones are dropped.
    void record_failure(const ErrorRecord& record) noexcept;
    [[nodiscard]] const ErrorRecord* failure() const noexcept;

    [[nodiscard]] StreamState state() const noexcept;
    [[nodiscard]] const AtomicWord& state_word() const noexcept { return state_; }
    [[nodiscard]] StreamFacts facts() const noexcept;
    [[nodiscard]] StreamCounters counters() const noexcept;

private:
    struct OutputPath final {
        DeviceFormat device{};
        bool resample{false};
        Resampler resampler{};
        Buffer<float> program{};  // block * program channels
        Buffer<float> staging{};  // block * device channels, at the program rate
        Buffer<float> device_floats{}; // maximum_device_frames * device channels
        u32 staged{0};     // frames in staging
        u32 staged_at{0};  // frames of staging consumed
        bool ready{false};
    };

    struct InputPath final {
        DeviceFormat device{};
        bool resample{false};
        Resampler resampler{};
        Buffer<float> device_floats{}; // maximum_device_frames * device channels
        Buffer<float> converted{};     // program-rate frames, device channels
        Buffer<float> mapped{};        // program-rate frames, program channels
        Buffer<float> program{};       // block * program channels, handed to the program
        FloatRing ring{};
        usize ring_target{0};          // floats the drift control aims at
        double correction{0.0};        // the ratio's relative correction now
        bool ready{false};
    };

    void render_floats(float* out, u32 frames, const DeviceTiming& timing) noexcept;
    bool stage_block(u32 wanted_device_frames, const DeviceTiming& timing) noexcept;
    void run_program(u32 frames, const DeviceTiming& timing, bool with_output) noexcept;
    void capture_floats(const float* in, u32 frames, const DeviceTiming& timing) noexcept;
    void track_drift() noexcept;
    void arm_drain() noexcept;
    void raise_notice(u32 bit) noexcept;
    void count(u64& counter, u64 amount) noexcept;
    [[nodiscard]] u64 read_count(const u64& counter) const noexcept;
    [[nodiscard]] u32 program_block_for(u32 device_frames) const noexcept;

    // Configuration.
    u32 rate_{48000};
    u32 output_channels_{2};
    u32 input_channels_{0};
    u32 block_frames_{0};
    Duration buffering_{Duration::milliseconds(default_buffering_milliseconds)};
    DeviceText output_device_{};
    DeviceText input_device_{};
    DeviceText application_name_{};
    StreamCallbacks callbacks_{};
    Backend backend_{Backend::null};

    OutputPath output_{};
    InputPath input_{};

    // Program-rate frames handed out.
    u64 position_{0};
    // Device frames still to play before a drain is done (device thread).
    i64 drain_left_{0};

    // The machine's state, a StreamState value; notices, a bit set.
    AtomicWord state_{0};
    AtomicWord notices_{0};
    AtomicWord lost_direction_{0};
    AtomicWord failed_{0};
    // Set by a transition to draining (any thread); render turns it into
    // drain_left_.
    AtomicWord drain_armed_{0};
    ErrorRecord failure_record_ = ErrorRecord::make(ErrorKind::internal_failure, "stxlib.audio.stream");
    // Flags for the next block, set by the device thread or a second host
    // thread: bit 0 output underflow, bit 1 input overflow, bit 2 input
    // underflow.
    AtomicWord block_flags_{0};

    StreamCounters counters_{};
};

} // namespace stxlib::audio::detail
