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
[[nodiscard]] usize fixed_region_span_bytes() noexcept;

// Main placement: hands the allocator its block, from main's frame, before
// the first allocation. The block must stay alive until the process ends
// and hold fixed_region_span_bytes(); it is zeroed here. False in any other
// placement, when a block was given already, or when it is too small; an
// allocation before the block is given is refused.
[[nodiscard]] bool give_fixed_region(void* memory, usize bytes) noexcept;

} // namespace stxlib

#endif
