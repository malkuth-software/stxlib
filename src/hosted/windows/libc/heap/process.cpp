// The C library's heap over the process heap (GetProcessHeap, HeapAlloc),
// the heap Microsoft's runtime uses. A selectable backend, not the default
// (heap/minmallocpp.cpp is); selected with STXLIB_LIBC_HEAP=process.
//
// Its limit: HeapAlloc aligns a block to 16 bytes and no further (Learn,
// "HeapAlloc"), and no block carries a header to place it higher, so
// allocate returns null for any alignment above 16 (_aligned_malloc then
// fails with ENOMEM). HeapSize gives the usable size.
//
// A block is checked by HeapValidate before it is sized or freed (Learn,
// "HeapValidate": with a block given, only that block is checked, and an
// address that is not one of the heap's blocks gives FALSE); it takes the
// heap's lock. The process heap is shared by every image, so this backend
// cannot tell images apart: another image's block is taken back as this
// image's own (README.md, "Heap").

#include "heap/heap.hpp"

#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>

namespace stxlib::windows_libc::heap {

namespace {

// HeapAlloc's alignment on both 64-bit targets.
constexpr size_t heap_alignment = 16;

bool is_block(const void* const block) noexcept {
    const bool result = block != nullptr && HeapValidate(GetProcessHeap(), 0, block) != FALSE;
    return result;
}

}  // namespace

void* allocate(const size_t bytes, const size_t alignment) noexcept {
    if (alignment > heap_alignment) return nullptr;
    void* const block = HeapAlloc(GetProcessHeap(), 0, bytes);
    return block;
}

// This backend knows no arena: every block is the process's.
void* allocate_for_caller(const size_t bytes, const size_t alignment) noexcept {
    void* const block = allocate(bytes, alignment);
    return block;
}

bool release(void* const block) noexcept {
    if (!is_block(block)) return false;
    const bool result = HeapFree(GetProcessHeap(), 0, block) != FALSE;
    return result;
}

size_t usable_size(const void* const block) noexcept {
    if (!is_block(block)) return 0;
    const SIZE_T bytes = HeapSize(GetProcessHeap(), 0, block);
    if (bytes == static_cast<SIZE_T>(-1)) return 0;
    return static_cast<size_t>(bytes);
}

}  // namespace stxlib::windows_libc::heap
