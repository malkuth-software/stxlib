#pragma once

// Optional<Value>: a value or nothing, the owned vocabulary's replacement
// for std::optional at a public surface (owner, D15 before 1.0; the public
// state shape of the roadmap's choice 10: a tagged union behind named
// factories and named queries).
//
// Shape: a one-byte presence tag, then the value's storage. Built only
// through none(), of() and the default constructor (none), read only
// through present(), value() (null when absent, never reading inactive
// storage) and value_or(). No conversion from or to Value is implicit.
//
// Unlike OperationResult, an Optional is an ordinary field type: it can be assigned
// (set(), reset(), and copy or move assignment), because the records it
// replaces std::optional in (layout margins, selected indices, colours) are
// plain data that callers update. Assignment takes the source's value into
// a local first (a copy or a move), then destroys the old value, then
// constructs the new one from the local; no step can fail. Taking the
// source first keeps an optional assigned from one held inside its own
// value correct (security audit 2026-11-15, A-stxlib-include-01-F2).
//
// Value: any type whose move constructor and destructor cannot throw. An
// Optional is copyable when Value has a non-throwing copy constructor, and
// trivially copyable (so a Vector of it relocates by memcpy and a record
// holding it stays plain data) when Value is.
//
// Guarded copy (TEMPORARY; owner, 2026-11-28: "we can do (b) for now,
// temporarily. but later, we can do a, and maybe we can change the variant
// type"; decision 2026-11-28-optional-guarded-copy). In a translation unit
// built with exceptions, a Value whose copy constructor exists but may throw
// (a record holding std::vector, std::variant or std::string) is copyable
// too: the copy runs inside a gate (gate.hpp, invoke_callback), so an
// exception that leaves Value's copy ends the process through fail_fast
// with the gate's record (std::bad_alloc: out_of_memory), and the copy
// stays noexcept. Nothing is half-built: the optional's presence is set
// only after the copy returns, and a throwing copy never returns. clone()
// copies the same Value through call_as_result instead and returns the
// exception's record as its failure. This overloads the generic type
// instead of giving each record its own noexcept copy (the owner's later
// option (a), with the BindingValue variant's design); remove it when that
// lands. Built without exceptions (or against an STXlib built with
// STXLIB_EXCEPTIONS=OFF, which records none), there is no guarded copy: a
// throwing-copy Value is not copyable, as before. A program that copies an
// Optional of such a Value must not mix the two settings for it (the class
// differs between them).
//
// clone(): the copy whose failure is reported (owner, 2026-11-27: "I would
// rather add a .clone() operation"). The ordinary copy above keeps its
// noexcept rule: for a Value from the owned vocabulary (Utf8String, Vector)
// it fails fast when the allocator refuses (decision 2026-11-16-vocabulary-
// copy). clone() copies through FallibleCopy<Value> (fallible_copy.hpp) when
// Value has declared one, and returns that copy's failure record unchanged;
// otherwise through the nothrow copy constructor, which cannot report and
// so always succeeds; otherwise, with the guarded copy above, through a
// gate that returns the copy's exception as the failure record. A Value
// with none of these (its copy can throw, it has declared no fallible copy,
// and the unit has no exceptions) cannot be cloned; naming clone() on it
// does not compile. An absent optional clones to an absent one without
// calling anything of Value's.
//
// Comparison: operator== is true when both are absent, or both present with
// equal values by Value's operator== (IEEE equality for floating point: a
// present NaN is unequal to everything, +0 equals -0).

// Early exits (owner, 2026-11-15, decisions/2026-11-15-early-exit-
// integrity.md): Value's constructors, destructor and operator== are the
// consumer's code. Form 1 at every call: presence is set only after a
// construction completes (copy, move, of, set) and cleared before the
// destructor runs (reset, take, set, assignment), so the flag never claims
// a value that is not live; value_or and operator== change nothing.
// clone() calls FallibleCopy<Value>::copy or the copy constructor on a value
// it only reads, and builds its result only from what that call returned:
// form 1, nothing of this optional's changes. The guarded copy (TEMPORARY)
// runs Value's copy inside a gate into a local, before any of this
// optional's state changes: an exception ends the process in the gate
// (copy, assignment, value_or) or comes back as clone()'s failure.

#include "stxlib/detail/construct.hpp"
#include "stxlib/fallible_copy.hpp"
#include "stxlib/require.hpp"
#include "stxlib/result.hpp"
#include "stxlib/types.hpp"

#if defined(__cpp_exceptions) && !defined(STXLIB_NO_EXCEPTION_RECORDER)
#include "stxlib/gate.hpp"
#endif

