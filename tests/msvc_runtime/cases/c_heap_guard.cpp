// The heap refuses every pointer it did not hand out, before it reads,
// copies or writes through it: free of a pointer into a block, of a block
// already freed and of memory on the stack; realloc of a freed block;
// _msize of a pointer into a block; _aligned_free of a pointer into an
// aligned block. Each ends the process by __fastfail
// (STATUS_STACK_BUFFER_OVERRUN), never corrupts it. Each runs in a child
// (this program with the case's name); the parent prints how each child
// ended. A control child, legal use only, must end normally. The parent
// also checks what the heap promises: _msize is at least the size asked
// for, and _aligned_malloc, _aligned_realloc and realloc keep every
// alignment from 16 bytes to 64 KiB. The class: a heap entry that trusts a
// pointer the allocator's own records do not vouch for, and a block whose
// size or alignment falls short of the request
// (src/hosted/windows/libc/memory.cpp). On the default heap; the process
// heap (STXLIB_LIBC_HEAP=process) gives no alignment above 16.
//
// The same refusals hold at process end, when ExitProcess has stopped the
// other threads and the allocator takes no lock: the "-at-end" cases
// return from main and misuse the heap from this program's TLS callback at
// DLL_PROCESS_DETACH: free of a process-heap block (memory another
// allocator owns, as another image's block is), free of a block twice,
// and free twice of a block too large for the allocator to serve then,
// which comes from the exit arena (src/hosted/windows/libc/heap/
// minmallocpp.cpp, "Process end"). The class: a heap that stops checking
// once the process is ending.

#include "case_support.hpp"

#include <malloc.h>
#include <stdint.h>
#include <string.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace {

constexpr DWORD fast_fail_status = 0xC0000409u;

// Which "-at-end" case the TLS callback runs; 0 for none. Set by the child
// before main returns.
int ending_case = 0;

// The same pointer, which the compiler can no longer follow to its malloc.
// Without this an optimised build removes a block that is only allocated
// and released, both releases with it, and the case tests nothing.
void* unseen(void* const block) {
    void* volatile kept = block;
    void* const result = kept;
    return result;
}

// One "-at-end" case's misuse, from the TLS callback. Returning means the
// heap accepted the pointer; the child then ends with status 0.
void misuse_at_end(const int which) {
    if (which == 1) {
        void* const foreign = HeapAlloc(GetProcessHeap(), 0, 256);
        if (foreign != nullptr) free(unseen(foreign));
    }
    if (which == 2) {
        void* const block = unseen(malloc(256));
        free(block);
        free(block);
    }
    if (which == 3) {
        // Every path the allocator has for this size takes a lock, so once
        // the process is ending the exit arena serves it.
        void* const block = unseen(malloc(5000000));
        free(block);
        free(block);
    }
}

void NTAPI at_end(PVOID const module, const DWORD reason, PVOID const reserved) {
    static_cast<void>(module);
    static_cast<void>(reserved);
    if (reason == DLL_PROCESS_DETACH && ending_case != 0) misuse_at_end(ending_case);
}

// Each case hands one heap entry a pointer it must refuse; returning from
// it means the entry accepted the pointer.
void misuse(const char* const name) {
    unsigned char* const block = static_cast<unsigned char*>(unseen(malloc(256)));
    unsigned char* const other = static_cast<unsigned char*>(unseen(malloc(256)));
    if (block == nullptr || other == nullptr) _exit(2);
    memset(block, 0x5A, 256);
    const char* const at_end_names[] = {"free-foreign-at-end", "free-twice-at-end", "free-arena-twice-at-end"};
    for (int index = 0; index < 3; ++index) {
        if (strcmp(name, at_end_names[index]) == 0) {
            ending_case = index + 1;
            return;
        }
    }
    if (strcmp(name, "control") == 0) {
        unsigned char* grown = static_cast<unsigned char*>(realloc(block, 4096));
        if (grown == nullptr || grown[255] != 0x5A || _msize(grown) < 4096) _exit(4);
        grown = static_cast<unsigned char*>(realloc(grown, 16));
        if (grown == nullptr || grown[15] != 0x5A || _msize(grown) < 16) _exit(4);
        free(grown);
        void* const aligned = _aligned_malloc(100, 4096);
        if (aligned == nullptr || (reinterpret_cast<uintptr_t>(aligned) & 4095) != 0) _exit(4);
        _aligned_free(aligned);
        free(other);
        _exit(0);
    }
    if (strcmp(name, "free-interior") == 0) free(block + 32);
    if (strcmp(name, "free-twice") == 0) {
        free(other);
        free(other);
    }
    if (strcmp(name, "free-stack") == 0) {
        alignas(64) unsigned char stack[64] = {};
        free(unseen(stack));
    }
    if (strcmp(name, "realloc-freed") == 0) {
        free(other);
        static_cast<void>(realloc(other, 1 << 16));
    }
    if (strcmp(name, "realloc-interior") == 0) static_cast<void>(realloc(block + 48, 8));
    if (strcmp(name, "msize-interior") == 0) static_cast<void>(_msize(block + 48));
    if (strcmp(name, "aligned-free-interior") == 0) {
        unsigned char* const aligned = static_cast<unsigned char*>(unseen(_aligned_malloc(256, 64)));
        if (aligned == nullptr) _exit(2);
        _aligned_free(aligned + 64);
    }
    _exit(1);
}

