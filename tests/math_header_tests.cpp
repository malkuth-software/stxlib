// Tests of STXlib's math.h (src/hosted/c_library/include/math.h), the one
// every target uses.
//
// - <cmath> and <math.h> both reach it: STXLIB_MATH_H is defined after
//   either, so libc++'s <cmath> and the C library's math.h go through it on
//   this target (it reaches the host's by #include_next, or is the C
//   library's on Windows);
// - every constant it adds is present with _DEFAULT_SOURCE (the feature-test
//   macro that opens them on every target, as glibc's __USE_MISC does), and
//   each double, float and long double form is within two units in the
//   last place of the value computed from the C library's functions (a
//   quotient of a library result is rounded twice), or, for exp and log
//   where the library's are less precise than the type (long double on
//   wasm32), of 40 significant digits;
// - MAXFLOAT is FLT_MAX;
// - the host's functions are still declared beside them (std::sqrt, sqrtf,
//   std::isnan through <cmath>).

#define _DEFAULT_SOURCE 1

#include <cmath>
#include <math.h>

#include "test_support.hpp"

#include <cfloat>
#include <limits>

#ifndef STXLIB_MATH_H
#error "math.h here is not STXlib's (src/hosted/c_library/include/math.h)"
#endif

namespace {

template <class Real>
bool within_two_ulps(Real value, Real expected) {
    const Real one_step = std::nextafter(expected, value);
    return value == expected || value == one_step || value == std::nextafter(one_step, value);
}

template <class Real>
bool within_one_ulp(Real value, Real expected) {
    return value == expected || value == std::nextafter(expected, value);
}

// Whether the C library's exp and log of Real are as precise as Real. Not
// on wasm32: Emscripten's musl implements expl and logl for its 128-bit
// long double as exp and log of double (musl src/math/expl.c and logl.c,
// "broken implementation to make things compile"), so there they are no
// oracle for a long double constant.
template <class Real>
bool library_exp_log_precise() {
    if (std::numeric_limits<Real>::digits <= std::numeric_limits<double>::digits) return true;
    const Real one = 1;
    const Real two = 2;
    const bool exp_wide = std::exp(one) != static_cast<Real>(std::exp(1.0));
    const bool log_wide = std::log(two) != static_cast<Real>(std::log(2.0));
    return exp_wide && log_wide;
}

// The five exp and log values: from the C library's functions where they
// are as precise as Real, else from 40 significant digits (Python's
// decimal at 50 digits: Decimal(1).exp(), Decimal(2).ln(), Decimal(10).ln()),
// written here apart from math.h's own digits.
template <class Real>
struct ExpLogValues final {
    Real e;
    Real log2e;
    Real log10e;
    Real ln2;
    Real ln10;
};

template <class Real>
ExpLogValues<Real> exp_log_values() {
    const Real one = 1;
    const Real two = 2;
    const Real ten = 10;
    if (library_exp_log_precise<Real>()) {
        const ExpLogValues<Real> computed{std::exp(one), one / std::log(two), one / std::log(ten), std::log(two),
                                          std::log(ten)};
        return computed;
    }
    const ExpLogValues<Real> digits{static_cast<Real>(2.718281828459045235360287471352662497757L),
                                    static_cast<Real>(1.442695040888963407359924681001892137427L),
                                    static_cast<Real>(0.4342944819032518276511289189166050822944L),
                                    static_cast<Real>(0.6931471805599453094172321214581765680755L),
                                    static_cast<Real>(2.302585092994045684017991454684364207601L)};
    return digits;
}

template <class Real>
void check_set(Real e, Real log2e, Real log10e, Real ln2, Real ln10, Real pi, Real pi_2, Real pi_4, Real one_pi,
               Real two_pi, Real two_sqrtpi, Real sqrt2, Real sqrt1_2) {
    const Real one = 1;
    const Real two = 2;
    const Real computed_pi = std::acos(-one);
    const ExpLogValues<Real> expected = exp_log_values<Real>();
    CHECK(within_two_ulps(e, expected.e));
    CHECK(within_two_ulps(log2e, expected.log2e));
    CHECK(within_two_ulps(log10e, expected.log10e));
    CHECK(within_two_ulps(ln2, expected.ln2));
    CHECK(within_two_ulps(ln10, expected.ln10));
    CHECK(within_two_ulps(pi, computed_pi));
    CHECK(within_two_ulps(pi_2, computed_pi / two));
    CHECK(within_two_ulps(pi_4, computed_pi / (two * two)));
    CHECK(within_two_ulps(one_pi, one / computed_pi));
    CHECK(within_two_ulps(two_pi, two / computed_pi));
    CHECK(within_two_ulps(two_sqrtpi, two / std::sqrt(computed_pi)));
    CHECK(within_two_ulps(sqrt2, std::sqrt(two)));
    CHECK(within_two_ulps(sqrt1_2, one / std::sqrt(two)));
}

void constants() {
    check_set<double>(M_E, M_LOG2E, M_LOG10E, M_LN2, M_LN10, M_PI, M_PI_2, M_PI_4, M_1_PI, M_2_PI, M_2_SQRTPI,
                      M_SQRT2, M_SQRT1_2);
    check_set<float>(M_Ef, M_LOG2Ef, M_LOG10Ef, M_LN2f, M_LN10f, M_PIf, M_PI_2f, M_PI_4f, M_1_PIf, M_2_PIf,
                     M_2_SQRTPIf, M_SQRT2f, M_SQRT1_2f);
    check_set<long double>(M_El, M_LOG2El, M_LOG10El, M_LN2l, M_LN10l, M_PIl, M_PI_2l, M_PI_4l, M_1_PIl, M_2_PIl,
                           M_2_SQRTPIl, M_SQRT2l, M_SQRT1_2l);
    // The forms are the same constant: each narrower form is the wider one
    // rounded once more.
    CHECK(within_one_ulp(M_PIf, static_cast<float>(M_PI)));
    CHECK(within_one_ulp(M_PI, static_cast<double>(M_PIl)));
    CHECK(MAXFLOAT == FLT_MAX);
}

void functions_still_declared() {
    CHECK(std::sqrt(4.0) == 2.0);
    CHECK(sqrtf(9.0f) == 3.0f);
    CHECK(std::isnan(std::numeric_limits<double>::quiet_NaN()));
    CHECK(!std::isnan(M_PI));
}

} // namespace

int main() {
    constants();
    functions_still_declared();
    return stxlib_tests::finish("math_header");
}
