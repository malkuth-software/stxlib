#pragma once

// x * 2^exponent rounded once, as C's ldexp is specified, from IEEE
// multiplication alone. The tests' input generators and references use it in
// place of the host's ldexp: frozen output hashes are bit-exact statements,
// and an input drawn through a host library function would make them a
// statement about that library (the UCRT's ldexp on windows-msvc gave other
// subnormal inputs, and hypot's frozen hash moved; RAVEN, 2026-12-07).
//
// The algorithm is musl's scalbn (src/math/scalbn.c, MIT): at most two exact
// steps by 2^1023 or 2^-969 bring the exponent into the normal range, then
// one multiplication by a normal power of two rounds once. In the subnormal
// direction each step keeps 53 bits of headroom, so the final rounding is the
// only one.

#include <bit>
#include <cstdint>

namespace stxlib_tests {

[[nodiscard]] inline double power_of_two_exact(const int exponent) {
    // A normal power of two: exponent in [-1022, 1023].
    const double result = std::bit_cast<double>(static_cast<std::uint64_t>(exponent + 1023) << 52);
    return result;
}

[[nodiscard]] inline double exact_scale(double x, int exponent) {
    if (exponent > 1023) {
        x *= 0x1p1023;
        exponent -= 1023;
        if (exponent > 1023) {
            x *= 0x1p1023;
            exponent -= 1023;
            if (exponent > 1023) exponent = 1023;
        }
    } else if (exponent < -1022) {
        x *= 0x1p-1022 * 0x1p53;
        exponent += 1022 - 53;
        if (exponent < -1022) {
            x *= 0x1p-1022 * 0x1p53;
            exponent += 1022 - 53;
            if (exponent < -1022) exponent = -1022;
        }
    }
    const double result = x * power_of_two_exact(exponent);
    return result;
}

// The float form: a float times a power of two is formed exactly in double
// (the float range is far inside it) and rounded once to float.
[[nodiscard]] inline float exact_scale(const float x, const int exponent) {
    const float result = static_cast<float>(exact_scale(static_cast<double>(x), exponent));
    return result;
}

} // namespace stxlib_tests
