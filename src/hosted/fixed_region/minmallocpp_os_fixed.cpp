// stx_minmallocpp's address space from one fixed block (STXC G1; ledger B3
// F1, the hardened mode's bounded memory): reserve, commit, decommit and
// release (src/state/stx_minmallocpp/os.hpp) served from a single block
// sized at build time. The rest of the host layer (the page size, yield,
// stop, the thread-exit hook) stays the family's own file.
//
// Chosen by the CMake option STXLIB_MINMALLOCPP_FIXED_REGION, which also
// picks where the block lives (STXLIB_MINMALLOCPP_FIXED_PLACEMENT):
//   0  static storage: a zero-initialised array in the program image;
//   1  main's frame: the program gives the block before its first
//      allocation (stxlib/fixed_region.hpp, give_fixed_region);
//   2  one host reservation, made at the first reserve (start-up), never
//      again: mmap or VirtualAlloc of address space only, then every commit
//      within it (mprotect, or VirtualAlloc with MEM_COMMIT) is checked
//      against the budget first. No mmap after start-up.
// STXLIB_MINMALLOCPP_FIXED_BYTES is the block's size: the most memory the
// allocator ever commits. STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES, 0 when
// not defined, is the address space of the growable area (below).
//
// Placements 0 and 1 need regions no larger than 64 MiB (layout.hpp,
// region_bytes): each reservation is a whole region at a region-aligned
// address, so the block must hold the regions it serves plus up to one
// region of alignment slack, and a 64-bit build's 1 GiB regions cannot sit
// in an image's static storage (the small code models address 2 GiB of
// data) or a thread's stack. On 64-bit hosts placement 2 is the one that
// works today; making static storage the default there needs compact
// regions on 64-bit, a change to the allocator's geometry put to the
// coordinator (2026-11-28 report, decision G1).
//
// How memory stays bounded. The block's address space is handed out by
// reserve as runs from a free list (sorted, merged, as the Emscripten layer
// keeps its own). Memory is the commit budget: commit counts the 4 KiB
// granules of its range not yet committed (a bitmap over
// the block, since region.cpp commits ranges partly committed already) and
// refuses, changing nothing, when they would take the committed total past
// STXLIB_MINMALLOCPP_FIXED_BYTES. The allocator turns that refusal into a
// null allocation; what a null means is the caller's (GUI.Forms: its own
// structures stop through fail_fast, content allocations fail with a named
// failure; ledger B3 F4). Decommit zeroes the range (os.hpp promises that a
// later commit reads zero) and returns its granules to the budget; the
// memory stays the block's. Release returns the run to the free list.
//
// Where a reservation goes. The block's regions sit in its region zone: the
// whole regions from the first region boundary in the block, as many as
// the budget needs. What lies outside the zone, before and after it, is
// one region's worth in all, and a reservation smaller than a region (the
// heap table, heap.cpp's ensure_started, reserved before any region) is
// put there first, in whichever side holds it; one at least does, since
// the table is far smaller than half a region. Taking the first fit
// instead put the table at the block's start, and when the block began
// just below a region boundary the table crossed it and pushed the zone a
// whole region on, past the block's end: every region reservation was
// refused and so every allocation (linux-musl CI 46323266735, where the
// host's mmap happened to return such an address; any host can).
//
// The growable area. Growable blocks (include/stxlib/growable_block.hpp:
// a canvas, a window's raster) are reserved for their largest size and
// committed a chunk at a time, so their address space is held for their
// lives. Taken from the heap's free list, they would hold runs the regions
// need and leave the zone in pieces, so that a region could be refused with
// memory to spare. A build that sets STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES
// gives them an area of their own, after the heap's span: reserve_growable
// takes runs from the area's free list only, and reserve never does, so the
// heap and the growable blocks cannot take each other's address space. The
// area is address space, not a second budget: its commits count against
// STXLIB_MINMALLOCPP_FIXED_BYTES with every other, so a refusal means the
// same wherever it comes from. Without the define the area is empty and
// growable blocks are reserved from the heap's list, as before.
//
// Page protection: placement 2 commits with the host's protection change,
// so reserved but uncommitted pages fault as in the default backend;
// decommitted pages stay readable (zeroed) rather than being protected
// again, because protecting them would take the host call this backend
// promises not to make after start-up on POSIX (MAP_FIXED). Placements 0
// and 1 have no protection at all, as on Emscripten: the guard slices of a
// region (page.hpp) are plain memory there.
//
// Locking: one flag lock (waited on with yield) guards the free list, the
// bitmap and the counters. It is taken around no other lock's call, and
// nothing inside it calls back into the allocator. Early exit: memset,
// mprotect, mmap and VirtualAlloc cannot unwind (os.hpp).

