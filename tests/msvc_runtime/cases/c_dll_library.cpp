// The library half of c_dll: a DLL with its own copy of STXlib's C library
// (each image links it statically), or the program's shared UCRT under the
// oracle.

#define C_DLL_LIBRARY
#include "c_dll_shared.hpp"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

void library_at_exit() {
    fputs("library: atexit ran\n", stdout);
    fflush(stdout);
}

} // namespace

C_DLL_API void* library_allocate(const size_t size) {
    char* const block = static_cast<char*>(malloc(size));
    if (block != nullptr) memset(block, 0x5A, size);
    return block;
}

C_DLL_API void library_release(void* const block) {
    free(block);
}

C_DLL_API int library_check(const void* const block, const size_t size) {
    const unsigned char* const bytes = static_cast<const unsigned char*>(block);
    for (size_t index = 0; index < size; ++index) {
        if (bytes[index] != 0xA5) return 0;
    }
    return 1;
}

C_DLL_API void library_register_exit() {
    atexit(library_at_exit);
}

C_DLL_API void library_say(const char* const text) {
    fputs(text, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}
