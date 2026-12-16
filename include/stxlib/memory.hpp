#pragma once

// STXlib's allocator, used by name, ported from stx_auxlib's memory module
// (stx_auxlib 08c8132, include/stx_auxlib/memory.hpp,
// docs/ALLOCATOR_OWNERSHIP.md). Code that wants its storage from STXlib
// (owned buffers, arenas, pools held by explicit owners) calls allocate and
// release here. Nothing is redirected to it: operator new and delete,
// malloc and free stay the toolchain's, in this program and in every module
// it loads (AGENTS.md: no global allocator is imposed on foreign code).
//
// Ownership boundary (owner, 2026-11-02): only our code allocates from this
// allocator, and only our code releases to it. A block from here is never
// handed to free, operator delete or a foreign library's release call, and
// a block from anywhere else is never passed to release.
//
// "Us" is STXlib as a whole, not one module: the allocator lives in
// stxlib_state (src/state/allocator.cpp), so a block allocated by STXlib's
// code in one module (a shared library, a DLL, the executable) may be
// released by STXlib's code in any other (the coordinator's application of
// the owner's model, 2026-11-13). On Windows that also keeps every block in
// one heap, where each module linking the static C runtime has its own.
//
// Growth (allocate_at_least, resize_in_place): a caller that grows storage
// asks for the block's usable bytes with allocate_at_least, and first tries
// to grow its block where it lies with resize_in_place, so that it moves
// its contents only when the block cannot grow. Both are exact answers of
// the backend: stx_minmallocpp gives a class block's class size, the slices
// of a page of one block, a mapping's committed pages; the host backend
// gives the size asked for and never resizes (0).
//
// Backend (STXLIB_ALLOCATOR, CMakeLists.txt): STXlib's own allocator,
// stx_minmallocpp (src/state/stx_minmallocpp), by default, Emscripten
// included; the host's C library in sanitizer builds, or when chosen.
// backend() says which is linked.
//
// Ownership tags (STXLIB_ALLOCATION_TAGS, CMakeLists.txt: by default on in
// Debug and sanitizer builds and in every build with the host backend, so
// a release is checked whichever backend is linked; security audit
// 2026-11-15, A-stxlib-include-01-F11): release ends the process with a report when given a
// block that is not from allocate or was already released, and a foreign
// free of a block from allocate is handed an address no allocation starts
// at. Release decides whether an address can be one of its blocks before it
// reads any byte at or around it, so a foreign address is refused without
// touching that memory: by a registry of live blocks with the host backend
// (allocator.cpp states the argument). stx_minmallocpp needs no tag: it
// refuses anything that is not a live block of its own, in every build.
// tags_checked() says whether this build checks.
//
// Process end (Windows; the security audit's A-stxlib-allocator-state-01-F2,
// confirmed on Windows hardware at 03a7630). Once ExitProcess has stopped
// the other threads (DLL_PROCESS_DETACH time), the allocator takes none of
// its locks, which a stopped thread may hold for ever. What allocate and
// release then do depends on the backend:
// - host (always tagged by default): every allocation returns null and
//   every release returns at once, whatever the size, leaving the block in
//   place (src/state/allocator.cpp, "Process end");
// - stx_minmallocpp (the default): an allocation its lock-free common path
//   can serve from the thread's own cached blocks still succeeds, any other
//   returns null; a release its common path can finish still frees the
//   block, one of an address that is no live block is refused as before,
//   any other returns at once and leaves the block in place
//   (src/state/stx_minmallocpp/allocator.hpp, "Process end"). Only blocks
//   the calling thread already has cached can be served: a thread that
//   never allocated before (its heap is the unbound sentinel, with nothing
//   cached) gets null for every size, as does any request whose class the
//   thread holds no free block of. Detach code usually runs on the thread
//   that called ExitProcess, which may never have allocated through
//   STXlib; then every allocation fails there, as on the host backend
//   (tests/allocator_exit_library.cpp is such a case);
// - host with the tags turned OFF: no lock of STXlib's is taken, and malloc
//   and free behave as the C runtime makes them.
// Either way nothing waits, and nothing more is given back: termination
// releases nothing. On POSIX hosts and Emscripten none of this happens.
//
// The block contents are indeterminate; Buffer (buffer.hpp) is the owner
// that initialises them.

