#pragma once

// Complex64 and Complex32 as the kernels see them (STXC C3).
//
// They are not std::complex: they are STXlib's own records (fft.hpp), a
// real part then an imaginary part with no padding. Scalar code reads and
// writes them by member (`c[k].re`, `c[k].im`). The kernels that stream a
// spectrum as interleaved reals (the PSFT, the generated straight-line
// kernels, DIF's and DIT's vector stores) take the address of the first
// value's real part from reals_of, the one place that says the layout makes
// that stream valid, and load and store it only through the lane helpers
// (lanes.inc, walk_lanes.inc). There is no pointer cast between the two
// record types and their reals anywhere else in the FFT.
//
// complex_in_reals is the opposite direction, for one use: plan.cpp keeps
// DIF's and DIT's spectrum inside the caller's workspace of reals (the
// magnitude calls and DIF's native-order buffer). It is the FFT's only
// representation cast; when the cast helpers land (STXC B1, storage_as) it
// becomes one of their calls.

#include "stxlib/fft.hpp"

#include <cstddef>
#include <new>
#include <type_traits>

namespace stxlib::fft::detail {

static_assert(std::is_standard_layout_v<Complex64> && std::is_trivially_copyable_v<Complex64>);
static_assert(offsetof(Complex64, re) == 0 && offsetof(Complex64, im) == sizeof(double));
static_assert(sizeof(Complex64) == 2 * sizeof(double) && alignof(Complex64) == alignof(double));
static_assert(std::is_standard_layout_v<Complex32> && std::is_trivially_copyable_v<Complex32>);
static_assert(offsetof(Complex32, re) == 0 && offsetof(Complex32, im) == sizeof(float));
static_assert(sizeof(Complex32) == 2 * sizeof(float) && alignof(Complex32) == alignof(float));

// The interleaved reals of a spectrum: values[k].re is reals[2k] and
// values[k].im is reals[2k + 1].
[[nodiscard]] inline double* reals_of(Complex64* const values) noexcept { return &(*values).re; }
[[nodiscard]] inline const double* reals_of(const Complex64* const values) noexcept { return &(*values).re; }
[[nodiscard]] inline float* reals_of(Complex32* const values) noexcept { return &(*values).re; }
[[nodiscard]] inline const float* reals_of(const Complex32* const values) noexcept { return &(*values).re; }

// A spectrum kept in a buffer of reals (2 reals per value; any real's
// address is aligned for the record, by the asserts above).
[[nodiscard]] inline Complex64* complex_in_reals(double* const reals) noexcept {
    return std::launder(reinterpret_cast<Complex64*>(reals));
}
[[nodiscard]] inline Complex32* complex_in_reals(float* const reals) noexcept {
    return std::launder(reinterpret_cast<Complex32*>(reals));
}

} // namespace stxlib::fft::detail
