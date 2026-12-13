// The public math functions (stxlib/math.hpp): STXlib's subnormal rule
// around the unflushed functions of dispatch.cpp. Owner decision 2026-11-13
// (notes decisions/2026-11-13-locals-float-mutability.md, "Subnormals"):
// STXlib's numeric code neither accepts nor produces subnormal values. Each
// function here reads every subnormal argument as zero of its sign, calls
// the unflushed function (the kernel the SIMD level selects, stx_auxlib
// b6e330a's bits), and returns a subnormal result as zero of its sign.
//
// The flush is done here, in software, on the bits: the floating-point
// environment's flush-to-zero and denormals-are-zero modes are never set or
// read, since changing the environment is a leak (the same decision,
// "Floating point is allowed and well bounded"). Zero, normal, infinite and
// NaN values pass through unchanged, NaN payloads included. New in STXlib
// batch 3c8; not from stx_auxlib.

#include "stxlib/math.hpp"

#define STXLIB_MATH_DECLARE_VARIANT unflushed
#include "variant_functions.hpp"
#undef STXLIB_MATH_DECLARE_VARIANT

#include "core/subnormal.hpp"

namespace stxlib::math {

namespace {

double flush(const double value) noexcept {
    return ::stxlib::detail::flush_subnormal(value);
}

float flush(const float value) noexcept {
    return ::stxlib::detail::flush_subnormal(value);
}

} // namespace

void sincos_t::operator()(const float angle, float& s, float& c) const noexcept {
    float kernel_s = 0.0f;
    float kernel_c = 0.0f;
    unflushed::sincos(flush(angle), kernel_s, kernel_c);
    s = flush(kernel_s);
    c = flush(kernel_c);
}

void sincos_t::operator()(const double x, double& s, double& c) const noexcept {
    double kernel_s = 0.0;
    double kernel_c = 0.0;
    unflushed::sincos(flush(x), kernel_s, kernel_c);
    s = flush(kernel_s);
    c = flush(kernel_c);
}

// sin and cos as single functions (roadmap R1): fronts over sincos above,
// so their bits and contracts are sincos'.
float sin_t::operator()(const float angle) const noexcept {
    float s = 0.0f;
    float c = 0.0f;
    sincos(angle, s, c);
    return s;
}

float cos_t::operator()(const float angle) const noexcept {
    float s = 0.0f;
    float c = 0.0f;
    sincos(angle, s, c);
    return c;
}

double sin_t::operator()(const double x) const noexcept {
    double s = 0.0;
    double c = 0.0;
    sincos(x, s, c);
    return s;
}

double cos_t::operator()(const double x) const noexcept {
    double s = 0.0;
    double c = 0.0;
    sincos(x, s, c);
    return c;
}

float exp_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::exp(flush(x)));
    return result;
}

double exp_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::exp(flush(x)));
    return result;
}

double log_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::log(flush(x)));
    return result;
}

float log_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::log(flush(x)));
    return result;
}

double log2_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::log2(flush(x)));
    return result;
}

float log2_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::log2(flush(x)));
    return result;
}

double log10_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::log10(flush(x)));
    return result;
}

float log10_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::log10(flush(x)));
    return result;
}

double pow_t::operator()(const double x, const double y) const noexcept {
    const double result = flush(unflushed::pow(flush(x), flush(y)));
    return result;
}

float pow_t::operator()(const float x, const float y) const noexcept {
    const float result = flush(unflushed::pow(flush(x), flush(y)));
    return result;
}

double hypot_t::operator()(const double x, const double y) const noexcept {
    const double result = flush(unflushed::hypot(flush(x), flush(y)));
    return result;
}

float hypot_t::operator()(const float x, const float y) const noexcept {
    const float result = flush(unflushed::hypot(flush(x), flush(y)));
    return result;
}

double atan_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::atan(flush(x)));
    return result;
}

float atan_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::atan(flush(x)));
    return result;
}

double atan2_t::operator()(const double y, const double x) const noexcept {
    const double result = flush(unflushed::atan2(flush(y), flush(x)));
    return result;
}

