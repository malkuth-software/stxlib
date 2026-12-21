#pragma once

// A stream's inventory: how many frames it keeps queued ahead of the
// device (output) or ahead of the program (duplex input). The owner's
// ruling (2026-12-06, "latency is a control issue, not a mode") and the
// coordinator's on its reading (2026-12-19, decision 1): a small device
// period, and an inventory that grows towards the stream's buffering (the
// ceiling, 100 ms by default) when the stream runs dry and drains again
// when it is calm, as LivePacing's inventory spends memory to hold the
// rate while the machine is busy.
//
// The policy, in device frames:
//   - the level starts at the floor: two device periods (one in hand, one
//     arriving), at least 5 ms;
//   - each underflow doubles it, up to the ceiling;
//   - after calm_seconds of frames with no underflow it gives back one
//     period, then one more every step_seconds, down to the floor.
// Growing costs nothing audible (the underflow already was); draining is
// silent too: the producer only queues less, the device plays what is
// queued. Time is counted in frames the device consumed, never on a clock,
// so the policy is the same at any speed (the null backend runs it
// unpaced in tests).
//
// Threads: elapsed and underflow on the device thread (or one host thread
// at a time); level, raises and lowers from any thread (relaxed words:
// each is a value on its own, no other data hangs on it).

#include "stxlib/atomic_word.hpp"
#include "stxlib/types.hpp"

namespace stxlib::audio::detail {

class Inventory final {
public:
    static constexpr u32 calm_seconds = 10;
    static constexpr u32 step_seconds = 2;

    Inventory() noexcept = default;
    Inventory(const Inventory&) = delete;
    Inventory& operator=(const Inventory&) = delete;
    Inventory(Inventory&&) = delete;
    Inventory& operator=(Inventory&&) = delete;
    ~Inventory() = default;

    // Sets the bounds and starts at the floor. `period` is the device's
    // period in frames, `ceiling` the most the stream may hold (raised to
    // the floor if below it), `rate` the frames per second the counts are
    // in. Before the device thread runs.
    void configure(u32 period, u32 ceiling, u32 rate) noexcept;

    [[nodiscard]] u32 level() const noexcept { return level_.load(MemoryOrder::relaxed); }
    [[nodiscard]] u32 floor() const noexcept { return floor_; }
    [[nodiscard]] u32 ceiling() const noexcept { return ceiling_; }
    [[nodiscard]] u32 period() const noexcept { return period_; }
    // Times the level rose, and fell.
    [[nodiscard]] u32 raises() const noexcept { return raises_.load(MemoryOrder::relaxed); }
    [[nodiscard]] u32 lowers() const noexcept { return lowers_.load(MemoryOrder::relaxed); }

    // The stream ran dry: double the level (to the ceiling), restart the
    // calm count.
    void underflow() noexcept;
    // `frames` more frames went by without an underflow.
    void elapsed(u32 frames) noexcept;

private:
    u32 period_{0};
    u32 floor_{0};
    u32 ceiling_{0};
    u32 rate_{48000};
    // Frames since the last underflow or the last step down.
    u64 calm_{0};
    bool stepping_{false};
    AtomicWord level_{0};
    AtomicWord raises_{0};
    AtomicWord lowers_{0};
};

} // namespace stxlib::audio::detail
