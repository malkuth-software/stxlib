# Numeric text

Header: `include/stxlib/numeric_text.hpp`. Namespace: `stxlib::text`.
Tests: `tests/numeric_text_tests.cpp`.

Locale-free formatting and parsing of numbers. It replaces `snprintf`,
`sscanf`, `std::to_string`, `std::sto*`, `atoi` and `atof`, the stream
manipulators and `setlocale`. There are no format strings: every format is a
typed record, so a format cannot mismatch its arguments or come from input.

## When to use it

- Writing numbers into text that must read the same on every host and in
  every locale (files, protocols, logs, user interfaces): `format_*`,
  `TextWriter`, `to_text`.
- Reading numbers from text with every failure reported: `parse_*`, and
  `TextScanner` for several fields in a row.

## Formatting

| Call | Writes |
|---|---|
| `format_signed`, `format_unsigned`, `format_integer` | an integer in base 2, 8, 10 or 16 (`IntegerFormat`: minimum digits, sign, letter case, field) |
| `format_real` (double or float) | a real in `shortest`, `fixed`, `scientific` or `general` notation (`RealFormat`) |
| `format_text` | text padded to a field |
| `TextWriter` | several items, one after another, into one buffer |
| `to_text` | an integer's decimal form, or a real's shortest form, in a small fixed record (`NumberText`, up to 32 bytes) |

Each `format_` call writes the whole item into storage the caller supplies,
or, when it does not fit, writes nothing and reports the bytes it needs
(`Formatted::required_bytes`). `TextWriter` appends whole items only; after
one does not fit it keeps counting, so the caller learns the size the whole
text needs and can retry. A buffer of `maximum_number_bytes` (4097) never
reports too small for one number.

The numbers are those of `std::to_chars`, which the standard fixes exactly:
the shortest form is the shortest text that parses back to the same value
(the shorter of fixed and scientific, fixed on a tie), and fixed and
scientific forms are correctly rounded. NaN is always "nan" (no sign, no
payload) and the infinities are "inf" and "-inf". `general` is printf's
`%g` in the C locale.

## Parsing

| Call | Reads |
|---|---|
| `parse_signed`, `parse_unsigned` | an optional sign, then digits of the base; no prefix (`0x` is refused) |
| `parse_double`, `parse_float` | an optional sign, decimal digits with an optional point and exponent, or `inf`, `infinity`, `nan` in any case; no hexadecimal floats |
| `TextScanner` | consecutive fields: `read_signed`, `read_unsigned`, `read_double`, `expect`, `read_until`, `skip_spaces` |
| `trim` | text without leading and trailing ASCII whitespace |

A parse reads the whole text and returns `Parsed<Value>`: the value, or a
`ParseFailure` (`empty`, `invalid`, `out_of_range`, `trailing_text`). It
never skips whitespace on its own. Reals are read as `std::from_chars`
reads them, correctly rounded; built for macOS before 26, whose libc++ has
no floating `from_chars`, STXlib's own reader rounds exactly in its place.
A `TextScanner` read either consumes its field and succeeds, or consumes
nothing and fails.

## Guarantees

- **Determinism.** The same output on every host and in every locale.
- **Memory.** Pure computation: no allocation, no host call, no state.
- **Bounds.** A field width or minimum digit count above `maximum_width`
  (4096), and a precision above `maximum_precision` (1100), are treated as
  those maxima, so no format can ask for unbounded output.
- **Subnormals.** A real below the type's smallest normal (after rounding)
  parses as zero of its sign on every host; `out_of_range` is for overflow
  only. `format_real` reads a subnormal value as zero of its sign.

## Example

```cpp
#include <stxlib/numeric_text.hpp>

char storage[64]{};
stxlib::text::TextWriter writer(stxlib::MutableView<char>(storage, sizeof(storage)));
writer.write_text(stxlib::TextView("width="));
writer.write_real(1.25, stxlib::text::RealFormat{.notation = stxlib::text::Notation::fixed, .precision = 2});
const stxlib::text::Formatted line = writer.finish();   // "width=1.25"

const stxlib::text::Parsed<double> width = stxlib::text::parse_double(stxlib::TextView("1.25"));
if (width.succeeded()) use(*width.value());
```

## Limits

- No grouping separators, no locale-specific digits or decimal marks.
- Integer parsing accepts no base prefix; hexadecimal floats are refused.
- Field widths count Unicode scalar values, not display columns.
