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
// reserve as runs of free granules: a second bitmap over the block marks
// each 4 KiB granule free or taken, so the free ranges are its maximal runs
// of free bits, always sorted and merged, and there is no list to fill: a
// released range cannot be lost. (Until 2026-12-27 the ranges were an
// array of 256, and a release that found it full and touched no neighbour
// was dropped, its address space gone for the program's life; the
// Emscripten layer had the same loss, fixed the same day.) Records inside
// the free ranges, the Emscripten layer's way, are not possible here: in
// placement 2 a free range is uncommitted address space, and writing a
// record would fault or take budget. reserve scans the bitmap a word at a
// time; it runs only when the allocator adds a region, a huge mapping or
// its heap table. Memory is the commit budget: commit counts the 4 KiB
// granules of its range not yet committed (a bitmap over
// the block, since region.cpp commits ranges partly committed already) and
// refuses, changing nothing, when they would take the committed total past
// STXLIB_MINMALLOCPP_FIXED_BYTES. The allocator turns that refusal into a
// null allocation; what a null means is the caller's (GUI.Forms: its own
// structures stop through fail_fast, content allocations fail with a named
// failure; ledger B3 F4). Decommit zeroes the range (os.hpp promises that a
// later commit reads zero) and returns its granules to the budget; the
// memory stays the block's. Release marks the run's granules free again.
//
// Where a reservation goes. The block's regions sit in its region zone: the
// whole regions from the first region boundary in the block, as many as
// the budget needs. What lies outside the zone, before and after it, is
// one region's worth in all plus the room of the allocator's book arena
// (layout.hpp, "The book arena": the books of as many regions as the
// block can hold, and their alignment), and a reservation smaller than a
// region (the book arena, then the heap table, heap.cpp's ensure_started,
// both reserved before any region) is put there first, in whichever side
// holds it; one at least does, since the arena has its own room and the
// table is far smaller than half a region. Taking the first fit
// instead put the table at the block's start, and when the block began
// just below a region boundary the table crossed it and pushed the zone a
// whole region on, past the block's end: every region reservation was
// refused and so every allocation (linux-musl CI 46323266735, where the
// host's mmap happened to return such an address; any host can).
//
// The growable area. Growable blocks (include/stxlib/growable_block.hpp:
// a canvas, a window's raster) are reserved for their largest size and
// committed a chunk at a time, so their address space is held for their
// lives. Taken from the heap's free space, they would hold runs the regions
// need and leave the zone in pieces, so that a region could be refused with
// memory to spare. A build that sets STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES
// gives them an area of their own, after the heap's span: one free bitmap
// covers the block, and reserve_growable searches only the area's granules
// and reserve only the heap's, so the
// heap and the growable blocks cannot take each other's address space. The
// area is address space, not a second budget: its commits count against
// STXLIB_MINMALLOCPP_FIXED_BYTES with every other, so a refusal means the
// same wherever it comes from. A released run is marked free in the bitmap,
// so neither part ever loses one (R5). Without the define the area is
// empty and growable blocks are reserved from the heap's space.
//
// The area begins on a growable_alignment boundary (64 KiB, the largest
// host page: 4 KiB on x64, 16 KiB on Apple arm64, up to 64 KiB on Linux
// arm64), whatever granule the block begins on, and the span holds that
// much slack before it. reserve_growable aligns to the host page, so an
// area that began between pages lost its first page's run, and a request
// for the whole area could never fit: the worst-address test build, whose
// block begins one granule below a region boundary, was refused it on
// macOS (16 KiB pages) and not on 4 KiB hosts. The slack before the area
// is the heap's.
//
// Page protection: placement 2 commits with the host's protection change,
// so reserved but uncommitted pages fault as in the default backend;
// decommitted pages stay readable (zeroed) rather than being protected
// again, because protecting them would take the host call this backend
// promises not to make after start-up on POSIX (MAP_FIXED). Placements 0
// and 1 have no protection at all, as on Emscripten: the guard slices of a
// region (page.hpp) are plain memory there.
//
// Locking: one flag lock (waited on with yield) guards the two bitmaps
// and the counters. It is taken around no other lock's call, and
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
#include "state/stx_minmallocpp/region.hpp"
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

