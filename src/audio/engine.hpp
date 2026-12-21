#pragma once

// The stream engine: what every backend drives. One per open stream.
//
// A backend's device thread calls render() for each output period and
// capture() for each input period, in the device's format and rate. The
// engine calls the program at the program's rate and channel count,
// converts between the two (samples.hpp, the resampler), keeps the
// inventories (inventory.hpp: how far output runs ahead of the device, and
// in duplex how much input waits for the program), pairs duplex input with
// output, and holds the stream's state machine (machine.hpp).
//
// Output inventory: a backend asks output_wanted(queued) how many frames
// to write now, `queued` being what its device still holds, and renders
// that many; it reports a dry device with note_output_underflow(), which
// raises the inventory. render() counts the frames that went by, which is
// how the inventory drains when calm.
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
// duplex; capture() compares the ring's fill with the input inventory's
// level and retunes the read ratio within +-1000 ppm, at most 10 ppm per
// period (the AWDL clock model's slewing: no click). Fill beyond the
// ring's room drops input (input_overflow); a short ring pads with silence
// (input_underflow), raises the input inventory and tops the ring up with
// silence to the new level. When calm the level steps down and the same
// control reads the ring down to it.

#include "stxlib/atomic_word.hpp"
#include "stxlib/audio.hpp"
#include "stxlib/buffer.hpp"
#include "stxlib/clocks.hpp"
#include "stxlib/result.hpp"

#include "audio/inventory.hpp"
#include "audio/machine.hpp"
#include "audio/resampler.hpp"
#include "audio/samples.hpp"

namespace stxlib::audio::detail {

// One direction as the device granted it.
struct DeviceFormat final {
    u32 rate{48000};
    u32 channels{2};
    SampleFormat format{SampleFormat::f32};
    // The device's own fixed latency (hardware, server transport), not the
    // queue we keep in it: the inventory adds that.
    Duration latency{};
    // The device's period: the most frames one render or capture call
    // carries, and the inventory's step.
    u32 period_frames{1024};
    // The most frames the device's queue holds (its buffer); 0 when it takes
    // what it is given (the inventory's ceiling is then the buffering).
    u32 queue_frames{0};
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

// The most a device's rate may differ from the stream's, as a ratio either
// way: the resampler's own limit (resampler.cpp, Resampler::create).
inline constexpr u32 maximum_device_ratio = 64;

// The capture scratch, in frames: what one conversion of a device chunk
// may produce at the program rate. Both the converted frames (device
// channels) and the mapped frames (program channels) hold this many frames
// of up to maximum_channels floats, so the channel map can never write
// past the end whatever the two channel counts are.
inline constexpr usize capture_scratch_frames = static_cast<usize>(maximum_device_frames) * 2U * 4U + 64U;

class Engine;

// A device format the engine's scratch is sized for: a known sample
// format, 1 to maximum_channels channels, a period and queue the engine
// clamps, and a rate within maximum_device_ratio of the stream's. Made
// only by Engine::admit, which refuses anything else; prepare_output and
// prepare_input take nothing but this type, so a format a backend or a
// sound server's reply names reaches the engine's buffers only once it is
// admitted (security audit 2026-12-20, R-002).
class AdmittedFormat final {
public:
    [[nodiscard]] const DeviceFormat& format() const noexcept { return format_; }
    // The most device frames one capture conversion takes: at the largest
    // read ratio this rate pair allows (twice nominal, the drift clamp) the
    // output, plus what the resampler's output FIFO may still hold, fits
    // capture_scratch_frames. At most maximum_device_frames.
    [[nodiscard]] u32 capture_chunk_frames() const noexcept { return capture_chunk_frames_; }

private:
    friend class Engine;
    AdmittedFormat(const DeviceFormat& format, const u32 capture_chunk_frames) noexcept
        : format_(format), capture_chunk_frames_(capture_chunk_frames) {}

    DeviceFormat format_;
    u32 capture_chunk_frames_;
};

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

    // Admits what a device granted for this stream (AdmittedFormat), after
    // configure. Failures: invalid_argument naming the device format.
    [[nodiscard]] OperationResult<AdmittedFormat> admit(const DeviceFormat& device) const noexcept;
    // The device side of each direction, before the device thread starts,
    // and again from the device thread after a reroute (the stream is not
    // calling the program then). Allocates the scratch and the resampler.
    // Failures: invalid_argument for a rate pair the resampler refuses;
    // out_of_memory.
    [[nodiscard]] OperationStatus prepare_output(const AdmittedFormat& admitted) noexcept;
    [[nodiscard]] OperationStatus prepare_input(const AdmittedFormat& admitted) noexcept;
    void set_backend(Backend backend) noexcept;

    // ---- the device thread ----

    // Fills `frames` device frames at `bytes` (frames * channels *
    // sample_bytes): the program's output while running, the queue's tail
    // while draining, silence otherwise.
    void render(Byte* bytes, u32 frames, const DeviceTiming& timing) noexcept;
    // Takes `frames` captured device frames at `bytes`. In a capture-only
    // stream it then calls the program for each whole block, unless the
    // backend hands that to its own thread (set_capture_calls_program).
    void capture(const Byte* bytes, u32 frames, const DeviceTiming& timing) noexcept;
    // Before the device thread starts. False: capture() only fills the
    // ring, and the backend's thread calls deliver_input() (CoreAudio,
    // whose capture runs on the host's real-time thread).
    void set_capture_calls_program(bool calls) noexcept { capture_calls_program_ = calls; }
    // A capture-only stream: calls the program for each whole block the
    // ring holds. The backend's thread, one thread at a time.
    void deliver_input(const DeviceTiming& timing) noexcept;
    // Frames to render now so the device holds the output inventory's level,
    // `queued` being the frames it still holds; 0 when it holds enough.
    [[nodiscard]] u32 output_wanted(u32 queued) const noexcept;
    [[nodiscard]] u32 output_level() const noexcept { return output_.inventory.level(); }
    [[nodiscard]] u32 output_period() const noexcept { return output_.device.period_frames; }
    // The device played silence for lack of data (an xrun the backend saw):
    // counted, flagged for the next block, and the inventory raised.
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
        Inventory inventory{}; // device frames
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
        // Duplex: program frames the ring keeps for the program; the drift
        // control aims the ring's fill at it.
        Inventory inventory{};
        // Set by the program side after an input underflow: the capture
        // side tops the ring up to the new level with silence once.
        AtomicWord prime{0};
        // The resampler's delay in thousandths of a device frame, as the
        // capture side last set its ratio: facts() reads it from the
        // owner's thread while the capture side retunes the resampler.
        AtomicWord latency_thousandths{0};
        u32 chunk_frames{maximum_device_frames}; // device frames per capture conversion
        double correction{0.0};        // the ratio's relative correction now
        bool ready{false};
    };

    void render_floats(float* out, u32 frames, const DeviceTiming& timing) noexcept;
    bool stage_block(u32 wanted_device_frames, const DeviceTiming& timing) noexcept;
    void run_program(u32 frames, const DeviceTiming& timing, bool with_output) noexcept;
    void capture_floats(const float* in, u32 frames, const DeviceTiming& timing) noexcept;
    void track_drift() noexcept;
    void prime_ring() noexcept;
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
    bool capture_calls_program_{true};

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
