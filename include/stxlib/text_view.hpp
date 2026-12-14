#pragma once

// TextView: borrowed text that is well-formed UTF-8 (detail/utf8.hpp).
//
// A TextView is made in one of three ways, and each establishes the
// encoding before the view exists:
// - from a string literal, checked by the compiler (the constructor is
//   consteval, so an ill-formed literal does not compile, and a literal has
//   static storage, so the view never dangles);
// - by validate_utf8 (text.hpp), which checks foreign bytes and fails with a
//   result when they are not UTF-8;
// - by STXlib's own types that hold validated text (ErrorRecord, Utf8String),
//   borrowing from them.
//
// Layout: a pointer to the first byte, then the byte count. No terminating
// NUL is promised; count() is the length. Lifetime: as the storage it was
// made from (a literal: the whole program).

#include "stxlib/detail/utf8.hpp"
#include "stxlib/require.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

namespace detail {
class TextViewAccess;

// Byte equality of two runs of `count` bytes, with no decision per byte, so that it
// vectorizes (an early return on the first difference may not read past it, and blocks the
// vectorizer): blocks of 16 bytes compared as the OR of their XORs, a difference ending the walk
// at its block; then the last few bytes as two overlapping words, which stay inside the runs.
[[nodiscard]] inline bool bytes_equal(const char* const left, const char* const right, const usize count) noexcept {
    constexpr usize block = 16;
    usize index = 0;
    for (; index + block <= count; index += block) {
        u32 difference = 0;
        for (usize offset = 0; offset < block; ++offset) {
            difference |= static_cast<u32>(static_cast<u8>(left[index + offset]) ^ static_cast<u8>(right[index + offset]));
        }
        if (difference != 0) return false;
    }
    const usize rest = count - index;
    if (rest >= 8) {
        u64 left_first = 0;
        u64 right_first = 0;
        u64 left_last = 0;
        u64 right_last = 0;
        __builtin_memcpy(&left_first, left + index, 8);
        __builtin_memcpy(&right_first, right + index, 8);
        __builtin_memcpy(&left_last, left + count - 8, 8);
        __builtin_memcpy(&right_last, right + count - 8, 8);
        return ((left_first ^ right_first) | (left_last ^ right_last)) == 0;
    }
    if (rest >= 4) {
        u32 left_first = 0;
        u32 right_first = 0;
        u32 left_last = 0;
        u32 right_last = 0;
        __builtin_memcpy(&left_first, left + index, 4);
        __builtin_memcpy(&right_first, right + index, 4);
        __builtin_memcpy(&left_last, left + count - 4, 4);
        __builtin_memcpy(&right_last, right + count - 4, 4);
        return ((left_first ^ right_first) | (left_last ^ right_last)) == 0;
    }
    u32 difference = 0;
    for (; index < count; ++index) difference |= static_cast<u32>(static_cast<u8>(left[index]) ^ static_cast<u8>(right[index]));
    return difference == 0;
}

} // namespace detail

class STXLIB_VIEW TextView final {
public:
    // The empty text.
    constexpr TextView() noexcept = default;

    // A string literal, checked at compile time: it must end with its NUL
    // (which is not part of the view) and be well-formed UTF-8. Implicit,
    // since a literal and its view mean the same text.
    template <usize Count>
    consteval TextView(const char (&literal)[Count]) noexcept : bytes_(literal), count_(Count - 1) {
        if (literal[Count - 1] != '\0') detail::literal_is_not_utf8();
        if (!detail::utf8_well_formed(literal, Count - 1)) detail::literal_is_not_utf8();
    }

    [[nodiscard]] constexpr const char* data() const noexcept { return bytes_; }
    [[nodiscard]] constexpr usize count() const noexcept { return count_; }
    [[nodiscard]] constexpr bool empty() const noexcept { return count_ == 0; }

    // Byte-wise equality: the same bytes in the same order. No
    // normalisation (two spellings of one character are different text).
    // At run time detail::bytes_equal, which vectorizes; in constant evaluation byte by byte.
    [[nodiscard]] constexpr bool operator==(const TextView& other) const noexcept {
        if (count_ != other.count_) return false;
        if (!__builtin_is_constant_evaluated()) return detail::bytes_equal(bytes_, other.bytes_, count_);
        for (usize index = 0; index < count_; ++index) {
            if (bytes_[index] != other.bytes_[index]) return false;
        }
        return true;
    }
    [[nodiscard]] constexpr bool operator!=(const TextView& other) const noexcept {
        const bool equal = *this == other;
        return !equal;
    }

private:
    friend class detail::TextViewAccess;

    // Bytes already known to be well-formed UTF-8 (TextViewAccess only).
    constexpr TextView(const char* const validated_bytes, const usize byte_count) noexcept
        : bytes_(validated_bytes), count_(byte_count) {}

    const char* bytes_{nullptr};
    usize count_{0};
};

namespace detail {

// For STXlib's own code that has validated the bytes it adopts: the
// validator (src/core/text.cpp) and the types that store validated text.
class TextViewAccess final {
public:
    // Requirement: bytes[0, count) is well-formed UTF-8 and outlives the view.
    [[nodiscard]] static constexpr TextView adopt_validated(const char* const bytes, const usize count) noexcept {
        const TextView result(bytes, count);
        return result;
    }

    // The first `count` bytes of a stored array, whose bound is checked here.
    // Requirement: count <= Capacity, and bytes[0, count) is well-formed
    // UTF-8 and outlives the view.
    template <usize Capacity>
    [[nodiscard]] static constexpr TextView adopt_validated_prefix(const char (&bytes)[Capacity] STXLIB_LIFETIMEBOUND,
                                                                   const usize count) noexcept {
        STXLIB_REQUIRE(count <= Capacity, "TextView: a stored text longer than its array");
        const TextView result(bytes, count);
        return result;
    }
};

} // namespace detail

} // namespace stxlib
