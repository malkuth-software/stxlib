#pragma once

// The C library's allocator seam: the one place memory.cpp gets its bytes.
// Each backend is one file in this folder, a selectable backend; the
// STXLIB_LIBC_HEAP cache entry names the one libc/CMakeLists.txt compiles
// (README.md, "Heap"):
//   minmallocpp.cpp  STXlib's own allocator, this image's copy (the default);
//   process.cpp      the process heap (HeapAlloc);
//   sanitizer.cpp    the sanitizer's malloc and free (AddressSanitizer
//                    builds, where compiler-rt owns the allocator).
// memory.cpp keeps the block header, alignment, zeroing and errno; a
// backend only hands out, checks and takes back raw blocks.

#include <stddef.h>

namespace stxlib::windows_libc::heap {

// At least `bytes` bytes aligned to 16, or null on exhaustion (nothing else
// changes: no errno, no output). `bytes` is never zero.
[[nodiscard]] void* allocate(size_t bytes) noexcept;

// Whether `block` is the start of one of this backend's live blocks. It
// changes nothing and reads no byte of the block; memory.cpp asks before it
// reads, writes or copies a block it was handed.
[[nodiscard]] bool owns(const void* block) noexcept;

// Takes back a block from allocate. False when `block` is not one of this
// backend's live blocks; the backend then leaves it alone. The sanitizer
// backend always returns true: AddressSanitizer reports a block it did not
// hand out and stops the process inside free.
[[nodiscard]] bool release(void* block) noexcept;

}  // namespace stxlib::windows_libc::heap
