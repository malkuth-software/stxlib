#pragma once

// stxlib::xml: the XML 1.0 character classes and the UTF-8 decoding the
// reader and the writer share (include/stxlib/xml.hpp). Internal. Moved
// from GUI.Forms' src/core/xml/xml_characters (J8).

#include "stxlib/types.hpp"
#include "stxlib/view.hpp"
#include "stxlib/xml.hpp"

namespace stxlib::xml::detail {

// One decoded UTF-8 sequence. length is the sequence's byte count, or zero
// when the bytes at the offset are not a well-formed UTF-8 sequence
// (overlong forms, surrogates, values above U+10FFFF and truncated
// sequences are all ill-formed).
struct DecodedCharacter final {
    u32 scalar{0};
    u32 length{0};
};

[[nodiscard]] inline bool is_continuation(const u8 byte) noexcept {
    const bool continuation = (byte & 0xC0U) == 0x80U;
    return continuation;
}

// Decodes the sequence starting at `offset`. Requirement: offset < count.
// Reads at most four bytes and never past bytes[count - 1].
[[nodiscard]] inline DecodedCharacter decode_utf8(const char* const bytes, const usize count, const usize offset) noexcept {
    const DecodedCharacter invalid{};
    const usize available = count - offset;
    const u8 lead = static_cast<u8>(bytes[offset]);
    if (lead < 0x80U) {
        const DecodedCharacter ascii{.scalar = lead, .length = 1};
        return ascii;
    }
    // The second byte's admitted range depends on the lead byte (Unicode
    // table 3-7): this is what rejects overlong forms, surrogates and values
    // above U+10FFFF.
    u32 length = 0;
    u8 second_low = 0x80U;
    u8 second_high = 0xBFU;
    u32 scalar = 0;
    if (lead >= 0xC2U && lead <= 0xDFU) {
        length = 2;
        scalar = lead & 0x1FU;
    } else if (lead >= 0xE0U && lead <= 0xEFU) {
        length = 3;
        scalar = lead & 0x0FU;
        if (lead == 0xE0U) second_low = 0xA0U;
        if (lead == 0xEDU) second_high = 0x9FU;
    } else if (lead >= 0xF0U && lead <= 0xF4U) {
        length = 4;
        scalar = lead & 0x07U;
        if (lead == 0xF0U) second_low = 0x90U;
        if (lead == 0xF4U) second_high = 0x8FU;
    } else {
        return invalid;
    }
    if (available < length) return invalid;
    const u8 second = static_cast<u8>(bytes[offset + 1U]);
    if (second < second_low || second > second_high) return invalid;
    scalar = (scalar << 6U) | (second & 0x3FU);
    for (u32 index = 2; index < length; ++index) {
        const u8 next = static_cast<u8>(bytes[offset + index]);
        if (!is_continuation(next)) return invalid;
        scalar = (scalar << 6U) | (next & 0x3FU);
    }
    const DecodedCharacter decoded{.scalar = scalar, .length = length};
    return decoded;
}

// XML 1.0 production [2] Char.
[[nodiscard]] inline bool is_xml_character(const u32 scalar) noexcept {
    if (scalar == 0x9U || scalar == 0xAU || scalar == 0xDU) return true;
    if ((scalar >= 0x20U && scalar <= 0xD7FFU)) return true;
    if ((scalar >= 0xE000U && scalar <= 0xFFFDU)) return true;
    const bool supplementary = (scalar >= 0x10000U && scalar <= 0x10FFFFU);
    return supplementary;
}
// XML 1.0 productions [4] NameStartChar and [4a] NameChar.
[[nodiscard]] bool is_name_start(u32 scalar) noexcept;
[[nodiscard]] bool is_name_character(u32 scalar) noexcept;

// Checks a whole name: nonempty, at most maximum_bytes, well-formed UTF-8,
// a name start character followed by name characters.
[[nodiscard]] Error validate_name(View<char> name, usize maximum_bytes) noexcept;

// Checks that text is well-formed UTF-8 made of XML characters.
[[nodiscard]] Error validate_characters(View<char> text) noexcept;

// Writes the UTF-8 form of a scalar value at `out` (room for four bytes)
// and returns its length. Requirement: a Unicode scalar value (not a
// surrogate, at most U+10FFFF).
[[nodiscard]] usize encode_utf8(u32 scalar, char* out) noexcept;

} // namespace stxlib::xml::detail
