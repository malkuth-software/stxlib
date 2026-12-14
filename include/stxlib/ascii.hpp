#pragma once

// ASCII character classes and case mapping, locale-free (roadmap M2, R2;
// audit B: the C <ctype.h> functions follow the C locale and are undefined
// for a negative char other than EOF).
//
// Each class is the C library's in the "C" locale (ISO C 7.4.1, POSIX
// "POSIX locale" LC_CTYPE), restricted to bytes 0x00..0x7F: a byte at or
// above 0x80 is in no class and is never changed by case mapping. So the
// functions take any char or byte, signed or not, and UTF-8 text passed
// through them byte by byte stays well-formed (a byte of a multi-byte
// sequence is never touched). tests/ascii_search_tests.cpp checks all 256
// byte values: 0x00..0x7F against the host C library in the "C" locale,
// 0x80..0xFF against the rule above.
//
// Header-only and constexpr: these are table-free comparisons.

#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

struct ascii_byte_t final {
    [[nodiscard]] constexpr u8 operator()(const char character) const noexcept { return static_cast<u8>(character); }
};
inline constexpr ascii_byte_t ascii_byte{};

struct is_ascii_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept { return ascii_byte(character) <= 0x7f; }
};
inline constexpr is_ascii_t is_ascii{};
struct is_ascii_upper_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        const bool result = byte >= 'A' && byte <= 'Z';
        return result;
    }
};
inline constexpr is_ascii_upper_t is_ascii_upper{};
struct is_ascii_lower_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        const bool result = byte >= 'a' && byte <= 'z';
        return result;
    }
};
inline constexpr is_ascii_lower_t is_ascii_lower{};
struct is_ascii_alpha_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const bool result = is_ascii_upper(character) || is_ascii_lower(character);
        return result;
    }
};
inline constexpr is_ascii_alpha_t is_ascii_alpha{};
struct is_ascii_digit_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        const bool result = byte >= '0' && byte <= '9';
        return result;
    }
};
inline constexpr is_ascii_digit_t is_ascii_digit{};
struct is_ascii_alnum_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const bool result = is_ascii_alpha(character) || is_ascii_digit(character);
        return result;
    }
};
inline constexpr is_ascii_alnum_t is_ascii_alnum{};
struct is_ascii_hex_digit_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        const bool letter = (byte >= 'a' && byte <= 'f') || (byte >= 'A' && byte <= 'F');
        const bool result = is_ascii_digit(character) || letter;
        return result;
    }
};
inline constexpr is_ascii_hex_digit_t is_ascii_hex_digit{};
// Space, tab, line feed, vertical tab, form feed, carriage return (isspace).
struct is_ascii_space_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        const bool result = byte == ' ' || (byte >= 0x09 && byte <= 0x0d);
        return result;
    }
};
inline constexpr is_ascii_space_t is_ascii_space{};
// Space and tab (isblank).
struct is_ascii_blank_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        const bool result = byte == ' ' || byte == 0x09;
        return result;
    }
};
inline constexpr is_ascii_blank_t is_ascii_blank{};
// 0x00..0x1F and 0x7F (iscntrl).
struct is_ascii_control_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        const bool result = byte <= 0x1f || byte == 0x7f;
        return result;
    }
};
inline constexpr is_ascii_control_t is_ascii_control{};
// 0x20..0x7E (isprint).
struct is_ascii_printable_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        const bool result = byte >= 0x20 && byte <= 0x7e;
        return result;
    }
};
inline constexpr is_ascii_printable_t is_ascii_printable{};
// 0x21..0x7E (isgraph).
struct is_ascii_graphic_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        const bool result = byte >= 0x21 && byte <= 0x7e;
        return result;
    }
};
inline constexpr is_ascii_graphic_t is_ascii_graphic{};
// Graphic and not alphanumeric (ispunct).
struct is_ascii_punctuation_t final {
    [[nodiscard]] constexpr bool operator()(const char character) const noexcept {
        const bool result = is_ascii_graphic(character) && !is_ascii_alnum(character);
        return result;
    }
};
inline constexpr is_ascii_punctuation_t is_ascii_punctuation{};

// 'A'..'Z' to 'a'..'z'; every other byte unchanged.
struct ascii_lower_t final {
    [[nodiscard]] constexpr char operator()(const char character) const noexcept {
        if (!is_ascii_upper(character)) return character;
        const char result = static_cast<char>(ascii_byte(character) + 0x20);
        return result;
    }
};
inline constexpr ascii_lower_t ascii_lower{};
// 'a'..'z' to 'A'..'Z'; every other byte unchanged.
struct ascii_upper_t final {
    [[nodiscard]] constexpr char operator()(const char character) const noexcept {
        if (!is_ascii_lower(character)) return character;
        const char result = static_cast<char>(ascii_byte(character) - 0x20);
        return result;
    }
};
inline constexpr ascii_upper_t ascii_upper{};

// The value of a digit in bases up to 36 ('0'..'9' then 'a'..'z' or
// 'A'..'Z' for 10..35), or -1 for any other byte.
struct ascii_digit_value_t final {
    [[nodiscard]] constexpr i32 operator()(const char character) const noexcept {
        const u8 byte = ascii_byte(character);
        if (byte >= '0' && byte <= '9') return static_cast<i32>(byte - '0');
        if (byte >= 'a' && byte <= 'z') return static_cast<i32>(byte - 'a') + 10;
        if (byte >= 'A' && byte <= 'Z') return static_cast<i32>(byte - 'A') + 10;
        return -1;
    }
};
inline constexpr ascii_digit_value_t ascii_digit_value{};

// Equality of two texts with ASCII letters compared without case; every
// other byte compared exactly (no Unicode case folding: that is C7).
struct equals_ignoring_ascii_case_t final {
    [[nodiscard]] constexpr bool operator()(const TextView left, const TextView right) const noexcept {
        if (left.count() != right.count()) return false;
        const char* const a = left.data();
        const char* const b = right.data();
        for (usize index = 0; index < left.count(); ++index) {
            if (ascii_lower(a[index]) != ascii_lower(b[index])) return false;
        }
        return true;
    }
};
inline constexpr equals_ignoring_ascii_case_t equals_ignoring_ascii_case{};

// Byte order of the two texts after ASCII lower-casing: negative, zero or
// positive, as compare_text (text.hpp) orders the unfolded texts.
struct compare_ignoring_ascii_case_t final {
    [[nodiscard]] constexpr i32 operator()(const TextView left, const TextView right) const noexcept {
        const usize shorter = left.count() < right.count() ? left.count() : right.count();
        const char* const a = left.data();
        const char* const b = right.data();
        for (usize index = 0; index < shorter; ++index) {
            const u8 x = ascii_byte(ascii_lower(a[index]));
            const u8 y = ascii_byte(ascii_lower(b[index]));
            if (x < y) return -1;
            if (x > y) return 1;
        }
        if (left.count() < right.count()) return -1;
        if (left.count() > right.count()) return 1;
        return 0;
    }
};
inline constexpr compare_ignoring_ascii_case_t compare_ignoring_ascii_case{};

} // namespace stxlib
