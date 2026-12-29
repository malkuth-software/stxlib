#pragma once

// The growable blocks' address space under the host allocator backend
// (state.hpp, AllocatorCalls::reserve_space and the rest; src/state/
// allocator.cpp). stx_minmallocpp has its own host layer for this (os.hpp);
// the host backend has none, so these are the same four steps over the
// host's mapping calls: space_posix.cpp (mmap, mprotect, munmap) and
// space_windows.cpp (VirtualAlloc, VirtualFree). Compiled into stxlib_state
// only with STXLIB_ALLOCATOR=host.
//
// The same promises as os.hpp: committed pages read as zero the first
// time and after a decommit; a refused commit changes nothing. None of the
// host calls can unwind.

#include "stxlib/types.hpp"

namespace stxlib::host_space {

// The host's page, at least 4 KiB: the commit granularity.
[[nodiscard]] usize unit() noexcept;
// `bytes` (a multiple of unit()) of address space with no access; null
// when the host refuses.
[[nodiscard]] void* reserve(usize bytes) noexcept;
[[nodiscard]] bool commit(void* address, usize bytes) noexcept;
void decommit(void* address, usize bytes) noexcept;
void release(void* address, usize bytes) noexcept;

} // namespace stxlib::host_space
