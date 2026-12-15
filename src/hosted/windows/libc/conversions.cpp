// Numeric conversions, integer arithmetic, sorting and random numbers of
// stdlib.h and inttypes.h (C17 7.22, 7.8.2; Learn for the Microsoft names).
//
// strto* and wcsto* are llvm-libc's parsers (src/__support/str_to_integer.h
// and str_to_float.h): correctly rounded, hexadecimal floats, "inf" and
// "nan(...)", errno ERANGE on overflow and underflow. The integer parsers
// take C17's prefixes only: with base 0 or 2, "0b1" converts its 0 and ends
// at the b (C23's binary prefix is not C17's, nor Microsoft's runtime's).
// The _l forms ignore the locale: the C locale is the only one. qsort and qsort_s are llvm-libc's
// introsort (src/stdlib/qsort_util.h).
//
// rand is Microsoft's generator (seed * 214013 + 2531011, bits 16 to 30),
// per thread, seeded 1, so sequences match Microsoft's runtime. rand_s is the
// system's random source (ProcessPrng in bcryptprimitives.dll, which
// Microsoft's rand_s also uses), loaded on first use.

#include "libc_internal.hpp"

#include "src/__support/CPP/type_traits.h"
#include "src/__support/str_to_float.h"
#include "src/__support/str_to_integer.h"
#include "src/stdlib/qsort_util.h"

#include <inttypes.h>
#include <string.h>

// Learn, "ProcessPrng": declared only, for its type; it is looked up at run
// time (load_prng), never linked.
extern "C" BOOL WINAPI ProcessPrng(unsigned char* data, size_t size);

