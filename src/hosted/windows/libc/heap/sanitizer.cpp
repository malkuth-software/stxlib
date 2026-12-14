// The C library's heap in an AddressSanitizer build: compiler-rt's
// allocator owns malloc, calloc, realloc, free and _msize (memory.cpp does
// not define them then, STXLIB_LIBC_SANITIZER_ALLOCATOR), and the aligned
// family's blocks come from its malloc, so the sanitizer sees every block.
// Selected by libc/CMakeLists.txt when the flags enable -fsanitize=address.

#include "heap/heap.hpp"

#include <stdlib.h>

namespace stxlib::windows_libc::heap {

void* allocate(const size_t bytes) noexcept {
    void* const block = malloc(bytes);
    return block;
}

bool release(void* const block) noexcept {
    free(block);
    return true;
}

}  // namespace stxlib::windows_libc::heap
