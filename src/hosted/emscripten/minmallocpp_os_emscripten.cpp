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
// The free list holds free_capacity ranges. Merging keeps it short (each
// range lies between two used ones), and a range that finds it full is
// left out of it: memory lost, never memory given twice. A lock of its own
// (a flag, waited on with yield) guards the list and the break; it is
// taken around no other lock's call, and nothing inside it calls back into
// the allocator.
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
#include <cstdint>
#include <cstring>

#include <unistd.h>

namespace stxlib::stx_minmallocpp::os {

namespace {

// A run of linear memory taken from sbrk and not in use: [begin, end);
// `written` when any byte of it may be nonzero (above).
struct FreeRange final {
    uptr begin{0};
    uptr end{0};
    bool written{false};
};

inline constexpr usize free_capacity = 256;

// The free list, sorted by begin, no two ranges touching, and its lock;
// and what reserve has done (reserve_counts).
struct Space final {
    std::atomic<bool> locked{false};
    FreeRange ranges[free_capacity]{};
    usize count{0};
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

void remove_range(const usize index) noexcept {
    for (usize next = index + 1; next < space.count; ++next) space.ranges[next - 1] = space.ranges[next];
    space.count = space.count - 1;
}

// Puts [begin, end) in the free list, merged with the ranges it touches
// (written when either is); left out when the list is full and it touches
// none. Under the lock.
void give_range(const uptr begin, const uptr end, const bool written) noexcept {
    if (begin >= end) return;
    usize index = 0;
    while (index < space.count && space.ranges[index].begin < begin) index = index + 1;
    const bool joins_before = index > 0 && space.ranges[index - 1].end == begin;
    const bool joins_after = index < space.count && space.ranges[index].begin == end;
    if (joins_before && joins_after) {
        space.ranges[index - 1].end = space.ranges[index].end;
        space.ranges[index - 1].written = space.ranges[index - 1].written || written || space.ranges[index].written;
        remove_range(index);
        return;
    }
    if (joins_before) {
        space.ranges[index - 1].end = end;
        space.ranges[index - 1].written = space.ranges[index - 1].written || written;
        return;
    }
    if (joins_after) {
        space.ranges[index].begin = begin;
        space.ranges[index].written = space.ranges[index].written || written;
        return;
    }
    if (space.count == free_capacity) return;
    for (usize slot = space.count; slot > index; --slot) space.ranges[slot] = space.ranges[slot - 1];
    space.ranges[index] = FreeRange{.begin = begin, .end = end, .written = written};
    space.count = space.count + 1;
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
    for (usize index = 0; index < space.count; ++index) {
        const FreeRange range = space.ranges[index];
        const uptr start = aligned_at_or_after(range.begin, alignment);
        if (start == 0 || start > range.end || range.end - start < bytes) continue;
        remove_range(index);
        give_range(range.begin, start, range.written);
        give_range(start + bytes, range.end, range.written);
        return Placed{.start = start, .written = range.written};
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
    if (grow > static_cast<usize>(INTPTR_MAX)) return Taken{};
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

void* reserve(const usize bytes, const usize alignment) noexcept {
    if (bytes == 0 || bytes > usize_max - alignment) return nullptr;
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
        bool done = false;
        for (usize index = 0; index < space.count && !done; ++index) {
            const FreeRange range = space.ranges[index];
            if (range.begin != end) continue;
            if (range.end - range.begin < more) return false;
            remove_range(index);
            give_range(end + more, range.end, range.written);
            zero = range.written;
            done = true;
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
    const ReserveCounts result = space.counts;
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
bool release(void* const address, const usize bytes, const usize alignment) noexcept {
    static_cast<void>(alignment);
    const uptr begin = reinterpret_cast<uptr>(address);
    const SpaceLock scope;
    give_range(begin, begin + bytes, true);
    return true;
}

} // namespace stxlib::stx_minmallocpp::os
