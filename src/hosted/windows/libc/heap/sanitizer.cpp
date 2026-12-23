// The C library's heap in an AddressSanitizer build: compiler-rt's
// allocator owns malloc, calloc, realloc, free and _msize (memory.cpp does
// not define them then, STXLIB_LIBC_SANITIZER_ALLOCATOR), and the aligned
// family's blocks come from its malloc, so the sanitizer sees every block.
// Selected by libc/CMakeLists.txt when the flags enable -fsanitize=address.
//
// The sizes and owners are the sanitizer's (compiler-rt's
// sanitizer/allocator_interface.h): __sanitizer_get_allocated_begin gives
// the start of the live block an address lies in (null for any other
// address), __sanitizer_get_allocated_size a live block's size.
//
// An alignment of 16 is malloc's own. A larger one is a malloc block of
// `bytes + alignment` bytes, handed out at its first address of that
// alignment; release and usable_size find the malloc block again through
// __sanitizer_get_allocated_begin and take an address only when it lies
// fewer bytes past that start than its own alignment (its lowest set bit),
// as such an address does. So in this build _aligned_free refuses an
// address in no live block and most addresses inside one, not every one;
// AddressSanitizer reports the rest as they are used. A block from
// _aligned_malloc handed to free is AddressSanitizer's to report.

#include "heap/heap.hpp"

#include <stdint.h>
#include <stdlib.h>

// compiler-rt's declarations (sanitizer/allocator_interface.h), repeated
// here: the C library is compiled without the compiler's own headers.
extern "C" const void* __sanitizer_get_allocated_begin(const void* pointer);
extern "C" size_t __sanitizer_get_allocated_size(const volatile void* pointer);

namespace stxlib::windows_libc::heap {

namespace {

constexpr size_t malloc_alignment = 16;

// The malloc block `block` was handed out from, or null when allocate did
// not hand `block` out.
const void* start_of(const void* const block) noexcept {
    if (block == nullptr) return nullptr;
    const void* const start = __sanitizer_get_allocated_begin(block);
    if (start == nullptr) return nullptr;
    const uintptr_t address = reinterpret_cast<uintptr_t>(block);
    const uintptr_t offset = address - reinterpret_cast<uintptr_t>(start);
    if (offset == 0) return start;
    const uintptr_t lowest = address & (~address + 1);
    if (lowest <= malloc_alignment || offset >= lowest) return nullptr;
    return start;
}

}  // namespace

void* allocate(const size_t bytes, const size_t alignment) noexcept {
    if (alignment <= malloc_alignment) {
        void* const block = malloc(bytes);
        return block;
    }
    if (bytes > static_cast<size_t>(-1) - alignment) return nullptr;
    void* const start = malloc(bytes + alignment);
    if (start == nullptr) return nullptr;
    const uintptr_t first = reinterpret_cast<uintptr_t>(start);
    const uintptr_t aligned = (first + (alignment - 1)) & ~static_cast<uintptr_t>(alignment - 1);
    return reinterpret_cast<void*>(aligned);
}

// This backend knows no arena: every block is the process's.
void* allocate_for_caller(const size_t bytes, const size_t alignment) noexcept {
    void* const block = allocate(bytes, alignment);
    return block;
}

bool release(void* const block) noexcept {
    const void* const start = start_of(block);
    if (start == nullptr) return false;
    free(const_cast<void*>(start));
    return true;
}

size_t usable_size(const void* const block) noexcept {
    const void* const start = start_of(block);
    if (start == nullptr) return 0;
    const size_t offset = static_cast<size_t>(reinterpret_cast<uintptr_t>(block) - reinterpret_cast<uintptr_t>(start));
    const size_t bytes = __sanitizer_get_allocated_size(start) - offset;
    return bytes;
}

}  // namespace stxlib::windows_libc::heap