namespace stxlib {

namespace detail {

// The guarded copy (TEMPORARY, see "Guarded copy" above). The copy and the
// clone of a Value whose copy may throw, each inside a gate: the copy fails
// fast on an exception, the clone returns it as a failure. Declared in
// every unit so Optional's members name them; defined only where the unit
// has exceptions and STXlib records them, and called only there (guarded
// below is false otherwise).
#if defined(__cpp_exceptions) && !defined(STXLIB_NO_EXCEPTION_RECORDER)
inline constexpr bool optional_guarded_copy = true;

// The gate's target: a copy of `source`. A named functor (house style: no
// lambdas).
template <typename Value>
struct OptionalCopyTarget final {
    const Value& source;

    Value operator()() const {
        Value copied(source);
        return copied;
    }
};

template <typename Value>
[[nodiscard]] Value optional_guarded_copy_of(const Value& source) noexcept {
    OptionalCopyTarget<Value> target{source};
    Value result = invoke_callback("stxlib.optional.copy", target);
    return result;
}

template <typename Value>
[[nodiscard]] OperationResult<Value> optional_guarded_clone_of(const Value& source) noexcept {
    OptionalCopyTarget<Value> target{source};
    OperationResult<Value> result = call_as_result("stxlib.optional.clone", target);
    return result;
}
#else
inline constexpr bool optional_guarded_copy = false;

template <typename Value>
[[nodiscard]] Value optional_guarded_copy_of(const Value& source) noexcept;
template <typename Value>
[[nodiscard]] OperationResult<Value> optional_guarded_clone_of(const Value& source) noexcept;
#endif

} // namespace detail

template <typename Value>
class Optional final {
    static_assert(__is_nothrow_constructible(Value, Value&&), "Optional's Value must be nothrow move constructible");
    static_assert(detail::nothrow_destructible<Value>, "Optional's Value must be nothrow destructible");

    static constexpr bool copyable = __is_nothrow_constructible(Value, const Value&);
    // TEMPORARY (see "Guarded copy"): a copy that may throw, run in a gate.
    static constexpr bool guarded =
        !copyable && detail::optional_guarded_copy && __is_constructible(Value, const Value&);
    static constexpr bool copies = copyable || guarded;
    static constexpr bool trivial = __is_trivially_copyable(Value);

    // A copy of `source`: the nothrow copy, or the guarded one.
    [[nodiscard]] static constexpr Value copy_of(const Value& source) noexcept
        requires(copies)
    {
        if constexpr (copyable) {
            Value result(source);
            return result;
        } else {
            Value result = detail::optional_guarded_copy_of<Value>(source);
            return result;
        }
    }

public:
    // Absent.
    constexpr Optional() noexcept : present_(false), storage_() {}

    [[nodiscard]] static constexpr Optional none() noexcept {
        Optional result;
        return result;
    }
    [[nodiscard]] static constexpr Optional of(Value contained) noexcept {
        Optional result(PresentTag{}, static_cast<Value&&>(contained));
        return result;
    }

    // Copying: trivial for a trivially copyable Value, member-wise
    // otherwise (guarded where Value's copy may throw), absent for a Value
    // that cannot be copied.
    constexpr Optional(const Optional& other) noexcept
        requires(trivial)
    = default;
    Optional(const Optional& other) noexcept
        requires(copies && !trivial)
        : present_(false), storage_() {
        if (other.present_) {
            if constexpr (copyable) {
                detail::construct<Value>(&storage_.value, other.storage_.value);
            } else {
                Value copied = copy_of(other.storage_.value);
                detail::construct<Value>(&storage_.value, static_cast<Value&&>(copied));
            }
            present_ = true;
        }
    }
    constexpr Optional& operator=(const Optional& other) noexcept
        requires(trivial)
    = default;
    Optional& operator=(const Optional& other) noexcept
        requires(copies && !trivial)
    {
        if (this == &other) return *this;
        if (!other.present_) {
            reset();
            return *this;
        }
        Value copied = copy_of(other.storage_.value);
        reset();
        detail::construct<Value>(&storage_.value, static_cast<Value&&>(copied));
        present_ = true;
        return *this;
    }

    // Moving: other keeps its presence, holding a moved-from value (as
    // Value's move defines it).
    constexpr Optional(Optional&& other) noexcept
        requires(trivial)
    = default;
    Optional(Optional&& other) noexcept
        requires(!trivial)
        : present_(false), storage_() {
        if (other.present_) {
            detail::construct<Value>(&storage_.value, static_cast<Value&&>(other.storage_.value));
            present_ = true;
        }
    }
    constexpr Optional& operator=(Optional&& other) noexcept
        requires(trivial)
    = default;
    Optional& operator=(Optional&& other) noexcept
        requires(!trivial)
    {
        if (this == &other) return *this;
        if (!other.present_) {
            reset();
            return *this;
        }
        Value taken(static_cast<Value&&>(other.storage_.value));
        reset();
        detail::construct<Value>(&storage_.value, static_cast<Value&&>(taken));
        present_ = true;
        return *this;
    }

    constexpr ~Optional()
        requires(trivial)
    = default;
    constexpr ~Optional()
        requires(!trivial)
    {
        reset();
    }

    // ---- queries ----------------------------------------------------------

