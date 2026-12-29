#pragma once

// stx_minmallocpp: STXlib's own allocator, inspired by and derived from
// mimalloc v3, with many features of its own (NOTICE says which are which;
// the owner, 2026-11-15), for stxlib_state's
// allocator calls (state.hpp, AllocatorCalls). layout.hpp, page.hpp,
// region.hpp and heap.hpp state the structure; this is the contract.
//
// Ownership. A block from allocate belongs to its caller until it is passed
// to release, once, from any thread. The allocator owns every byte of
// address space it reserves and returns it to the host only through its own
// calls; it never frees memory it did not reserve.
//
// Failure. Exhaustion (the host refuses address space or memory, or a fixed
// table is full) is a null result at the call and changes nothing else: no
// errno, no output, no waiting, no handler. A release of an address that is
// not the start of a live block is `refused`, decided without reading or
// writing the address or anything near it, in every build. Finding the
// allocator's own state contradicted (a block released twice from two
// threads, seen only when the two releases meet) stops the process.
//
// What it never does: throw, call back into any other code, call a
// new-handler, read the environment, write to a stream, read the clock,
// draw entropy, or make a host call that is a cancellation point (os.hpp).
// It never reads or writes the memory of a block, live or free.
//
// Threads. Any thread may call anything here at any time, including during
// its own exit and after its exit hook has run. A thread's first allocation
// gives it a heap; its normal exit gives that heap's pages up. Process
// termination releases nothing. Not async-signal-safe. Not usable in the
// child of a fork of a multithreaded process.
//
// Process end (Windows; the logic review's L-05, the security audit's
// A-stxlib-allocator-state-01-F2). ExitProcess stops every other thread
// where it stands and then runs the modules' DLL_PROCESS_DETACH code on
// the exiting thread; a stopped thread may hold one of the allocator's
// locks, which nothing will ever let go. Once os::process_ending() says so,
// the allocator takes no lock: allocate still serves a block its common
// path can take (it takes no lock) and returns null for anything else;
// release finishes on its common path, and otherwise refuses what
// usable_size refuses (its tests take no lock) and returns released at
// once, leaving the block where it is; trim and end_thread return having
// given back nothing. The
// memory goes with the process, as termination's rule says (rule 1:
// termination releases nothing). Only the exiting thread runs then, so the
// moment the answer turns true needs no ordering with other threads.
// The host backend is stricter (src/state/allocator.cpp): there every
// allocation fails and every release returns at once, whatever the size
// (memory.hpp, "Process end", compares them).
//
// What has been built, run and proved, and under which sanitizers, is in
// proofs/REPORT.md (stx_minmallocpp) and proofs/ic.

#include "stxlib/types.hpp"

