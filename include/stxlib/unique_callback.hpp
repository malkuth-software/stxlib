#pragma once

// UniqueCallback<Signature>: the unique owner of one callback target, the
// owning, move-only callable of house style section 5 ("use an owning
// callable when state must be retained"). CallbackTarget (callback.hpp)
// stays the non-owning form: a function and a borrowed context.
//
// Why STXlib has its own (projects roadmap STD_INHOUSE_PLAN_2026-12-01,
// item 1; evidence STD_WEAK_SPOTS_AUDIT_2026-12-01): std::function's call
// operator is const but calls its target as non-const (N4348), it is
// copyable, so every target must be, and libc++'s small buffer copies on
// move and sends a 24-byte target to the heap (the divergence audit, item
// 7). Our pinned libc++ ships no move_only_function.
//
// Signatures. The signature carries const and noexcept:
//   UniqueCallback<Return(Arguments...)>                 calls a mutable target;
//   UniqueCallback<Return(Arguments...) const>           only a target callable
//                                                        as const, from a const
//                                                        callback;
//   UniqueCallback<Return(Arguments...) noexcept>        only a target whose
//   UniqueCallback<Return(Arguments...) const noexcept>  call is noexcept; the
//                                                        call operator is then
//                                                        noexcept too.
// A target that does not meet its signature is refused at compile time.
//
// Targets are named (house style section 9: no lambdas): a named functor,
// a function pointer, a function with a context this callback owns
// (bind), or a CallbackTarget (from_target, borrowed as before).
//
// Ownership. Made only by make, make_inline, bind and from_target. Moving
// transfers the target and leaves the source empty; copying is deleted.
// Calling an empty callback is a failed requirement (require.hpp): the
// process ends with "UniqueCallback: call of an empty callback", never
// undefined behaviour.
//
// Storage. A target is stored inline when it fits the buffer
// (unique_callback_buffer_size bytes, alignment unique_callback_buffer_
// alignment) and relocates trivially; any other target lives in a block of
// its own on STXlib's allocator, and the buffer holds the block's address.
// make reports a refused allocation as out_of_memory, constructing nothing
// and leaving its argument as it was (Unique's rule, D8 = a).
//
// The buffer's size comes from a census of the functors gui_forms binds at
// its std::function sites (2026-12-01, about 150 binding sites of 96
// functor types, sizes on LP64 libc++): 62 bind 8 bytes or less, 49 bind 16,
// 14 bind 24, 10 bind 32 and 9 bind 48 (a relay that holds a std::function).
// 32 bytes holds 94 per cent of them, four pointers, or two shared owners
// (a shared_ptr and a weak_ptr). A callback is then 32 bytes of buffer and
// two function pointers: 48 bytes on a 64-bit host.
//
// Relocation. Only trivially relocatable targets are stored inline, and a
// block's address relocates trivially, so a UniqueCallback relocates
// trivially whatever its target: a move is a copy of its bytes, and a
// Vector of callbacks grows by memcpy (TrivialRelocation, declared below).
// A functor holding owners that are not trivially copyable (shared_ptr,
// weak_ptr) is stored inline only when its type declares TrivialRelocation
// itself; otherwise it goes to the heap.
//
// Layout (defined here, the same on every host apart from the width of a
// function pointer): the buffer, the invoke function, then the destroy
// function. Empty: invoke and destroy null. destroy is null for an inline
// target that is trivially destructible.
//
// Early exits (AGENTS.md; owner, 2026-11-15): the target's constructor,
// destructor and call are the consumer's code. Form 1 at every call: make
// constructs into storage no callback owns yet; reset and assignment clear
// this callback's fields, and assignment takes the source into them, before
// the old target's destructor runs, so no callback refers to it during it;
// a call leaves the callback whole (it changes nothing of the callback's
// own fields), and the target may destroy or reassign the callback that
// called it only if it touches nothing of itself afterwards (as with any
// object that destroys itself).

#include "stxlib/callback.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/detail/construct.hpp"
#include "stxlib/detail/vocabulary_allocation.hpp"
#include "stxlib/error.hpp"
#include "stxlib/require.hpp"
#include "stxlib/result.hpp"
#include "stxlib/trivial_relocation.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

inline constexpr usize unique_callback_buffer_size = 32;
inline constexpr usize unique_callback_buffer_alignment = 8;

