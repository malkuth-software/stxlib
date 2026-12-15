// The library of tests/allocator_exit_tests.cpp (tests/allocator_exit.hpp).
//
// The logic review's L-05 (src/hosted/windows/minmallocpp_os_windows.cpp):
// when a Windows process ends, the host stops every other thread where it
// stands, possibly inside an allocator lock, and then detaches each library.
// A release or slow-path allocation made during that detach would wait for
// ever on the stopped thread's lock. The workers here keep the allocator's
// locks busy until the end; the destructor of `detach_check` runs during this
// library's detach (MinGW runs a library's static destructors from its
// DLL_PROCESS_DETACH) and takes every path that locks.
//
// Once the process is ending the allocator may refuse (a null block) rather
// than take a lock, so the destructor counts refusals instead of failing on
// them: what it checks is that every call returns. It writes
// "ok <refused>" to the marker, and on Windows also what
// RtlDllShutdownInProgress (ntdll, looked up by name) said at the start of
// this library's DLL_PROCESS_DETACH and in the destructor, and whether the
// detach's reserved argument was non-null (Microsoft's DllMain page: non-null
// when the process is terminating), as " shutdown=<at detach>,<in destructor>
// reserved=<0|1>". The STXlib fix for L-05 assumes the first value is 1
// during a normal ExitProcess.
//
// The C library at detach. Before any file is opened there, the C library's
// own allocation family is exercised: malloc at a small, a medium and a huge
// size, calloc, realloc growing and shrinking, the usable size, a 64 KiB
// aligned block, strdup and operator new. The class: a C library whose heap
// refuses at process end what its own callers (fopen, a stream's buffer,
// the C++ library) cannot take as exhaustion; with Windows' own C library
// (own-libc-win) every allocation there failed, because the detaching
// thread had nothing cached in this image (src/hosted/windows/libc/heap/
// minmallocpp.cpp, "Process end"). Each step that returns null, loses
// contents, or reports fewer usable bytes than asked for sets a bit; any
// bit makes the marker "libc <bits>" instead of "ok", which the host counts
// as a child without the marker. On Windows the steps run first thing in
// DLL_PROCESS_DETACH, so no fopen there has allocated before them.

#include "allocator_exit.hpp"

#include "stxlib/memory.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>

#if defined(_WIN32) || defined(__linux__)
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#elif defined(__FreeBSD__)
#include <malloc_np.h>
#endif

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

using stxlib::u32;
using stxlib::usize;

constexpr usize ring_slots = 64;
constexpr usize marker_capacity = 1024;

// Sizes across the small and medium classes, a singleton (the structure
// lock and a host reservation) and zero.
constexpr usize worker_sizes[] = {48, 1000, 70000, 3000000, 16, 0, 520000, 256};
constexpr usize worker_size_count = sizeof(worker_sizes) / sizeof(worker_sizes[0]);

// RtlDllShutdownInProgress's answer: -1 unknown (not Windows, or not found),
// else 0 or 1.
int shutdown_in_progress() noexcept {
#if defined(_WIN32)
    // ntdll exports it (undocumented in the SDK headers): BOOLEAN NTAPI (void).
    using ShutdownQuery = BOOLEAN(NTAPI*)();
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return -1;
    const FARPROC found = GetProcAddress(ntdll, "RtlDllShutdownInProgress");
    if (found == nullptr) return -1;
    ShutdownQuery query = nullptr;
    static_assert(sizeof(query) == sizeof(found), "function pointers share one representation");
    std::memcpy(&query, &found, sizeof(query));
    const int result = query() != 0 ? 1 : 0;
    return result;
#else
    return -1;
#endif
}

// Written by DllMain at DLL_PROCESS_DETACH, read by the destructor after it
// (MinGW's DLL entry calls DllMain before the library's destructors).
int shutdown_at_detach = -1;
int reserved_at_detach = -1;
// The C library steps' bits, once run (libc_steps); -1 until then.
long libc_failures = -1;

// The C library's usable size of a block from its malloc family, or
// `asked` where the host has no such call (then only null is checked).
usize usable_bytes(void* const block, const usize asked) noexcept {
#if defined(_WIN32)
    static_cast<void>(asked);
    const usize result = _msize(block);
#elif defined(__APPLE__)
    static_cast<void>(asked);
    const usize result = malloc_size(block);
#elif defined(__linux__) || defined(__FreeBSD__)
    static_cast<void>(asked);
    const usize result = malloc_usable_size(block);
#else
    static_cast<void>(block);
    const usize result = asked;
#endif
    return result;
}

bool all_bytes(const unsigned char* const block, const usize count, const unsigned char value) noexcept {
    for (usize index = 0; index < count; ++index) {
        if (block[index] != value) return false;
    }
    return true;
}

