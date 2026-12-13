// Sample conversion, channel mapping and the float ring (samples.hpp).

#include "audio/samples.hpp"

#include "core/host_failure.hpp"

namespace stxlib::audio::detail {

namespace {

// Clips to [-1, 1]; NaN (the one value unequal to itself) becomes 0.
double clipped(const float sample) noexcept {
    const double value = static_cast<double>(sample);
    if (!(value == value)) return 0.0;
    if (value > 1.0) return 1.0;
    if (value < -1.0) return -1.0;
    return value;
}

// Round to nearest, ties away from zero, of a value already inside the
// target's range.
i64 rounded(const double value) noexcept {
    const double shifted = value >= 0.0 ? value + 0.5 : value - 0.5;
    const i64 result = static_cast<i64>(shifted);
    return result;
}

i64 bounded(const i64 value, const i64 low, const i64 high) noexcept {
    if (value < low) return low;
    if (value > high) return high;
    return value;
}

void put_le(Byte* const out, const u32 value, const u32 bytes) noexcept {
    for (u32 index = 0; index < bytes; ++index) out[index] = static_cast<Byte>((value >> (8U * index)) & 0xFFU);
}

u32 get_le(const Byte* const in, const u32 bytes) noexcept {
    u32 value = 0;
    for (u32 index = 0; index < bytes; ++index) value |= static_cast<u32>(in[index]) << (8U * index);
    return value;
}

// Sign-extends the low `bits` of `value`.
i32 sign_extended(const u32 value, const u32 bits) noexcept {
    const u32 shift = 32U - bits;
    const u32 raised = value << shift;
    const i32 result = static_cast<i32>(raised) >> shift;
    return result;
}

void encode_integer(const float* const in, const usize samples, Byte* const out, const u32 bits,
                    const u32 bytes) noexcept {
    const double scale = static_cast<double>(static_cast<i64>(1) << (bits - 1U));
    const i64 high = (static_cast<i64>(1) << (bits - 1U)) - 1;
    const i64 low = -(static_cast<i64>(1) << (bits - 1U));
    for (usize index = 0; index < samples; ++index) {
        const i64 value = bounded(rounded(clipped(in[index]) * scale), low, high);
        put_le(out + index * bytes, static_cast<u32>(value), bytes);
    }
}

void decode_integer(const Byte* const in, const usize samples, float* const out, const u32 bits,
                    const u32 bytes) noexcept {
    const double scale = 1.0 / static_cast<double>(static_cast<i64>(1) << (bits - 1U));
    for (usize index = 0; index < samples; ++index) {
        const i32 value = sign_extended(get_le(in + index * bytes, bytes), bits);
        out[index] = static_cast<float>(static_cast<double>(value) * scale);
    }
}

usize round_up_power_of_two(const usize count) noexcept {
    usize result = 1;
    while (result < count) result <<= 1U;
    return result;
}

} // namespace

void encode_samples(const SampleFormat format, const float* const in, const usize samples, Byte* const out) noexcept {
    switch (format) {
    case SampleFormat::s16:
        encode_integer(in, samples, out, 16, 2);
        return;
    case SampleFormat::s24_packed:
        encode_integer(in, samples, out, 24, 3);
        return;
    case SampleFormat::s24_in_32:
        encode_integer(in, samples, out, 24, 4);
        return;
    case SampleFormat::s32:
        encode_integer(in, samples, out, 32, 4);
        return;
    case SampleFormat::f32:
        for (usize index = 0; index < samples; ++index) {
            u32 bits = 0;
            __builtin_memcpy(&bits, &in[index], sizeof bits);
            put_le(out + index * 4, bits, 4);
        }
        return;
    }
    // A format outside the set writes silence, which every format spells
    // as zero bytes.
    __builtin_memset(out, 0, samples);
}

void decode_samples(const SampleFormat format, const Byte* const in, const usize samples, float* const out) noexcept {
    switch (format) {
    case SampleFormat::s16:
        decode_integer(in, samples, out, 16, 2);
        return;
    case SampleFormat::s24_packed:
        decode_integer(in, samples, out, 24, 3);
        return;
    case SampleFormat::s24_in_32:
        decode_integer(in, samples, out, 24, 4);
        return;
    case SampleFormat::s32:
        decode_integer(in, samples, out, 32, 4);
        return;
    case SampleFormat::f32:
        for (usize index = 0; index < samples; ++index) {
            const u32 bits = get_le(in + index * 4, 4);
            __builtin_memcpy(&out[index], &bits, sizeof bits);
        }
        return;
    }
    for (usize index = 0; index < samples; ++index) out[index] = 0.0F;
}

void map_channels(const float* const in, const u32 from, float* const out, const u32 to, const usize frames) noexcept {
    if (from == to) {
        __builtin_memmove(out, in, frames * from * sizeof(float));
        return;
    }
    if (from == 1 && to == 2) {
        // Backwards, so `out` may be the same storage as `in`.
        for (usize frame = frames; frame > 0; --frame) {
            const float sample = in[frame - 1];
            out[2 * (frame - 1)] = sample;
            out[2 * (frame - 1) + 1] = sample;
        }
        return;
    }
    // Stereo to mono.
    for (usize frame = 0; frame < frames; ++frame) {
        const float sum = in[2 * frame] + in[2 * frame + 1];
        out[frame] = 0.5F * sum;
    }
}

OperationStatus FloatRing::allocate(const usize floats) noexcept {
    const Operation operation = "stxlib.audio.ring";
    if (floats == 0 || floats > (static_cast<usize>(1) << 30U)) {
        return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_value);
    }
    const usize count = round_up_power_of_two(floats);
    OperationResult<Buffer<float>> made = Buffer<float>::allocate_zeroed(count);
    if (made.failed()) return made.status();
    storage_ = static_cast<OperationResult<Buffer<float>>&&>(made).take_value();
    mask_ = count - 1;
    head_.store(0, MemoryOrder::relaxed);
    tail_.store(0, MemoryOrder::relaxed);
    return OperationStatus::success();
}

