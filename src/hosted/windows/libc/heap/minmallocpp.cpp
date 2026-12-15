// The C library's heap over stx_minmallocpp (src/state/stx_minmallocpp),
// STXlib's own allocator, over VirtualAlloc (STUDY.md 2.2, decision 3).
//
// This image's own copy: libc/CMakeLists.txt compiles the allocator's
// sources into stxlib_libc with its namespace renamed
// (stx_minmallocpp=stxlib_libc_minmallocpp) and its thread-exit TLS callback
// renamed (STXLIB_MINMALLOCPP_TLS_CALLBACK), so an image that also links
// stxlib_state statically holds two independent allocators, never one
// mixed from objects built with different options. Per image, as the C
// library's other state: a block is released by the image that allocated
// it (README.md, "Heap").

#include "heap/heap.hpp"

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/heap.hpp"

namespace stxlib::windows_libc::heap {

namespace {

// malloc's alignment on both Windows targets (Learn, "malloc").
constexpr size_t block_alignment = 16;

}  // namespace

void* allocate(const size_t bytes) noexcept {
    void* const block = stx_minmallocpp::allocate(bytes, block_alignment);
    return block;
}

bool owns(const void* const block) noexcept {
    const bool result = stx_minmallocpp::owns(block);
    return result;
}

bool release(void* const block) noexcept {
    const bool result = stx_minmallocpp::release(block) == stx_minmallocpp::Release::released;
    return result;
}

}  // namespace stxlib::windows_libc::heap