#include "stxlib/detail/early_exit.hpp"
#include "stxlib/types.hpp"

// ic: stxlib::memory: generated from include/stxlib/memory.ic.toml by tools/ic_declarations.py; edit the declaration,
// ic: not these lines. Thread: any, unless a call says otherwise. Identity: block address: the start of a block from
// ic: allocate, not yet released; a stale one: requirement, unchanged.
namespace stxlib::memory {

enum class Backend : u8 {
    host = 1,
    // 2 was the C mimalloc, removed (the owner, 2026-11-15); not reused.
    // STXlib's own allocator (src/state/stx_minmallocpp), chosen with
    // STXLIB_ALLOCATOR=stx_minmallocpp. It refuses a release of anything
    // that is not a live block of its own in every build, so tags_checked()
    // is true with it.
    stx_minmallocpp = 3,
};

struct backend_t final {
    [[nodiscard]] Backend operator()() const noexcept;
};
inline constexpr backend_t backend{};

// True when this build tags its blocks and checks them on release.
struct tags_checked_t final {
    [[nodiscard]] bool operator()() const noexcept;
};
inline constexpr tags_checked_t tags_checked{};

// Allocates `size` bytes aligned to `alignment`, a power of two. A size of
// zero yields a unique non-null block. Returns null when alignment is not a
// power of two, when the size cannot be represented with the alignment's
// bookkeeping, or when memory is exhausted. Never throws and never calls the
// new-handler.
struct allocate_t final {
    // ic: Requires power_of_two(alignment), else returns null, unchanged. Fails exhausted (memory is exhausted, or the
    // ic: size is not representable with the alignment's bookkeeping: a null result), unchanged. Returns void*, owned
    // ic: by the caller.
    [[nodiscard]] STXLIB_NO_UNWIND void* operator()(usize size, usize alignment) const noexcept;
};
inline constexpr allocate_t allocate{};

// A block and the bytes its owner may use: at least the size asked for.
// The layout is ours: the address, then the byte count.
struct SizedBlock final {
    void* address{nullptr};
    usize bytes{0};

    // Memberwise: the same address and the same byte count.
    friend constexpr bool operator==(const SizedBlock&, const SizedBlock&) noexcept = default;
};

// allocate, also giving the block's usable bytes, at least `size` (the
// whole of them are the caller's, and release takes the block as it takes
// any other). {null, 0} wherever allocate would give null.
struct allocate_at_least_t final {
    // ic: Requires power_of_two(alignment), else returns SizedBlock{}, unchanged. Fails exhausted (memory is exhausted,
    // ic: or the size is not representable with the alignment's bookkeeping: a null address), unchanged. Returns
    // ic: SizedBlock, owned by the caller.
    [[nodiscard]] STXLIB_NO_UNWIND SizedBlock operator()(usize size, usize alignment) const noexcept;
};
inline constexpr allocate_at_least_t allocate_at_least{};

// Grows or shrinks a live block from allocate or allocate_at_least without
// moving it: its usable bytes after the call, at least `size`, or 0 when it
// cannot, with the block and its contents unchanged. The first
// min(size, usable bytes before) bytes keep their values; bytes it adds are
// indeterminate. The block keeps its alignment. A block from anywhere else
// gives 0: one release would refuse is never read or written.
struct resize_in_place_t final {
    // ic: Returns usize.
    [[nodiscard]] STXLIB_NO_UNWIND usize operator()(void* address, usize size) const noexcept;
};
inline constexpr resize_in_place_t resize_in_place{};

// Releases a block from allocate or allocate_at_least; null is a no-op. A block from anywhere
// else, or released twice, ends the process with stx_minmallocpp and in the
// tag-checking mode, which is every default build; it is undefined
// behaviour only in a host-backend build whose tags were turned OFF.
struct release_t final {
    // ic: Transfers the block from caller to the allocator.
    STXLIB_NO_UNWIND void operator()(void* address) const noexcept;
};
inline constexpr release_t release{};

} // namespace stxlib::memory
