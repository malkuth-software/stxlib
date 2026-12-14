// Two images, each with the C library: each image's blocks may be read and
// written by the other and are released by the image that allocated them
// (the rule for separate static runtimes, which the oracle's one ucrtbase
// heap also satisfies), output from both arrives in program order when
// each flushes, and exit runs the program's atexit functions, then the
// DLL's as it unloads. The class: per-image state leaking into another
// image (heap headers, exit order).

#include "case_support.hpp"
#include "c_dll_shared.hpp"

#include <string.h>

namespace {

void program_at_exit() {
    fputs("program: atexit ran\n", stdout);
    fflush(stdout);
}

} // namespace

int main() {
    atexit(program_at_exit);
    library_register_exit();
    int wrong = 0;
    for (size_t size = 1; size < 70000; size = size * 3 + 1) {
        // The DLL allocates, the program reads and writes, the DLL releases.
        unsigned char* const from_library = static_cast<unsigned char*>(library_allocate(size));
        if (from_library == nullptr || from_library[size - 1] != 0x5A) {
            wrong = wrong + 1;
        } else {
            memset(from_library, 0xA5, size);
            if (library_check(from_library, size) == 0) wrong = wrong + 1;
        }
        library_release(from_library);
        // The program allocates, the DLL reads, the program releases.
        unsigned char* const from_program = static_cast<unsigned char*>(malloc(size));
        if (from_program == nullptr) {
            wrong = wrong + 1;
            continue;
        }
        memset(from_program, 0xA5, size);
        if (library_check(from_program, size) == 0) wrong = wrong + 1;
        free(from_program);
    }
    SAYF("program: cross-image blocks wrong %d", wrong);
    library_say("library: says this second");
    say("program: says this third");
    return wrong == 0 ? 0 : 1;
}
