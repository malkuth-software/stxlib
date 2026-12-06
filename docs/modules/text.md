# Text processing

Headers: `ascii.hpp`, `case_folding.hpp`, `transcode.hpp`,
`unicode_properties.hpp`, `search.hpp`, `textlayout.hpp`, `markdown.hpp`,
`syntax.hpp`, `json.hpp` (all under `include/stxlib/`). Text is STXlib's
`TextView` and `Utf8String` ([owned vocabulary](vocabulary.md)); numbers in
text are [numeric text](numeric-text.md).

Every module here is locale-free: the same answer in every locale and on
every host.

## ASCII classes (`ascii.hpp`)

The C library's character classes and case mapping in the "C" locale,
restricted to bytes 0x00 to 0x7F. A byte at or above 0x80 is in no class
and is never changed, so UTF-8 passed through byte by byte stays
well-formed. Header-only and `constexpr`. Tests check all 256 byte values.

## Case folding (`case_folding.hpp`)

Simple Unicode case folding, for caseless matching: a search field, a file
name compared as a case-insensitive file system compares it, a sort key's
tie-break. Data: Unicode 18.0.0's CaseFolding.txt, statuses C and S (1,533
code points).

- Every code point maps to one code point; "ß" does not match "ss" (that
  is full folding; `fold_case_full` gives it for one code point).
- The Turkic dotted and dotless I are not used: "I" folds to "i" in every
  language.
- No normalization; folding is idempotent.
- Pure computation. Tests check every code point from 0 to 0x10FFFF.

## Transcoding (`transcode.hpp`)

Between UTF-8, UTF-16 (`u16` units), UTF-32 (`u32` units) and WTF-8, the
same on every platform. Converting from UTF-8 cannot fail on the text.
Converting to UTF-8 fails with `invalid_argument` on an unpaired surrogate
or a value that is not a scalar value, with the offending unit's index as
the detail code. WTF-8 carries any 16-bit sequence losslessly (Windows file
names) and travels as bytes, never as `TextView`. No output is written on
failure: every conversion checks and counts first, then writes.

## Unicode properties (`unicode_properties.hpp`)

A code point's general category, and canonical composition and
decomposition (the steps of NFC and NFD), from the Unicode Character
Database 18.0. Pure: a fixed number of table reads or one binary search. A
number above 0x10FFFF is unassigned.

## Search (`search.hpp`)

Byte and text search without allocation: Crochemore and Perrin's two-way
algorithm, constant extra space, linear in the worst case whatever the
needle (at most 2n - m comparisons after a linear preprocessing). In
well-formed UTF-8 a match begins and ends on code point boundaries, so the
text forms return boundaries and the pieces of a split are well-formed.
ASCII case-insensitive forms map only A to Z.

## Text layout (`textlayout.hpp`)

What a paragraph needs before it is laid out in lines, from one pass over
it, at Unicode 18.0.0: bidirectional levels (UAX #9), line-break
opportunities (UAX #14) and script runs (UAX #24). See
[stxlib::textlayout](../TEXTLAYOUT.md) for the design and its differences
from the libraries it replaces.

## Markdown (`markdown.hpp`)

A Markdown reader, a conversion of MD4C 0.6.0's design. The dialect is
CommonMark 0.31.2 without raw HTML, with `~~strikethrough~~` when asked.
HTML syntax is always text; tables and task lists are not read. It reads
only: it writes no HTML and opens no link or image. The result is a flat
tape of events in source order (enter and leave block, enter and leave
span, text), each with its byte range in the source; no caller code runs
during the parse.

## Syntax highlighting (`syntax.hpp`)

One table-driven lexical highlighter for every language: a language is
constant data. `lex_line` gives one line's tokens with no allocation and no
failure; `line_exit_state` carries comments and strings to the next line;
`Document` keeps one entry state per line (about 12 bytes a line) and
re-lexes after an edit only until a line is entered in its old state. It
does not parse, so it does not tell a variable from a parameter. Malformed
bytes never fail. A `Document` belongs to one thread at a time.

## JSON (`json.hpp`, `json_tape.hpp`)

The one JSON reader (RFC 8259) of STXlib, GUI.Forms and the stx packages, in
`stxlib::algorithms` beside XML; stx_json is its standard-typed package. A
read is one pass over the input that writes a flat value tape: one 16-byte
node per value and per member name, each string decoded and each number's
text copied into an arena of the input's size, in two blocks sized before
the read from the input's size by a proven node bound
(`json_read_bytes_bound`). No recursion; one flat state machine. The string
scan and the whitespace skip have scalar and SSE2/NEON forms, picked by the
SIMD level; both give the same tape. UTF-8 is checked; a byte order mark, repeated names (unless
`JsonDuplicates::keep`), lone surrogate escapes and raw control characters
are refused; every limit in `JsonLimits` is its own named `JsonError` with a
line, column and byte offset. Numbers keep their text: `integer()` reads one
written as an integer exactly, `number()` is correctly rounded,
`whole_integer()` is JSON Schema's integer. `JsonReader` reads into caller
blocks without allocating; the core (`json_tape.hpp`) calls no allocator,
host or state, so the appliance's web interface links it alone. `JsonWriter`
appends to a caller's `Utf8String`. Design and proofs:
`src/algorithms/json/DESIGN.md`.

## Limits

- Case folding is simple folding only for text; there is no locale
  tailoring.
- No normalization form is applied anywhere implicitly.
- The Markdown reader and the syntax highlighter are readers; neither
  renders.
