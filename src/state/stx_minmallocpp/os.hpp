#pragma once

// stx_minmallocpp's whole view of the host: address space reserved,
// committed, decommitted and released; a yield; a stop; and the thread-exit
// hook. Implemented once per host family under src/hosted/
// (posix/minmallocpp_os_posix.cpp, windows/minmallocpp_os_windows.cpp; on
// Emscripten the POSIX file without the address space, which
// emscripten/minmallocpp_os_emscripten.cpp gives over linear memory; with
// STXLIB_MINMALLOCPP_FIXED_REGION, every family's file without the address
// space, which fixed_region/minmallocpp_os_fixed.cpp gives from one block), the
// only places that name a host interface (AGENTS.md, "Hard boundaries").
//
// Early exit (AGENTS.md; the owner, 2026-11-15: "allocators must not
// unwind"). The host functions behind this interface are, on POSIX hosts,
// mmap, mprotect, munmap, sched_yield and sysconf, the pthread key calls
// pthread_key_create, pthread_setspecific and pthread_getspecific, and
// abort; on Windows, VirtualAlloc, VirtualFree, GetSystemInfo,
// SwitchToThread, GetModuleHandleW, GetProcAddress, ntdll's
// RtlDllShutdownInProgress and abort; on Emscripten, sbrk in place of
// mmap, mprotect and munmap (minmallocpp_os_emscripten.cpp gives the
// reasons), and emscripten_get_heap_max. None can unwind.
// mmap, mprotect, munmap and sched_yield are in neither list of
// cancellation points (POSIX.1-2024, XSH 2.9.5.2, read 2026-11-15); sysconf
// and the three pthread key calls were not looked up there (unconfirmed).
// abort is called only by stop, which ends the process; it raises SIGABRT,
// so a handler the program installed runs first. The allocator makes each
// call with its tables whole and needs no cancellation guard.
// tools/check_object_surface.py checks this list, as written in
// tools/object_surface/stx_minmallocpp.toml, against the compiled objects.
//
// Nothing here reads the environment, writes to a stream, draws entropy or
// reads the clock.

#include "stxlib/types.hpp"