namespace detail {

// Trivially copyable, or declared by the target's type
// (trivial_relocation.hpp).
template <typename Target>
inline constexpr bool unique_callback_relocates_trivially = relocates_trivially<Target>;

// The buffer: an inline target's bytes, or the address of its block.
union UniqueCallbackStorage {
    alignas(unique_callback_buffer_alignment) u8 bytes[unique_callback_buffer_size];
    void* block;
};

template <bool Condition, typename WhenTrue, typename WhenFalse>
struct UniqueCallbackSelect final {
    using Type = WhenTrue;
};
template <typename WhenTrue, typename WhenFalse>
struct UniqueCallbackSelect<false, WhenTrue, WhenFalse> final {
    using Type = WhenFalse;
};

template <typename Type>
struct UniqueCallbackIsConst final {
    static constexpr bool value = false;
};
template <typename Type>
struct UniqueCallbackIsConst<const Type> final {
    static constexpr bool value = true;
};

template <typename Type>
struct UniqueCallbackIsReference final {
    static constexpr bool value = false;
};
template <typename Type>
struct UniqueCallbackIsReference<Type&> final {
    static constexpr bool value = true;
};

// Never defined: names a value of Type in unevaluated operands only.
template <typename Type>
Type&& unique_callback_declared() noexcept;

// How a target is reached: const for a const signature.
template <typename Target, bool Const>
using UniqueCallbackTargetReference = typename UniqueCallbackSelect<Const, const Target&, Target&>::Type;

// What calling the target returns.
template <typename Target, bool Const, typename... Arguments>
struct UniqueCallbackCallResult final {
    using Type = decltype(unique_callback_declared<UniqueCallbackTargetReference<Target, Const>>()(
        unique_callback_declared<Arguments>()...));
};

template <typename Target, bool Const, typename... Arguments>
concept UniqueCallbackCallable = requires(UniqueCallbackTargetReference<Target, Const> target,
                                          Arguments&&... arguments) {
    target(static_cast<Arguments&&>(arguments)...);
};

template <typename Target, bool Const, typename... Arguments>
concept UniqueCallbackNoexceptCallable = requires(UniqueCallbackTargetReference<Target, Const> target,
                                                  Arguments&&... arguments) {
    { target(static_cast<Arguments&&>(arguments)...) } noexcept;
};

template <typename Target, typename Return, bool Const, typename... Arguments>
inline constexpr bool unique_callback_returns =
    __is_same(Return, void) ||
    __is_convertible(typename UniqueCallbackCallResult<Target, Const, Arguments...>::Type, Return);

template <typename Target, typename Return, bool Const, bool Noexcept, typename... Arguments>
concept UniqueCallbackAcceptable =
    !UniqueCallbackIsReference<Target>::value && !UniqueCallbackIsConst<Target>::value &&
    UniqueCallbackCallable<Target, Const, Arguments...> &&
    (!Noexcept || UniqueCallbackNoexceptCallable<Target, Const, Arguments...>) &&
    unique_callback_returns<Target, Return, Const, Arguments...> && __is_nothrow_constructible(Target, Target&&) &&
    nothrow_destructible<Target>;

template <typename Target, typename Return, bool Const, bool Noexcept, typename... Arguments>
inline constexpr bool unique_callback_accepts = UniqueCallbackAcceptable<Target, Return, Const, Noexcept, Arguments...>;

template <typename Target>
inline constexpr bool unique_callback_inline =
    sizeof(Target) <= unique_callback_buffer_size && alignof(Target) <= unique_callback_buffer_alignment &&
    unique_callback_relocates_trivially<Target>;

// The target in the storage, by where it lives. A borrow of the storage:
// refused for a temporary (house style, section 1).
template <typename Target>
Target& unique_callback_inline_target(UniqueCallbackStorage& storage) noexcept {
    Target* const target = storage_as<Target, unique_callback_buffer_alignment>(storage.bytes);
    return *target;
}
template <typename Target>
const Target& unique_callback_inline_target(const UniqueCallbackStorage& storage) noexcept {
    const Target* const target = storage_as<const Target, unique_callback_buffer_alignment>(storage.bytes);
    return *target;
}
template <typename Target>
const Target& unique_callback_inline_target(const UniqueCallbackStorage&& storage) = delete;
template <typename Target>
Target& unique_callback_heap_target(UniqueCallbackStorage& storage) noexcept {
    Target* const target = static_cast<Target*>(storage.block);
    return *target;
}
template <typename Target>
const Target& unique_callback_heap_target(const UniqueCallbackStorage& storage) noexcept {
    const Target* const target = static_cast<const Target*>(storage.block);
    return *target;
}
template <typename Target>
const Target& unique_callback_heap_target(const UniqueCallbackStorage&& storage) = delete;

// Destroys an inline target (only when it is not trivially destructible).
template <typename Target>
void unique_callback_destroy_inline(UniqueCallbackStorage& storage) noexcept {
    Target& target = unique_callback_inline_target<Target>(storage);
    destroy(&target);
}

// Destroys a target in its own block and releases the block.
template <typename Target>
void unique_callback_destroy_heap(UniqueCallbackStorage& storage) noexcept {
    void* const block = storage.block;
    Target* const target = static_cast<Target*>(block);
    destroy(target);
    vocabulary_release(block);
}

// Calls the target in the storage. Storage is const for a const signature.
template <typename Target, bool Heap, typename Return, bool Const, bool Noexcept, typename... Arguments>
struct UniqueCallbackInvoker final {
    using Storage = typename UniqueCallbackSelect<Const, const UniqueCallbackStorage, UniqueCallbackStorage>::Type;