// The census (proofs/b1/tools/census.py, STXLIB_CENSUS) parses every file
// of the tree with no build's options, so it reads this one as a build with
// the backend would compile it: the reserved placement, the one that works
// on 64-bit hosts (above), and CMake's default size. Before the includes,
// so that os.hpp declares the backend's own calls.
#if defined(STXLIB_CENSUS) && !defined(STXLIB_MINMALLOCPP_FIXED_REGION)
#define STXLIB_MINMALLOCPP_FIXED_REGION 1
#define STXLIB_MINMALLOCPP_FIXED_PLACEMENT 2
#define STXLIB_MINMALLOCPP_FIXED_BYTES 268435456ULL
#endif

#include "state/stx_minmallocpp/layout.hpp"
#include "state/stx_minmallocpp/os.hpp"
#include "stxlib/fixed_region.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>

#if !defined(STXLIB_MINMALLOCPP_FIXED_BYTES)
#error "the fixed-region backend needs STXLIB_MINMALLOCPP_FIXED_BYTES"
#endif
#if !defined(STXLIB_MINMALLOCPP_FIXED_PLACEMENT)
#error "the fixed-region backend needs STXLIB_MINMALLOCPP_FIXED_PLACEMENT (0 static, 1 main, 2 reserved)"
#endif
#if !defined(STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES)
#define STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES 0ULL
#endif

#if STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 2
#if defined(_WIN32)
#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#endif