// The address space the block spans: the heap's (the budget rounded up to
// whole regions, plus one region of slack for alignment, plus the book
// arena the allocator reserves for a block of that span), then the
// growable area. fixed_memory_bytes reports the span, and the arena's own
// room is part of it: the fixed point below, which the arena's size, far
// below a region's per region, reaches in a round or two. For placement 2
// this is address space only; for 0 and 1 it is memory, so their budget is
// the whole span.
inline constexpr usize zone_regions = (budget_bytes + region_bytes - 1) / region_bytes;
// What the growable area is aligned to, and the slack the span holds for it
// (the file comment, "The growable area"); none without an area.
inline constexpr usize growable_alignment = growable_bytes == 0 ? 0 : usize{65536};
inline constexpr usize zone_span_bytes = (zone_regions + 1) * region_bytes;

[[nodiscard]] consteval usize span_with_book_arena() {
    usize span = zone_span_bytes + growable_alignment + growable_bytes;
    for (usize round = 0; round < 8; ++round) {
        span = zone_span_bytes + book_arena_bytes(span) + book_alignment + growable_alignment + growable_bytes;
    }
    return span;
}

inline constexpr usize span_bytes = span_with_book_arena();
static_assert(span_bytes == zone_span_bytes + book_arena_bytes(span_bytes) + book_alignment + growable_alignment +
                                growable_bytes,
              "the block's span holds the book arena a block of its span asks");
// The heap's part of the span; the growable area begins at its end,
// rounded up to growable_alignment, and ends within the span.
inline constexpr usize heap_span_bytes = span_bytes - growable_alignment - growable_bytes;
inline constexpr usize granule_count = span_bytes / granule_bytes;
// What placement 2 asks the host for, and what placement 0's storage
// holds. The test build STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS (CMake
// target stxlib_stx_minmallocpp_fixed_worst_tests) takes two regions more
// and puts the block's start one granule below a region boundary inside
// them, the address that left a first-fit heap table in the region zone's
// way (the file comment, "Where a reservation goes"). Placement 1's block
// is main's, so the test build has no worst address there.
#if defined(STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS)
static_assert(placement != Placement::main_frame, "the worst-address test build places the block itself: placement 0 or 2");
inline constexpr usize reservation_bytes = span_bytes + 2 * region_bytes;
#elif STXLIB_MINMALLOCPP_FIXED_PLACEMENT != 1
inline constexpr usize reservation_bytes = span_bytes;
#endif
inline constexpr usize bitmap_words = (granule_count + 63) / 64;

// A run of the block not in use: [begin, end).
struct FreeRange final {
    uptr begin{0};
    uptr end{0};
};

struct Block final {
    std::atomic<bool> locked{false};
    bool ready{false};
    uptr begin{0};
    uptr end{0};
    // The region zone (above): [zone_begin, zone_end).
    uptr zone_begin{0};
    uptr zone_end{0};
    // The growable area (above): [area_begin, area_end), growable_bytes on
    // a growable_alignment boundary, empty when the build gives none. The
    // heap searches below area_begin.
    uptr area_begin{0};
    uptr area_end{0};
    usize committed{0};
    // The most the block has held committed at once (fixed_region_usage).
    usize committed_peak{0};
    // The most it has held in use at once: committed less the allocator's
    // idle units (note_in_use).
    usize in_use_peak{0};
    u64 bitmap[bitmap_words]{};
    // A bit per granule, set while the granule is free address space (in
    // no reservation).
    u64 free_bits[bitmap_words]{};
};

constinit Block block{};

#if STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 0
// The block itself, in the image's zero-initialised storage (with the
// worst-address test build, the larger storage the block lies inside).
alignas(slice_bytes) constinit unsigned char storage[reservation_bytes]{};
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

