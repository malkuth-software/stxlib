// The C library's heap in an AddressSanitizer build: compiler-rt's
// allocator owns malloc, calloc, realloc, free and _msize (memory.cpp does
// not define them then, STXLIB_LIBC_SANITIZER_ALLOCATOR), and the aligned
// family's blocks come from its malloc, so the sanitizer sees every block.
// Selected by libc/CMakeLists.txt when the flags enable -fsanitize=address.
//
// owns asks the sanitizer (__sanitizer_get_ownership, compiler-rt's
// sanitizer/allocator_interface.h: true for the start of a live block of
// its allocator). release always returns true (heap/heap.hpp): free reports
// and stops on a block the sanitizer did not hand out.

#include "heap/heap.hpp"

#include <stdlib.h>

// compiler-rt's declaration (sanitizer/allocator_interface.h), repeated
// here: the C library is compiled without the compiler's own headers.
extern "C" int __sanitizer_get_ownership(const volatile void* pointer);

namespace stxlib::windows_libc::heap {

void* allocate(const size_t bytes) noexcept {
    void* const block = malloc(bytes);
    return block;
}

bool owns(const void* const block) noexcept {
    const bool result = __sanitizer_get_ownership(block) != 0;
    return result;
}

bool release(void* const block) noexcept {
    free(block);
    return true;
}

}  // namespace stxlib::windows_libc::heap
