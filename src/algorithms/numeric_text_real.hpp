#pragma once

// A decimal real read without the C++ library's floating std::from_chars,
// for stxlib::text (numeric_text.cpp) where that is unavailable: libc++
// marks it unavailable before macOS 26, so a build for an earlier macOS
// cannot call it (stx#16's macos-15 leg, 2026-12-02). Elsewhere
// numeric_text.cpp uses from_chars and this reader only runs in the tests,
// which check it against from_chars where both exist.
//
// It reads from_chars's general format exactly: an optional '-'; "inf",
// "infinity" or "nan", or "nan(" letters, digits and '_' ")", in any case;
// or digits with at most one '.', at least one digit, then an exponent
// ('e' or 'E', an optional sign, at least one digit) taken only when whole.
// No '+', no space, no hexadecimal. The digits are rewritten as an integer
// significand and a decimal exponent ("12345e-3"), with at most
// significant_digits digits kept and a sticky 1 for any nonzero digit
// dropped (768 decide a double's rounding), and handed to the C library's
// strtod or strtof, which round correctly to nearest on the hosts that need
// this (macOS's gdtoa). With no radix character in that text the locale
// cannot change the result.

#include "stxlib/types.hpp"

#if defined(__APPLE__) && defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) && \
    __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 260000
#define STXLIB_TEXT_OWN_REAL_READ 1
#else
#define STXLIB_TEXT_OWN_REAL_READ 0
#endif

namespace stxlib::text::detail {

enum class RealRead : u8 {
    ok,
    // No number at the start: nothing consumed.
    invalid,
    // A finite text whose value rounds past the type's largest.
    overflow,
};

template <typename Real>
struct RealReadResult final {
    Real value{};
    usize consumed{0};
    RealRead status{RealRead::invalid};
};

[[nodiscard]] RealReadResult<double> read_real_double(const char* first, const char* last) noexcept;
[[nodiscard]] RealReadResult<float> read_real_float(const char* first, const char* last) noexcept;

} // namespace stxlib::text::detail
