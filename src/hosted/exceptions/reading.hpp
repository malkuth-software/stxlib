#pragma once

// Reading the tables the compiler and the linker wrote: unaligned values,
// LEB128 numbers and the encoded pointers of the DWARF exception tables
// (LSB Core 5.0, "DWARF Exception Header Encoding"; the numbers are DWARF
// 5, section 7.6). The tables are our own image's code data, so nothing
// here checks a bound.

#include "stxlib/types.hpp"

namespace stxlib::exceptions {

template <typename Value>
[[nodiscard]] inline Value read_at(const Byte* const address) noexcept {
    Value value{};
    __builtin_memcpy(&value, address, sizeof(Value));
    return value;
}

template <typename Value>
[[nodiscard]] inline Value read_at(const uptr address) noexcept {
    const Value result = read_at<Value>(reinterpret_cast<const Byte*>(address));
    return result;
}

// Reads a value and moves the cursor past it.
template <typename Value>
[[nodiscard]] inline Value take(const Byte*& cursor) noexcept {
    const Value result = read_at<Value>(cursor);
    cursor += sizeof(Value);
    return result;
}

// `distance` bytes from `address`, either way. Pointer arithmetic, so that a
// negative distance is no unsigned wrap.
[[nodiscard]] inline uptr moved(const uptr address, const i64 distance) noexcept {
    const uptr result = reinterpret_cast<uptr>(reinterpret_cast<const Byte*>(address) + distance);
    return result;
}

[[nodiscard]] inline u64 take_unsigned(const Byte*& cursor) noexcept {
    u64 value = 0;
    u32 shift = 0;
    u8 byte = 0;
    do {
        byte = take<u8>(cursor);
        value |= static_cast<u64>(byte & 0x7f) << shift;
        shift += 7;
    } while ((byte & 0x80) != 0);
    return value;
}

[[nodiscard]] inline i64 take_signed(const Byte*& cursor) noexcept {
    u64 value = 0;
    u32 shift = 0;
    u8 byte = 0;
    do {
        byte = take<u8>(cursor);
        value |= static_cast<u64>(byte & 0x7f) << shift;
        shift += 7;
    } while ((byte & 0x80) != 0);
    if (shift < 64 && (byte & 0x40) != 0) value |= u64_max << shift;
    const i64 result = static_cast<i64>(value);
    return result;
}

// An encoded pointer: the low four bits give the value's form, the next
// three what it is relative to, the top bit one more load.
inline constexpr u8 pointer_absent = 0xff;
inline constexpr u8 pointer_form_mask = 0x0f;
inline constexpr u8 pointer_relative_mask = 0x70;
inline constexpr u8 pointer_to_itself = 0x10;
inline constexpr u8 pointer_to_table = 0x30;
inline constexpr u8 pointer_indirect = 0x80;

// Reads one; `table` is the base of a table-relative value. False for a
// form no compiler of ours writes.
[[nodiscard]] inline bool take_pointer(const Byte*& cursor, const u8 encoding, const uptr table, uptr& out) noexcept {
    const uptr here = reinterpret_cast<uptr>(cursor);
    i64 distance = 0;
    switch (encoding & pointer_form_mask) {
    case 0x00: distance = take<i64>(cursor); break;
    case 0x01: distance = static_cast<i64>(take_unsigned(cursor)); break;
    case 0x02: distance = static_cast<i64>(take<u16>(cursor)); break;
    case 0x03: distance = static_cast<i64>(take<u32>(cursor)); break;
    case 0x04: distance = take<i64>(cursor); break;
    case 0x09: distance = take_signed(cursor); break;
    case 0x0a: distance = static_cast<i64>(take<i16>(cursor)); break;
    case 0x0b: distance = static_cast<i64>(take<i32>(cursor)); break;
    case 0x0c: distance = take<i64>(cursor); break;
    default: return false;
    }
    if (distance == 0) {
        out = 0;
        return true;
    }
    uptr value = 0;
    switch (encoding & pointer_relative_mask) {
    case 0x00: value = static_cast<uptr>(distance); break;
    case pointer_to_itself: value = moved(here, distance); break;
    case pointer_to_table: value = moved(table, distance); break;
    default: return false;
    }
    if ((encoding & pointer_indirect) != 0) value = read_at<uptr>(value);
    out = value;
    return true;
}

// The bytes one fixed-size encoded pointer takes, or 0 for a LEB128 form.
[[nodiscard]] inline usize pointer_bytes(const u8 encoding) noexcept {
    switch (encoding & pointer_form_mask) {
    case 0x02:
    case 0x0a: return 2;
    case 0x03:
    case 0x0b: return 4;
    case 0x00:
    case 0x04:
    case 0x0c: return 8;
    default: return 0;
    }
}

} // namespace stxlib::exceptions
