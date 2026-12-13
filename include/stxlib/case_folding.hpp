#pragma once

// Simple Unicode case folding (M2 C7; owner choice 9 of 2026-11-15:
// simple folding before 1.0). For caseless matching of text: a search
// field, a file name compared the way a case-insensitive file system
// compares it, a sort key's tie-break. Locale-free (D9 a): the same answer
// in every locale and on every host, unlike towlower, CompareStringOrdinal
// with ignore-case, strcasecmp or ICU under a default locale, which follow
// the host's tables and Unicode version.
//
// The data: Unicode 18.0.0's CaseFolding.txt, mappings with status C and S
// (the file's "Usage" A, simple case folding), 1,533 code points
// (third_party/unicode-18.0.0/, pinned by SHA-256 in PROVENANCE.md; Unicode
// License v3). tools/gen_case_folding.py generates the table and checks the
// properties stated below before writing it.
//
// What simple folding is and is not:
// - every code point maps to one code point (itself when the file does not
//   list it); "ß" stays "ß" and does not match "ss" (that is full folding,
//   status F: fold_case_full below gives it for one code point; the
//   functions over text here are simple folding only);
// - the Turkic dotted and dotless I (status T) are not used: "I" folds to
//   "i" in every language;
// - no normalisation: "é" as one code point and "e" followed by U+0301 are
//   different text before and after folding;
// - idempotent: folding folded text changes nothing;
// - U+212A KELVIN SIGN folds to "k" and U+017F LONG S to "s", so text that
//   is not ASCII can fold to ASCII; ASCII folds only A-Z, to a-z.
//
// Every function here is pure computation: no allocation, no host call, no
// state. In proof scope: tests/case_folding_tests.cpp checks every code
// point 0 to 0x10FFFF against an independent reading of CaseFolding.txt;
// proofs/esbmc/case_folding.cpp states the bounded harnesses.

#include "stxlib/numeric_text.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::text {

// The Unicode version of the table.
inline constexpr u32 case_folding_unicode_major = 18;
inline constexpr u32 case_folding_unicode_minor = 0;
inline constexpr u32 case_folding_unicode_update = 0;

// The simple case folding of one code point. A value that is not a scalar
// value (a surrogate, or above 0x10FFFF) is returned unchanged, as is every
// code point the table does not list.
struct fold_case_simple_t final {
    [[nodiscard]] u32 operator()(u32 code_point) const noexcept;
};
inline constexpr fold_case_simple_t fold_case_simple{};

// The full case folding of one code point: CaseFolding.txt's mapping with
// status F where the code point has one (105 code points, each to two or
// three code points: "ß" to "ss", U+0390 to three), otherwise its simple
// folding. For matching that must treat such spellings as equal, as a
// Markdown link label is matched. As with simple folding: no Turkic
// mappings, no normalisation, and folding a folded code point changes
// nothing. A value that is not a scalar value is returned unchanged.
// Checked against the file at every code point (tests/
// case_folding_tests.cpp).
inline constexpr usize full_fold_longest = 3;

struct FullFold final {
    // How many of `scalars` are the folding: 1 to full_fold_longest.
    u32 count{1};
    u32 scalars[full_fold_longest]{0, 0, 0};
};

struct fold_case_full_t final {
    [[nodiscard]] FullFold operator()(u32 code_point) const noexcept;
};
inline constexpr fold_case_full_t fold_case_full{};

// The most bytes the folding of `byte_count` bytes of text takes: no
// scalar's UTF-8 form grows by more than half (two bytes to three, the
// largest growth in the table; tools/gen_case_folding.py checks it).
struct maximum_folded_bytes_t final {
    [[nodiscard]] constexpr usize operator()(const usize byte_count) const noexcept {
        return byte_count + byte_count / 2;
    }
};
inline constexpr maximum_folded_bytes_t maximum_folded_bytes{};

// The bytes the folding of `text` takes, at most maximum_folded_bytes of its
// count.
struct folded_bytes_t final {
    [[nodiscard]] usize operator()(TextView text) const noexcept;
};
inline constexpr folded_bytes_t folded_bytes{};

// Writes the simple case folding of `text`, scalar by scalar, to
// output[0, n) and returns written(that text, well-formed UTF-8); or writes
// nothing and returns too_small(n) when n > output.count(). The result is
// borrowed from `output`. Requirement: `output` does not overlap `text`.
struct fold_case_t final {
    [[nodiscard]] Formatted operator()(MutableView<char> output, TextView text) const noexcept;
};
inline constexpr fold_case_t fold_case{};

// The order of two texts' foldings, scalar value by scalar value, a proper
// prefix first; the same as comparing the folded bytes, since UTF-8
// preserves the order of scalar values. Not a collation: no language's
// alphabetical order.
enum class TextOrder : i8 {
    before = -1,
    same = 0,
    after = 1,
};

// Compares without folding into storage.
struct compare_folded_t final {
    [[nodiscard]] TextOrder operator()(TextView left, TextView right) const noexcept;
};
inline constexpr compare_folded_t compare_folded{};

// Whether the texts are equal after simple case folding.
struct equal_folded_t final {
    [[nodiscard]] bool operator()(TextView left, TextView right) const noexcept;
};
inline constexpr equal_folded_t equal_folded{};

} // namespace stxlib::text