    [[nodiscard]] constexpr bool present() const noexcept { return present_; }
    [[nodiscard]] constexpr bool absent() const noexcept { return !present_; }

    // The value, or null when absent. Borrowed from this optional: valid
    // until it is reset, assigned, moved from or destroyed.
    [[nodiscard]] constexpr const Value* value() const& noexcept {
        if (!present_) return nullptr;
        return &storage_.value;
    }
    [[nodiscard]] constexpr Value* value() & noexcept {
        if (!present_) return nullptr;
        return &storage_.value;
    }
    const Value* value() const&& = delete;
    Value* value() && = delete;

    // A copy of the value, or `fallback` when absent.
    [[nodiscard]] constexpr Value value_or(const Value& fallback) const noexcept {
        static_assert(copies, "Optional::value_or needs a copy constructor (nothrow, or guarded)");
        if (!present_) {
            Value result = copy_of(fallback);
            return result;
        }
        Value result = copy_of(storage_.value);
        return result;
    }

    // Moves the value out; the optional is absent afterwards.
    // Requirement: present().
    [[nodiscard]] constexpr Value take() noexcept {
        STXLIB_REQUIRE(present_, "Optional::take on an absent value");
        Value result(static_cast<Value&&>(storage_.value));
        reset();
        return result;
    }

    // A copy of this optional, its failure reported (see "clone()" above).
    // Fails with whatever FallibleCopy<Value>::copy fails with (for the
    // owned vocabulary: out_of_memory, or limit_exceeded when the size is
    // not representable); this optional is unchanged either way. Returns an
    // Optional owned by the caller: absent when this one is absent.
    [[nodiscard]] OperationResult<Optional> clone() const noexcept
        // Checked where clone() is named, not where Optional<Value> is: a
        // FallibleCopy specialization declared after the type stays legal.
        requires(FallibleCopy<Value>::declared || copies)
    {
        if (!present_) return OperationResult<Optional>::success(Optional());
        if constexpr (FallibleCopy<Value>::declared) {
            OperationResult<Value> copied = FallibleCopy<Value>::copy(storage_.value);
            if (copied.failed()) return OperationResult<Optional>::failure(*copied.error());
            Optional made(PresentTag{}, static_cast<OperationResult<Value>&&>(copied).take_value());
            return OperationResult<Optional>::success(static_cast<Optional&&>(made));
        } else if constexpr (guarded) {
            // TEMPORARY (see "Guarded copy"): the copy's exception, as a record.
            OperationResult<Value> copied = detail::optional_guarded_clone_of<Value>(storage_.value);
            if (copied.failed()) return OperationResult<Optional>::failure(*copied.error());
            Optional made(PresentTag{}, static_cast<OperationResult<Value>&&>(copied).take_value());
            return OperationResult<Optional>::success(static_cast<Optional&&>(made));
        } else {
            Value copied(storage_.value);
            Optional made(PresentTag{}, static_cast<Value&&>(copied));
            return OperationResult<Optional>::success(static_cast<Optional&&>(made));
        }
    }

    // ---- changes (none can fail) ------------------------------------------

    // Present with `replacement` (moved in); a previous value is destroyed first.
    void set(Value replacement) noexcept {
        reset();
        detail::construct<Value>(&storage_.value, static_cast<Value&&>(replacement));
        present_ = true;
    }

    // Absent; a previous value is destroyed.
    constexpr void reset() noexcept {
        if (!present_) return;
        present_ = false;
        if constexpr (!trivial) detail::destroy(&storage_.value);
    }

    [[nodiscard]] constexpr bool operator==(const Optional& other) const noexcept {
        if (present_ != other.present_) return false;
        if (!present_) return true;
        const bool result = storage_.value == other.storage_.value;
        return result;
    }
    [[nodiscard]] constexpr bool operator!=(const Optional& other) const noexcept {
        const bool equal = *this == other;
        return !equal;
    }

private:
    struct PresentTag final {};
    struct Nothing final {};
    // A union whose special members are trivial exactly when Value's are,
    // so a trivially copyable Value gives a trivially copyable Optional.
    union Storage {
        Nothing nothing;
        Value value;

        constexpr Storage() noexcept : nothing() {}
        constexpr explicit Storage(PresentTag, Value&& moved) noexcept : value(static_cast<Value&&>(moved)) {}
        constexpr Storage(const Storage&) noexcept
            requires(trivial)
        = default;
        constexpr Storage& operator=(const Storage&) noexcept
            requires(trivial)
        = default;
        constexpr ~Storage()
            requires(trivial)
        = default;
        // Optional's own members construct and destroy the active member.
        constexpr ~Storage()
            requires(!trivial)
        {}
    };

    constexpr Optional(PresentTag tag, Value&& moved) noexcept : present_(true), storage_(tag, static_cast<Value&&>(moved)) {}

    bool present_;
    Storage storage_;
};

} // namespace stxlib
