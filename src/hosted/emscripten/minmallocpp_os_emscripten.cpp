// stx_minmallocpp's address space on Emscripten (src/state/stx_minmallocpp/
// os.hpp): reserve, commit, decommit and release over wasm linear memory.
// The rest of the host layer (the page size, yield, stop and the
// thread-exit hook) is the POSIX one, minmallocpp_os_posix.cpp, compiled
// for Emscripten with these four left out: Emscripten's musl has sysconf,
// sched_yield, abort and the pthread key calls, and runs key destructors
// when a pthread exits.
//
// Linear memory has no page protection and no unmapped pages: every byte
// below the memory's current size is readable and writable, memory only
// grows, and nothing can be handed back to the host (WebAssembly core
// specification, memory instructions: memory.grow, and no shrink). So:
//
// Reserving takes the range from the top of linear memory with sbrk
// (unistd.h; system/lib/libc/sbrk.c at 7.0.3: a compare-exchange on the
// break, growing the memory when the new break is past its size, (void*)-1
// when it cannot), at the first multiple of the alignment at or after the
// break. A range the allocator releases goes to a free list here, kept
// sorted and merged with its neighbours, and a later reservation takes the
// first range in it that holds an aligned run of its size, before it moves
// the break; the pieces before and after that run stay in the list.
// Nothing is given back to the host, since linear memory cannot shrink.
// In a program that links stxlib_state the break is malloc_emscripten.cpp's
// and this is its one user (malloc is stx_minmallocpp's there); a program
// that links the allocator alone (its direct tests) keeps Emscripten's
// sbrk and dlmalloc beside it, which this file allows for below.
//
// os.hpp promises that committed pages read as zero. Memory above the
// break has never been written: linear memory grows zeroed (memory.grow),
// and nothing lowers the break once raised (Emscripten builds its dlmalloc
// with MORECORE_CANNOT_TRIM, system/lib/dlmalloc.c at 7.0.3, and this file
// never gives memory back). So a range is zeroed only when it may have been
// written: each range of the free list says whether it may (`written`), a
// range the allocator released may, the pieces the break's alignment left
// over may not, and two merged ranges may when either may. A reservation
// from the break, or from a range never written, is used as it is; one
// from a written range is zeroed once, whole. Zeroing untouched memory cost
// no linear memory, but it made every reserved page resident in the
// browser's process (each region was 64 MiB then).
//
// Why not Emscripten's allocator, as this file first did (dlmalloc's
// emscripten_builtin_memalign, which Emscripten's mmap uses): regions and
// huge mappings are aligned to the region size, 64 MiB on wasm32, and
// dlmalloc meets an alignment by taking the request plus the alignment and
// returning the part before the aligned start to its free lists. Its chunk
// header puts the next free byte just past each aligned run, so the next
// reservation's leading part was nearly a whole region, and nothing of that
// size is ever asked of dlmalloc again: each reservation grew the memory by
// about 64 MiB more than it held (measured 2026-11-23: a 17 MiB block cost
// 127.56 MiB of linear memory). From the break, the leading part is empty
// when the previous reservation ended the memory, and otherwise is what
// dlmalloc (which also takes its memory with sbrk, and allows another
// caller to move the break: it then starts a new segment) took since,
// rounded up to the alignment; that part goes to the free list.
//
// The free list has no capacity to run out of: each free range keeps its
// own record (FreeNode) in its first granule, so the list holds as many
// ranges as there are, and no range is ever left out of it. Every range
// begins and ends on a granule (alignof(max_align_t), 8 bytes on wasm32:
// the alignment Emscripten's sbrk keeps the break at, system/lib/libc/
// sbrk.c, SBRK_ALIGNMENT): reservations and releases are rounded up to whole
// granules, and alignments below one granule are raised to it, so every
// piece left over is at least one granule and holds its record. (Until
// 2026-12-27 the list was an array of 256 ranges, and a range that found it
// full was left out: memory lost for the program's life, which the fft
// tests on fixed memory ran into.) A record is plain memory of the range:
// when the range stops being one (taken, or merged into the range before
// it) its granule is zeroed, so a range never written reads zero outside
// its own record, and a run taken from it reads zero whole. The list is
// kept sorted by address and merged with its neighbours; a reservation
// takes the first range that holds an aligned run (first fit). A lock of
// its own (a flag, waited on with yield) guards the list and the break; it
// is taken around no other lock's call, and nothing inside it calls back
// into the allocator.
//
// Committing changes nothing and cannot fail: the range is already
// readable and writable, and it reads as zero because the reservation was
// zeroed and decommit zeroes again. It must not zero, because region.cpp
// commits ranges that are partly committed already (commit_units: "a range
// that is already committed is committed again, which changes nothing").
//
// Decommitting zeroes the range, so that a later commit reads zero. The
// memory is not given back; it stays part of the wasm memory, whose size
// never shrinks. The cost is one memset of whole 1 MiB units (region.cpp
// decommits units only), made under the structure lock like every host
// call there.
//
// Releasing puts the reservation in the free list. Emscripten's mmap
// could not stand in for any of this: its munmap refuses a part of a
// mapping (emscripten_mmap.c, __syscall_munmap: "We don't support partial
// munmapping"), which an aligned reservation trims, and mprotect is not
// implemented ("unsupported syscall: __syscall_mprotect" at run time, every
// commit then refused). Page protection is therefore never asked for on
// Emscripten; the guard slices of a region (page.hpp) are plain memory
// there.
//
// Early exit. sbrk is C, compiled without exceptions; it calls
// emscripten_resize_heap, which grows the memory or reports that it cannot,
// and neither is a cancellation point or calls back into STXlib. The free
// list is plain loads and stores, and memset a plain store loop. None can
// unwind.

