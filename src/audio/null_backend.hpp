#pragma once

// The null backend: a device that plays into nothing and captures silence,
// paced by the interval clock on a STXlib Thread. It runs on every host.
// It is also the model backend for the machine tests: a test raises a host
// event (a loss, a default change, a server loss, a failure), and the
// device thread classifies and feeds it to the engine on its next period
// exactly as a real backend's thread does with what its host reports.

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
    void stop() noexcept override;
    void close() noexcept override;

    // Any thread: handled on the device thread's next period.
    void raise(NullEvent event) noexcept;
    void set_default_available(bool available) noexcept;
    // Periods the device thread has run; render calls made.
    [[nodiscard]] u64 periods() const noexcept;
    // Waits until the device thread has run `count` more periods than now,
    // or `timeout` passes; false on timeout.
    [[nodiscard]] bool wait_periods(u64 count, Duration timeout) const noexcept;
    // Reroutes taken.
    [[nodiscard]] u32 reroutes() const noexcept;

private:
    static void run(const StopSignal& stop, void* context) noexcept;
    void period() noexcept;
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
    // Set while the device delivers periods (start .. stop, or until a loss).
    AtomicWord delivering_{0};
    IntervalTime next_{};
};

} // namespace stxlib::audio::detail