// What the block holds in use: committed less the allocator's idle units
// (os.hpp, idle_unit_bytes), which are committed but serve nothing. The
// empty pages a heap keeps (one per class at most, a medium page's 512 KiB
// at the largest) count as in use: telling them apart would cost the
// allocation path a count. Under the lock.
[[nodiscard]] usize in_use_now() noexcept {
    const usize idle = stx_minmallocpp::idle_unit_bytes();
    const usize result = idle < block.committed ? block.committed - idle : 0;
    return result;
}

// Brings the peak in use up to date. Under the lock.
void note_in_use() noexcept {
    const usize in_use = in_use_now();
    if (in_use > block.in_use_peak) block.in_use_peak = in_use;
}

// Marks granules [first, last) free or taken. Under the lock.
void mark_free(const usize first, const usize last, const bool free) noexcept {
    usize granule = first;
    while (granule < last) {
        const usize word = granule / 64;
        const usize low = granule % 64;
        const usize count = (last - granule) < (64 - low) ? (last - granule) : (64 - low);
        const u64 bits = count == 64 ? ~u64{0} : ((u64{1} << count) - 1) << low;
        if (free) {
            block.free_bits[word] = block.free_bits[word] | bits;
        } else {
            block.free_bits[word] = block.free_bits[word] & ~bits;
        }
        granule = granule + count;
    }
}

// The first granule in [from, limit) whose free bit is `free`; `limit`
// when there is none. Under the lock.
[[nodiscard]] usize next_with(const usize from, const bool free, const usize limit) noexcept {
    usize granule = from;
    while (granule < limit) {
        const usize word = granule / 64;
        const u64 value = free ? block.free_bits[word] : ~block.free_bits[word];
        const u64 ahead = value & (~u64{0} << (granule % 64));
        if (ahead != 0) {
            const usize found = word * 64 + static_cast<usize>(__builtin_ctzll(ahead));
            return found < limit ? found : limit;
        }
        granule = (word + 1) * 64;
    }
    return limit;
}

// The free range in [from, limit) that starts at the first free granule
// at or after `from`, cut at `limit`; {0, 0} when there is none. The heap
// searches its part of the block and the growable area its own (limit and
// from at the area's first granule), so neither takes the other's room.
// Under the lock.
[[nodiscard]] FreeRange free_run_from(const usize from, const usize limit) noexcept {
    const usize first = next_with(from, true, limit);
    if (first == limit) return FreeRange{};
    const usize last = next_with(first, false, limit);
    const FreeRange range{.begin = block.begin + first * granule_bytes, .end = block.begin + last * granule_bytes};
    return range;
}

// Puts [begin, end) (inside the block, on granules) back as free address
// space; it merges with what it touches by construction. Under the lock.
void give_range(const uptr begin, const uptr end) noexcept {
    if (begin >= end) return;
    mark_free(static_cast<usize>((begin - block.begin) / granule_bytes),
              static_cast<usize>((end - block.begin) / granule_bytes), true);
}

