// Tests of stxlib::text's numbers (include/stxlib/numeric_text.hpp).
// Ported from stx_auxlib's tests/text_tests.cpp at b6e330a with the same
// expectations, plus the caller-storage rules (whole or nothing, the size
// needed, TextWriter) that STXlib's interface adds.
//
// Exact expectations come from the C++ standard's definitions. A
// differential check compares fixed, scientific and general (%g) output with
// the host's
// snprintf, which is correctly rounded on the hosts tested here (macOS,
// glibc; the Windows UCRT is too) and runs in the "C" locale because
// nothing here calls setlocale; shortest output is checked by round trip.
// The differential and round-trip checks are sampled (200,000 doubles and
// 100,000 floats over every exponent), not exhaustive.

#include "stxlib/numeric_text.hpp"
#include "stxlib/text.hpp"

#include "algorithms/numeric_text_real.hpp"
#include "core/checked.hpp"
#include "core/subnormal.hpp"
#include "test_support.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

namespace {

namespace text = stxlib::text;
using stxlib::i64;
using stxlib::TextView;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;

std::string string_of(const TextView view) {
    const std::string result(view.data(), view.count());
    return result;
}

// A view of a test string. Requirement: the string is UTF-8 and outlives
// the view.
TextView view_of(const std::string& value) {
    stxlib::OperationResult<TextView> validated = stxlib::validate_utf8(value.data(), value.size());
    CHECK(validated.succeeded());
    if (!validated.succeeded()) return TextView();
    const TextView result = static_cast<stxlib::OperationResult<TextView>&&>(validated).take_value();
    return result;
}

char storage[text::maximum_number_bytes];

std::string written(const text::Formatted& formatted) {
    CHECK(formatted.succeeded());
    if (!formatted.succeeded()) return std::string("<too small>");
    const std::string result = string_of(*formatted.text());
    return result;
}

std::string signed_text(const i64 value, const text::IntegerFormat& format) {
    const std::string result = written(text::format_signed(stxlib::MutableView<char>(storage), value, format));
    return result;
}

std::string unsigned_text(const u64 value, const text::IntegerFormat& format) {
    const std::string result = written(text::format_unsigned(stxlib::MutableView<char>(storage), value, format));
    return result;
}

std::string real_text(const double value, const text::RealFormat& format) {
    const std::string result = written(text::format_real(stxlib::MutableView<char>(storage), value, format));
    return result;
}

std::string number(const text::NumberText& record) {
    const std::string result = string_of(record.view());
    return result;
}

void integers() {
    CHECK(signed_text(0, {}) == "0");
    CHECK(signed_text(-42, {}) == "-42");
    CHECK(signed_text(std::numeric_limits<i64>::min(), {}) == "-9223372036854775808");
    CHECK(unsigned_text(std::numeric_limits<u64>::max(), {}) == "18446744073709551615");
    CHECK(signed_text(7, {.sign = text::Sign::always}) == "+7");
    CHECK(signed_text(0, {.sign = text::Sign::always}) == "+0");
    // %02X, %08x, %04u
    CHECK(unsigned_text(10, {.base = text::Base::hexadecimal, .minimum_digits = 2, .letters = text::Letters::upper}) ==
          "0A");
    CHECK(unsigned_text(0xbeef, {.base = text::Base::hexadecimal, .minimum_digits = 8}) == "0000beef");
    CHECK(unsigned_text(42, {.minimum_digits = 4}) == "0042");
    CHECK(signed_text(-5, {.minimum_digits = 4}) == "-0005");
    CHECK(unsigned_text(5, {.base = text::Base::binary}) == "101");
    CHECK(unsigned_text(8, {.base = text::Base::octal}) == "10");
    // %2zu, %-6d, fill
    CHECK(unsigned_text(3, {.field = {.width = 2}}) == " 3");
    CHECK(signed_text(-12, {.field = {.width = 6, .alignment = text::Alignment::left}}) == "-12   ");
    CHECK(signed_text(12, {.field = {.width = 5, .fill = '*'}}) == "***12");
    CHECK(signed_text(123456, {.field = {.width = 3}}) == "123456");
    // Caps: an enormous width or digit count is bounded.
    CHECK(unsigned_text(1, {.minimum_digits = 1u << 30}).size() == text::maximum_width);
    CHECK(signed_text(-1, {.minimum_digits = 1u << 30}).size() == text::maximum_number_bytes);
    // Widths far past the cap at every usize width: the top bit, and all
    // bits. (This was usize{1} << 40, a shift past usize's width on wasm32,
    // where the run read it as 1 << 8 and gave a field of 256.)
    CHECK(signed_text(1, {.field = {.width = usize{1} << (sizeof(usize) * 8 - 1)}}).size() == text::maximum_width);
    CHECK(signed_text(1, {.field = {.width = stxlib::usize_max}}).size() == text::maximum_width);
    // The generic forms pick signedness from the type.
    char both[16]{};
    text::TextWriter writer(stxlib::MutableView<char>{both});
    writer.write_integer(static_cast<unsigned char>(200));
    writer.write_integer(static_cast<short>(-3));
    CHECK(written(writer.finish()) == "200-3");
    CHECK(number(text::to_text(-17)) == "-17");
    CHECK(number(text::to_text(17ull)) == "17");
    CHECK(number(text::to_text(std::numeric_limits<i64>::min())) == "-9223372036854775808");
    CHECK(number(text::to_text(std::numeric_limits<u64>::max())) == "18446744073709551615");
}

void reals() {
    CHECK(number(text::to_text(0.1)) == "0.1");
    CHECK(number(text::to_text(1e21)) == "1e+21");
    CHECK(number(text::to_text(123456.0)) == "123456");
    CHECK(number(text::to_text(-0.0)) == "-0");
    // STXlib batch 3c9: a subnormal formats as zero of its sign; the
    // smallest normal is kept.
    CHECK(number(text::to_text(5e-324)) == "0");
    CHECK(number(text::to_text(-5e-324)) == "-0");
    CHECK(number(text::to_text(-0x0.fffffffffffffp-1022)) == "-0");
    CHECK(number(text::to_text(0x1p-149f)) == "0");
    CHECK(number(text::to_text(-2.2250738585072014e-308)) == "-2.2250738585072014e-308");
    CHECK(number(text::to_text(1.17549435e-38f)) == "1.1754944e-38");
    CHECK(number(text::to_text(0.1f)) == "0.1");
    CHECK(number(text::to_text(1.0f / 3.0f)) == "0.33333334");
    CHECK(number(text::to_text(std::numeric_limits<double>::quiet_NaN())) == "nan");
    CHECK(number(text::to_text(-std::numeric_limits<double>::quiet_NaN())) == "nan");
    CHECK(number(text::to_text(std::numeric_limits<double>::infinity())) == "inf");
    CHECK(number(text::to_text(-std::numeric_limits<double>::infinity())) == "-inf");
    // %.1f, %.3f, %3.0f, %.3e
    CHECK(real_text(2.25, {.notation = text::Notation::fixed, .precision = 1}) == "2.2");
    CHECK(real_text(2.35, {.notation = text::Notation::fixed, .precision = 1}) == "2.4");
    CHECK(real_text(-1.0005, {.notation = text::Notation::fixed, .precision = 3}) == "-1.000");
    CHECK(real_text(7.6, {.notation = text::Notation::fixed, .precision = 0, .field = {.width = 3}}) == "  8");
    CHECK(real_text(12345.678, {.notation = text::Notation::scientific, .precision = 3}) == "1.235e+04");
    CHECK(real_text(1.5, {.sign = text::Sign::always}) == "+1.5");
    CHECK(real_text(std::numeric_limits<double>::infinity(), {.sign = text::Sign::always}) == "+inf");
    // %g (M2 C3): precision significant digits, trailing zeros removed,
    // scientific below 1e-4 or from 10^precision.
    const text::RealFormat g6{.notation = text::Notation::general};
    const text::RealFormat g17{.notation = text::Notation::general, .precision = 17};
    const text::RealFormat g0{.notation = text::Notation::general, .precision = 0};
    CHECK(real_text(0.1, g17) == "0.10000000000000001");
    CHECK(real_text(1.0 / 3.0, g17) == "0.33333333333333331");
    CHECK(real_text(1.0, g17) == "1");
    CHECK(real_text(123456.0, g6) == "123456");
    CHECK(real_text(1234567.0, g6) == "1.23457e+06");
    CHECK(real_text(999999.5, g6) == "1e+06");
    CHECK(real_text(0.0001, g6) == "0.0001");
    CHECK(real_text(0.00001, g6) == "1e-05");
    CHECK(real_text(0.000123456789, g6) == "0.000123457");
    CHECK(real_text(1e21, g6) == "1e+21");
    CHECK(real_text(-0.0, g6) == "-0");
    CHECK(real_text(0.0, g17) == "0");
    CHECK(real_text(100.0, g0) == "1e+02");
    CHECK(real_text(0.5, g0) == "0.5");
    CHECK(real_text(2.5, {.notation = text::Notation::general, .precision = 1}) == "2");
    CHECK(real_text(9.9999, {.notation = text::Notation::general, .precision = 3}) == "10");
    CHECK(real_text(1.5, {.notation = text::Notation::general, .sign = text::Sign::always}) == "+1.5");
    CHECK(real_text(5e-324, g17) == "0");
    CHECK(real_text(std::numeric_limits<double>::quiet_NaN(), g17) == "nan");
    CHECK(real_text(-std::numeric_limits<double>::infinity(), g17) == "-inf");
    CHECK(real_text(1.7976931348623157e308, g17) == "1.7976931348623157e+308");
    CHECK(written(text::format_real(stxlib::MutableView<char>(storage), 0.1f,
                                    {.notation = text::Notation::general, .precision = 9})) == "0.100000001");
    // A precision above maximum_precision is maximum_precision, which
    // covers every exact expansion; %g drops the trailing zeros, so the
    // smallest normal comes out as its exact expansion (715 significant
    // digits) in the scientific form.
    const std::string longest =
        real_text(2.2250738585072014e-308, {.notation = text::Notation::general, .precision = 1u << 20});
    CHECK(longest.size() == 1 + 1 + 714 + 5);
    const std::string huge = real_text(1e308, {.notation = text::Notation::fixed, .precision = 1u << 20});
    CHECK(huge.size() == 309 + 1 + text::maximum_precision);
    const std::string huge_negative =
        real_text(-1.7976931348623157e308, {.notation = text::Notation::fixed, .precision = 1u << 20});
    CHECK(huge_negative.size() == 1 + 309 + 1 + text::maximum_precision);
}

// The caller-storage rules: whole or nothing, and the size needed.
void caller_storage() {
    char small[4] = {'x', 'x', 'x', 'x'};
    const stxlib::MutableView<char> four(small);
    const text::Formatted too_long = text::format_signed(four, -12345);
    CHECK(!too_long.succeeded() && too_long.text() == nullptr && too_long.required_bytes() == 6);
    CHECK(small[0] == 'x' && small[3] == 'x');
    const text::Formatted fits = text::format_signed(four, -123);
    CHECK(fits.succeeded() && fits.required_bytes() == 4 && string_of(*fits.text()) == "-123");
    const text::Formatted nothing = text::format_unsigned(stxlib::MutableView<char>(), 7);
    CHECK(!nothing.succeeded() && nothing.required_bytes() == 1);
    const text::Formatted wide = text::format_real(four, 1.5, {.field = {.width = 10}});
    CHECK(!wide.succeeded() && wide.required_bytes() == 10);

    // Text padding counts scalar values: "é" is one value in two bytes.
    char padded[16]{};
    const text::Formatted accent =
        text::format_text(stxlib::MutableView<char>(padded), "\xc3\xa9", {.width = 3, .fill = '.'});
    CHECK(written(accent) == "..\xc3\xa9");
    const text::Formatted left =
        text::format_text(stxlib::MutableView<char>(padded), "ab", {.width = 4, .alignment = text::Alignment::left});
    CHECK(written(left) == "ab  ");

    // TextWriter: whole items, then the size the whole text needs.
    char line[12]{};
    text::TextWriter writer(stxlib::MutableView<char>{line});
    writer.write_text("Row ");
    writer.write_unsigned(5);
    writer.write_text(" of ");
    writer.write_unsigned(10);
    CHECK(written(writer.finish()) == "Row 5 of 10");
    writer.write_text(" rows");
    const text::Formatted overflowed = writer.finish();
    CHECK(!overflowed.succeeded() && overflowed.required_bytes() == 16);
    // After an item has not fitted, later items are not written even if
    // they would fit, so the storage holds whole items only.
    writer.write_text("!");
    CHECK(writer.finish().required_bytes() == 17 && line[11] == '\0');
    writer.clear();
    writer.write_real(0.25, {.notation = text::Notation::fixed, .precision = 3});
    CHECK(written(writer.finish()) == "0.250");
}

// STXlib batch 3c9: the subnormal rule, written here by classification
// (independently of src/core/subnormal.hpp).
double flushed(const double value) {
    if (std::fpclassify(value) == FP_SUBNORMAL) return std::copysign(0.0, value);
    return value;
}

float flushed(const float value) {
    if (std::fpclassify(value) == FP_SUBNORMAL) return std::copysign(0.0f, value);
    return value;
}

// Deterministic pseudo-random doubles over every exponent, subnormals
// included (SplitMix64 over raw bit patterns). STXlib: a subnormal sample
// formats and parses as its flushed value, zero of its sign, so the round
// trip and the host's text are taken for that value.
STXLIB_MODULAR u64 next_bits(u64& state) {
    state += 0x9e3779b97f4a7c15ULL;
    u64 mixed = state;
    mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
    mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebULL;
    const u64 result = mixed ^ (mixed >> 31);
    return result;
}

void round_trips_and_host_agreement() {
    u64 state = 1;
    char host[2048];
    bool round_trips = true;
    bool host_agrees = true;
    for (int sample = 0; sample < 200000; ++sample) {
        const double value = flushed(std::bit_cast<double>(next_bits(state)));
        if (!std::isfinite(value)) continue;
        const text::NumberText shortest = text::to_text(value);
        const text::Parsed<double> back = text::parse_double(shortest.view());
        const bool same = back.succeeded() && std::bit_cast<u64>(*back.value()) == std::bit_cast<u64>(value);
        if (!same) std::fprintf(stderr, "no round trip: %s\n", number(shortest).c_str());
        round_trips = round_trips && same;
        if (sample % 4 != 0) continue;
        const int precision = sample % 25;
        std::snprintf(host, sizeof host, "%.*e", precision, value);
        const std::string scientific =
            real_text(value, {.notation = text::Notation::scientific, .precision = static_cast<usize>(precision)});
        if (scientific != host) std::fprintf(stderr, "scientific %s, host %s\n", scientific.c_str(), host);
        host_agrees = host_agrees && scientific == host;
        if (std::fabs(value) < 1e30) {
            std::snprintf(host, sizeof host, "%.*f", precision, value);
            const std::string fixed =
                real_text(value, {.notation = text::Notation::fixed, .precision = static_cast<usize>(precision)});
            if (fixed != host) std::fprintf(stderr, "fixed %s, host %s\n", fixed.c_str(), host);
            host_agrees = host_agrees && fixed == host;
        }
        std::snprintf(host, sizeof host, "%.*g", precision, value);
        const std::string general =
            real_text(value, {.notation = text::Notation::general, .precision = static_cast<usize>(precision)});
        if (general != host) std::fprintf(stderr, "general %s, host %s\n", general.c_str(), host);
        host_agrees = host_agrees && general == host;
        // %.17g round trips every double (17 = max_digits10).
        const std::string seventeen = real_text(value, {.notation = text::Notation::general, .precision = 17});
        const text::Parsed<double> again = text::parse_double(view_of(seventeen));
        const bool same17 = again.succeeded() && std::bit_cast<u64>(*again.value()) == std::bit_cast<u64>(value);
        if (!same17) std::fprintf(stderr, "no %%.17g round trip: %s\n", seventeen.c_str());
        round_trips = round_trips && same17;
    }
    for (int sample = 0; sample < 100000; ++sample) {
        const float value = flushed(std::bit_cast<float>(static_cast<std::uint32_t>(next_bits(state))));
        if (!std::isfinite(value)) continue;
        const text::NumberText shortest = text::to_text(value);
        const text::Parsed<float> back = text::parse_float(shortest.view());
        const bool same =
            back.succeeded() && std::bit_cast<std::uint32_t>(*back.value()) == std::bit_cast<std::uint32_t>(value);
        if (!same) std::fprintf(stderr, "no float round trip: %s\n", number(shortest).c_str());
        round_trips = round_trips && same;
        if (sample % 4 != 0) continue;
        // A float's %g is the %g of its exact double value.
        const int precision = sample % 12;
        std::snprintf(host, sizeof host, "%.*g", precision, static_cast<double>(value));
        const std::string general = written(text::format_real(
            stxlib::MutableView<char>(storage), value,
            {.notation = text::Notation::general, .precision = static_cast<usize>(precision)}));
        if (general != host) std::fprintf(stderr, "float general %s, host %s\n", general.c_str(), host);
        host_agrees = host_agrees && general == host;
    }
    CHECK(round_trips);
    CHECK(host_agrees);
}

// The parsed value; zero after a failed check.
template <typename Value>
Value value_of(const text::Parsed<Value>& parsed) {
    CHECK(parsed.succeeded());
    if (!parsed.succeeded()) return Value{};
    const Value result = *parsed.value();
    return result;
}

template <typename Value>
bool fails_with(const text::Parsed<Value>& parsed, const text::ParseFailure failure) {
    const bool result = !parsed.succeeded() && *parsed.failure() == failure;
    return result;
}

void parsing() {
    CHECK(value_of(text::parse_signed("+5")) == 5);
    CHECK(value_of(text::parse_signed("-5")) == -5);
    CHECK(value_of(text::parse_signed("-9223372036854775808")) == std::numeric_limits<i64>::min());
    CHECK(value_of(text::parse_unsigned("ff", text::Base::hexadecimal)) == 255);
    CHECK(value_of(text::parse_unsigned("FF", text::Base::hexadecimal)) == 255);
    CHECK(fails_with(text::parse_signed(""), text::ParseFailure::empty));
    CHECK(fails_with(text::parse_signed(" 5"), text::ParseFailure::invalid));
    CHECK(fails_with(text::parse_signed("5 "), text::ParseFailure::trailing_text));
    CHECK(fails_with(text::parse_signed("5x"), text::ParseFailure::trailing_text));
    CHECK(fails_with(text::parse_signed("+"), text::ParseFailure::invalid));
    CHECK(fails_with(text::parse_signed("+-5"), text::ParseFailure::invalid));
    CHECK(fails_with(text::parse_signed("9223372036854775808"), text::ParseFailure::out_of_range));
    CHECK(fails_with(text::parse_unsigned("-1"), text::ParseFailure::invalid));
    CHECK(fails_with(text::parse_unsigned("0x10", text::Base::hexadecimal), text::ParseFailure::trailing_text));

    CHECK(value_of(text::parse_double("1.5e+3")) == 1500.0);
    CHECK(value_of(text::parse_double("+.5")) == 0.5);
    // STXlib batch 3c9: a real below the smallest normal parses as zero of
    // its sign, whether the host's from_chars gives the subnormal, zero, or
    // out_of_range (stx_auxlib reported 1e-400 and 2e-324 as out_of_range).
    CHECK(std::bit_cast<u64>(value_of(text::parse_double("1e-310"))) == 0);
    CHECK(std::bit_cast<u64>(value_of(text::parse_double("-1e-310"))) == 0x8000000000000000ULL);
    CHECK(std::bit_cast<u64>(value_of(text::parse_double("1e-400"))) == 0);
    CHECK(std::bit_cast<u64>(value_of(text::parse_double("-2e-324"))) == 0x8000000000000000ULL);
    CHECK(std::bit_cast<u64>(value_of(text::parse_double("0.000000001e-320"))) == 0);
    CHECK(std::bit_cast<u64>(value_of(text::parse_double("2.2250738585072011e-308"))) == 0);
    CHECK(value_of(text::parse_double("2.2250738585072014e-308")) == 0x1p-1022);
    CHECK(value_of(text::parse_double("100000e-312")) == 1e-307);
    CHECK(std::bit_cast<std::uint32_t>(value_of(text::parse_float("1e-40"))) == 0);
    CHECK(std::bit_cast<std::uint32_t>(value_of(text::parse_float("-1e-50"))) == 0x80000000U);
    CHECK(value_of(text::parse_float("1.17549435e-38")) == 0x1p-126f);
    CHECK(fails_with(text::parse_double("1e99999999999999999999"), text::ParseFailure::out_of_range));
    CHECK(fails_with(text::parse_double("0.0001e313"), text::ParseFailure::out_of_range));
    CHECK(std::isinf(value_of(text::parse_double("inf"))));
    CHECK(std::isinf(value_of(text::parse_double("-Infinity"))));
    CHECK(std::isnan(value_of(text::parse_double("NaN"))));
    CHECK(std::signbit(value_of(text::parse_double("-0"))));
    CHECK(fails_with(text::parse_double("1e309"), text::ParseFailure::out_of_range));
    CHECK(fails_with(text::parse_float("3.5e38"), text::ParseFailure::out_of_range));
    CHECK(fails_with(text::parse_double("1e"), text::ParseFailure::trailing_text));
    CHECK(fails_with(text::parse_double("0x1p3"), text::ParseFailure::trailing_text));
    CHECK(fails_with(text::parse_double("."), text::ParseFailure::invalid));
    CHECK(fails_with(text::parse_double("1,5"), text::ParseFailure::trailing_text));

    CHECK(text::trim("  \t a b \r\n") == TextView("a b"));
    CHECK(text::trim(" \n ").empty());
    CHECK(text::trim("").empty());
}

void scanning() {
    const std::string input = "12,-34; name=5.5 tail";
    text::TextScanner scanner(view_of(input));
    i64 first = 0;
    i64 second = 0;
    TextView key{};
    double real = 0.0;
    CHECK(scanner.read_signed(first) && first == 12);
    CHECK(!scanner.read_signed(second) && scanner.position() == 2);
    CHECK(scanner.expect(",") && scanner.read_signed(second) && second == -34);
    CHECK(scanner.expect(";") && scanner.skip_spaces() == 1);
    CHECK(scanner.read_until("=", key) && key == TextView("name"));
    CHECK(!scanner.expect(":") && scanner.expect("="));
    CHECK(scanner.read_double(real) && real == 5.5);
    CHECK(scanner.rest() == TextView(" tail") && !scanner.at_end());
    TextView word{};
    static_cast<void>(scanner.skip_spaces());
    CHECK(scanner.read_until(" ", word) && word == TextView("tail") && scanner.at_end());
    CHECK(!scanner.read_until(" ", word));
    CHECK(!scanner.expect("x"));
}

// The reader for hosts without a floating std::from_chars
// (numeric_text_real.hpp) against from_chars, where both exist: the same
// consumed length, the same failures, and bit-equal values once subnormals
// are flushed as stxlib::text flushes them. A from_chars out_of_range for a
// vanishing value is the reader's zero or subnormal. Where the reader is
// parse_double's and parse_float's (own_real_read) every parsing check above
// runs through it, and the from_chars call below is never instantiated.
template <typename Real, typename Bits>
bool reader_agrees(const std::string& input) {
    if constexpr (stxlib::text::detail::own_real_read) {
        static_cast<void>(input);
        return true;
    } else {
        const char* const first = input.data();
        const char* const last = first + input.size();
        Real expected = 0;
        const std::from_chars_result want = std::from_chars(first, last, expected, std::chars_format::general);
        stxlib::text::detail::RealReadResult<Real> got{};
        if constexpr (sizeof(Real) == sizeof(double)) {
            got = stxlib::text::detail::read_real_double(first, last);
        } else {
            got = stxlib::text::detail::read_real_float(first, last);
        }
        using stxlib::text::detail::RealRead;
        bool same = false;
        if (want.ec == std::errc::invalid_argument) {
            same = got.status == RealRead::invalid;
        } else if (static_cast<usize>(want.ptr - first) != got.consumed) {
            same = false;
        } else if (want.ec == std::errc::result_out_of_range) {
            same = got.status == RealRead::overflow ||
                   (got.status == RealRead::ok && stxlib::detail::flush_subnormal(got.value) == Real{0});
        } else if (std::isnan(expected)) {
            same = got.status == RealRead::ok && std::isnan(got.value) && std::signbit(got.value) == std::signbit(expected);
        } else {
            same = got.status == RealRead::ok &&
                   std::bit_cast<Bits>(stxlib::detail::flush_subnormal(got.value)) ==
                       std::bit_cast<Bits>(stxlib::detail::flush_subnormal(expected));
        }
        if (!same) std::fprintf(stderr, "own real reader differs from from_chars on \"%s\"\n", input.c_str());
        return same;
    }
}

bool reader_agrees_both(const std::string& input) {
    const bool as_double = reader_agrees<double, u64>(input);
    const bool as_float = reader_agrees<float, std::uint32_t>(input);
    return as_double && as_float;
}

void own_real_reader() {
    const char* const fixed[] = {
        "0", "-0", "1", "5.", ".5", "-.5", "1.5e+3", "1e", "1e+", "1e-", "1e5x", "0x1p3", ".", "-", "", "e5", ".e5",
        "inf", "-INF", "infinity", "InFiNiTy", "infinit", "nan", "-nan", "nan()", "nan(abc_123)", "nan(", "nan(a-b)",
        "1e-310", "1e-400", "-2e-324", "2.2250738585072011e-308", "2.2250738585072014e-308", "100000e-312",
        "1e309", "1.7976931348623157e308", "1.7976931348623158e308", "1.7976931348623159e308", "1e99999999999999999999",
        "0.0001e313", "3.4028235e38", "3.4028236e38", "3.5e38", "1.17549435e-38", "1e-40", "-1e-50",
        "9007199254740993", "9007199254740992.5", "4.9406564584124654e-324", "0.000000000000000000000000000001e30",
        "00000000000000000000000000000000000001.5", "1,5", "12 ", "+1", " 1"};
    bool agrees = true;
    for (const char* const input : fixed) agrees = reader_agrees_both(input) && agrees;
    // Halfway cases past the kept digits: 2^-1074's and 1 + 2^-53's exact
    // decimals, then nudged by a digit far beyond the 800 kept.
    std::string halfway = "1.00000000000000011102230246251565404236316680908203125";
    agrees = reader_agrees_both(halfway) && agrees;
    std::string long_halfway = halfway + std::string(900, '0');
    agrees = reader_agrees_both(long_halfway) && agrees;
    agrees = reader_agrees_both(long_halfway + "1") && agrees;
    agrees = reader_agrees_both("0." + std::string(400, '0') + "1e400") && agrees;
    agrees = reader_agrees_both(std::string(1200, '9') + "e-1200") && agrees;
    u64 state = 7;
    char buffer[64];
    for (int sample = 0; sample < 50000; ++sample) {
        const double value = std::bit_cast<double>(next_bits(state));
        std::snprintf(buffer, sizeof buffer, "%.*e", sample % 30, value);
        agrees = reader_agrees_both(buffer) && agrees;
        std::snprintf(buffer, sizeof buffer, "%.17g", value);
        agrees = reader_agrees_both(buffer) && agrees;
    }
    CHECK(agrees);
}

// The decimal digits of value x factor^times, for a small factor.
std::string decimal_product(const u64 value, const u32 factor, const int times) {
    std::string digits = std::to_string(value);
    for (int time = 0; time < times; ++time) {
        u32 carry = 0;
        for (usize place = digits.size(); place > 0; --place) {
            const u32 product = static_cast<u32>(digits[place - 1] - '0') * factor + carry;
            digits[place - 1] = static_cast<char>('0' + product % 10);
            carry = product / 10;
        }
        while (carry != 0) {
            digits.insert(digits.begin(), static_cast<char>('0' + carry % 10));
            carry /= 10;
        }
    }
    return digits;
}

// significand x 2^-power exactly, as significand x 5^power "e-" power.
std::string dyadic(const u64 significand, const int power) {
    const std::string result = decimal_product(significand, 5, power) + "e-" + std::to_string(power);
    return result;
}

// digits x 10^exponent nudged up by a 1 after `zeros` more zeros, or down by
// lowering the last (nonzero) digit and following it with `nines` nines.
std::string nudged_up(const std::string& digits, const int exponent, const usize zeros) {
    const std::string result =
        digits + std::string(zeros, '0') + "1e" + std::to_string(exponent - static_cast<int>(zeros) - 1);
    return result;
}

std::string nudged_down(std::string digits, const int exponent, const usize nines) {
    digits.back() = static_cast<char>(digits.back() - 1);
    const std::string result = digits + std::string(nines, '9') + "e" + std::to_string(exponent - static_cast<int>(nines));
    return result;
}

template <typename Real, typename Bits>
bool reads_as(const std::string& input, const Real expected) {
    stxlib::text::detail::RealReadResult<Real> got{};
    if constexpr (sizeof(Real) == sizeof(double)) {
        got = stxlib::text::detail::read_real_double(input.data(), input.data() + input.size());
    } else {
        got = stxlib::text::detail::read_real_float(input.data(), input.data() + input.size());
    }
    const bool same = got.status == stxlib::text::detail::RealRead::ok && got.consumed == input.size() &&
                      std::bit_cast<Bits>(got.value) == std::bit_cast<Bits>(expected);
    if (!same) std::fprintf(stderr, "own real reader misrounds \"%.80s\" (%zu characters)\n", input.c_str(), input.size());
    return same;
}

template <typename Real>
bool overflows(const std::string& input) {
    stxlib::text::detail::RealReadResult<Real> got{};
    if constexpr (sizeof(Real) == sizeof(double)) {
        got = stxlib::text::detail::read_real_double(input.data(), input.data() + input.size());
    } else {
        got = stxlib::text::detail::read_real_float(input.data(), input.data() + input.size());
    }
    const bool same = got.status == stxlib::text::detail::RealRead::overflow && got.consumed == input.size();
    if (!same) std::fprintf(stderr, "own real reader does not overflow on \"%.80s\"\n", input.c_str());
    return same;
}

// The reader's rounding on every host, from exact expectations rather than
// a library: to nearest, ties to even, whatever the number of digits, so a
// text exactly on a midpoint goes to the even neighbour and one with any
// nonzero digit past it, however far, goes up. The midpoints are exact
// decimals of m x 2^-k (up to 1,077 characters), nudged by digits 900
// places further. Subnormals are read unflushed here; stxlib::text flushes
// them after.
void own_reader_rounds() {
    bool rounds = true;
    // Doubles near 1: 1 + 2^-53 is the midpoint below an odd neighbour, so
    // it goes down to 1; 1 + 3 x 2^-53 is below an even one and goes up.
    const double one_up = std::nextafter(1.0, 2.0);
    const double one_up2 = std::nextafter(one_up, 2.0);
    const std::string half = decimal_product((u64{1} << 53) + 1, 5, 53);
    const std::string three_halves = decimal_product((u64{1} << 53) + 3, 5, 53);
    rounds = reads_as<double, u64>(dyadic((u64{1} << 53) + 1, 53), 1.0) && rounds;
    rounds = reads_as<double, u64>(nudged_up(half, -53, 900), one_up) && rounds;
    rounds = reads_as<double, u64>(nudged_up(half, -53, 0), one_up) && rounds;
    rounds = reads_as<double, u64>(dyadic((u64{1} << 53) + 3, 53), one_up2) && rounds;
    rounds = reads_as<double, u64>(nudged_down(three_halves, -53, 900), one_up) && rounds;
    rounds = reads_as<double, u64>("1.00000000000000011102230246251565404236316680908203125" + std::string(900, '0'), 1.0) && rounds;
    rounds = reads_as<double, u64>("1.00000000000000011102230246251565404236316680908203125" + std::string(900, '0') + "1",
                                   one_up) && rounds;
    // Very long texts: digits far past the 800 kept, leading zeros, scales
    // that cancel.
    rounds = reads_as<double, u64>("1." + std::string(5000, '0') + "1", 1.0) && rounds;
    rounds = reads_as<double, u64>("0." + std::string(5000, '0') + "1e5001", 1.0) && rounds;
    rounds = reads_as<double, u64>(std::string(1200, '9') + "e-1200", 1.0) && rounds;
    rounds = reads_as<double, u64>("1" + std::string(4000, '0') + "e-4000", 1.0) && rounds;
    rounds = reads_as<double, u64>(std::string(3000, '0') + "0.5", 0.5) && rounds;
    // Subnormals: half the least goes to zero (even), any more to the least;
    // 3 halves to 2; the midpoint below the least normal to it (the largest
    // subnormal is odd).
    const double least = std::ldexp(1.0, -1074);
    rounds = reads_as<double, u64>(dyadic(1, 1075), 0.0) && rounds;
    rounds = reads_as<double, u64>(nudged_up(decimal_product(1, 5, 1075), -1075, 900), least) && rounds;
    rounds = reads_as<double, u64>(dyadic(1, 1074), least) && rounds;
    rounds = reads_as<double, u64>(dyadic(3, 1075), 2 * least) && rounds;
    rounds = reads_as<double, u64>(nudged_down(decimal_product(3, 5, 1075), -1075, 900), least) && rounds;
    rounds = reads_as<double, u64>(dyadic((u64{1} << 53) - 1, 1075), std::numeric_limits<double>::min()) && rounds;
    rounds = reads_as<double, u64>("-" + dyadic(1, 1075), -0.0) && rounds;
    // The top: the midpoint between the largest and 2^1024 overflows, as
    // the standard's rounding to an unbounded exponent does; below it, the
    // largest.
    const std::string top = decimal_product((u64{1} << 54) - 1, 2, 970);
    rounds = overflows<double>(top + "e0") && rounds;
    rounds = reads_as<double, u64>(nudged_down(top, 0, 900), std::numeric_limits<double>::max()) && rounds;
    rounds = reads_as<double, u64>("1.7976931348623157e308", std::numeric_limits<double>::max()) && rounds;
    rounds = overflows<double>("1e309") && rounds;
    rounds = overflows<double>("1" + std::string(1000, '0')) && rounds;
    rounds = reads_as<double, u64>("1e-99999999999999999999", 0.0) && rounds;
    // The same for float.
    const float float_up = std::nextafter(1.0F, 2.0F);
    const float float_up2 = std::nextafter(float_up, 2.0F);
    const std::string float_half = decimal_product((u64{1} << 24) + 1, 5, 24);
    rounds = reads_as<float, std::uint32_t>(dyadic((u64{1} << 24) + 1, 24), 1.0F) && rounds;
    rounds = reads_as<float, std::uint32_t>(nudged_up(float_half, -24, 900), float_up) && rounds;
    rounds = reads_as<float, std::uint32_t>(dyadic((u64{1} << 24) + 3, 24), float_up2) && rounds;
    rounds = reads_as<float, std::uint32_t>(nudged_down(decimal_product((u64{1} << 24) + 3, 5, 24), -24, 900), float_up) &&
             rounds;
    rounds = reads_as<float, std::uint32_t>(dyadic((u64{1} << 53) + 1, 53), 1.0F) && rounds;
    const float float_least = std::ldexp(1.0F, -149);
    rounds = reads_as<float, std::uint32_t>(dyadic(1, 150), 0.0F) && rounds;
    rounds = reads_as<float, std::uint32_t>(nudged_up(decimal_product(1, 5, 150), -150, 900), float_least) && rounds;
    rounds = reads_as<float, std::uint32_t>(dyadic(3, 150), 2 * float_least) && rounds;
    rounds = reads_as<float, std::uint32_t>(dyadic((u64{1} << 24) - 1, 150), std::numeric_limits<float>::min()) && rounds;
    const std::string float_top = decimal_product((u64{1} << 25) - 1, 2, 103);
    rounds = overflows<float>(float_top) && rounds;
    rounds = reads_as<float, std::uint32_t>(nudged_down(float_top, 0, 900), std::numeric_limits<float>::max()) && rounds;
    rounds = overflows<float>("1e39") && rounds;
    CHECK(rounds);
}

} // namespace

int main() {
    integers();
    reals();
    caller_storage();
    round_trips_and_host_agreement();
    parsing();
    own_real_reader();
    own_reader_rounds();
    scanning();
    return stxlib_tests::finish("stxlib numeric text");
}
