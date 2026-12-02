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
// No '+', no space, no hexadecimal. It keeps significant_digits digits and
// a sticky 1 for any nonzero digit dropped (a double's midpoints have at
// most 767), and rounds to nearest, ties to even, itself: short exact cases
// by one exact floating operation (Clinger's), the rest by an approximation
// from the C library's strtod on at most 19 digits, corrected by comparing
// the decimal exactly, in big integers, with the candidate, its neighbour
// and the midpoint between them. The C library rounds only that short
// approximation: a library's strtod need not round long texts correctly
// (the Windows UCRT's does not; stxlib#16, 2026-12-02), so it never decides
// a result. With no radix character in that text the locale cannot change
// the approximation either.

#include "stxlib/types.hpp"

namespace stxlib::text::detail {

// Whether numeric_text.cpp reads reals with this reader: a build for macOS
// before 26. Code naming the floating from_chars sits in a discarded
// `if constexpr (!own_real_read)` branch of a template, where an
// unavailable declaration is never instantiated.
#if defined(__APPLE__) && defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) && \
    __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 260000
inline constexpr bool own_real_read = true;
#else
inline constexpr bool own_real_read = false;
#endif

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