#include "state/stx_minmallocpp/os.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <emscripten/heap.h>
#include <unistd.h>

namespace stxlib::stx_minmallocpp::os {

namespace {

// The unit every range begins, ends and is sized in (above).
inline constexpr usize granule = alignof(std::max_align_t);
static_assert((granule & (granule - 1)) == 0 && granule >= 2, "the granule is a power of two, at least 2");

// A free range's record, kept in the range's own first granule: where the
// range ends, the next range's start (0 for none), and whether any byte of
// the range may be nonzero (`written`; above). Stored as two words, the
// flag in the end's low bit (an end is on a granule, so that bit is free).
struct FreeNode final {
    uptr end{0};
    uptr next{0};
    bool written{false};
};
struct StoredNode final {
    uptr end_and_written{0};
    uptr next{0};
};
static_assert(sizeof(StoredNode) <= granule, "a free range's record fits in its first granule");

// The free list's first range (0 for none), and what reserve has done
// (reserve_counts).
struct Space final {
    std::atomic<bool> locked{false};
    uptr head{0};
    ReserveCounts counts{};
};

constinit Space space{};

class SpaceLock final {
public:
    SpaceLock() noexcept {
        while (space.locked.exchange(true, std::memory_order_acquire)) yield();
    }
    ~SpaceLock() { space.locked.store(false, std::memory_order_release); }
    SpaceLock(const SpaceLock&) = delete;
    SpaceLock& operator=(const SpaceLock&) = delete;
};

// The first multiple of `alignment` (a power of two) at or after `value`;
// 0 when there is none below the address limit.
[[nodiscard]] uptr aligned_at_or_after(const uptr value, const usize alignment) noexcept {
    const uptr mask = static_cast<uptr>(alignment) - 1;
    if (value > ~mask) return 0;
    return (value + mask) & ~mask;
}

[[nodiscard]] FreeNode read_node(const uptr at) noexcept {
    StoredNode stored{};
    std::memcpy(&stored, reinterpret_cast<const void*>(at), sizeof(StoredNode));
    const FreeNode node{.end = stored.end_and_written & ~static_cast<uptr>(1), .next = stored.next,
                        .written = (stored.end_and_written & 1U) != 0};
    return node;
}

void write_node(const uptr at, const FreeNode& node) noexcept {
    const StoredNode stored{.end_and_written = node.end | (node.written ? 1U : 0U), .next = node.next};
    std::memcpy(reinterpret_cast<void*>(at), &stored, sizeof(StoredNode));
}

// The granule a record was in, zero again once it is no range's record.
void clear_node(const uptr at) noexcept { std::memset(reinterpret_cast<void*>(at), 0, granule); }

// Links the range at `at` after `previous` (0: as the list's first).
void link_after(const uptr previous, const uptr at) noexcept {
    if (previous == 0) {
        space.head = at;
        return;
    }
    FreeNode before = read_node(previous);
    before.next = at;
    write_node(previous, before);
}

// Puts [begin, end) in the free list, merged with the ranges it touches
// (written when either is). Both ends on granules (above); a piece that is
// not (none is, by construction) is counted as unrecorded. Under the lock.
void give_range(const uptr begin, const uptr end, const bool written) noexcept {
    if (begin >= end) return;
    if ((begin & (granule - 1)) != 0 || (end & (granule - 1)) != 0) {
        space.counts.unrecorded_bytes = space.counts.unrecorded_bytes + static_cast<usize>(end - begin);
        return;
    }
    uptr previous = 0;
    uptr next = space.head;
    while (next != 0 && next < begin) {
        previous = next;
        next = read_node(next).next;
    }
    const FreeNode before = previous != 0 ? read_node(previous) : FreeNode{};
    const FreeNode after = next != 0 ? read_node(next) : FreeNode{};
    const bool joins_before = previous != 0 && before.end == begin;
    const bool joins_after = next != 0 && next == end;
    space.counts.listed_bytes = space.counts.listed_bytes + static_cast<usize>(end - begin);
    if (joins_before) {
        FreeNode merged = before;
        merged.written = before.written || written;
        if (joins_after) {
            merged.end = after.end;
            merged.next = after.next;
            if (after.written) merged.written = true;
            clear_node(next);
            space.counts.listed_ranges = space.counts.listed_ranges - 1;
        } else {
            merged.end = end;
        }
        write_node(previous, merged);
        return;
    }
    FreeNode made{.end = end, .next = next, .written = written};
    if (joins_after) {
        made.end = after.end;
        made.next = after.next;
        if (after.written) made.written = true;
        clear_node(next);
    } else {
        space.counts.listed_ranges = space.counts.listed_ranges + 1;
    }
    write_node(begin, made);
    link_after(previous, begin);
}

// A run of linear memory placed for a reservation: its start (0 for none)
// and whether it may hold nonzero bytes.
struct Placed final {
    uptr start{0};
    bool written{false};
};

// An aligned run of `bytes` from the free list, the rest of its range left
// there; start 0 when no range holds one. Under the lock.
[[nodiscard]] Placed take_listed(const usize bytes, const usize alignment) noexcept {
    uptr previous = 0;
    uptr at = space.head;
    while (at != 0) {
        const FreeNode range = read_node(at);
        const uptr start = aligned_at_or_after(at, alignment);
        if (start == 0 || start > range.end || range.end - start < bytes) {
            previous = at;
            at = range.next;
            continue;
        }
        // Unlinked and its record cleared before the pieces either side go
        // back (with records of their own).
        if (previous == 0) {
            space.head = range.next;
        } else {
            FreeNode before = read_node(previous);
            before.next = range.next;
            write_node(previous, before);
        }
        clear_node(at);
        space.counts.listed_ranges = space.counts.listed_ranges - 1;
        space.counts.listed_bytes = space.counts.listed_bytes - static_cast<usize>(range.end - at);
        const bool written = range.written;
        give_range(at, start, written);
        give_range(start + bytes, range.end, written);
        return Placed{.start = start, .written = written};
    }
    return Placed{};
}

// A range taken from the break: [begin, end); begin 0 when the memory
// cannot grow.
struct Taken final {
    uptr begin{0};
    uptr end{0};
};

// Moves the break by `grow`.
[[nodiscard]] Taken take_break(const usize grow) noexcept {
    // sbrk rounds an increment up to its alignment, the granule: asked in
    // granules, the range it moves past is exactly [begin, begin + grow).
    if (grow > static_cast<usize>(INTPTR_MAX) || (grow & (granule - 1)) != 0) return Taken{};
    void* const taken = ::sbrk(static_cast<intptr_t>(grow));
    if (taken == reinterpret_cast<void*>(-1)) return Taken{};
    const uptr begin = reinterpret_cast<uptr>(taken);
    return Taken{.begin = begin, .end = begin + grow};
}

// The aligned run of `bytes` in `taken`, the rest of it going to the free
// list; 0 when it holds no such run (then all of it goes to the list).
[[nodiscard]] uptr place_in(const Taken taken, const usize bytes, const usize alignment) noexcept {
    const uptr placed = aligned_at_or_after(taken.begin, alignment);
    if (placed != 0 && placed <= taken.end && taken.end - placed >= bytes) {
        give_range(taken.begin, placed, false);
        give_range(placed + bytes, taken.end, false);
        return placed;
    }
    give_range(taken.begin, taken.end, false);
    return 0;
}

// An aligned run of `bytes` past the break, the break moved past it; 0
// when the memory cannot grow. The break moves first by the padding to
// the next aligned address and `bytes`. Another sbrk (outside this
// allocator, which holds the space lock) between reading the break and
// moving it leaves what this took misplaced, and it goes to the free list.
// If it still ends at the break, the break moves on by just what completes
// the aligned run that starts inside it, and the free list, which merges
// the two pieces, gives the run: one alignment at most more than the run
// needed. Only if another sbrk came between those two as well does the
// break move once more, by `bytes` and a whole alignment, which holds an
// aligned run wherever it starts. So the run is refused only when the
// memory cannot grow, never because of another sbrk; what is left over
// goes to the free list.
[[nodiscard]] Placed take_from_break(const usize bytes, const usize alignment) noexcept {
    const uptr top = reinterpret_cast<uptr>(::sbrk(0));
    const uptr start = aligned_at_or_after(top, alignment);
    if (start == 0 || bytes > usize_max - (start - top)) return Placed{};
    const Taken first = take_break(static_cast<usize>(start - top) + bytes);
    if (first.begin == 0) return Placed{};
    const uptr placed = place_in(first, bytes, alignment);
    if (placed != 0) return Placed{.start = placed, .written = false};
    const uptr inside = aligned_at_or_after(first.begin, alignment);
    if (inside != 0 && bytes <= usize_max - inside && inside + bytes > first.end) {
        const Taken more = take_break(static_cast<usize>(inside + bytes - first.end));
        if (more.begin != 0) give_range(more.begin, more.end, false);
        if (more.begin == first.end) {
            // The two pieces merge in the list; written only if a written
            // neighbour joined them.
            const Placed joined = take_listed(bytes, alignment);
            if (joined.start != 0) return joined;
        }
    }
    // reserve has made sure that bytes + alignment does not overflow.
    const Taken sure = take_break(bytes + alignment);
    if (sure.begin == 0) return Placed{};
    const uptr result = place_in(sure, bytes, alignment);
    return Placed{.start = result, .written = false};
}

} // namespace

void* reserve(const usize asked, const usize asked_alignment) noexcept {
    // Whole granules, aligned to one at least (above).
    const usize alignment = asked_alignment > granule ? asked_alignment : granule;
    if (asked == 0 || asked > usize_max - alignment - granule) return nullptr;
    const usize bytes = (asked + granule - 1) & ~(granule - 1);
    Placed placed{};
    {
        const SpaceLock scope;
        placed = take_listed(bytes, alignment);
        if (placed.start == 0) placed = take_from_break(bytes, alignment);
        if (placed.start != 0) {
            space.counts.reservations = space.counts.reservations + 1;
            space.counts.reserved_bytes = space.counts.reserved_bytes + bytes;
            if (bytes > space.counts.largest_reservation) space.counts.largest_reservation = bytes;
            if (placed.written) {
                space.counts.zeroed_reservations = space.counts.zeroed_reservations + 1;
                space.counts.zeroed_bytes = space.counts.zeroed_bytes + bytes;
            }
        }
    }
    if (placed.start == 0) return nullptr;
    void* const result = reinterpret_cast<void*>(placed.start);
    // The run is ours alone now, so it is zeroed outside the lock.
    if (placed.written) std::memset(result, 0, bytes);
    return result;
}

// A reservation grows where it lies (os.hpp, extend): into the free run
// that starts where it ends, or, when it ends at the break, by moving the
// break. The run taken from the list is zeroed when it may have been
// written, as reserve zeroes one; memory past the break never has been.
bool extend(void* const address, const usize bytes, const usize more) noexcept {
    const uptr end = reinterpret_cast<uptr>(address) + bytes;
    if (more == 0) return true;
    bool zero = false;
    {
        const SpaceLock scope;
        // The free range that starts where the reservation ends, if any
        // (the list is sorted by address): taken whole, its rest given back.
        uptr previous = 0;
        uptr at = space.head;
        while (at != 0 && at < end) {
            previous = at;
            at = read_node(at).next;
        }
        const bool done = at == end;
        if (done) {
            const FreeNode range = read_node(at);
            if (range.end - at < more) return false;
            if (previous == 0) {
                space.head = range.next;
            } else {
                FreeNode before = read_node(previous);
                before.next = range.next;
                write_node(previous, before);
            }
            clear_node(at);
            space.counts.listed_ranges = space.counts.listed_ranges - 1;
            space.counts.listed_bytes = space.counts.listed_bytes - static_cast<usize>(range.end - at);
            give_range(end + more, range.end, range.written);
            zero = range.written;
        }
        if (!done) {
            if (reinterpret_cast<uptr>(::sbrk(0)) != end) return false;
            const Taken taken = take_break(more);
            if (taken.begin == 0) return false;
            if (taken.begin != end) {
                // Another sbrk came first: what was taken is not adjacent.
                give_range(taken.begin, taken.end, false);
                return false;
            }
        }
        space.counts.reserved_bytes = space.counts.reserved_bytes + more;
        if (bytes + more > space.counts.largest_reservation) space.counts.largest_reservation = bytes + more;
    }
    if (zero) std::memset(reinterpret_cast<void*>(end), 0, more);
    return true;
}

ReserveCounts reserve_counts() noexcept {
    const SpaceLock scope;
    ReserveCounts result = space.counts;
    for (uptr at = space.head; at != 0;) {
        const FreeNode range = read_node(at);
        const usize bytes = static_cast<usize>(range.end - at);
        if (bytes > result.largest_listed) result.largest_listed = bytes;
        at = range.next;
    }
    return result;
}

bool commit(void* const address, const usize bytes) noexcept {
    static_cast<void>(address);
    static_cast<void>(bytes);
    return true;
}

void decommit(void* const address, const usize bytes) noexcept { std::memset(address, 0, bytes); }

// A block's start is its reservation's here (reserve), so there is
// nothing for the host to show; the range goes to the free list.
bool release(void* const address, const usize asked, const usize alignment) noexcept {
    static_cast<void>(alignment);
    const uptr begin = reinterpret_cast<uptr>(address);
    // As reserve rounded it: whole granules.
    const usize bytes = (asked + granule - 1) & ~(granule - 1);
    const SpaceLock scope;
    give_range(begin, begin + bytes, true);
    return true;
}

// Linear memory is fixed when its maximum (emscripten/heap.h) is its size
// now: the one-thread build (ALLOW_MEMORY_GROWTH=0, INITIAL_MEMORY =
// MAXIMUM_MEMORY; cmake/StxlibWebMemory.cmake). Where it can grow (the
// threaded build, up to its maximum), 0. One JavaScript import that reads
// a number, and the memory.size instruction; neither can unwind.
usize fixed_memory_bytes() noexcept {
    const usize most = static_cast<usize>(::emscripten_get_heap_max());
    const usize now = static_cast<usize>(__builtin_wasm_memory_size(0)) * 65536;
    const usize result = most <= now ? most : 0;
    return result;
}

} // namespace stxlib::stx_minmallocpp::os