    static Return call(UniqueCallbackTargetReference<Target, Const> target, Arguments&&... arguments) noexcept(Noexcept) {
        if constexpr (__is_same(Return, void)) {
            target(static_cast<Arguments&&>(arguments)...);
        } else {
            Return result = target(static_cast<Arguments&&>(arguments)...);
            return result;
        }
    }

    static Return invoke(Storage& storage, Arguments&&... arguments) noexcept(Noexcept) {
        if constexpr (Heap) {
            UniqueCallbackTargetReference<Target, Const> target = unique_callback_heap_target<Target>(storage);
            return call(target, static_cast<Arguments&&>(arguments)...);
        } else {
            UniqueCallbackTargetReference<Target, Const> target = unique_callback_inline_target<Target>(storage);
            return call(target, static_cast<Arguments&&>(arguments)...);
        }
    }
};

// A function with the context it is called with, owned by the callback
// (bind). The function sees the context as const for a const signature.
template <typename Context, typename Return, bool Const, bool Noexcept, typename... Arguments>
struct UniqueCallbackBound final {
    using ContextReference = typename UniqueCallbackSelect<Const, const Context&, Context&>::Type;
    using Function = Return (*)(ContextReference context, Arguments... arguments) noexcept(Noexcept);

    Function function;
    Context context;

    Return operator()(Arguments&&... arguments) noexcept(Noexcept)
        requires(!Const)
    {
        if constexpr (__is_same(Return, void)) {
            function(context, static_cast<Arguments&&>(arguments)...);
        } else {
            Return result = function(context, static_cast<Arguments&&>(arguments)...);
            return result;
        }
    }

    Return operator()(Arguments&&... arguments) const noexcept(Noexcept)
        requires(Const)
    {
        if constexpr (__is_same(Return, void)) {
            function(context, static_cast<Arguments&&>(arguments)...);
        } else {
            Return result = function(context, static_cast<Arguments&&>(arguments)...);
            return result;
        }
    }
};

// A CallbackTarget, borrowed as ever (from_target). Calling it changes
// nothing of the callback, so it serves a const signature too.
template <typename Return, typename... Arguments>
struct UniqueCallbackBorrowed final {
    CallbackTarget<Return(Arguments...)> callback;

    Return operator()(Arguments&&... arguments) const {
        typename CallbackTarget<Return(Arguments...)>::Function function = callback.function();
        if constexpr (__is_same(Return, void)) {
            function(callback.context(), static_cast<Arguments&&>(arguments)...);
        } else {
            Return result = function(callback.context(), static_cast<Arguments&&>(arguments)...);
            return result;
        }
    }
};

// The callback for one signature, written once for the four forms
// (UniqueCallback below names it from the signature).
template <typename Return, bool Const, bool Noexcept, typename... Arguments>
class UniqueCallbackOf final {
public:
    using Storage = typename UniqueCallbackSelect<Const, const UniqueCallbackStorage, UniqueCallbackStorage>::Type;
    using Invoke = Return (*)(Storage& storage, Arguments&&... arguments) noexcept(Noexcept);
    using Destroy = void (*)(UniqueCallbackStorage& storage) noexcept;
    template <typename Context>
    using BoundFunction = typename UniqueCallbackBound<Context, Return, Const, Noexcept, Arguments...>::Function;

    // True when make stores a Target inline: it never allocates, and
    // make_inline accepts it.
    template <typename Target>
    static constexpr bool stores_inline = unique_callback_inline<Target>;

    // True when make accepts a Target: an object type (not a reference,
    // not const) callable with the signature's arguments (as const for a
    // const signature, noexcept for a noexcept one), whose result converts
    // to the signature's, and which moves and destroys without throwing.
    template <typename Target>
    static constexpr bool accepts = unique_callback_accepts<Target, Return, Const, Noexcept, Arguments...>;

