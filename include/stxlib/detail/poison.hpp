#pragma once

// Poisoning of dead storage in AddressSanitizer builds (roadmap item 12,
// slot poisoning; the sanitizer audit of 2026-12-10, finding 9's class).
//
// A slot that goes back to its pool, a removed element's place and a
// vector's spare capacity stay mapped: the allocator sees no free, so
// AddressSanitizer alone reports nothing when stale code touches them.
// Poisoning marks those bytes unaddressable from the release until the slot
// is taken again, so a touch after release is a deterministic report at the
// faulting access, on one thread, with no race needed to expose it.
//
// Every owner that poisons opens what it poisoned before it hands the
// storage back to its allocator (a reused block must not arrive poisoned)
// and before its own writes into a dead slot.
//
// In every other build (no AddressSanitizer: release, ThreadSanitizer, the
// model checkers) the functions compile to nothing and `poisoning` is false.
//
// Granularity: AddressSanitizer tracks 8-byte granules, and a granule can
// be addressable only as a prefix. A poisoned region may therefore leave up
// to 7 bytes at its end addressable where the following bytes are live; a
// region that starts inside a granule poisons that granule's suffix, which
// the shadow can express.

#include "stxlib/types.hpp"

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define STXLIB_POISONING 1
#endif
#endif
#if !defined(STXLIB_POISONING) && defined(__SANITIZE_ADDRESS__)
#define STXLIB_POISONING 1
#endif
#ifndef STXLIB_POISONING
#define STXLIB_POISONING 0
#endif

#if STXLIB_POISONING
// AddressSanitizer's interface, declared as compiler-rt's
// include/sanitizer/asan_interface.h declares it (size_t is __SIZE_TYPE__,
// usize here): a public header includes no angle-bracket header
// (tools/check_public_headers.py). The runtime of every -fsanitize=address
// link defines them.
extern "C" {
void __asan_poison_memory_region(void const volatile* address, stxlib::usize size);
void __asan_unpoison_memory_region(void const volatile* address, stxlib::usize size);
int __asan_address_is_poisoned(void const volatile* address);
}
#endif

namespace stxlib::detail {

// Whether this build poisons dead storage.
inline constexpr bool poisoning = STXLIB_POISONING != 0;

// Marks `bytes` bytes from `start` unaddressable. Zero bytes changes nothing.
inline void poison_region(const void* const start, const usize bytes) noexcept {
#if STXLIB_POISONING
    if (bytes != 0) __asan_poison_memory_region(start, bytes);
#else
    static_cast<void>(start);
    static_cast<void>(bytes);
#endif
}

// Marks `bytes` bytes from `start` addressable again. Zero bytes changes
// nothing.
inline void unpoison_region(const void* const start, const usize bytes) noexcept {
#if STXLIB_POISONING
    if (bytes != 0) __asan_unpoison_memory_region(start, bytes);
#else
    static_cast<void>(start);
    static_cast<void>(bytes);
#endif
}

// Whether the byte at `address` is poisoned; false in a build that does not
// poison. For tests and for the checks an owner makes on its own invariant.
[[nodiscard]] inline bool address_poisoned(const void* const address) noexcept {
#if STXLIB_POISONING
    const bool result = __asan_address_is_poisoned(address) != 0;
    return result;
#else
    static_cast<void>(address);
    return false;
#endif
}

} // namespace stxlib::detail
