#pragma once

// TrivialRelocation<Value>: the explicit declaration by which a type says
// that relocating one of its values (move-constructing a new value from it,
// then destroying the old one) is the same as copying its bytes to the new
// place and forgetting the old place. Vector uses it to grow, insert and
// erase by memcpy and memmove instead of element by element (std:: weak
// spots audit 2026-12-01, item 2; P1144).
//
// Why a declaration and not detection: the house style (section 7) requires
// explicit participation, and nothing in the language can see that a move
// constructor followed by a destructor amounts to a byte copy. A type opts
// in by specializing TrivialRelocation beside its own definition with
//
//     static constexpr bool declared = true;
//
// or with a constant expression, for a wrapper whose answer depends on what
// it holds (Optional<Value> declares relocates_trivially<Value>). The
// primary template declares nothing (declared is false).
//
// A type may declare it only when all of these hold:
// - no pointer or reference to the value itself is kept anywhere, in the
//   value or outside it (an owner of a heap block qualifies; a node linked
//   to its neighbours by address does not);
// - its move constructor leaves nothing in the source that its destructor
//   then has to undo beyond what the moved bytes now carry;
// - it has no virtual base.
//
// Declared in STXlib: Unique (unique.hpp), Shared and Weak (shared.hpp),
// Optional of a type that relocates trivially (optional.hpp). The owning
// callable (item 1) declares its own beside its definition.
//
// relocates_trivially<Value> is the question Vector asks: trivially
// copyable (memcpy was always sound), or declared.
//
// Unique, Shared and Weak are [[clang::trivial_abi]] (STXlib builds with
// clang only): a by-value parameter of the class is passed in registers
// when it fits, and the called function, not the caller, destroys it (on
// the Itanium C++ ABI; on the Microsoft ABI the attribute does not make
// them trivial for calls, and TrivialRelocation alone stands). Only
// a type that could declare TrivialRelocation may carry the attribute; the
// destruction order it changes is reviewed in docs/TRIVIAL_ABI_REVIEW.md.

#include "stxlib/types.hpp"

namespace stxlib {

template <typename Value>
struct TrivialRelocation {
    static constexpr bool declared = false;
};

template <typename Value>
inline constexpr bool relocates_trivially = __is_trivially_copyable(Value) || TrivialRelocation<Value>::declared;

} // namespace stxlib
