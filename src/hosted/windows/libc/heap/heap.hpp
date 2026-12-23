#pragma once

// The C library's allocator seam: the one place memory.cpp gets its bytes.
// Each backend is one file in this folder, a selectable backend; the
// STXLIB_LIBC_HEAP cache entry names the one libc/CMakeLists.txt compiles
// (README.md, "Heap"):
//   minmallocpp.cpp  STXlib's own allocator, this image's copy (the default);
//   process.cpp      the process heap (HeapAlloc), alignments up to 16 only;
//   sanitizer.cpp    the sanitizer's allocator (AddressSanitizer builds,
//                    where compiler-rt owns malloc and its family).
// A block carries nothing below it: its size and its owner are the
// backend's own records. memory.cpp keeps zeroing, realloc's rule and errno.

#include <stddef.h>

namespace stxlib::windows_libc::heap {

// At least `bytes` bytes aligned to `alignment` (a power of two, at least
// 16), or null on exhaustion or an alignment the backend cannot give.
// Nothing else changes: no errno, no output. `bytes` may be zero. Always
// the process heap's: the default, for everything the C library allocates
// itself (libc_internal.hpp, own_allocate).
[[nodiscard]] void* allocate(size_t bytes, size_t alignment) noexcept;

// The same for the public malloc family only (memory.cpp's entries): on a
// ManagedThread, the run's arena first, which goes at the run's kill.
[[nodiscard]] void* allocate_for_caller(size_t bytes, size_t alignment) noexcept;

// Takes back a block from allocate or allocate_for_caller. False when `block` is not the start of
// one of this backend's live blocks; the backend then leaves it alone.
[[nodiscard]] bool release(void* block) noexcept;

// The usable bytes of a live block from allocate, at least what was asked
// for; 0 when `block` is not the start of one of this backend's live
// blocks. Changes nothing and reads no byte of the block.
[[nodiscard]] size_t usable_size(const void* block) noexcept;

}  // namespace stxlib::windows_libc::heap
