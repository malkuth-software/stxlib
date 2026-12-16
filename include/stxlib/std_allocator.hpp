#pragma once

// StdAllocator<Value>: the allocator type of a standard container whose
// storage is ours (owner, 2026-12-15: "anything internal is on our
// allocator"). A standard container inside STXlib, an stx_* library or
// GUI.Forms names it as its allocator, so its blocks come from STXlib's
// allocator (memory.hpp) in any link, whatever the program's operator new
// is: the allocator is part of the container's type, not of the module.
//
// It replaces nothing global and is never forced on a program: the
// standard types at a public surface keep std::allocator, so the program's
// own operator new allocates them and its own delete frees them. Only
// storage that stays inside uses this type.
//
// Exhaustion fails fast (ruling D1, 2026-12-15): STXlib never unwinds, and a
// standard container has no way to carry out_of_memory back as a value.
// Code that should see exhaustion as a result uses Vector, Buffer or
// Utf8String instead. GUI.Forms keeps its own LibraryAllocator (the library
// seam, its counts, its test observer and the teardown reserve), which
// throws at GUI.Forms' declared edge.
//
// No std type appears here (AGENTS.md, hard boundaries): the allocator
// requirements are met by the members' names alone. Stateless, so every
// instance compares equal (allocator_traits reads is_always_equal from
// is_empty), and storage moves freely between containers.

#include "stxlib/error.hpp"
#include "stxlib/fail_fast.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

namespace detail {

// Ends the process with an out_of_memory record: a container asked for
// storage the allocator refused, or whose size overflows.
[[noreturn]] inline void std_allocator_exhausted() noexcept {
    fail_fast(ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.std_allocator.allocate"));
}

} // namespace detail

template <typename Value>
class StdAllocator {
public:
    using value_type = Value;

    template <typename Other>
    struct rebind {
        using other = StdAllocator<Other>;
    };

    constexpr StdAllocator() noexcept {}
    template <typename Other>
    constexpr StdAllocator(const StdAllocator<Other>&) noexcept {}

    // `count` values' storage, aligned to Value; fails fast when the size
    // overflows or the allocator refuses. Zero yields a unique block.
    [[nodiscard]] Value* allocate(const usize count) const noexcept {
        constexpr usize value_bytes = sizeof(Value);
        if (count > static_cast<usize>(-1) / value_bytes) detail::std_allocator_exhausted();
        void* const block = memory::allocate(count * value_bytes, alignof(Value));
        if (block == nullptr) detail::std_allocator_exhausted();
        Value* const values = static_cast<Value*>(block);
        return values;
    }

    void deallocate(Value* const values, const usize) const noexcept {
        memory::release(values);
    }
};

template <typename Left, typename Right>
[[nodiscard]] constexpr bool operator==(const StdAllocator<Left>&, const StdAllocator<Right>&) noexcept {
    return true;
}

template <typename Left, typename Right>
[[nodiscard]] constexpr bool operator!=(const StdAllocator<Left>&, const StdAllocator<Right>&) noexcept {
    return false;
}

} // namespace stxlib
