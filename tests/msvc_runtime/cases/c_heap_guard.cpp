// The heap refuses every pointer it did not hand out, before it reads a
// size, copies or writes: free, realloc (shrinking and growing), _msize and
// _aligned_free of a pointer into a block, of a block already freed, of a
// block whose header a stray write changed, of a header copied below
// another address, and of memory that never came from the heap each end
// the process by __fastfail (STATUS_STACK_BUFFER_OVERRUN), never corrupt
// it. Each forgery runs in a child (this program with the forgery's name);
// the parent prints how each child ended. A control child, legal use only,
// must end normally. The class: a heap entry trusting the caller-writable
// header below a block (src/hosted/windows/libc/memory.cpp).

#include "case_support.hpp"

#include <malloc.h>
#include <stdint.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace {

constexpr DWORD fast_fail_status = 0xC0000409u;

// A block's 16 bytes below it, copied 32 bytes into the block, so that the
// pointer 48 bytes in has a header that was valid for another address.
unsigned char* copied_header(unsigned char* const block) {
    memcpy(block + 32, block - 16, 16);
    return block + 48;
}

// Each forgery hands one heap entry a pointer it must refuse; returning
// from it means the entry accepted the pointer.
void forge(const char* const name) {
    unsigned char* const block = static_cast<unsigned char*>(malloc(256));
    unsigned char* const other = static_cast<unsigned char*>(malloc(256));
    if (block == nullptr || other == nullptr) _exit(2);
    memset(block, 0x5A, 256);
    if (strcmp(name, "control") == 0) {
        unsigned char* grown = static_cast<unsigned char*>(realloc(block, 4096));
        if (grown == nullptr || grown[255] != 0x5A || _msize(grown) != 4096) _exit(4);
        grown = static_cast<unsigned char*>(realloc(grown, 16));
        if (grown == nullptr || _msize(grown) != 16) _exit(4);
        free(grown);
        void* const aligned = _aligned_malloc(100, 4096);
        if (aligned == nullptr || (reinterpret_cast<uintptr_t>(aligned) & 4095) != 0) _exit(4);
        _aligned_free(aligned);
        free(other);
        _exit(0);
    }
    if (strcmp(name, "free-interior") == 0) free(block + 32);
    if (strcmp(name, "free-copied-header") == 0) free(copied_header(block));
    if (strcmp(name, "free-twice") == 0) {
        free(other);
        free(other);
    }
    if (strcmp(name, "free-after-stray-write") == 0) {
        block[-1] = static_cast<unsigned char>(block[-1] ^ 0x01);
        free(block);
    }
    if (strcmp(name, "free-foreign") == 0) {
        alignas(16) unsigned char stack[64] = {};
        memcpy(stack, block - 16, 16);
        free(stack + 16);
    }
    if (strcmp(name, "realloc-shrink-copied-header") == 0) static_cast<void>(realloc(copied_header(block), 8));
    if (strcmp(name, "realloc-grow-copied-header") == 0) static_cast<void>(realloc(copied_header(block), 1 << 20));
    if (strcmp(name, "realloc-freed") == 0) {
        free(other);
        static_cast<void>(realloc(other, 1 << 16));
    }
    if (strcmp(name, "msize-copied-header") == 0) static_cast<void>(_msize(copied_header(block)));
    if (strcmp(name, "aligned-free-interior") == 0) {
        unsigned char* const aligned = static_cast<unsigned char*>(_aligned_malloc(256, 64));
        if (aligned == nullptr) _exit(2);
        _aligned_free(aligned + 64);
    }
    _exit(1);
}

// Runs this program with one forgery's name and returns its exit status.
DWORD run_child(const char* const name) {
    wchar_t path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0) return 0xFFFFFFFFu;
    wchar_t command[2 * MAX_PATH] = {};
    int used = 0;
    command[used++] = L'"';
    for (int index = 0; path[index] != L'\0'; ++index) command[used++] = path[index];
    command[used++] = L'"';
    command[used++] = L' ';
    for (int index = 0; name[index] != '\0'; ++index) command[used++] = static_cast<wchar_t>(name[index]);
    command[used] = L'\0';
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process) == FALSE) {
        return 0xFFFFFFFFu;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD status = 0xFFFFFFFFu;
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return status;
}

} // namespace

int main(const int argc, char** const argv) {
    if (argc >= 2) forge(argv[1]);
    const char* const forgeries[] = {
        "free-interior",
        "free-copied-header",
        "free-twice",
        "free-after-stray-write",
        "free-foreign",
        "realloc-shrink-copied-header",
        "realloc-grow-copied-header",
        "realloc-freed",
        "msize-copied-header",
        "aligned-free-interior",
    };
    int wrong = 0;
    const DWORD control = run_child("control");
    SAYF("control: %s", control == 0 ? "ended normally" : "failed");
    if (control != 0) wrong = wrong + 1;
    for (const char* const name : forgeries) {
        const DWORD status = run_child(name);
        const bool refused = status == fast_fail_status;
        SAYF("%s: %s", name, refused ? "ended by fastfail" : "accepted");
        if (!refused) wrong = wrong + 1;
    }
    return wrong == 0 ? 0 : 1;
}