float atan2_t::operator()(const float y, const float x) const noexcept {
    const float result = flush(unflushed::atan2(flush(y), flush(x)));
    return result;
}

double asin_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::asin(flush(x)));
    return result;
}

float asin_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::asin(flush(x)));
    return result;
}

double acos_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::acos(flush(x)));
    return result;
}

float acos_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::acos(flush(x)));
    return result;
}

double tan_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::tan(flush(x)));
    return result;
}

float tan_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::tan(flush(x)));
    return result;
}

double cbrt_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::cbrt(flush(x)));
    return result;
}

float cbrt_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::cbrt(flush(x)));
    return result;
}

double sinh_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::sinh(flush(x)));
    return result;
}

float sinh_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::sinh(flush(x)));
    return result;
}

double cosh_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::cosh(flush(x)));
    return result;
}

float cosh_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::cosh(flush(x)));
    return result;
}

double tanh_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::tanh(flush(x)));
    return result;
}

float tanh_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::tanh(flush(x)));
    return result;
}

double asinh_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::asinh(flush(x)));
    return result;
}

float asinh_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::asinh(flush(x)));
    return result;
}

double acosh_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::acosh(flush(x)));
    return result;
}

float acosh_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::acosh(flush(x)));
    return result;
}

double atanh_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::atanh(flush(x)));
    return result;
}

float atanh_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::atanh(flush(x)));
    return result;
}

double exp2_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::exp2(flush(x)));
    return result;
}

float exp2_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::exp2(flush(x)));
    return result;
}

double expm1_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::expm1(flush(x)));
    return result;
}

float expm1_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::expm1(flush(x)));
    return result;
}

double log1p_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::log1p(flush(x)));
    return result;
}

float log1p_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::log1p(flush(x)));
    return result;
}

void sincospi_t::operator()(const float x, float& s, float& c) const noexcept {
    float kernel_s = 0.0f;
    float kernel_c = 0.0f;
    unflushed::sincospi(flush(x), kernel_s, kernel_c);
    s = flush(kernel_s);
    c = flush(kernel_c);
}

void sincospi_t::operator()(const double x, double& s, double& c) const noexcept {
    double kernel_s = 0.0;
    double kernel_c = 0.0;
    unflushed::sincospi(flush(x), kernel_s, kernel_c);
    s = flush(kernel_s);
    c = flush(kernel_c);
}

double sinpi_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::sinpi(flush(x)));
    return result;
}

float sinpi_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::sinpi(flush(x)));
    return result;
}

double cospi_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::cospi(flush(x)));
    return result;
}

float cospi_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::cospi(flush(x)));
    return result;
}

double sincpi_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::sincpi(flush(x)));
    return result;
}

float sincpi_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::sincpi(flush(x)));
    return result;
}

double cosm1_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::cosm1(flush(x)));
    return result;
}

float cosm1_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::cosm1(flush(x)));
    return result;
}

double cosm1pi_t::operator()(const double x) const noexcept {
    const double result = flush(unflushed::cosm1pi(flush(x)));
    return result;
}

float cosm1pi_t::operator()(const float x) const noexcept {
    const float result = flush(unflushed::cosm1pi(flush(x)));
    return result;
}

// sincosd writes every zero as +0 (math.hpp): the flush can make a tiny
// sine -0, and adding +0 changes -0 alone.
void sincosd_t::operator()(const double x, double& s, double& c) const noexcept {
    double kernel_s = 0.0;
    double kernel_c = 0.0;
    unflushed::sincosd(flush(x), kernel_s, kernel_c);
    s = flush(kernel_s) + 0.0;
    c = flush(kernel_c) + 0.0;
}

void sincosd_t::operator()(const float x, float& s, float& c) const noexcept {
    float kernel_s = 0.0f;
    float kernel_c = 0.0f;
    unflushed::sincosd(flush(x), kernel_s, kernel_c);
    s = flush(kernel_s) + 0.0f;
    c = flush(kernel_c) + 0.0f;
}

} // namespace stxlib::math
