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

// Decodes the sequence starting at `offset`. Requirement: offset < count.
// Reads at most four bytes and never past bytes[count - 1].
[[nodiscard]] DecodedCharacter decode_utf8(const char* bytes, usize count, usize offset) noexcept;

// XML 1.0 production [2] Char.
[[nodiscard]] bool is_xml_character(u32 scalar) noexcept;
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
