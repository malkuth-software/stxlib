// stx_minmallocpp's host layer on Windows (src/state/stx_minmallocpp/
// os.hpp). The whole host surface of the allocator is here: VirtualAlloc,
// VirtualFree, VirtualQuery, GetSystemInfo, SwitchToThread, abort, and a TLS callback for
// the thread-exit hook, and the process-end query (ntdll's
// RtlDllShutdownInProgress, found with GetModuleHandleW and GetProcAddress).
// kernel32, that one ntdll export and the C runtime's abort only.
//
// Reserving. VirtualAlloc with MEM_RESERVE and PAGE_NOACCESS. Windows
// cannot trim a reservation, so an aligned one is made by reserving
// alignment bytes more, noting the aligned address inside, releasing, and
// reserving exactly there. Another thread can take the address in between
// (VirtualAlloc places a reservation in the lowest hole that fits, so
// threads reserving at once probe the same hole, and each one's probe can
// sit on the address another is about to take, round after round). When
// that happens the reservation is made once more, alignment bytes larger,
// and kept: it holds an aligned run of `bytes` wherever it starts, and the
// slack before and after that run stays reserved with it, address space
// that costs nothing. So a reservation is refused only when the host has
// no free hole of bytes + alignment, never because of other threads'
// reservations, and it takes at most four host calls. Releasing finds the
// reservation's own start with VirtualQuery (AllocationBase), which is the
// block's address unless the reservation was the larger one; a range the
// host shows free, or a start further below the block than the alignment
// reserve could have put between them, is no reservation of ours, and is
// refused rather than freed.
//
// Committing is VirtualAlloc with MEM_COMMIT and PAGE_READWRITE; committed
// pages read as zero. Windows charges commit here, so exhaustion arrives as
// false and reaches the caller as a null allocation. Decommitting is
// VirtualFree with MEM_DECOMMIT.
//
// The thread-exit hook is a TLS callback in .CRT$XLY, which the loader
// calls with DLL_THREAD_DETACH in the context of each thread that exits
// cleanly, as DllMain would be (notes planning/stages/E-thread-records.md,
// section 3, gives the sources). It runs under the loader lock; the
// allocator's work there is its own table edits and VirtualFree, none of
// which waits on a thread that waits on the loader lock. Process
// termination and TerminateThread send no DLL_THREAD_DETACH, which is the
// owner's rule that termination frees nothing.
//
// Process end (the logic review's L-05; the security audit's
// A-stxlib-allocator-state-01-F2). ExitProcess stops every other thread
// where it stands, then calls each module's DLL_PROCESS_DETACH on the
// exiting thread (DllMain's page: lpReserved is non-null "if the process
// is terminating"); a stopped thread may hold an allocator lock that is
// never let go. process_ending() says when that has begun, and the
// allocator then takes no lock (allocator.hpp, "Process end"). It asks
// ntdll's RtlDllShutdownInProgress (Microsoft Learn, "RtlDllShutdownInProgress
// function", devnotes: exported by ntdll.dll, no SDK header, so it is
// looked up by name; TRUE while the process is shutting down). It is taken
// to turn true before the first module's DLL_PROCESS_DETACH, so that a
// module that depends on this one and is detached before it is covered
// too (unconfirmed: the loader's order is not documented; a Windows run is
// to show it). The
// lookup is made once, in this callback's DLL_PROCESS_ATTACH, under the
// loader lock, with GetModuleHandleW on ntdll (always loaded) and
// GetProcAddress, neither of which loads a module. Where the lookup finds
// nothing, this module's own DLL_PROCESS_DETACH with a non-null lpReserved
// sets a flag that says the same from then on. A FreeLibrary of the module
// (lpReserved null) leaves the other threads running and sets nothing.

// Two forms of the callback: MinGW's (MSYS2 CLANG64) and the MSVC target's
// (clang on x86_64- or aarch64-pc-windows-msvc); no other Windows toolchain is supported.

#include "state/stx_minmallocpp/os.hpp"

