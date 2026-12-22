#pragma once

// Thrown types on the Microsoft object ABI: a ThrowInfo, whose references
// are offsets from the image that holds it (msvc_abi.hpp has the layouts).

#include "hosted/exceptions/module_mark.hpp"
#include "hosted/exceptions/runtime.hpp"
#include "hosted/windows/msvc_runtime/msvc_abi.hpp"

namespace stxlib::exceptions {

// The image is found from the ThrowInfo's own address, which lies in the
// image that throws.
[[nodiscard]] ThrownType thrown_type_of(const msvc_runtime::ThrowInfo& info) noexcept;
// The thrown type itself, the first of the types a handler may name.
[[nodiscard]] const msvc_runtime::CatchableType& exact_type(const ThrownType& type) noexcept;
[[nodiscard]] void (*destructor_of(const ThrownType& type) noexcept)(void*);

// A captured exception holding a copy of `object`, not in flight.
[[nodiscard]] Shared* capture_copy(const void* object, const msvc_runtime::ThrowInfo& info) noexcept;

} // namespace stxlib::exceptions
