#pragma once

// The null backend: a device that plays into nothing and captures silence,
// paced by the interval clock on a STXlib Thread. It runs on every host.
// It is also the model backend for the machine and inventory tests:
//   - a test raises a host event (a loss, a default change, a server loss,
//     a failure), and the device thread classifies and feeds it to the
//     engine on its next period exactly as a real backend's thread does
//     with what its host reports;
//   - the device keeps a queue as a real one does: each period it plays one
//     period from the queue (a short queue is an underflow, reported once
//     per dry spell), then the backend tops the queue up to the inventory's
//     level (Engine::output_wanted). stall(n) skips n top-ups, as a busy
//     machine would; stall_series repeats a stall on the device's own
//     clock, so the calm between stalls does not depend on when the test
//     thread runs;
//   - input_skew_ppm runs the capture clock that much fast (or slow) of
//     the playback clock, for the duplex drift control.
// Its device ids are "" (the default) and "null"; any other is not found.

#include "stxlib/atomic_word.hpp"
#include "stxlib/threads.hpp"

#include "audio/backend.hpp"

namespace stxlib::audio::detail {

struct NullDeviceSetup final {
    u32 rate{48000};
    u32 period_frames{480};
    SampleFormat format{SampleFormat::f32};
    u32 output_channels{2};
    u32 input_channels{2};
    // The device's queue in frames (DeviceFormat::queue_frames); 0 takes
    // what the inventory asks.
    u32 queue_frames{0};
    // The capture clock's offset from the playback clock, in parts per
    // million, within +-100000.
    i32 input_skew_ppm{0};
    // A reroute after a loss finds a device while this is true.
    bool default_available{true};
    // Pace by the clock; false runs periods back to back (tests).
    bool paced{true};
};

enum class NullEvent : u8 {
    none = 0,
    device_lost = 1,
    default_changed = 2,
    server_lost = 3,
    failure = 4,
    moved = 5,
};

class NullBackend final : public DeviceBackend {
public:
    explicit NullBackend(const NullDeviceSetup& setup) noexcept : setup_(setup) {}
    ~NullBackend() override;
    NullBackend(const NullBackend&) = delete;
    NullBackend& operator=(const NullBackend&) = delete;
    NullBackend(NullBackend&&) = delete;
    NullBackend& operator=(NullBackend&&) = delete;

    [[nodiscard]] Backend kind() const noexcept override { return Backend::null; }
    [[nodiscard]] OperationStatus open(Engine& engine) noexcept override;
    [[nodiscard]] OperationStatus start() noexcept override;
    [[nodiscard]] OperationStatus stop() noexcept override;
    void close() noexcept override;

    // Any thread: handled on the device thread's next period.
    void raise(NullEvent event) noexcept;
    void set_default_available(bool available) noexcept;
    // Any thread: the next `periods` periods play from the queue without
    // topping it up.
    void stall(u32 periods) noexcept;
    // Any thread: `rounds` stalls of `periods` each, `apart` (at least 1)
    // topped-up periods between them, counted by the device thread. One
    // series at a time; a stall() call meanwhile ends the series after it.
    void stall_series(u32 periods, u32 rounds, u32 apart) noexcept;
    // Periods the device thread has run; render calls made.
    [[nodiscard]] u64 periods() const noexcept;
    // Waits until the device thread has run `count` more periods than now,
    // or `timeout` passes; false on timeout.
    [[nodiscard]] bool wait_periods(u64 count, Duration timeout) const noexcept;
    // Reroutes taken.
    [[nodiscard]] u32 reroutes() const noexcept;
    // Frames the output queue holds after the last period.
    [[nodiscard]] u32 queued() const noexcept { return queued_word_.load(MemoryOrder::acquire); }

private:
    static void run(const StopSignal& stop, void* context) noexcept;
    void period() noexcept;
    void play_period(const DeviceTiming& timing) noexcept;
    [[nodiscard]] u32 input_frames_now() noexcept;
    void handle(NullEvent event) noexcept;
    void act(const Transition& taken, Direction direction) noexcept;

    NullDeviceSetup setup_{};
    Engine* engine_{nullptr};
    Thread thread_{};
    bool thread_running_{false}; // owner's thread only
    Buffer<Byte> output_bytes_{};
    Buffer<Byte> input_bytes_{};
    AtomicWord event_{0};
    AtomicWord available_{1};
    AtomicWord periods_{0};
    AtomicWord reroutes_{0};
    AtomicWord stall_{0};
    // A stall series (stall_series): its stall and gap lengths, written
    // before series_left_, which counts the stalls still to come and is
    // published before stall_.
    AtomicWord series_periods_{0};
    AtomicWord series_apart_{0};
    AtomicWord series_left_{0};
    AtomicWord queued_word_{0};
    // Set while the device delivers periods (start .. stop, or until a loss).
    AtomicWord delivering_{0};
    IntervalTime next_{};
    // Device thread: the output queue in frames, whether it has been filled
    // once, whether it is dry now; the capture clock's millionths of a frame.
    u32 queued_{0};
    bool primed_{false};
    bool dry_{false};
    // Device thread: topped-up periods left before the series' next stall.
    u32 apart_left_{0};
    u64 input_millionths_{0};
};

} // namespace stxlib::audio::detail