    // Empty.
    constexpr UniqueCallbackOf() noexcept = default;

    // Owns `target`, moved from the argument (pass a temporary, or cast a
    // named functor to an rvalue: the transfer is explicit). Inline when it
    // fits (stores_inline); otherwise in a block of its own, and a refused
    // allocation fails with out_of_memory, constructing nothing and leaving
    // `target` as it was.
    template <typename Target>
    [[nodiscard]] static OperationResult<UniqueCallbackOf> make(Target&& target) noexcept
        requires(UniqueCallbackAcceptable<Target, Return, Const, Noexcept, Arguments...>)
    {
        UniqueCallbackOf result;
        if constexpr (unique_callback_inline<Target>) {
            result.adopt_inline<Target>(static_cast<Target&&>(target));
        } else {
            void* const block = vocabulary_allocate(sizeof(Target), alignof(Target));
            if (block == nullptr) {
                const ErrorRecord exhausted = ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.unique_callback.make");
                return OperationResult<UniqueCallbackOf>::failure(exhausted);
            }
            construct<Target>(block, static_cast<Target&&>(target));
            result.storage_.block = block;
            result.invoke_ = &UniqueCallbackInvoker<Target, true, Return, Const, Noexcept, Arguments...>::invoke;
            result.destroy_ = &unique_callback_destroy_heap<Target>;
        }
        return OperationResult<UniqueCallbackOf>::success(static_cast<UniqueCallbackOf&&>(result));
    }

    // As make, for a target stored inline: it cannot fail. A target that
    // does not fit is refused at compile time.
    template <typename Target>
    [[nodiscard]] static UniqueCallbackOf make_inline(Target&& target) noexcept
        requires(UniqueCallbackAcceptable<Target, Return, Const, Noexcept, Arguments...>)
    {
        static_assert(unique_callback_inline<Target>,
                      "UniqueCallback::make_inline: the target is too large, over-aligned or not trivially "
                      "relocatable; use make");
        UniqueCallbackOf result;
        result.adopt_inline<Target>(static_cast<Target&&>(target));
        return result;
    }

    // `function` called with `context`, which this callback owns (moved
    // from the argument). To borrow a context instead, make Context a
    // pointer. The function sees the context as const for a const
    // signature. Inline when Context is small and relocates trivially;
    // otherwise as make.
    template <typename Context>
    [[nodiscard]] static OperationResult<UniqueCallbackOf> bind(const BoundFunction<Context> function,
                                                                Context&& context) noexcept
        requires(!UniqueCallbackIsReference<Context>::value && !UniqueCallbackIsConst<Context>::value)
    {
        STXLIB_REQUIRE(function != nullptr, "UniqueCallback::bind: a callback needs a function");
        using Bound = UniqueCallbackBound<Context, Return, Const, Noexcept, Arguments...>;
        Bound bound{function, static_cast<Context&&>(context)};
        OperationResult<UniqueCallbackOf> result = make(static_cast<Bound&&>(bound));
        return result;
    }

    // A CallbackTarget, still borrowed: its binder keeps the context alive
    // (callback.hpp). Never allocates. Not for a noexcept signature: a
    // CallbackTarget's function is not noexcept. An unbound target makes an
    // empty callback.
    [[nodiscard]] static UniqueCallbackOf from_target(const CallbackTarget<Return(Arguments...)> callback) noexcept
        requires(!Noexcept)
    {
        UniqueCallbackOf result;
        if (!callback.bound()) return result;
        result.adopt_inline<UniqueCallbackBorrowed<Return, Arguments...>>(
            UniqueCallbackBorrowed<Return, Arguments...>{callback});
        return result;
    }

    UniqueCallbackOf(const UniqueCallbackOf&) = delete;
    UniqueCallbackOf& operator=(const UniqueCallbackOf&) = delete;

    // Takes other's target; other is empty. The target is relocated by
    // copying the buffer (see "Relocation" above).
    UniqueCallbackOf(UniqueCallbackOf&& other) noexcept
        : storage_(other.storage_), invoke_(other.invoke_), destroy_(other.destroy_) {
        other.invoke_ = nullptr;
        other.destroy_ = nullptr;
    }