namespace stxlib::stx_minmallocpp::os {

// The host's page size in bytes: a power of two, or 0 when the host does
// not say. The allocator refuses to start unless it is a power of two no
// larger than a slice (65,536).
[[nodiscard]] usize page_bytes() noexcept;

// Reserves `bytes` of address space at a multiple of `alignment`, with no
// access and no memory behind it. `bytes` and `alignment` are multiples of
// the page size and `alignment` is a power of two. Null when the host
// refuses; that takes a lack of room, never other threads' reservations
// and releases made at the same time. The room asked of the host is a free
// hole of `bytes + alignment` (address space, where addresses are
// reserved; linear memory on the web, where a lost race against another
// caller of the break costs at most one alignment more). At most a fixed
// number of host calls.
[[nodiscard]] void* reserve(usize bytes, usize alignment) noexcept;

// Makes [address, address + bytes), whole pages inside a reservation,
// readable and writable. Pages committed for the first time, or again after
// decommit, read as zero. False when the host refuses (its commit limit);
// the range is then as it was.
[[nodiscard]] bool commit(void* address, usize bytes) noexcept;

// Gives the memory behind [address, address + bytes) back to the host and
// removes access; the address space stays reserved. If the host refuses,
// the range stays committed, which costs memory and breaks nothing: no
// caller relies on the contents of a range it decommitted.
void decommit(void* address, usize bytes) noexcept;

// The bytes every reservation comes from, where that is memory of a size
// fixed for the program's life, for the allocator to plan its book arena
// by (layout.hpp, "The book arena"): the one-thread web build's linear
// memory, which cannot grow; the fixed block's span. 0 where memory can
// grow (the threaded web build) or reservations are address space (POSIX
// hosts, Windows): there no arena is set aside, and a program does not
// start heavier by the books of regions it may never make.
[[nodiscard]] usize fixed_memory_bytes() noexcept;

// Releases a whole reservation made by reserve(bytes, alignment), given
// by the address reserve returned. False, with nothing released, when the
// host shows that the address is not one: the allocator's own state is
// then contradicted (region.cpp, release_reservation).
[[nodiscard]] bool release(void* address, usize bytes, usize alignment) noexcept;

// Address space for a growable block (include/stxlib/growable_block.hpp):
// `bytes`, a multiple of the page size, at a page boundary, as reserve
// gives it. A growable block is reserved for its largest size and then
// committed and decommitted a chunk at a time (commit, decommit), so its
// address never moves; release(address, bytes, page_bytes()) gives it
// back. The fixed-region backend keeps growable blocks in an area of their
// own, outside the region zone, so the heap's regions can neither take nor
// fragment it (minmallocpp_os_fixed.cpp, "The growable area"); every other
// backend takes it as any other reservation.
#if defined(STXLIB_MINMALLOCPP_FIXED_REGION)
[[nodiscard]] void* reserve_growable(usize bytes) noexcept;
#else
[[nodiscard]] inline void* reserve_growable(const usize bytes) noexcept {
    void* const result = reserve(bytes, page_bytes());
    return result;
}
#endif

// Extends the reservation [address, address + bytes), made by reserve or
// reserve_growable, by `more` bytes in place (both multiples of the page
// size): true when [address + bytes, address + bytes + more) is now part of
// it, reserved and, where reservation is memory, committed; false, with
// nothing changed, when it cannot grow where it lies. Only Emscripten's
// linear memory extends (a reservation at the break, or one followed by a
// free run of the layer's list): there a reservation is memory, so a block
// is reserved small and grows; on hosts with address space a block is
// reserved for its largest size at once and never extends.
#if defined(__EMSCRIPTEN__) && !defined(STXLIB_MINMALLOCPP_FIXED_REGION)
[[nodiscard]] bool extend(void* address, usize bytes, usize more) noexcept;
#else
[[nodiscard]] inline bool extend(void* const address, const usize bytes, const usize more) noexcept {
    static_cast<void>(address);
    static_cast<void>(bytes);
    static_cast<void>(more);
    return false;
}
#endif

// Lets another thread run; used only while waiting for a lock.
void yield() noexcept;

// Ends the process abnormally. Called when the allocator finds its own
// state contradicted (a block released twice across threads).
[[noreturn]] void stop() noexcept;

// The thread-exit hook. arm_thread_exit asks the host to call
// thread_ending, on this thread, when it exits normally; false when the
// host cannot (the thread then never gets a heap of its own). On POSIX
// hosts thread_ending receives `context`; on Windows the host's hook runs
// for every thread and passes null. Process termination calls nothing (the
// owner's rule: termination frees nothing). thread_ending is the
// allocator's (allocator.cpp).
//
// To be replaced by one call from stxlib_state's own thread-exit hook once
// the thread records land (notes planning/stages/E-thread-records.md).
[[nodiscard]] bool arm_thread_exit(void* context) noexcept;

// What the calling thread armed and has not yet given up, or null. The
// allocator's thread_local pointer is a cache of this: on a host that
// frees a thread's thread_local storage before its exit hook runs
// (suspected of macOS), the pointer reads as fresh again while the thread
// still has a heap, and this says so.
[[nodiscard]] void* armed_context() noexcept;

// True once the calling thread's exit hook has run, for as long as the
// host keeps saying so. Such a thread is given no new heap.
[[nodiscard]] bool thread_has_ended() noexcept;

// Tells the host that the calling thread has given up what it armed, so
// the hook will not be called with it (end_thread, allocator.hpp).
void mark_thread_ended() noexcept;

#if defined(STXLIB_STATE_PRIVATE)
// A private module's end (heap.cpp, release_module): the host forgets the
// thread-exit hook, so that no thread exiting after the unload calls into
// the module. POSIX: the key is deleted; Windows: nothing (the hook is a
// TLS callback of the image).
void release_thread_exit() noexcept;
#endif

// True once the process has begun to end in a way that stops its other
// threads where they stand (Windows: ExitProcess, which stops every other
// thread before it sends DLL_PROCESS_DETACH). A stopped thread may hold an
// allocator lock for ever, so from then on the allocator takes none: its
// slow paths refuse instead (allocator.hpp, "Process end"). False for the
// whole run on POSIX hosts and Emscripten, where exit leaves the other
// threads running until the process is gone. Takes no lock and calls
// nothing that can wait or exit early.
#if defined(_WIN32)
[[nodiscard]] bool process_ending() noexcept;
#else
[[nodiscard]] inline bool process_ending() noexcept { return false; }
#endif

#if defined(__EMSCRIPTEN__) && !defined(STXLIB_MINMALLOCPP_FIXED_REGION)
// What reserve has done since the program began (minmallocpp_os_emscripten.cpp):
// every reservation is linear memory for the page's life, so these are its
// census. A reservation is zeroed only when its range may have been written.
// The free list now: its ranges and their bytes (memory reserved once and
// released, held for the next reservation), and the bytes no range could
// record (none by construction: every piece is whole granules); and the
// free list's largest range, found by a walk of the list (a diagnostic's,
// not a hot path's).
struct ReserveCounts final {
    usize reservations{0};
    usize reserved_bytes{0};
    usize largest_reservation{0};
    usize zeroed_reservations{0};
    usize zeroed_bytes{0};
    usize listed_ranges{0};
    usize listed_bytes{0};
    usize unrecorded_bytes{0};
    usize largest_listed{0};
};
[[nodiscard]] ReserveCounts reserve_counts() noexcept;
#endif

#if defined(STXLIB_MINMALLOCPP_FIXED_REGION)
// The fixed-region backend's own calls (src/hosted/fixed_region/
// minmallocpp_os_fixed.cpp, STXC G1), which then provides reserve, commit,
// decommit and release above in place of the family's file.
//
// The bytes committed now, and the most the block ever commits (the build's
// STXLIB_MINMALLOCPP_FIXED_BYTES): commit refuses past it.
[[nodiscard]] usize fixed_region_committed() noexcept;
[[nodiscard]] usize fixed_region_budget() noexcept;
// The size of the growable area (the build's
// STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES, whole granules; 0 when the
// build gives none, and growable blocks then share the heap's space).
[[nodiscard]] usize fixed_region_growable_area() noexcept;
// The bytes a block given by main must hold (main placement only).
[[nodiscard]] usize fixed_region_span() noexcept;
// Main placement: the block, given once before the first allocation; false
// in any other placement, when given twice or when too small.
[[nodiscard]] bool give_fixed_region_block(void* memory, usize bytes) noexcept;
// The allocator took an idle unit back into use without a commit
// (region.cpp, commit_run): the block's peak in use (fixed_region_usage) is
// brought up to date, as commit does.
void fixed_region_note_use() noexcept;
#endif

} // namespace stxlib::stx_minmallocpp::os

namespace stxlib::stx_minmallocpp {

// Called by the host layer at a thread's normal exit, with the context the
// thread armed or null (os::arm_thread_exit). Abandons the thread's pages
// and frees its heap slot.
void thread_ending(void* context) noexcept;

// The bytes of every region's idle units: committed, with no slice in use
// (region.hpp, "Commit units"). A relaxed read of one counter, which
// region.cpp keeps beside each region's own count under the structure
// lock; the fixed-region backend subtracts it from what it has committed
// for the block's in-use figure.
[[nodiscard]] usize idle_unit_bytes() noexcept;

// The size of the most recent request the allocator refused for want of
// memory, after its trim and retry (heap.hpp, reclaim_after_refusal); 0
// before any. refill and allocate_general (allocator.cpp) note it, a class
// refill as the class's block size; region.cpp keeps it, one relaxed word,
// so with several threads it is the latest of theirs. The fixed-region
// backend reports it (stxlib/fixed_region.hpp, FixedRegionUsage).
void note_refused_request(usize bytes) noexcept;
[[nodiscard]] usize refused_request_bytes() noexcept;

} // namespace stxlib::stx_minmallocpp