// Takes [begin, begin + span_bytes) as the block: its bounds, its region
// zone, its growable area and their free ranges. Under the lock.
void set_up_block(const uptr begin) noexcept {
    block.begin = begin;
    block.end = begin + span_bytes;
    block.zone_begin = aligned_at_or_after(begin, region_bytes);
    block.zone_end = block.zone_begin + zone_regions * region_bytes;
    block.area_begin = begin + heap_span_bytes;
    if constexpr (growable_bytes != 0) block.area_begin = aligned_at_or_after(block.area_begin, growable_alignment);
    block.area_end = block.area_begin + growable_bytes;
    give_range(block.begin, block.end);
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
#else
    return false; // placement 1: give_fixed_region sets the block up
#endif
#if defined(STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS)
    // The test's worst case (reservation_bytes): the block begins one
    // granule below a region boundary, inside the larger storage or
    // reservation.
    begin = aligned_at_or_after(begin + region_bytes, region_bytes) - granule_bytes;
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

void* reserve(const usize asked, const usize asked_alignment) noexcept {
    if (asked == 0 || asked_alignment == 0 || asked > usize_max - asked_alignment - granule_bytes) return nullptr;
    // Whole granules, at a granule at least (the free bitmap's unit).
    const usize bytes = (asked + granule_bytes - 1) & ~(granule_bytes - 1);
    const usize alignment = asked_alignment > granule_bytes ? asked_alignment : granule_bytes;
    uptr start = 0;
    {
        const BlockLock scope;
        if (!block_ready()) return nullptr;
        // Outside the zone first for what is smaller than a region, then
        // the first fit anywhere.
        const bool small = alignment < region_bytes && bytes < region_bytes;
        for (usize pass = small ? 0 : 1; pass < 2 && start == 0; ++pass) {
            const usize heap_limit = static_cast<usize>((block.area_begin - block.begin) / granule_bytes);
            usize from = 0;
            while (from < heap_limit) {
                const FreeRange range = free_run_from(from, heap_limit);
                if (range.end == 0) break;
                from = static_cast<usize>((range.end - block.begin) / granule_bytes);
                const uptr found = pass == 0 ? fit_outside_zone(range, bytes, alignment)
                                             : fit_in(range, range.begin, bytes, alignment);
                if (found == 0) continue;
                const usize first = static_cast<usize>((found - block.begin) / granule_bytes);
                mark_free(first, first + bytes / granule_bytes, false);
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
            // The area's own granules, first fit, as the heap's are searched.
            const usize area_first = static_cast<usize>((block.area_begin - block.begin) / granule_bytes);
            const usize area_last = static_cast<usize>((block.area_end - block.begin) / granule_bytes);
            const usize rounded = (bytes + granule_bytes - 1) & ~(granule_bytes - 1);
            usize from = area_first;
            while (from < area_last) {
                const FreeRange range = free_run_from(from, area_last);
                if (range.end == 0) break;
                from = static_cast<usize>((range.end - block.begin) / granule_bytes);
                const uptr found = fit_in(range, range.begin, rounded, alignment);
                if (found == 0) continue;
                const usize first = static_cast<usize>((found - block.begin) / granule_bytes);
                mark_free(first, first + rounded / granule_bytes, false);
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
    if (block.committed > block.committed_peak) block.committed_peak = block.committed;
    note_in_use();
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

bool release(void* const address, const usize asked, const usize alignment) noexcept {
    static_cast<void>(alignment);
    const uptr begin = reinterpret_cast<uptr>(address);
    // As reserve rounded it: whole granules.
    const usize bytes = (asked + granule_bytes - 1) & ~(granule_bytes - 1);
    {
        const BlockLock scope;
        if (!block.ready || begin < block.begin || begin > block.end || bytes > static_cast<usize>(block.end - begin) ||
            (begin - block.begin) % granule_bytes != 0) {
            return false;
        }
    }
    decommit(address, bytes);
    const BlockLock scope;
    give_range(begin, begin + bytes);
    return true;
}

usize fixed_memory_bytes() noexcept { return span_bytes; }

usize fixed_region_committed() noexcept {
    const BlockLock scope;
    const usize result = block.committed;
    return result;
}

usize fixed_region_budget() noexcept { return budget_bytes; }

void fixed_region_note_use() noexcept {
    const BlockLock scope;
    note_in_use();
}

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

FixedRegionUsage fixed_region_usage_t::operator()() const noexcept {
    FixedRegionUsage usage{};
    usage.budget = stx_minmallocpp::os::budget_bytes;
    usage.span = stx_minmallocpp::os::fixed_region_span();
    {
        const stx_minmallocpp::os::BlockLock scope;
        usage.committed = stx_minmallocpp::os::block.committed;
        usage.committed_peak = stx_minmallocpp::os::block.committed_peak;
        usage.in_use = stx_minmallocpp::os::in_use_now();
        usage.in_use_peak = stx_minmallocpp::os::block.in_use_peak;
    }
    usage.refused_last = stx_minmallocpp::refused_request_bytes();
    return usage;
}

void fixed_region_census_t::operator()(FixedRegionCensus& census) const noexcept {
    stx_minmallocpp::region_census(census);
}

} // namespace stxlib