bool aligned_to(const void* const block, const size_t alignment) {
    const bool result = (reinterpret_cast<uintptr_t>(block) & (alignment - 1)) == 0;
    return result;
}

// _msize at least the request, at every size from 0 to past a huge block.
int sizes_hold() {
    const size_t sizes[] = {0, 1, 15, 16, 17, 100, 129, 1000, 4097, 65537, 524289, 600000, 5000000, 40000000};
    int wrong = 0;
    for (const size_t size : sizes) {
        void* const block = malloc(size);
        if (block == nullptr || _msize(block) < size) wrong = wrong + 1;
        free(block);
    }
    return wrong;
}

// Every alignment from 16 to 64 KiB, through _aligned_malloc, a growing and
// a shrinking _aligned_realloc, with _msize at least each request.
int alignments_hold() {
    int wrong = 0;
    for (size_t alignment = 16; alignment <= 65536; alignment = alignment * 2) {
        const size_t sizes[] = {1, 100, 5000, 300000};
        for (const size_t size : sizes) {
            void* block = _aligned_malloc(size, alignment);
            if (block == nullptr || !aligned_to(block, alignment) || _msize(block) < size) {
                wrong = wrong + 1;
                _aligned_free(block);
                continue;
            }
            block = _aligned_realloc(block, size * 3, alignment);
            if (block == nullptr || !aligned_to(block, alignment) || _msize(block) < size * 3) wrong = wrong + 1;
            if (block != nullptr) block = _aligned_realloc(block, 1, alignment);
            if (block == nullptr || !aligned_to(block, alignment)) wrong = wrong + 1;
            _aligned_free(block);
        }
    }
    return wrong;
}

// Runs this program with one case's name and returns its exit status.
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
    if (argc >= 2) {
        // Only an "-at-end" case returns: it misuses the heap at detach.
        misuse(argv[1]);
        return 0;
    }
    const char* const cases[] = {
        "free-interior",
        "free-twice",
        "free-stack",
        "realloc-freed",
        "realloc-interior",
        "msize-interior",
        "aligned-free-interior",
        "free-foreign-at-end",
        "free-twice-at-end",
        "free-arena-twice-at-end",
    };
    int wrong = 0;
    const DWORD control = run_child("control");
    SAYF("control: %s", control == 0 ? "ended normally" : "failed");
    if (control != 0) wrong = wrong + 1;
    for (const char* const name : cases) {
        const DWORD status = run_child(name);
        const bool refused = status == fast_fail_status;
        SAYF("%s: %s", name, refused ? "ended by fastfail" : "accepted");
        if (!refused) wrong = wrong + 1;
    }
    const int short_sizes = sizes_hold();
    SAYF("_msize: %s", short_sizes == 0 ? "at least every request" : "short");
    const int misaligned = alignments_hold();
    SAYF("alignments 16 to 65536: %s", misaligned == 0 ? "all held" : "not held");
    wrong = wrong + short_sizes + misaligned;
    return wrong == 0 ? 0 : 1;
}

// This program's TLS callback (at_end), in the MSVC target's spelling, as
// src/hosted/windows/minmallocpp_os_windows.cpp places the allocator's: const
// data in .CRT$XLY, kept with the TLS directory by /INCLUDE.
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:c_heap_guard_at_end_callback")
extern "C" {
#pragma const_seg(".CRT$XLY")
extern const PIMAGE_TLS_CALLBACK c_heap_guard_at_end_callback;
const PIMAGE_TLS_CALLBACK c_heap_guard_at_end_callback = &at_end;
#pragma const_seg()
}