    // Takes other's target, then destroys this one's; other is empty. The
    // source is taken first because it may live inside the target this
    // owns (a callback owning a callback), and this callback and the source
    // hold their new values before the old target's destructor runs (form
    // 1). The old inline target is relocated to a local to be destroyed.
    UniqueCallbackOf& operator=(UniqueCallbackOf&& other) noexcept {
        if (this == &other) return *this;
        UniqueCallbackStorage previous_storage = storage_;
        const Destroy previous_destroy = destroy_;
        storage_ = other.storage_;
        invoke_ = other.invoke_;
        destroy_ = other.destroy_;
        other.invoke_ = nullptr;
        other.destroy_ = nullptr;
        if (previous_destroy != nullptr) previous_destroy(previous_storage);
        return *this;
    }

    ~UniqueCallbackOf() { reset(); }

    [[nodiscard]] bool present() const noexcept { return invoke_ != nullptr; }
    [[nodiscard]] bool empty() const noexcept { return invoke_ == nullptr; }
    explicit operator bool() const noexcept { return invoke_ != nullptr; }

    // Destroys the target (releasing its block); this callback is empty
    // afterwards. The fields are cleared first (form 1).
    void reset() noexcept {
        if (invoke_ == nullptr) return;
        UniqueCallbackStorage previous_storage = storage_;
        const Destroy previous_destroy = destroy_;
        invoke_ = nullptr;
        destroy_ = nullptr;
        if (previous_destroy != nullptr) previous_destroy(previous_storage);
    }

    // Calls the target with `arguments`, forwarded as the signature names
    // them. Requirement: present(). The const form exists only for a
    // const signature, the mutable form only for the other.
    Return operator()(Arguments... arguments) noexcept(Noexcept)
        requires(!Const)
    {
        STXLIB_REQUIRE(invoke_ != nullptr, "UniqueCallback: call of an empty callback");
        if constexpr (__is_same(Return, void)) {
            invoke_(storage_, static_cast<Arguments&&>(arguments)...);
        } else {
            Return result = invoke_(storage_, static_cast<Arguments&&>(arguments)...);
            return result;
        }
    }

    Return operator()(Arguments... arguments) const noexcept(Noexcept)
        requires(Const)
    {
        STXLIB_REQUIRE(invoke_ != nullptr, "UniqueCallback: call of an empty callback");
        if constexpr (__is_same(Return, void)) {
            invoke_(storage_, static_cast<Arguments&&>(arguments)...);
        } else {
            Return result = invoke_(storage_, static_cast<Arguments&&>(arguments)...);
            return result;
        }
    }

private:
    // Constructs `target` in the buffer. Requirement: empty, and Target
    // stored inline.
    template <typename Target>
    void adopt_inline(Target&& target) noexcept {
        construct<Target>(static_cast<void*>(storage_.bytes), static_cast<Target&&>(target));
        invoke_ = &UniqueCallbackInvoker<Target, false, Return, Const, Noexcept, Arguments...>::invoke;
        if constexpr (__is_trivially_destructible(Target)) {
            destroy_ = nullptr;
        } else {
            destroy_ = &unique_callback_destroy_inline<Target>;
        }
    }

    UniqueCallbackStorage storage_{};
    Invoke invoke_{nullptr};
    Destroy destroy_{nullptr};
};

template <typename Signature>
struct UniqueCallbackFor;

template <typename Return, typename... Arguments>
struct UniqueCallbackFor<Return(Arguments...)> final {
    using Type = UniqueCallbackOf<Return, false, false, Arguments...>;
};
template <typename Return, typename... Arguments>
struct UniqueCallbackFor<Return(Arguments...) const> final {
    using Type = UniqueCallbackOf<Return, true, false, Arguments...>;
};
template <typename Return, typename... Arguments>
struct UniqueCallbackFor<Return(Arguments...) noexcept> final {
    using Type = UniqueCallbackOf<Return, false, true, Arguments...>;
};
template <typename Return, typename... Arguments>
struct UniqueCallbackFor<Return(Arguments...) const noexcept> final {
    using Type = UniqueCallbackOf<Return, true, true, Arguments...>;
};

} // namespace detail

template <typename Signature>
using UniqueCallback = typename detail::UniqueCallbackFor<Signature>::Type;

// Every UniqueCallback relocates trivially, whatever its target: an inline
// target is stored only when it relocates trivially itself, and a heap
// target is reached through the block's address, which relocates as bytes
// (see "Relocation" above). The callback keeps no pointer to itself, and
// its move constructor leaves the source empty, which its destructor does
// not undo (trivial_relocation.hpp's conditions).
template <typename Return, bool Const, bool Noexcept, typename... Arguments>
struct TrivialRelocation<detail::UniqueCallbackOf<Return, Const, Noexcept, Arguments...>> {
    static constexpr bool declared = true;
};

} // namespace stxlib
