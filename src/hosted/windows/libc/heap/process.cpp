// The C library's heap over the process heap (GetProcessHeap, HeapAlloc),
// the heap Microsoft's runtime uses. Not the default (heap/minmallocpp.cpp
// is); selected with STXLIB_LIBC_HEAP=process. The process heap is shared
// by every image, but memory.cpp's rule stays per image (README.md,
// "Heap"), so switching backends changes no caller's obligations.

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

bool release(void* const block) noexcept {
    const bool result = HeapFree(GetProcessHeap(), 0, block) != FALSE;
    return result;
}

}  // namespace stxlib::windows_libc::heap
