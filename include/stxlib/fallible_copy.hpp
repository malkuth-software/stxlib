#pragma once

// FallibleCopy<Value>: the explicit declaration by which a type says how to
// copy one of its values with the failure reported instead of fatal (owner,
// 2026-11-27: "I would rather add a .clone() operation"). Optional::clone()
// uses it; anything else that copies a held value on request may too.
//
// Why a declaration and not a member: the house style (section 7) requires
// explicit participation in a protocol, so a coincidentally named member
// (copy(), clone()) must not choose how a value is copied. A type opts in by
// specializing FallibleCopy with
//
//     static constexpr bool declared = true;
//     [[nodiscard]] static OperationResult<Value> copy(const Value& source) noexcept;
//
// The primary template declares nothing (declared is false). A value whose
// type has not opted in is copied by its ordinary copy constructor, which
// must then be nothrow; for the owned vocabulary that ordinary copy fails
// fast on exhaustion (decision 2026-11-16-vocabulary-copy), so only a
// declared copy reports it.
//
// Declared here: none. Utf8String (text.hpp) and Vector (vector.hpp) declare
// theirs beside their types, through their named copy().
//
// Early exits: copy() is the declaring type's code; callers treat it as
// form 1 (nothing of theirs is half-built across the call).

#include "stxlib/result.hpp"

namespace stxlib {

template <typename Value>
struct FallibleCopy {
    static constexpr bool declared = false;
};

} // namespace stxlib
