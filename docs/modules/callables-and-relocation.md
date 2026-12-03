# Callbacks, UniqueCallback and trivial relocation

Headers: `include/stxlib/unique_callback.hpp`, `include/stxlib/callback.hpp`,
`include/stxlib/trivial_relocation.hpp`, `include/stxlib/fallible_copy.hpp`.
Namespace: `stxlib`. Tests: `tests/unique_callback_tests.cpp`,
`tests/trivial_relocation_tests.cpp`.

Two kinds of callback, and two explicit declarations a type can make about
how it may be moved or copied.

## Callbacks

| Type | Owns its target | Use |
|---|---|---|
| `CallbackTarget<Return(Arguments...)>` | no: a function pointer and a borrowed context | a delegate where a function and a context pointer suffice; never allocates |
| `UniqueCallback<Signature>` | yes, move-only | an owning callable, when state must be retained |

A `CallbackTarget` has no call operator: it is invoked only through the
callback gate (`invoke_callback`, `gate.hpp`), which catches an exception
from the target. Whoever binds it keeps the context alive until the target
can no longer be invoked.

`UniqueCallback` replaces `std::function`, whose call operator is const
while it calls its target as non-const, which must be copyable, and which
libc++ sends to the heap for a 24-byte target.

### Signatures

The signature carries `const` and `noexcept`:

- `UniqueCallback<Return(Arguments...)>` calls a mutable target;
- `... const` accepts only a target callable as const, from a const
  callback;
- `... noexcept` accepts only a target whose call is noexcept, and its own
  call operator is then noexcept.

A target that does not meet its signature is refused at compile time.

### Making one

Targets are named (no lambdas): a named functor, a function pointer, a
function with a context the callback owns, or a borrowed `CallbackTarget`.

- `make(target)`: inline when it fits, otherwise in a block of its own;
  returns `OperationResult`, and a refused allocation is `out_of_memory`
  with nothing constructed and the argument as it was.
- `make_inline(target)`: only targets that fit (`stores_inline<Target>`);
  never allocates.
- `bind(function, context)`: a function called with a context the callback
  owns (make the context a pointer to borrow it instead).
- `from_target(target)`: a `CallbackTarget`, still borrowed; never
  allocates.

### Guarantees

- **Storage.** A target is stored inline when it fits the 32-byte buffer
  (`unique_callback_buffer_size`, alignment 8) and relocates trivially.
  A callback is the buffer and two function pointers: 48 bytes on a 64-bit
  host.
- **Ownership.** Moving transfers the target and leaves the source empty;
  copying is deleted.
- **Empty calls.** Calling an empty callback is a failed requirement: the
  process ends with a report, never undefined behaviour.
- **Relocation.** Every `UniqueCallback` relocates trivially, whatever its
  target, so a `Vector` of callbacks grows by `memcpy`.

## Trivial relocation

`TrivialRelocation<Value>` is the explicit declaration that relocating a
value (move-constructing a new one from it, then destroying the old one) is
the same as copying its bytes and forgetting the old place. `Vector` uses
it to grow, insert and erase with `memcpy` and `memmove` instead of element
by element. `relocates_trivially<Value>` is true for trivially copyable
types and for types that declare it.

A type opts in beside its own definition:

```cpp
template <>
struct stxlib::TrivialRelocation<Canvas> {
    static constexpr bool declared = true;
};
```

It may declare it only when no pointer or reference to the value itself is
kept anywhere, its move constructor leaves nothing in the source that its
destructor must undo, and it has no virtual base. STXlib declares it for
`Unique`, `Shared`, `Weak`, `Optional` of a trivially relocatable type, and
`UniqueCallback`. `Unique`, `Shared` and `Weak` are also
`[[clang::trivial_abi]]`; the destruction order that changes is reviewed in
[the trivial_abi review](../TRIVIAL_ABI_REVIEW.md).

Detection is not used, because nothing in the language can see that a move
followed by a destruction amounts to a byte copy, and the house style asks
for explicit participation.

## Fallible copy

`FallibleCopy<Value>` is the explicit declaration of how to copy a value
with the failure reported instead of fatal: a type declares `declared =
true` and a static `copy(const Value&)` returning `OperationResult<Value>`.
`Optional::clone()` uses it. `Utf8String` and `Vector` declare theirs
through their named `copy()`. A type that has not opted in is copied by its
ordinary copy constructor; for the owned vocabulary that copy fails fast on
exhaustion, so only a declared copy reports it.

## Limits

- A `UniqueCallback` target that holds owners which are not trivially
  copyable (`shared_ptr`, `weak_ptr`) is stored inline only when its type
  declares `TrivialRelocation`; otherwise it goes to the heap.
- `from_target` is not available for a noexcept signature.
- A target may destroy the callback that called it only if it touches
  nothing of itself afterwards.