#include <atomic>
#include <cstdlib>

#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>

namespace stxlib::stx_minmallocpp::os {

namespace {

// RtlDllShutdownInProgress: BOOLEAN NTAPI (void), declared here because no
// SDK header does.
using ShutdownQuery = BOOLEAN(NTAPI*)();

// Set once at process attach; null when ntdll gave nothing.
constinit std::atomic<ShutdownQuery> shutdown_query{nullptr};
static_assert(std::atomic<ShutdownQuery>::is_always_lock_free, "the shutdown query is read without a lock");
// Set at this module's DLL_PROCESS_DETACH when the process is ending.
constinit std::atomic<bool> process_detached{false};

void find_shutdown_query() noexcept {
    const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return;
    const FARPROC found = ::GetProcAddress(ntdll, "RtlDllShutdownInProgress");
    if (found == nullptr) return;
    // Through void*, which Windows' function and data pointers share.
    const ShutdownQuery query = reinterpret_cast<ShutdownQuery>(reinterpret_cast<void*>(found));
    shutdown_query.store(query, std::memory_order_release);
}

void NTAPI thread_callback(PVOID module, const DWORD reason, PVOID reserved) {
    static_cast<void>(module);
    if (reason == DLL_PROCESS_ATTACH) {
        find_shutdown_query();
        return;
    }
    if (reason == DLL_PROCESS_DETACH) {
        if (reserved != nullptr) process_detached.store(true, std::memory_order_release);
        return;
    }
    if (reason == DLL_THREAD_DETACH) thread_ending(nullptr);
}

} // namespace

usize page_bytes() noexcept {
    SYSTEM_INFO information{};
    ::GetSystemInfo(&information);
    const usize result = static_cast<usize>(information.dwPageSize);
    return result;
}

// With STXLIB_MINMALLOCPP_FIXED_REGION the address space comes from the
// fixed block (src/hosted/fixed_region/minmallocpp_os_fixed.cpp) instead.
#if !defined(STXLIB_MINMALLOCPP_FIXED_REGION)
void* reserve(const usize bytes, const usize alignment) noexcept {
    if (bytes > usize_max - alignment) return nullptr;
    const usize span = bytes + alignment;
    const uptr mask = ~static_cast<uptr>(alignment - 1);
    void* const probe = ::VirtualAlloc(nullptr, span, MEM_RESERVE, PAGE_NOACCESS);
    if (probe == nullptr) return nullptr;
    const uptr aligned = (reinterpret_cast<uptr>(probe) + (alignment - 1)) & mask;
    static_cast<void>(::VirtualFree(probe, 0, MEM_RELEASE));
    void* const exact = ::VirtualAlloc(reinterpret_cast<void*>(aligned), bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (exact != nullptr) return exact;
    // Another thread took the address: the larger reservation, kept.
    void* const kept = ::VirtualAlloc(nullptr, span, MEM_RESERVE, PAGE_NOACCESS);
    if (kept == nullptr) return nullptr;
    void* const result = reinterpret_cast<void*>((reinterpret_cast<uptr>(kept) + (alignment - 1)) & mask);
    return result;
}

bool commit(void* const address, const usize bytes) noexcept {
    const bool result = ::VirtualAlloc(address, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
    return result;
}

void decommit(void* const address, const usize bytes) noexcept {
    static_cast<void>(::VirtualFree(address, bytes, MEM_DECOMMIT));
}

bool release(void* const address, const usize bytes, const usize alignment) noexcept {
    static_cast<void>(bytes);
    // The reservation's own start: the address itself, or less than one
    // alignment before it for a reservation kept larger (reserve above).
    MEMORY_BASIC_INFORMATION information{};
    if (::VirtualQuery(address, &information, sizeof(information)) == 0) return false;
    const uptr block = reinterpret_cast<uptr>(address);
    const uptr start = reinterpret_cast<uptr>(information.AllocationBase);
    if (information.State == MEM_FREE || start > block || block - start >= alignment) return false;
    const bool result = ::VirtualFree(information.AllocationBase, 0, MEM_RELEASE) != FALSE;
    return result;
}

// Address space: no bound the allocator plans for (os.hpp).
usize fixed_memory_bytes() noexcept { return 0; }
#endif

void yield() noexcept { static_cast<void>(::SwitchToThread()); }

// std-rules: allow(bare-termination) the allocator's integrity stop: below fail_fast, which must not allocate; integrity_found records why first (os.hpp)
void stop() noexcept { std::abort(); }

bool arm_thread_exit(void* const context) noexcept {
    // The callback below runs for every thread; nothing to arm per thread.
    static_cast<void>(context);
    return true;
}

// The allocator's thread_local pointer is reliable here until the callback
// has run, so there is nothing more to say about a thread.
void* armed_context() noexcept { return nullptr; }

bool thread_has_ended() noexcept { return false; }

// The callback finds the thread's pointer already at the ended sentinel.
void mark_thread_ended() noexcept {}

bool process_ending() noexcept {
    if (process_detached.load(std::memory_order_acquire)) return true;
    const ShutdownQuery query = shutdown_query.load(std::memory_order_acquire);
    const bool result = query != nullptr && query() != FALSE;
    return result;
}

#if defined(STXLIB_STATE_PRIVATE)
void release_thread_exit() noexcept {}
#endif

} // namespace stxlib::stx_minmallocpp::os

// The C library's own copy (src/hosted/windows/libc/heap/minmallocpp.cpp,
// STXLIB_MINMALLOCPP_LIBC_COPY, with the namespace renamed) gives its
// callback another name, so an image holding both copies keeps both
// callbacks.
#if defined(STXLIB_MINMALLOCPP_LIBC_COPY)
#define STXLIB_MINMALLOCPP_TLS_CALLBACK stxlib_libc_minmallocpp_thread_callback
#define STXLIB_MINMALLOCPP_TLS_USED stxlib_libc_minmallocpp_tls_used
#else
#define STXLIB_MINMALLOCPP_TLS_CALLBACK stx_minmallocpp_thread_callback
#define STXLIB_MINMALLOCPP_TLS_USED stx_minmallocpp_tls_used
#endif

#if defined(__MINGW32__)
extern "C" {
extern const IMAGE_TLS_DIRECTORY _tls_used;
// Keeps the C runtime's TLS directory, which holds the callback table, in
// the image.
__attribute__((used)) static const void* const STXLIB_MINMALLOCPP_TLS_USED = &_tls_used;
__attribute__((used, section(".CRT$XLY"))) PIMAGE_TLS_CALLBACK STXLIB_MINMALLOCPP_TLS_CALLBACK =
    &stxlib::stx_minmallocpp::os::thread_callback;
}
#elif defined(_MSC_VER)
// The MSVC target (x86_64- or aarch64-pc-windows-msvc, compiled by clang): the same
// callback in the Microsoft C runtime's spelling. The TLS directory,
// _tls_used, is the startup objects' (tlssup), kept by an /INCLUDE as the
// callback is; the entry is const data in .CRT$XLY, as in
// thread_exit_windows.cpp.
#pragma comment(linker, "/INCLUDE:_tls_used")
#if defined(STXLIB_MINMALLOCPP_LIBC_COPY)
#pragma comment(linker, "/INCLUDE:stxlib_libc_minmallocpp_thread_callback")
#else
#pragma comment(linker, "/INCLUDE:stx_minmallocpp_thread_callback")
#endif
extern "C" {
#pragma const_seg(".CRT$XLY")
extern const PIMAGE_TLS_CALLBACK STXLIB_MINMALLOCPP_TLS_CALLBACK;
const PIMAGE_TLS_CALLBACK STXLIB_MINMALLOCPP_TLS_CALLBACK = &stxlib::stx_minmallocpp::os::thread_callback;
#pragma const_seg()
}
#else
#error "stx_minmallocpp on Windows is written for MinGW (MSYS2 CLANG64) and the MSVC target only"
#endif