// ic: stxlib::stx_minmallocpp: generated from src/state/stx_minmallocpp/allocator.ic.toml by tools/ic_declarations.py;
// ic: edit the declaration, not these lines. Thread: any, unless a call says otherwise. Identity: block address: the
// ic: start of a live block; a stale one: returns Release::refused, unchanged.
namespace stxlib::stx_minmallocpp {

enum class Release : u8 {
    released = 0,
    // The address is not the start of a live block of this allocator.
    refused = 1,
};

// `size` bytes aligned to `alignment`. A size of zero yields a unique
// block. Null when alignment is not a power of two or exceeds a region
// (1 GiB; 16 MiB with 32-bit addresses, layout.hpp), when size exceeds
// half the address space, or on exhaustion. The contents are
// indeterminate. Blocks of up to 512 KiB with an alignment of up to 64 KiB
// cost a fixed number of steps on the fast path.
// ic: Requires power_of_two(alignment) and alignment <= alignment_limit and size <= largest_request, else returns null,
// ic: unchanged. Fails exhausted (the host refuses address space or memory, or a fixed table is full: a null result,
// ic: nothing else changes), unchanged. Returns void*, owned by the caller.
[[nodiscard]] void* allocate(usize size, usize alignment) noexcept;

// A block and the bytes its caller may use.
struct SizedBlock final {
    void* address;
    usize bytes;
};

// allocate, also giving the block's usable bytes: what usable_size says of
// it, at least `size`. A block of a class has its class's size (at most 25%
// above the request past 128 bytes), a page of one block whole 64 KiB
// slices, a mapping of its own whole host pages. {null, 0} where allocate
// returns null. The fast path is allocate's, returning a value it holds.
// ic: Requires power_of_two(alignment) and alignment <= alignment_limit and size <= largest_request, else returns null,
// ic: unchanged. Fails exhausted (the host refuses address space or memory, or a fixed table is full: {null, 0},
// ic: nothing else changes), unchanged. Returns SizedBlock, owned by the caller.
[[nodiscard]] SizedBlock allocate_at_least(usize size, usize alignment) noexcept;

// Releases a block from allocate. Refuses null, an address outside the
// allocator's address space, an address inside its metadata, an address
// that is not a block's start, and a block that is already free.
// ic: Transfers the block from caller to allocator.
[[nodiscard]] Release release(void* address) noexcept;

// The usable bytes of a live block from allocate: at least the size asked
// for, and every byte of it the caller's. 0 for anything release refuses,
// decided the same way, from the allocator's own page and huge-block
// records, without reading or writing the address or anything near it and
// without a lock. Changes nothing. The answer about a block another thread
// releases or resizes at the same moment may be either.
// ic: Returns usize.
[[nodiscard]] usize usable_size(const void* address) noexcept;

// Grows or shrinks a live block from allocate without moving it, and
// returns its usable bytes after: at least `size` (a size of zero counts
// as one). 0 when it cannot, and then nothing has changed. The block's
// first min(old, new) usable bytes are as they were; bytes it gains are
// indeterminate. The allocator never copies a block: a caller that gets 0
// and still needs the room allocates, copies and releases.
//   - A block of a class: its class's size when `size` fits it, else 0;
//     it never changes.
//   - A page of one block: grows by the free slices that directly follow
//     it in its region, taken under the structure lock, and shrinks by
//     giving its tail slices back; 0 when they are not free, the host
//     refuses memory, or the process is ending ("Process end",
//     above).
//   - A mapping of its own: grows by committing more of the address space
//     it already reserved, and shrinks by decommitting its tail, with the
//     host calls every host has (os.hpp: commit, decommit); 0 beyond the
//     reservation or when the host refuses. Where addresses are wide the
//     reservation is the block's size rounded up to 1 GiB; on wasm32 it is
//     the block's own pages (region.cpp, huge_reservation), so there a
//     mapping shrinks and grows back but never past its first size.
// 0 for anything release refuses, decided as usable_size decides it, and
// for a size above largest_request. The caller owns the block, as for
// release; another thread's usable_size of the block at the same moment
// may give the size before or after.
// ic: Returns usize.
[[nodiscard]] usize resize_in_place(void* address, usize size) noexcept;

// Merges releases from other threads into the calling thread's pages,
// frees its empty pages, and returns idle memory to the host: every region
// left wholly idle is given back whole (region.hpp, "Retiring a region"),
// and the idle units of the others are decommitted. A maintenance call for
// a quiet moment; proportional to the pages the thread owns and to the
// number of regions. A mapping (a request past singleton_limit) whose
// reservation or commit the host refuses retires the wholly idle regions
// too, and is tried once more, so no mapping is refused while idle regions
// hold the room or the committed budget it needs.
void trim() noexcept;

// Gives up the calling thread's heap now, as its exit would: its pages are
// abandoned (or freed if empty) and its slot returned. The thread may go on
// allocating and releasing; it is then served as a thread without a heap.
// For a thread that wants its memory handed on before it exits, and for
// STXlib's own thread-exit hook to call once it replaces the allocator's.
void end_thread() noexcept;

} // namespace stxlib::stx_minmallocpp
