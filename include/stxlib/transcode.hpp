#pragma once

// Public transcoding between UTF-8, UTF-16, UTF-32 and WTF-8 (roadmap M2,
// R15; audit B: codecvt and wstring_convert are deprecated and leave the
// standard in C++26, the mbrtoc functions follow the C locale, and
// consumers call MultiByteToWideChar directly).
//
// UTF-8 is STXlib's text (TextView, Utf8String: well-formed by
// construction). UTF-16 units are u16 and UTF-32 units u32, so the forms
// are the same on every platform (wchar_t is 16 bits on Windows and 32
// elsewhere; a Windows caller passes its wchar_t buffer through a u16 view
// of the same storage). Converting from UTF-8 cannot fail on the text; only
// owned output can run out of memory. Converting to UTF-8 fails with
// invalid_argument on an unpaired surrogate (UTF-16) or a value that is not
// a Unicode scalar value (UTF-32); the record's detail code is the index of
// the offending unit, saturated at 2^32 - 1.
//
// WTF-8 (core/wtf8.hpp, Simon Sapin's encoding) carries any sequence of
// 16-bit units losslessly, unpaired surrogates included, for names the host
// does not check (Windows file names). It is not UTF-8 when it holds a
// surrogate, so it travels as bytes (View<char>, Vector<char>), never as
// TextView. Path uses the same encoding for its Windows names.
//
// No output is written on failure: every conversion into caller storage or
// onto an existing Utf8String checks and counts its input first, then
// writes. tests/transcode_tests.cpp checks every scalar value, every pair of
// 16-bit units and the round trips over its stated domains
// (proofs/REPORT.md).

// Early exits (owner, 2026-11-15, decisions/2026-11-15-early-exit-
// integrity.md): no consumer code runs here. Form 1: every conversion
// checks and counts before it writes, and appends to a Utf8String through
// its own operations (text.hpp).

#include "stxlib/result.hpp"
#include "stxlib/text.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"
#include "stxlib/vector.hpp"
#include "stxlib/view.hpp"

namespace stxlib {

// ---- code points in UTF-8 text ------------------------------------------

// One decoded code point: its value and the byte length of its sequence.
struct DecodedCodePoint final {
    u32 value;
    u32 length;
};

// The number of code points in the text.
struct code_point_count_t final {
    [[nodiscard]] usize operator()(TextView text) const noexcept;
};
inline constexpr code_point_count_t code_point_count{};

// The code point whose sequence starts at `offset`. out_of_range when
// offset >= count; invalid_argument when offset is not a boundary.
struct code_point_at_t final {
    [[nodiscard]] OperationResult<DecodedCodePoint> operator()(TextView text, usize offset) const noexcept;
};
inline constexpr code_point_at_t code_point_at{};

// ---- UTF-16 ---------------------------------------------------------------

// The number of UTF-16 units the text needs.
struct utf16_count_t final {
    [[nodiscard]] usize operator()(TextView text) const noexcept;
};
inline constexpr utf16_count_t utf16_count{};

// The number of UTF-8 bytes the units need; invalid_argument at the first
// unpaired surrogate.
struct utf8_count_of_utf16_t final {
    [[nodiscard]] OperationResult<usize> operator()(View<u16> units) const noexcept;
};
inline constexpr utf8_count_of_utf16_t utf8_count_of_utf16{};

// Writes the text as UTF-16 to output[0, utf16_count) and returns that
// count. limit_exceeded when output is shorter; output is then unchanged.
struct write_utf16_t final {
    [[nodiscard]] OperationResult<usize> operator()(TextView text, MutableView<u16> output) const noexcept;
};
inline constexpr write_utf16_t write_utf16{};

// Writes the units as UTF-8 to output[0, n) and returns n (the bytes are
// then well-formed; validate_utf8 adopts them as a TextView).
// invalid_argument for an unpaired surrogate, limit_exceeded when output is
// shorter; output is then unchanged.
struct write_utf8_of_utf16_t final {
    [[nodiscard]] OperationResult<usize> operator()(View<u16> units, MutableView<char> output) const noexcept;
};
inline constexpr write_utf8_of_utf16_t write_utf8_of_utf16{};

// Owned forms. out_of_memory when the allocation is refused.
struct utf16_of_t final {
    [[nodiscard]] OperationResult<Vector<u16>> operator()(TextView text) const noexcept;
};
inline constexpr utf16_of_t utf16_of{};
struct text_of_utf16_t final {
    [[nodiscard]] OperationResult<Utf8String> operator()(View<u16> units) const noexcept;
};
inline constexpr text_of_utf16_t text_of_utf16{};
// Appends the units to `text`; on failure `text` is unchanged.
struct append_utf16_t final {
    [[nodiscard]] OperationStatus operator()(Utf8String& text, View<u16> units) const noexcept;
};
inline constexpr append_utf16_t append_utf16{};

// ---- UTF-32 ---------------------------------------------------------------

struct utf32_of_t final {
    [[nodiscard]] OperationResult<Vector<u32>> operator()(TextView text) const noexcept;
};
inline constexpr utf32_of_t utf32_of{};
// invalid_argument for a surrogate or a value above U+10FFFF.
struct text_of_utf32_t final {
    [[nodiscard]] OperationResult<Utf8String> operator()(View<u32> code_points) const noexcept;
};
inline constexpr text_of_utf32_t text_of_utf32{};
// Appends the code points to `text`; on failure `text` is unchanged.
struct append_utf32_t final {
    [[nodiscard]] OperationStatus operator()(Utf8String& text, View<u32> code_points) const noexcept;
};
inline constexpr append_utf32_t append_utf32{};

// ---- WTF-8 ----------------------------------------------------------------

// Whether the bytes are well-formed WTF-8 (well-formed UTF-8 is).
struct is_wtf8_t final {
    [[nodiscard]] bool operator()(View<char> bytes) const noexcept;
};
inline constexpr is_wtf8_t is_wtf8{};

// The units as WTF-8: a high surrogate followed by a low one is one
// supplementary code point, any other surrogate is encoded alone. Only an
// allocation can fail.
struct wtf8_of_utf16_t final {
    [[nodiscard]] OperationResult<Vector<char>> operator()(View<u16> units) const noexcept;
};
inline constexpr wtf8_of_utf16_t wtf8_of_utf16{};

// The 16-bit units well-formed WTF-8 names; invalid_argument when the bytes
// are not WTF-8 (detail code: the offset where reading stopped).
struct utf16_of_wtf8_t final {
    [[nodiscard]] OperationResult<Vector<u16>> operator()(View<char> bytes) const noexcept;
};
inline constexpr utf16_of_wtf8_t utf16_of_wtf8{};

} // namespace stxlib