namespace stxlib::stx_minmallocpp::os {

namespace {

enum class Placement : u8 {
    static_storage = 0,
    main_frame = 1,
    reserved = 2,
};

inline constexpr Placement placement = static_cast<Placement>(STXLIB_MINMALLOCPP_FIXED_PLACEMENT);
inline constexpr usize budget_bytes = static_cast<usize>(STXLIB_MINMALLOCPP_FIXED_BYTES);
inline constexpr usize granule_bytes = 4096;
inline constexpr usize growable_bytes = static_cast<usize>(STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES);

static_assert(placement == Placement::static_storage || placement == Placement::main_frame ||
                  placement == Placement::reserved,
              "STXLIB_MINMALLOCPP_FIXED_PLACEMENT is 0, 1 or 2");
static_assert(placement == Placement::reserved || budget_bytes >= region_bytes, "a static or main block holds at least one region");
static_assert(budget_bytes > 0, "the block is not empty");
static_assert(budget_bytes % granule_bytes == 0, "the block is a whole number of 4 KiB granules");
static_assert(growable_bytes % granule_bytes == 0, "the growable area is a whole number of 4 KiB granules");
static_assert(placement == Placement::reserved || region_bytes <= (usize{1} << 26),
              "static and main placements need regions of at most 64 MiB (see the file comment)");

// The address space the block spans: the heap's, the budget rounded up to
// whole regions plus one region of slack for alignment, then the growable
// area. For placement 2 this is address space only; for 0 and 1 it is
// memory, so their budget is the whole span.
inline constexpr usize zone_regions = (budget_bytes + region_bytes - 1) / region_bytes;
inline constexpr usize heap_span_bytes = (zone_regions + 1) * region_bytes;
inline constexpr usize span_bytes = heap_span_bytes + growable_bytes;
inline constexpr usize granule_count = span_bytes / granule_bytes;
// What placement 2 asks the host for. The test build
// STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS (CMake target
// stxlib_stx_minmallocpp_fixed_worst_tests) reserves two regions more and
// puts the block's start one granule below a region boundary inside it,
// the address that left a first-fit heap table in the region zone's way
// (the file comment, "Where a reservation goes").
#if STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 2 && defined(STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS)
inline constexpr usize reservation_bytes = span_bytes + 2 * region_bytes;
#elif STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 2
inline constexpr usize reservation_bytes = span_bytes;
#endif
inline constexpr usize bitmap_words = (granule_count + 63) / 64;

// A run of the block not in use: [begin, end).
struct FreeRange final {
    uptr begin{0};
    uptr end{0};
};

inline constexpr usize free_capacity = 256;

// Free runs, sorted by begin, no two touching.
struct FreeList final {
    FreeRange ranges[free_capacity]{};
    usize count{0};
};

struct Block final {
    std::atomic<bool> locked{false};
    bool ready{false};
    uptr begin{0};
    uptr end{0};
    // The region zone (above): [zone_begin, zone_end).
    uptr zone_begin{0};
    uptr zone_end{0};
    // The growable area (above): [area_begin, end), empty when the build
    // gives none.
    uptr area_begin{0};
    usize committed{0};
    // The heap's runs, in [begin, area_begin), and the growable area's.
    FreeList heap{};
    FreeList area{};
    u64 bitmap[bitmap_words]{};
};

constinit Block block{};

#if STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 0
// The block itself, in the image's zero-initialised storage.
alignas(slice_bytes) constinit unsigned char storage[span_bytes]{};
#endif

class BlockLock final {
public:
    BlockLock() noexcept {
        while (block.locked.exchange(true, std::memory_order_acquire)) yield();
    }
    ~BlockLock() { block.locked.store(false, std::memory_order_release); }
    BlockLock(const BlockLock&) = delete;
    BlockLock& operator=(const BlockLock&) = delete;
};

[[nodiscard]] uptr aligned_at_or_after(const uptr value, const usize alignment) noexcept {
    const uptr mask = static_cast<uptr>(alignment) - 1;
    if (value > ~mask) return 0;
    return (value + mask) & ~mask;
}

void remove_range(FreeList& list, const usize index) noexcept {
    for (usize next = index + 1; next < list.count; ++next) list.ranges[next - 1] = list.ranges[next];
    list.count = list.count - 1;
}

// Puts [begin, end) in `list`, merged with the ranges it touches; left out
// when the list is full and it touches none (address space lost, never
// given twice). Under the lock.
void give_range(FreeList& list, const uptr begin, const uptr end) noexcept {
    if (begin >= end) return;
    usize index = 0;
    while (index < list.count && list.ranges[index].begin < begin) index = index + 1;
    const bool joins_before = index > 0 && list.ranges[index - 1].end == begin;
    const bool joins_after = index < list.count && list.ranges[index].begin == end;
    if (joins_before && joins_after) {
        list.ranges[index - 1].end = list.ranges[index].end;
        remove_range(list, index);
        return;
    }
    if (joins_before) {
        list.ranges[index - 1].end = end;
        return;
    }
    if (joins_after) {
        list.ranges[index].begin = begin;
        return;
    }
    if (list.count == free_capacity) return;
    for (usize slot = list.count; slot > index; --slot) list.ranges[slot] = list.ranges[slot - 1];
    list.ranges[index] = FreeRange{.begin = begin, .end = end};
    list.count = list.count + 1;
}

// The list a run of the block returns to: the growable area's when it lies
// there, the heap's otherwise.
[[nodiscard]] FreeList& list_of(const uptr address) noexcept {
    if (address >= block.area_begin && block.area_begin != block.end) return block.area;
    return block.heap;
}

// Takes [begin, begin + span_bytes) as the block: its bounds, its region
// zone, its growable area and their free ranges. Under the lock.
void set_up_block(const uptr begin) noexcept {
    block.begin = begin;
    block.end = begin + span_bytes;
    block.zone_begin = aligned_at_or_after(begin, region_bytes);
    block.zone_end = block.zone_begin + zone_regions * region_bytes;
    block.area_begin = begin + heap_span_bytes;
    give_range(block.heap, block.begin, block.area_begin);
    give_range(block.area, block.area_begin, block.end);
    block.ready = true;
}

// The block's address space, set up once: from static storage, from the
// block main gave, or from the one host reservation. False when there is
// none (main has not given its block, or the host refused). Under the lock.
[[nodiscard]] bool block_ready() noexcept {
    if (block.ready) return true;
    uptr begin = 0;
#if STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 0
    begin = reinterpret_cast<uptr>(static_cast<unsigned char*>(storage));
#elif STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 2
#if defined(_WIN32)
    void* const reserved = ::VirtualAlloc(nullptr, reservation_bytes, MEM_RESERVE, PAGE_NOACCESS);
#else
    void* reserved = ::mmap(nullptr, reservation_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (reserved == MAP_FAILED) reserved = nullptr;
#endif
    if (reserved == nullptr) return false;
    begin = reinterpret_cast<uptr>(reserved);
#if defined(STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS)
    // The test's worst case (reservation_bytes): the block begins one
    // granule below a region boundary, inside the larger reservation.
    begin = aligned_at_or_after(begin + region_bytes, region_bytes) - granule_bytes;
#endif
#else
    return false; // placement 1: give_fixed_region sets the block up
#endif
    set_up_block(begin);
    return true;
}

[[nodiscard]] usize granule_of(const uptr address) noexcept {
    const usize result = static_cast<usize>((address - block.begin) / granule_bytes);
    return result;
}

[[nodiscard]] bool granule_committed(const usize granule) noexcept {
    const bool result = (block.bitmap[granule / 64] >> (granule % 64) & 1U) != 0;
    return result;
}

void mark_granule(const usize granule, const bool committed) noexcept {
    const u64 bit = u64{1} << (granule % 64);
    if (committed) {
        block.bitmap[granule / 64] = block.bitmap[granule / 64] | bit;
    } else {
        block.bitmap[granule / 64] = block.bitmap[granule / 64] & ~bit;
    }
}

// Whether [address, address + bytes) lies inside the block, on granules.
[[nodiscard]] bool inside_block(const uptr address, const usize bytes) noexcept {
    const bool result = block.ready && address >= block.begin && address <= block.end &&
                        bytes <= static_cast<usize>(block.end - address) &&
                        (address - block.begin) % granule_bytes == 0 && bytes % granule_bytes == 0;
    return result;
}

[[nodiscard]] bool host_commit(void* const address, const usize bytes) noexcept {
#if STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 2
#if defined(_WIN32)
    const bool result = ::VirtualAlloc(address, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    const bool result = ::mprotect(address, bytes, PROT_READ | PROT_WRITE) == 0;
#endif
    return result;
#else
    static_cast<void>(address);
    static_cast<void>(bytes);
    return true;
#endif
}

// Where in `range`, at or after `from`, `bytes` aligned to `alignment`
// fit; 0 when they do not.
[[nodiscard]] uptr fit_in(const FreeRange range, const uptr from, const usize bytes, const usize alignment) noexcept {
    const uptr aligned = aligned_at_or_after(from, alignment);
    if (aligned == 0 || aligned < range.begin || aligned > range.end || range.end - aligned < bytes) return 0;
    return aligned;
}

// Where in `range` a reservation smaller than a region fits outside the
// region zone (above); 0 when it does not.
[[nodiscard]] uptr fit_outside_zone(const FreeRange range, const usize bytes, const usize alignment) noexcept {
    const uptr before = fit_in(range, range.begin, bytes, alignment);
    if (before != 0 && (before >= block.zone_end || (before <= block.zone_begin && block.zone_begin - before >= bytes))) {
        return before;
    }
    const uptr after = fit_in(range, range.begin > block.zone_end ? range.begin : block.zone_end, bytes, alignment);
    return after;
}

} // namespace

void* reserve(const usize bytes, const usize alignment) noexcept {
    if (bytes == 0 || alignment == 0 || bytes > usize_max - alignment) return nullptr;
    uptr start = 0;
    {
        const BlockLock scope;
        if (!block_ready()) return nullptr;
        // Outside the zone first for what is smaller than a region, then
        // the first fit anywhere.
        const bool small = alignment < region_bytes && bytes < region_bytes;
        for (usize pass = small ? 0 : 1; pass < 2 && start == 0; ++pass) {
            for (usize index = 0; index < block.heap.count; ++index) {
                const FreeRange range = block.heap.ranges[index];
                const uptr found = pass == 0 ? fit_outside_zone(range, bytes, alignment)
                                             : fit_in(range, range.begin, bytes, alignment);
                if (found == 0) continue;
                remove_range(block.heap, index);
                give_range(block.heap, range.begin, found);
                give_range(block.heap, found + bytes, range.end);
                start = found;
                break;
            }
        }
    }
    void* const result = reinterpret_cast<void*>(start);
    return result;
}

void* reserve_growable(const usize bytes) noexcept {
    const usize page = page_bytes();
    const usize alignment = page > granule_bytes ? page : granule_bytes;
    if constexpr (growable_bytes == 0) {
        void* const shared = reserve(bytes, alignment);
        return shared;
    } else {
        if (bytes == 0 || bytes > usize_max - alignment) return nullptr;
        uptr start = 0;
        {
            const BlockLock scope;
            if (!block_ready()) return nullptr;
            for (usize index = 0; index < block.area.count; ++index) {
                const FreeRange range = block.area.ranges[index];
                const uptr found = fit_in(range, range.begin, bytes, alignment);
                if (found == 0) continue;
                remove_range(block.area, index);
                give_range(block.area, range.begin, found);
                give_range(block.area, found + bytes, range.end);
                start = found;
                break;
            }
        }
        void* const result = reinterpret_cast<void*>(start);
        return result;
    }
}

bool commit(void* const address, const usize bytes) noexcept {
    const uptr begin = reinterpret_cast<uptr>(address);
    const BlockLock scope;
    if (!inside_block(begin, bytes)) return false;
    const usize first = granule_of(begin);
    const usize last = first + bytes / granule_bytes;
    usize fresh = 0;
    for (usize granule = first; granule < last; ++granule) {
        if (!granule_committed(granule)) fresh = fresh + 1;
    }
    // Refuse before changing anything: the range stays as it was (os.hpp).
    if (fresh * granule_bytes > budget_bytes - block.committed) return false;
    if (fresh != 0 && !host_commit(address, bytes)) return false;
    for (usize granule = first; granule < last; ++granule) mark_granule(granule, true);
    block.committed = block.committed + fresh * granule_bytes;
    return true;
}

void decommit(void* const address, const usize bytes) noexcept {
    const uptr begin = reinterpret_cast<uptr>(address);
    const BlockLock scope;
    if (!inside_block(begin, bytes)) return;
    const usize first = granule_of(begin);
    const usize last = first + bytes / granule_bytes;
    for (usize granule = first; granule < last; ++granule) {
        if (!granule_committed(granule)) continue;
        // Zeroed so that a later commit reads zero (os.hpp); the memory stays
        // the block's.
        std::memset(reinterpret_cast<void*>(block.begin + granule * granule_bytes), 0, granule_bytes);
        mark_granule(granule, false);
        block.committed = block.committed - granule_bytes;
    }
}

bool release(void* const address, const usize bytes, const usize alignment) noexcept {
    static_cast<void>(alignment);
    const uptr begin = reinterpret_cast<uptr>(address);
    {
        const BlockLock scope;
        if (!block.ready || begin < block.begin || begin > block.end || bytes > static_cast<usize>(block.end - begin)) {
            return false;
        }
    }
    decommit(address, bytes);
    const BlockLock scope;
    give_range(list_of(begin), begin, begin + bytes);
    return true;
}

usize fixed_region_committed() noexcept {
    const BlockLock scope;
    const usize result = block.committed;
    return result;
}

usize fixed_region_budget() noexcept { return budget_bytes; }

usize fixed_region_growable_area() noexcept { return growable_bytes; }

usize fixed_region_span() noexcept { return span_bytes + granule_bytes; }

bool give_fixed_region_block(void* const memory, const usize bytes) noexcept {
    if constexpr (placement != Placement::main_frame) {
        static_cast<void>(memory);
        static_cast<void>(bytes);
        return false;
    } else {
        const BlockLock scope;
        if (block.ready || memory == nullptr || bytes < span_bytes + granule_bytes) return false;
        // The granule bitmap counts from a granule boundary.
        const uptr begin = aligned_at_or_after(reinterpret_cast<uptr>(memory), granule_bytes);
        if (begin == 0) return false;
        std::memset(reinterpret_cast<void*>(begin), 0, span_bytes);
        set_up_block(begin);
        return true;
    }
}

} // namespace stxlib::stx_minmallocpp::os

namespace stxlib {

bool give_fixed_region_t::operator()(void* const memory, const usize bytes) const noexcept {
    const bool result = stx_minmallocpp::os::give_fixed_region_block(memory, bytes);
    return result;
}

usize fixed_region_span_bytes_t::operator()() const noexcept { return stx_minmallocpp::os::fixed_region_span(); }

} // namespace stxlib
