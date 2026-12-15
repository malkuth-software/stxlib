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
// it (README.md, "Heap"). The allocator aligns each block itself and
// refuses, from its own records, any address that is not a live block's
// start (allocator.hpp), so every check memory.cpp makes is the
// allocator's.

#include "heap/heap.hpp"

#include "state/stx_minmallocpp/allocator.hpp"

namespace stxlib::windows_libc::heap {

void* allocate(const size_t bytes, const size_t alignment) noexcept {
    void* const block = stx_minmallocpp::allocate(bytes, alignment);
    return block;
}

bool release(void* const block) noexcept {
    const bool result = stx_minmallocpp::release(block) == stx_minmallocpp::Release::released;
    return result;
}

size_t usable_size(const void* const block) noexcept {
    const size_t bytes = stx_minmallocpp::usable_size(block);
    return bytes;
}

}  // namespace stxlib::windows_libc::heap
