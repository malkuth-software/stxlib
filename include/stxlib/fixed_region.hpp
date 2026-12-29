#pragma once

// The fixed-region allocator backend's public calls (STXC G1). A build made
// with STXLIB_MINMALLOCPP_FIXED_REGION serves every STXlib allocation, and
// so every GUI.Forms allocation, from one block whose size is fixed at
// build time; the allocator refuses once the block is full. Where the
// block lives is the build's choice (static storage, main's frame, or one
// host reservation at start-up; src/hosted/fixed_region/
// minmallocpp_os_fixed.cpp).
//
// These calls exist only in such a build (the define is a public compile
// definition of stxlib_state there).

#include "stxlib/types.hpp"

#if defined(STXLIB_MINMALLOCPP_FIXED_REGION)

namespace stxlib {

// The bytes a block given from main's frame must hold (main placement).
struct fixed_region_span_bytes_t final {
    [[nodiscard]] usize operator()() const noexcept;
};
inline constexpr fixed_region_span_bytes_t fixed_region_span_bytes{};

// Main placement: hands the allocator its block, from main's frame, before
// the first allocation. The block must stay alive until the process ends
// and hold fixed_region_span_bytes(); it is zeroed here. False in any other
// placement, when a block was given already, or when it is too small; an
// allocation before the block is given is refused.
struct give_fixed_region_t final {
    [[nodiscard]] bool operator()(void* memory, usize bytes) const noexcept;
};
inline constexpr give_fixed_region_t give_fixed_region{};

// The block's census: its budget (STXLIB_MINMALLOCPP_FIXED_BYTES), the
// address space it spans, what is committed now, the most ever committed
// at once, and what is in use now and at most: committed less the
// allocator's idle units, the memory it keeps committed for reuse with
// nothing in it (up to 8 MiB of each 16 MiB region on wasm32), which it
// gives back before it refuses an allocation. The peak in use is the
// figure a program's block is sized from; the peak committed climbs toward
// the budget as idle units gather, whatever the program needs. In use
// still counts the empty page a thread's heap keeps per size class.
// refused_last is the size of the most recent request refused for want of
// memory (0 before any): read beside in_use where a refusal is caught, it
// says what was asked for and how full the block was.
struct FixedRegionUsage final {
    usize budget{};
    usize span{};
    usize committed{};
    usize committed_peak{};
    usize in_use{};
    usize in_use_peak{};
    usize refused_last{};
};
struct fixed_region_usage_t final {
    [[nodiscard]] FixedRegionUsage operator()() const noexcept;
};
inline constexpr fixed_region_usage_t fixed_region_usage{};

} // namespace stxlib

#endif
