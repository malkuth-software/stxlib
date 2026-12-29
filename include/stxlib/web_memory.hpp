#pragma once

// The web's memory census (STXC G1): what a web program's linear memory
// holds, from STXlib's own records. On the web every allocation, C code
// and Emscripten's runtime included, is stx_minmallocpp's (src/hosted/
// emscripten/malloc_emscripten.cpp), and its address space comes from the
// break, which only it moves; so the break less what the allocator's free
// list holds is what the allocator has in use, regions and their idle
// pages included.
//
// The call exists only where STXlib supplies malloc (STXLIB_WEB_OWN_MALLOC,
// a public compile definition of stxlib_state on Emscripten with
// stx_minmallocpp).

#include "stxlib/types.hpp"

#if defined(STXLIB_WEB_OWN_MALLOC)

namespace stxlib {

// linear_bytes: the memory's size (it never shrinks: its high-water mark).
// break_address, heap_base: the break and where it started (the end of the
// static data and the main thread's stack). held_bytes: what the break has
// passed, less the free list. listed_bytes, listed_ranges: the free list,
// memory reserved once and released, kept for the next reservation.
// reserved_bytes, reservations: what reserve has handed out since the
// program began, counted when handed out (a total, not what is held now).
// With STXLIB_MINMALLOCPP_FIXED_REGION the allocator's block is in the
// image and the list, reserved and held figures are 0 (fixed_region.hpp
// has that block's census).
struct WebMemoryUsage final {
    usize linear_bytes{};
    usize break_address{};
    usize heap_base{};
    usize held_bytes{};
    usize listed_bytes{};
    usize listed_ranges{};
    usize reserved_bytes{};
    usize reservations{};
};
struct web_memory_usage_t final {
    [[nodiscard]] WebMemoryUsage operator()() const noexcept;
};
inline constexpr web_memory_usage_t web_memory_usage{};

} // namespace stxlib

#endif
