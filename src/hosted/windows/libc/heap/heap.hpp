#pragma once

// The C library's allocator seam: the one place memory.cpp gets its bytes.
// Each backend is one file in this folder; libc/CMakeLists.txt compiles the
// one STXLIB_LIBC_HEAP names (README.md, "Heap"):
//   minmallocpp.cpp  STXlib's own allocator, this image's copy (the default);
//   process.cpp      the process heap (HeapAlloc), kept for comparison;
//   sanitizer.cpp    the sanitizer's malloc and free (AddressSanitizer
//                    builds, where compiler-rt owns the allocator).
// memory.cpp keeps the block header, alignment, zeroing and errno; a
// backend only hands out and takes back raw blocks.

#include <stddef.h>

namespace stxlib::windows_libc::heap {

// At least `bytes` bytes aligned to 16, or null on exhaustion (nothing else
// changes: no errno, no output). `bytes` is never zero.
[[nodiscard]] void* allocate(size_t bytes) noexcept;

// Takes back a block from allocate. False when `block` is not one of this
// backend's live blocks; the backend then leaves it alone.
[[nodiscard]] bool release(void* block) noexcept;

}  // namespace stxlib::windows_libc::heap
