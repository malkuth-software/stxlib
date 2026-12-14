#pragma once

// Sample conversion between the program's float and the device formats,
// channel mapping, and the single-producer single-consumer float ring the
// streams pass frames through.
//
// Conversion (audio.hpp, SampleFormat): little-endian bytes on every host,
// written and read byte by byte, so the host's byte order never matters.
// Float to integer clips to [-1, 1] and rounds to nearest (ties away from
// zero); NaN becomes 0. No dither: s16's rounding noise is about -101 dB
// below full scale, under every device's own floor that the rulings name.
// Integer to float divides by 2^(bits - 1), so the most negative value is
// exactly -1.

#include "stxlib/atomic_word.hpp"
#include "stxlib/audio.hpp"
#include "stxlib/buffer.hpp"
#include "stxlib/types.hpp"

namespace stxlib::audio::detail {

// Converts `samples` floats to `format` at `out` (samples * sample_bytes
// bytes). `in` and `out` do not overlap.
void encode_samples(SampleFormat format, const float* in, usize samples, Byte* out) noexcept;
// Converts `samples` samples of `format` at `in` to floats.
void decode_samples(SampleFormat format, const Byte* in, usize samples, float* out) noexcept;

// Maps `frames` interleaved frames of `from` channels to `to` channels
// (1 or 2 each): mono to stereo duplicates, stereo to mono averages.
void map_channels(const float* in, u32 from, float* out, u32 to, usize frames) noexcept;

// An SPSC ring of floats: one producer thread, one consumer thread.
// Capacity is a power of two in floats, at most 2^30; the positions are
// u32 counts that wrap, so (tail - head) is the fill as long as the fill
// never exceeds the capacity (it cannot: writes take at most the free
// room). The producer publishes with a release store of the tail, the
// consumer with a release store of the head; each reads the other's with
// acquire. Waiters (BlockingStream) wait on the positions' words.
class FloatRing final {
public:
    FloatRing() noexcept = default;
    FloatRing(const FloatRing&) = delete;
    FloatRing& operator=(const FloatRing&) = delete;
    FloatRing(FloatRing&&) = delete;
    FloatRing& operator=(FloatRing&&) = delete;
    ~FloatRing() = default;

    // Allocates at least `floats` floats (rounded up to a power of two).
    // Before any thread uses the ring.
    [[nodiscard]] OperationStatus allocate(usize floats) noexcept;

    [[nodiscard]] usize capacity() const noexcept { return mask_ + 1; }
    [[nodiscard]] usize readable() const noexcept;
    [[nodiscard]] usize writable() const noexcept;

    // Producer: writes min(count, writable()) floats; returns them.
    usize write(const float* in, usize count) noexcept;
    // Producer: writes min(count, writable()) zeros.
    usize write_silence(usize count) noexcept;
    // Consumer: reads min(count, readable()) floats; returns them.
    usize read(float* out, usize count) noexcept;
    // Consumer: drops min(count, readable()) floats.
    usize discard(usize count) noexcept;

    // The words waiters watch: the head moves when the consumer reads, the
    // tail when the producer writes.
    [[nodiscard]] const AtomicWord& head_word() const noexcept { return head_; }
    [[nodiscard]] const AtomicWord& tail_word() const noexcept { return tail_; }
    void notify_all() noexcept;

private:
    Buffer<float> storage_{};
    usize mask_{0};
    AtomicWord head_{0};
    AtomicWord tail_{0};
};

} // namespace stxlib::audio::detail
