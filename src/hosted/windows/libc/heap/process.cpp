// The C library's heap over the process heap (GetProcessHeap, HeapAlloc),
// the heap Microsoft's runtime uses. Not the default (heap/minmallocpp.cpp
// is); selected with STXLIB_LIBC_HEAP=process. The process heap is shared
// by every image, but memory.cpp's rule stays per image (README.md,
// "Heap"), so switching backends changes no caller's obligations; this
// backend cannot tell images apart, so a block of another image is taken
// back as this image's own.
//
// owns is HeapValidate on the one block (Learn, "HeapValidate": with a
// block given, only that block is checked, and an address that is not one
// of the heap's blocks gives FALSE). It takes the heap's lock.

#include "heap/heap.hpp"

#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>

namespace stxlib::windows_libc::heap {

void* allocate(const size_t bytes) noexcept {
    void* const block = HeapAlloc(GetProcessHeap(), 0, bytes);
    return block;
}

bool owns(const void* const block) noexcept {
    const bool result = HeapValidate(GetProcessHeap(), 0, block) != FALSE;
    return result;
}

bool release(void* const block) noexcept {
    const bool result = HeapFree(GetProcessHeap(), 0, block) != FALSE;
    return result;
}

}  // namespace stxlib::windows_libc::heap