usize FloatRing::readable() const noexcept {
    const u32 tail = tail_.load(MemoryOrder::acquire);
    const u32 head = head_.load(MemoryOrder::acquire);
    const usize result = static_cast<usize>(tail - head);
    return result;
}

usize FloatRing::writable() const noexcept {
    if (storage_.empty()) return 0;
    const usize result = capacity() - readable();
    return result;
}

usize FloatRing::write(const float* const in, const usize count) noexcept {
    if (storage_.empty()) return 0;
    const u32 tail = tail_.load(MemoryOrder::relaxed);
    const u32 head = head_.load(MemoryOrder::acquire);
    const usize room = capacity() - static_cast<usize>(tail - head);
    const usize taken = count < room ? count : room;
    float* const base = storage_.mutable_view().data();
    for (usize index = 0; index < taken; ++index) base[(static_cast<usize>(tail) + index) & mask_] = in[index];
    tail_.store(tail + static_cast<u32>(taken), MemoryOrder::release);
    return taken;
}

usize FloatRing::write_silence(const usize count) noexcept {
    if (storage_.empty()) return 0;
    const u32 tail = tail_.load(MemoryOrder::relaxed);
    const u32 head = head_.load(MemoryOrder::acquire);
    const usize room = capacity() - static_cast<usize>(tail - head);
    const usize taken = count < room ? count : room;
    float* const base = storage_.mutable_view().data();
    for (usize index = 0; index < taken; ++index) base[(static_cast<usize>(tail) + index) & mask_] = 0.0F;
    tail_.store(tail + static_cast<u32>(taken), MemoryOrder::release);
    return taken;
}

usize FloatRing::read(float* const out, const usize count) noexcept {
    if (storage_.empty()) return 0;
    const u32 head = head_.load(MemoryOrder::relaxed);
    const u32 tail = tail_.load(MemoryOrder::acquire);
    const usize filled = static_cast<usize>(tail - head);
    const usize taken = count < filled ? count : filled;
    const float* const base = storage_.view().data();
    for (usize index = 0; index < taken; ++index) out[index] = base[(static_cast<usize>(head) + index) & mask_];
    head_.store(head + static_cast<u32>(taken), MemoryOrder::release);
    return taken;
}

usize FloatRing::discard(const usize count) noexcept {
    if (storage_.empty()) return 0;
    const u32 head = head_.load(MemoryOrder::relaxed);
    const u32 tail = tail_.load(MemoryOrder::acquire);
    const usize filled = static_cast<usize>(tail - head);
    const usize taken = count < filled ? count : filled;
    head_.store(head + static_cast<u32>(taken), MemoryOrder::release);
    return taken;
}

void FloatRing::notify_all() noexcept {
    head_.notify_all();
    tail_.notify_all();
}

} // namespace stxlib::audio::detail
