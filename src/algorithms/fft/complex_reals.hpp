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
// magnitude calls and DIF's native-order buffer). It does not cast a
// pointer to reals into a pointer to records, which would assume an object
// of both types in the same bytes (STXC C3; the S3 representation smell).
// It makes the records: the region's bytes become `count` Complex64 or
// Complex32 objects, an array, and the kernels then use those objects (by
// member, or through the lane helpers from reals_of). Complex64 and
// Complex32 are implicit-lifetime types (trivially copyable aggregates), so
// std::start_lifetime_as_array makes them where the library has it, and
// otherwise std::memmove of the region onto itself, which implicitly
// creates the objects the program needs there and returns a pointer to the
// created array ([cstring.syn]; [intro.object], implicit object creation).
// Either keeps the bytes. The region is scratch the kernels write before
// they read, and a memmove whose source and destination are one pointer is
// removed by the compiler, so neither adds work: the generated code is
// unchanged.

#include "stxlib/fft.hpp"

#include "stxlib/types.hpp"

#include <cstddef>
#include <cstring>
#include <memory>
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

// A spectrum of `count` values kept in a buffer of at least 2 count reals
// (any real's address is aligned for the record, by the asserts above): the
// records made in it, as above. The reals there end; the caller reads the
// region only through the result until it writes reals there again.
template <typename Record, typename Real>
[[nodiscard]] inline Record* records_in_reals(Real* const reals, const usize count) noexcept {
    // An implicit-lifetime type: an aggregate with a trivial destructor.
    static_assert(std::is_aggregate_v<Record> && std::is_trivially_destructible_v<Record>);
    static_assert(sizeof(Record) == 2 * sizeof(Real) && alignof(Record) == alignof(Real));
#if defined(__cpp_lib_start_lifetime_as) && __cpp_lib_start_lifetime_as >= 202207L
    Record* const records = std::start_lifetime_as_array<Record>(static_cast<void*>(reals), count);
    return records;
#else
    void* const made = std::memmove(static_cast<void*>(reals), static_cast<const void*>(reals), count * sizeof(Record));
    Record* const records = static_cast<Record*>(made);
    return records;
#endif
}

[[nodiscard]] inline Complex64* complex_in_reals(double* const reals, const usize count) noexcept {
    Complex64* const values = records_in_reals<Complex64>(reals, count);
    return values;
}
[[nodiscard]] inline Complex32* complex_in_reals(float* const reals, const usize count) noexcept {
    Complex32* const values = records_in_reals<Complex32>(reals, count);
    return values;
}

} // namespace stxlib::fft::detail
