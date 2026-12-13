#pragma once

// A function pointer that calls an STXlib function object. STXlib's public
// functions are function objects (include/stxlib/prefer.hpp), so a table of
// function pointers takes the address of one of these instead:
// &call_double<stxlib::math::exp_t, stxlib::math::exp> calls the double
// overload of stxlib::math::exp. The argument's type selects the overload,
// as the pointer's type did through static_cast before.

namespace stxlib_tests {

template <typename Object, const Object& function>
[[nodiscard]] double call_double(const double x) noexcept {
    const double result = function(x);
    return result;
}

template <typename Object, const Object& function>
[[nodiscard]] float call_float(const float x) noexcept {
    const float result = function(x);
    return result;
}

template <typename Object, const Object& function>
[[nodiscard]] double call_double_pair(const double x, const double y) noexcept {
    const double result = function(x, y);
    return result;
}

template <typename Object, const Object& function>
[[nodiscard]] float call_float_pair(const float x, const float y) noexcept {
    const float result = function(x, y);
    return result;
}

} // namespace stxlib_tests