namespace stxlib::windows_libc {

namespace {

namespace internal = LIBC_NAMESPACE::internal;

bool valid_base(const int base) noexcept {
    const bool valid = base == 0 || (base >= 2 && base <= 36);
    return valid;
}

// Where a C23 binary prefix starts (after the space and the sign) when base
// is 0 or 2, else null. llvm-libc's parser takes that prefix; C17 does not.
template <class Unit>
const Unit* binary_prefix(const Unit* const text, const int base) noexcept {
    if (base != 0 && base != 2) return nullptr;
    constexpr size_t unbounded = static_cast<size_t>(-1);
    size_t at = internal::first_non_whitespace(text, unbounded);
    if (internal::get_sign(text + at) != 0) at = at + 1;
    if (!internal::is_binary_start(text + at, unbounded)) return nullptr;
    return text + at;
}

template <class Integer, class Unit>
Integer to_integer(const Unit* const text, Unit** const end, const int base) noexcept {
    if (text == nullptr) invalid_parameter();
    if (!valid_base(base)) {
        if (end != nullptr) *end = const_cast<Unit*>(text);
        set_errno(EINVAL);
        return 0;
    }
    const Unit* const zero = binary_prefix(text, base);
    if (zero != nullptr) {
        // The 0 is the whole subject sequence; the end is the b after it.
        if (end != nullptr) *end = const_cast<Unit*>(zero + 1);
        return 0;
    }
    const LIBC_NAMESPACE::StrToNumResult<Integer> result = internal::strtointeger<Integer>(text, base);
    if (result.error != 0) set_errno(result.error);
    if (end != nullptr) *end = const_cast<Unit*>(text + result.parsed_len);
    return result.value;
}

template <class Real, class Unit>
Real to_real(const Unit* const text, Unit** const end) noexcept {
    if (text == nullptr) invalid_parameter();
    const LIBC_NAMESPACE::StrToNumResult<Real> result = internal::strtofloatingpoint<Real>(text);
    if (result.error != 0) set_errno(result.error);
    if (end != nullptr) *end = const_cast<Unit*>(text + result.parsed_len);
    return result.value;
}

// The atoi family: base 10, no end pointer. C17 7.22.1.2 leaves a value out
// of range undefined; Microsoft's runtime saturates and sets ERANGE, as this
// does.
template <class Integer, class Unit>
Integer to_integer_quietly(const Unit* const text) noexcept {
    const Integer value = to_integer<Integer>(text, static_cast<Unit**>(nullptr), 10);
    return value;
}

// The itoa family (Learn, "_itoa, _itow ..."): radix 2 to 36, lower-case
// digits; a negative value has a sign only in radix 10, otherwise its two's
// complement digits.
template <class Unit, class Value>
size_t integer_text(Unit* const out, const Value value, const int radix) noexcept {
    using Unsigned = LIBC_NAMESPACE::cpp::make_unsigned_t<Value>;
    const bool negative = radix == 10 && value < 0;
    uint64_t magnitude = static_cast<Unsigned>(value);
    if (negative) magnitude = 0 - static_cast<uint64_t>(static_cast<int64_t>(value));
    Unit digits[66];
    size_t count = 0;
    do {
        const unsigned digit = static_cast<unsigned>(magnitude % static_cast<unsigned>(radix));
        digits[count] = static_cast<Unit>(digit < 10 ? '0' + digit : 'a' + digit - 10);
        count = count + 1;
        magnitude = magnitude / static_cast<unsigned>(radix);
    } while (magnitude != 0);
    size_t length = 0;
    if (negative) {
        out[0] = static_cast<Unit>('-');
        length = 1;
    }
    while (count > 0) {
        count = count - 1;
        out[length] = digits[count];
        length = length + 1;
    }
    out[length] = 0;
    return length;
}

template <class Unit, class Value>
Unit* integer_to_text(const Value value, Unit* const buffer, const int radix) noexcept {
    if (buffer == nullptr || radix < 2 || radix > 36) invalid_parameter();
    static_cast<void>(integer_text(buffer, value, radix));
    return buffer;
}

template <class Value>
errno_t integer_to_text_s(const Value value, char* const buffer, const size_t size, const int radix) noexcept {
    if (buffer == nullptr || size == 0) invalid_parameter();
    if (radix < 2 || radix > 36) {
        buffer[0] = '\0';
        invalid_parameter();
    }
    char text[68];
    const size_t length = integer_text(text, value, radix);
    if (length + 1 > size) {
        buffer[0] = '\0';
        invalid_parameter();
    }
    memcpy(buffer, text, length + 1);
    return 0;
}

using Compare = int(__cdecl*)(const void*, const void*);
using CompareWithContext = int(__cdecl*)(void*, const void*, const void*);

class LessThan final {
public:
    explicit LessThan(const Compare compare) noexcept : compare_(compare) {}
    bool operator()(const void* const left, const void* const right) const { return compare_(left, right) < 0; }

private:
    Compare compare_;
};

class LessThanWithContext final {
public:
    LessThanWithContext(const CompareWithContext compare, void* const context) noexcept
        : compare_(compare), context_(context) {}
    bool operator()(const void* const left, const void* const right) const {
        return compare_(context_, left, right) < 0;
    }

private:
    CompareWithContext compare_;
    void* context_;
};

constinit thread_local uint32_t random_state = 1;

using ProcessPrng = decltype(&::ProcessPrng);
constinit INIT_ONCE prng_once = INIT_ONCE_STATIC_INIT;
constinit ProcessPrng process_prng = nullptr;

BOOL CALLBACK load_prng(INIT_ONCE* const once, void* const parameter, void** const context) {
    static_cast<void>(once);
    static_cast<void>(parameter);
    static_cast<void>(context);
    HMODULE const module = LoadLibraryExW(L"bcryptprimitives.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (module != nullptr) {
        const FARPROC found = GetProcAddress(module, "ProcessPrng");
        process_prng = reinterpret_cast<ProcessPrng>(reinterpret_cast<void*>(found));
    }
    return TRUE;
}

}  // namespace

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

long __cdecl strtol(const char* const text, char** const end, const int base) {
    const long value = libc::to_integer<long>(text, end, base);
    return value;
}

long long __cdecl strtoll(const char* const text, char** const end, const int base) {
    const long long value = libc::to_integer<long long>(text, end, base);
    return value;
}

unsigned long __cdecl strtoul(const char* const text, char** const end, const int base) {
    const unsigned long value = libc::to_integer<unsigned long>(text, end, base);
    return value;
}

unsigned long long __cdecl strtoull(const char* const text, char** const end, const int base) {
    const unsigned long long value = libc::to_integer<unsigned long long>(text, end, base);
    return value;
}

long long __cdecl _strtoi64(const char* const text, char** const end, const int base) {
    const long long value = libc::to_integer<long long>(text, end, base);
    return value;
}

unsigned long long __cdecl _strtoui64(const char* const text, char** const end, const int base) {
    const unsigned long long value = libc::to_integer<unsigned long long>(text, end, base);
    return value;
}

intmax_t __cdecl strtoimax(const char* const text, char** const end, const int base) {
    const intmax_t value = libc::to_integer<intmax_t>(text, end, base);
    return value;
}

uintmax_t __cdecl strtoumax(const char* const text, char** const end, const int base) {
    const uintmax_t value = libc::to_integer<uintmax_t>(text, end, base);
    return value;
}

long __cdecl _strtol_l(const char* const text, char** const end, const int base, const _locale_t locale) {
    static_cast<void>(locale);
    const long value = libc::to_integer<long>(text, end, base);
    return value;
}

long long __cdecl _strtoll_l(const char* const text, char** const end, const int base, const _locale_t locale) {
    static_cast<void>(locale);
    const long long value = libc::to_integer<long long>(text, end, base);
    return value;
}

unsigned long __cdecl _strtoul_l(const char* const text, char** const end, const int base, const _locale_t locale) {
    static_cast<void>(locale);
    const unsigned long value = libc::to_integer<unsigned long>(text, end, base);
    return value;
}

unsigned long long __cdecl _strtoull_l(const char* const text, char** const end, const int base,
                                       const _locale_t locale) {
    static_cast<void>(locale);
    const unsigned long long value = libc::to_integer<unsigned long long>(text, end, base);
    return value;
}

double __cdecl strtod(const char* const text, char** const end) {
    const double value = libc::to_real<double>(text, end);
    return value;
}

float __cdecl strtof(const char* const text, char** const end) {
    const float value = libc::to_real<float>(text, end);
    return value;
}

long double __cdecl strtold(const char* const text, char** const end) {
    const long double value = libc::to_real<double>(text, end);
    return value;
}

double __cdecl _strtod_l(const char* const text, char** const end, const _locale_t locale) {
    static_cast<void>(locale);
    const double value = libc::to_real<double>(text, end);
    return value;
}

float __cdecl _strtof_l(const char* const text, char** const end, const _locale_t locale) {
    static_cast<void>(locale);
    const float value = libc::to_real<float>(text, end);
    return value;
}

long double __cdecl _strtold_l(const char* const text, char** const end, const _locale_t locale) {
    static_cast<void>(locale);
    const long double value = libc::to_real<double>(text, end);
    return value;
}

long __cdecl wcstol(const wchar_t* const text, wchar_t** const end, const int base) {
    const long value = libc::to_integer<long>(text, end, base);
    return value;
}

long long __cdecl wcstoll(const wchar_t* const text, wchar_t** const end, const int base) {
    const long long value = libc::to_integer<long long>(text, end, base);
    return value;
}

unsigned long __cdecl wcstoul(const wchar_t* const text, wchar_t** const end, const int base) {
    const unsigned long value = libc::to_integer<unsigned long>(text, end, base);
    return value;
}

unsigned long long __cdecl wcstoull(const wchar_t* const text, wchar_t** const end, const int base) {
    const unsigned long long value = libc::to_integer<unsigned long long>(text, end, base);
    return value;
}

intmax_t __cdecl wcstoimax(const wchar_t* const text, wchar_t** const end, const int base) {
    const intmax_t value = libc::to_integer<intmax_t>(text, end, base);
    return value;
}

uintmax_t __cdecl wcstoumax(const wchar_t* const text, wchar_t** const end, const int base) {
    const uintmax_t value = libc::to_integer<uintmax_t>(text, end, base);
    return value;
}

double __cdecl wcstod(const wchar_t* const text, wchar_t** const end) {
    const double value = libc::to_real<double>(text, end);
    return value;
}

float __cdecl wcstof(const wchar_t* const text, wchar_t** const end) {
    const float value = libc::to_real<float>(text, end);
    return value;
}

long double __cdecl wcstold(const wchar_t* const text, wchar_t** const end) {
    const long double value = libc::to_real<double>(text, end);
    return value;
}

int __cdecl atoi(const char* const text) {
    const int value = libc::to_integer_quietly<int>(text);
    return value;
}

long __cdecl atol(const char* const text) {
    const long value = libc::to_integer_quietly<long>(text);
    return value;
}

long long __cdecl atoll(const char* const text) {
    const long long value = libc::to_integer_quietly<long long>(text);
    return value;
}

double __cdecl atof(const char* const text) {
    const double value = libc::to_real<double>(text, static_cast<char**>(nullptr));
    return value;
}

int __cdecl _wtoi(const wchar_t* const text) {
    const int value = libc::to_integer_quietly<int>(text);
    return value;
}

long __cdecl _wtol(const wchar_t* const text) {
    const long value = libc::to_integer_quietly<long>(text);
    return value;
}

long long __cdecl _wtoll(const wchar_t* const text) {
    const long long value = libc::to_integer_quietly<long long>(text);
    return value;
}

long long __cdecl _wtoi64(const wchar_t* const text) {
    const long long value = libc::to_integer_quietly<long long>(text);
    return value;
}

double __cdecl _wtof(const wchar_t* const text) {
    const double value = libc::to_real<double>(text, static_cast<wchar_t**>(nullptr));
    return value;
}

char* __cdecl _itoa(const int value, char* const buffer, const int radix) {
    char* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

char* __cdecl _ltoa(const long value, char* const buffer, const int radix) {
    char* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

char* __cdecl _ultoa(const unsigned long value, char* const buffer, const int radix) {
    char* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

char* __cdecl _i64toa(const long long value, char* const buffer, const int radix) {
    char* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

char* __cdecl _ui64toa(const unsigned long long value, char* const buffer, const int radix) {
    char* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

wchar_t* __cdecl _itow(const int value, wchar_t* const buffer, const int radix) {
    wchar_t* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

wchar_t* __cdecl _ltow(const long value, wchar_t* const buffer, const int radix) {
    wchar_t* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

wchar_t* __cdecl _ultow(const unsigned long value, wchar_t* const buffer, const int radix) {
    wchar_t* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

wchar_t* __cdecl _i64tow(const long long value, wchar_t* const buffer, const int radix) {
    wchar_t* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

wchar_t* __cdecl _ui64tow(const unsigned long long value, wchar_t* const buffer, const int radix) {
    wchar_t* const result = libc::integer_to_text(value, buffer, radix);
    return result;
}

errno_t __cdecl _itoa_s(const int value, char* const buffer, const size_t size, const int radix) {
    const errno_t status = libc::integer_to_text_s(value, buffer, size, radix);
    return status;
}

errno_t __cdecl _ltoa_s(const long value, char* const buffer, const size_t size, const int radix) {
    const errno_t status = libc::integer_to_text_s(value, buffer, size, radix);
    return status;
}

errno_t __cdecl _ultoa_s(const unsigned long value, char* const buffer, const size_t size, const int radix) {
    const errno_t status = libc::integer_to_text_s(value, buffer, size, radix);
    return status;
}

errno_t __cdecl _i64toa_s(const long long value, char* const buffer, const size_t size, const int radix) {
    const errno_t status = libc::integer_to_text_s(value, buffer, size, radix);
    return status;
}

errno_t __cdecl _ui64toa_s(const unsigned long long value, char* const buffer, const size_t size, const int radix) {
    const errno_t status = libc::integer_to_text_s(value, buffer, size, radix);
    return status;
}

int __cdecl abs(const int value) {
    const int result = value < 0 ? -value : value;
    return result;
}

long __cdecl labs(const long value) {
    const long result = value < 0 ? -value : value;
    return result;
}

long long __cdecl llabs(const long long value) {
    const long long result = value < 0 ? -value : value;
    return result;
}

long long __cdecl _abs64(const long long value) {
    const long long result = value < 0 ? -value : value;
    return result;
}

intmax_t __cdecl imaxabs(const intmax_t value) {
    const intmax_t result = value < 0 ? -value : value;
    return result;
}

div_t __cdecl div(const int numerator, const int denominator) {
    const div_t result{numerator / denominator, numerator % denominator};
    return result;
}

ldiv_t __cdecl ldiv(const long numerator, const long denominator) {
    const ldiv_t result{numerator / denominator, numerator % denominator};
    return result;
}

lldiv_t __cdecl lldiv(const long long numerator, const long long denominator) {
    const lldiv_t result{numerator / denominator, numerator % denominator};
    return result;
}

imaxdiv_t __cdecl imaxdiv(const intmax_t numerator, const intmax_t denominator) {
    const imaxdiv_t result{numerator / denominator, numerator % denominator};
    return result;
}

void __cdecl qsort(void* const base, const size_t count, const size_t size, const libc::Compare compare) {
    if (count != 0 && (base == nullptr || size == 0 || compare == nullptr)) libc::invalid_parameter();
    libc::internal::unstable_sort_dispatch(base, count, size, libc::LessThan(compare));
}

void __cdecl qsort_s(void* const base, const rsize_t count, const rsize_t size, const libc::CompareWithContext compare,
                     void* const context) {
    if (count != 0 && (base == nullptr || size == 0 || compare == nullptr)) libc::invalid_parameter();
    libc::internal::unstable_sort_dispatch(base, count, size, libc::LessThanWithContext(compare, context));
}

void* __cdecl bsearch(const void* const key, const void* const base, const size_t count, const size_t size,
                      const libc::Compare compare) {
    if (count != 0 && (base == nullptr || compare == nullptr)) libc::invalid_parameter();
    size_t low = 0;
    size_t high = count;
    while (low < high) {
        const size_t middle = low + (high - low) / 2;
        const void* const element = static_cast<const char*>(base) + middle * size;
        const int order = compare(key, element);
        if (order == 0) return const_cast<void*>(element);
        if (order < 0) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return nullptr;
}

void* __cdecl bsearch_s(const void* const key, const void* const base, const rsize_t count, const rsize_t size,
                        const libc::CompareWithContext compare, void* const context) {
    if (count != 0 && (base == nullptr || compare == nullptr)) libc::invalid_parameter();
    size_t low = 0;
    size_t high = count;
    while (low < high) {
        const size_t middle = low + (high - low) / 2;
        const void* const element = static_cast<const char*>(base) + middle * size;
        const int order = compare(context, key, element);
        if (order == 0) return const_cast<void*>(element);
        if (order < 0) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return nullptr;
}

int __cdecl rand(void) {
    libc::random_state = libc::random_state * 214013u + 2531011u;
    const int value = static_cast<int>((libc::random_state >> 16) & 0x7FFFu);
    return value;
}

void __cdecl srand(const unsigned seed) {
    libc::random_state = seed;
}

errno_t __cdecl rand_s(unsigned* const value) {
    if (value == nullptr) libc::invalid_parameter();
    static_cast<void>(InitOnceExecuteOnce(&libc::prng_once, &libc::load_prng, nullptr, nullptr));
    *value = 0;
    if (libc::process_prng == nullptr ||
        libc::process_prng(reinterpret_cast<unsigned char*>(value), sizeof(*value)) == FALSE) {
        libc::set_errno(ENOMEM);
        return ENOMEM;
    }
    return 0;
}

}  // extern "C"