// The C library's allocation family, each step's failure one bit.
long libc_steps() noexcept {
    long failed = 0;
    constexpr usize malloc_sizes[] = {100, 70000, 3000000};
    for (usize index = 0; index < 3; ++index) {
        const usize size = malloc_sizes[index];
        unsigned char* const block = static_cast<unsigned char*>(std::malloc(size));
        if (block == nullptr || usable_bytes(block, size) < size) failed = failed | (1L << index);
        if (block != nullptr) std::memset(block, 0x5A, size);
        std::free(block);
    }
    constexpr usize calloc_count = 10;
    constexpr usize calloc_size = 100;
    unsigned char* const zeroed = static_cast<unsigned char*>(std::calloc(calloc_count, calloc_size));
    if (zeroed == nullptr || !all_bytes(zeroed, calloc_count * calloc_size, 0) ||
        usable_bytes(zeroed, calloc_count * calloc_size) < calloc_count * calloc_size) {
        failed = failed | (1L << 3);
    }
    std::free(zeroed);
    constexpr usize first = 256;
    constexpr usize grown_size = 70000;
    constexpr usize shrunk_size = 16;
    unsigned char* block = static_cast<unsigned char*>(std::malloc(first));
    if (block == nullptr) {
        failed = failed | (1L << 4);
    } else {
        std::memset(block, 0x5A, first);
        unsigned char* const grown = static_cast<unsigned char*>(std::realloc(block, grown_size));
        if (grown == nullptr || !all_bytes(grown, first, 0x5A) || usable_bytes(grown, grown_size) < grown_size) {
            failed = failed | (1L << 5);
        }
        if (grown != nullptr) block = grown;
        unsigned char* const shrunk = static_cast<unsigned char*>(std::realloc(block, shrunk_size));
        if (shrunk == nullptr || !all_bytes(shrunk, shrunk_size, 0x5A) || usable_bytes(shrunk, shrunk_size) < shrunk_size) {
            failed = failed | (1L << 6);
        }
        if (shrunk != nullptr) block = shrunk;
        std::free(block);
    }
    constexpr usize aligned_alignment = 65536;
    constexpr usize aligned_size = 1000;
#if defined(_WIN32)
    void* const aligned = _aligned_malloc(aligned_size, aligned_alignment);
#else
    // aligned_alloc's size is a multiple of the alignment (C17 7.22.3.1).
    void* const aligned = std::aligned_alloc(aligned_alignment, aligned_alignment);
#endif
    if (aligned == nullptr || (reinterpret_cast<std::uintptr_t>(aligned) & (aligned_alignment - 1)) != 0 ||
        usable_bytes(aligned, aligned_size) < aligned_size) {
        failed = failed | (1L << 7);
    }
#if defined(_WIN32)
    _aligned_free(aligned);
#else
    std::free(aligned);
#endif
    const char* const text = "allocator_exit";
#if defined(_WIN32)
    char* const copy = _strdup(text);
#else
    char* const copy = strdup(text);
#endif
    if (copy == nullptr || std::strcmp(copy, text) != 0) failed = failed | (1L << 8);
    std::free(copy);
    constexpr usize new_size = 3000;
    void* const made = ::operator new(new_size, std::nothrow);
    if (made == nullptr) failed = failed | (1L << 9);
    ::operator delete(made);
    return failed;
}

void worker(const u32 seed) noexcept {
    void* ring[ring_slots] = {};
    usize step = seed;
    for (;;) {
        const usize slot = step % ring_slots;
        stxlib::memory::release(ring[slot]);
        const usize size = worker_sizes[(step / 3) % worker_size_count];
        ring[slot] = stxlib::memory::allocate(size, 16);
        if (ring[slot] != nullptr && size > 0) static_cast<char*>(ring[slot])[0] = 1;
        step = step + 7;
    }
}

struct DetachCheck final {
    char marker[marker_capacity] = {};

    DetachCheck() noexcept = default;
    DetachCheck(const DetachCheck&) = delete;
    DetachCheck& operator=(const DetachCheck&) = delete;

    ~DetachCheck() {
        if (marker[0] == '\0') return;
        const int shutdown_in_destructor = shutdown_in_progress();
        if (libc_failures < 0) libc_failures = libc_steps();
        u32 refused = 0;
        for (const usize size : worker_sizes) {
            void* const block = stxlib::memory::allocate(size, 64);
            if (block == nullptr && size > 0) refused = refused + 1;
            stxlib::memory::release(block);
        }
        std::FILE* const file = std::fopen(marker, "wb");
        if (file == nullptr) std::abort();
        if (libc_failures != 0) static_cast<void>(std::fprintf(file, "libc %ld ", libc_failures));
        static_cast<void>(std::fprintf(file, "ok %u shutdown=%d,%d reserved=%d", refused, shutdown_at_detach,
                                       shutdown_in_destructor, reserved_at_detach));
        static_cast<void>(std::fclose(file));
    }
};

DetachCheck detach_check;

} // namespace

#if defined(_WIN32)
extern "C" BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    static_cast<void>(module);
    if (reason == DLL_PROCESS_DETACH) {
        shutdown_at_detach = shutdown_in_progress();
        reserved_at_detach = reserved != nullptr ? 1 : 0;
        // Before the early marker's fopen, so that nothing has allocated in
        // this image during the detach yet.
        if (detach_check.marker[0] != '\0') libc_failures = libc_steps();
        // Also written at once, before any allocation, so the values are
        // known even when the destructor that follows does not return.
        if (detach_check.marker[0] != '\0') {
            char early[marker_capacity + 8] = {};
            static_cast<void>(std::snprintf(early, sizeof(early), "%s.detach", detach_check.marker));
            std::FILE* const file = std::fopen(early, "wb");
            if (file != nullptr) {
                static_cast<void>(std::fprintf(file, "shutdown=%d reserved=%d", shutdown_at_detach, reserved_at_detach));
                static_cast<void>(std::fclose(file));
            }
        }
    }
    return TRUE;
}
#endif

namespace stxlib_allocator_exit {

u32 start_workers(const u32 count) noexcept {
    u32 started = 0;
    for (u32 index = 0; index < count; ++index) {
        std::thread thread(worker, index * 13 + 1);
        thread.detach();
        started = started + 1;
    }
    return started;
}

void arm_detach_check(const char* const path) noexcept {
    const usize length = std::strlen(path);
    if (length >= marker_capacity) std::abort();
    std::memcpy(detach_check.marker, path, length + 1);
}

} // namespace stxlib_allocator_exit
