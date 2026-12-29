#pragma once

// stx_minmallocpp: the process-wide structure. The directory of our
// address space, the regions, the index of free slice runs, commit units,
// huge mappings, and the abandoned-page lists.
//
// Everything in Structure is guarded by Structure::lock unless it is an
// atomic. What a holder does while holding it: table edits of a fixed
// number of steps, and host calls (os.hpp: none can unwind or be
// cancelled), which are: three commits per contiguous range of
// uncommitted units a run touches; one decommit per contiguous range of
// units that go idle past the limit; one region reservation with one
// commit (and, the first time a slot is used where there is no book arena,
// one book reservation) when no run fits; and, in trim only (which a
// refusal runs: heap.hpp, reclaim_after_refusal), one decommit per idle unit of every region
// and, for each region wholly idle, its retirement (below). Every table is
// whole whenever control leaves this module.
//
// Bounded costs (the owner, 2026-11-15: no slow path with an unpredictable
// cost). Free runs of slices are filed by length in a two-level segregated
// index (TLSF: Masmano, Ripoll, Crespo and Real, "TLSF: a new dynamic
// memory allocator for real-time systems", ECRTS 2004). Finding a run that
// fits, splitting it, and coalescing a freed run with its neighbours each
// take a fixed number of steps, whatever the heap's history:
//
//   first level   floor(log2(length)), 0 to 14 (a run has 1 to 16,384
//                 slices; 32-bit: 0 to 8, 1 to 256);
//   second level  for lengths of 4 and more, the next two bits of the
//                 length (4 lists); below that one list per length (1; 2
//                 and 3).
//
// A request is rounded up to the next list's smallest length, so any run in
// the list found is long enough and no list is searched. Pages of 1, 8 and
// 64 slices are exactly a list's smallest length, so they lose nothing.
//
// Boundary tags. run_length[s] is the run's length at the first and at the
// last slice of every free run, and 0 at the first and last slice of every
// allocated run (take_run clears them). Free runs are always coalesced, so
// "the slice before mine has a non-zero tag" is exactly "a free run ends
// there". Tags inside a run mean nothing and are never read.
//
// Commit units. A unit (1 MiB of data) is committed when its first slice
// is allocated. When its last slice is freed it stays committed, as an
// idle unit, unless the region already has idle_unit_limit of them; then
// it is decommitted at once. No clock and no schedule: the decision is made
// under the lock at the moment the unit goes idle.
//
// Retiring a region (the owner, 2026-12-28, on the design note
// design-region-retirement.md). A region is wholly idle when its slices
// are one free run: run_length[0] == region_slices, one test. Then no page
// is in it (a page is made from a taken run and gives it back when freed),
// so no PageMeta of it is on a queue or a list, no block of it is live and
// no remote release is pending. Where every reserved byte is memory
// (wasm32's linear memory, the fixed block), keeping such a region keeps
// its 16 MiB from any other use, and a large request was refused with most
// of the memory idle (stx_minmallocpp_direct_tests, reservations_zeroed_once,
// on the web without threads: 288 MiB in regions, the free list's largest
// range 48 MiB, 256 KiB short of the mapping asked). So a wholly idle region
// is retired: its run leaves the index, its directory cell reads cell_none,
// its slot is freed and its address range is released to the host, which
// gives back whatever of it was committed (os.hpp, release; no decommit
// first). Its book stays: every table a release reads is there, so a
// release racing the retirement reads the book, never the released range,
// and is refused (head_code_names: the heads are all 0, and after the slot
// is reused they name the new region's cell). The same on every host.
// When: in every trim, and so after the host refuses memory: a refused
// huge mapping's reservation or commit (on the fixed block idle committed
// units hold the budget), a refused page of one block, a refused class
// refill. There allocate_general and refill (allocator.cpp, heap.cpp) give
// back what the heap holds unused (heap.hpp, reclaim_after_refusal: the
// trim, which retires) and try the request once more.
// Not in add_region: it is reached only when no free run fits the request,
// and a wholly idle region's run of region_slices fits every request
// take_run takes, so none exists then. Never on a page's free, which would
// churn a region about to be used again. A fixed number of steps per
// region, and one release.
//
// What the stamp leaves open: a release that read a region's cell, then
// stalls while the region is retired, its slot is reused at another cell
// and a page is made at the same head there, reads that page's head with
// the old cell, which no longer matches, and is refused; but if the slot's
// new region is at the same cell (the host gave the same range back), the
// stamp matches, and the release acts on the new page. Only a release of
// an address already released (a client's double release) can be that
// late, so this narrows, and does not widen, what the refusal argument
// covers (proofs/REPORT.md, release).

#include "state/stx_minmallocpp/page.hpp"
#include "stxlib/fixed_region.hpp"

#include <new>

namespace stxlib::stx_minmallocpp {

struct Heap;

// ---- the directory ---------------------------------------------------------------

// A cell's value (uptr, so a region's can name its book):
//   cell_none           not ours;
//   book | 1            a standard region occupying exactly this cell (1 GiB;
//                       32-bit: 16 MiB), whose book (layout.hpp) is at
//                       `book`, aligned to a slice, so its low bit is free;
//   even, from 2        where addresses are wide, huge_cell(index) for the
//                       huge mapping that covers it; on wasm32,
//                       cell_huge_first when one or more huge mappings start
//                       in the cell, which Structure::huge_starts lists.
inline constexpr uptr cell_none = 0;
inline constexpr uptr cell_region_tag = 1;
inline constexpr uptr cell_huge_first = 2;
static_assert(book_alignment >= 2, "a book's address leaves the region tag free");

[[nodiscard]] constexpr bool is_region_cell(const uptr cell) noexcept {
    const bool result = (cell & cell_region_tag) != 0;
    return result;
}

[[nodiscard]] constexpr bool is_huge_cell(const uptr cell) noexcept {
    const bool result = cell != cell_none && (cell & cell_region_tag) == 0;
    return result;
}

[[nodiscard]] constexpr uptr region_cell(const uptr book) noexcept {
    const uptr result = book | cell_region_tag;
    return result;
}

[[nodiscard]] constexpr uptr book_of_cell(const uptr cell) noexcept {
    const uptr result = cell & ~cell_region_tag;
    return result;
}

// Where addresses are wide: the cell of huge record `index`, and back.
[[nodiscard]] constexpr uptr huge_cell(const usize index) noexcept {
    const uptr result = cell_huge_first + (static_cast<uptr>(index) << 1);
    return result;
}

[[nodiscard]] constexpr usize huge_index_of_cell(const uptr cell) noexcept {
    const usize result = static_cast<usize>((cell - cell_huge_first) >> 1);
    return result;
}

// One cell per region-sized span below 2^address_bits. Written with release after what it names is
// ready; read with acquire. The cells are plain integers reached through
// std::atomic_ref: an array of 262,144 std::atomic objects costs the
// compiler one constructor evaluation per element, which passes Clang's
// limit for a constant initialiser with libc++, and the array must be
// constant-initialised (a run-time initialiser could zero cells already
// set). 2 MiB of zero pages where addresses are wide, touched where used.
extern constinit uptr directory[directory_cells];

// ESBMC's atomics model has no atomic_ref; its harnesses define
// STXLIB_PROOF_ESBMC and use a single-threaded shim (proofs/esbmc/
// esbmc_atomic_ref.hpp) without these members. Every real build still
// checks them.
#if !defined(STXLIB_PROOF_ESBMC)
static_assert(std::atomic_ref<uptr>::is_always_lock_free && std::atomic_ref<uptr>::required_alignment <= alignof(uptr),
              "stx_minmallocpp: a directory cell is a lock-free atomic in place");
#endif

[[nodiscard]] inline uptr directory_cell(const usize index) noexcept {
    const std::atomic_ref<uptr> cell(directory[index]);
    const uptr result = cell.load(std::memory_order_acquire);
    return result;
}

inline void set_directory_cell(const usize index, const uptr value) noexcept {
    const std::atomic_ref<uptr> cell(directory[index]);
    cell.store(value, std::memory_order_release);
}

// ---- regions ---------------------------------------------------------------------

inline constexpr u32 idle_unit_limit = 8;

// ---- free runs (TLSF) ----------------------------------------------------------------

inline constexpr usize run_first_levels = 15;
inline constexpr usize run_second_levels = 4;

// A free run's name in the index: ((region slot + 1) << 14) | first slice
// (32-bit: << 8). Every slice is data, slice 0 included, so the slot is
// counted from 1, and 0 names no run.
inline constexpr u32 no_run = 0;
inline constexpr usize run_slice_bits = head_bits;
static_assert((region_capacity + 1) << run_slice_bits <= u32_max, "a run name holds a slot and a slice index");

[[nodiscard]] constexpr u32 run_name(const usize slot, const usize slice) noexcept {
    const u32 result = static_cast<u32>(((slot + 1) << run_slice_bits) | slice);
    return result;
}

struct RunList final {
    usize first{0};
    usize second{0};
};

// The list that holds free runs of `length` slices. Requires
// 1 <= length < 2^15.
[[nodiscard]] constexpr RunList run_list_of(const usize length) noexcept {
    const usize first = static_cast<usize>(std::bit_width(length)) - 1;
    usize second = 0;
    if (first < 2) {
        second = length - (static_cast<usize>(1) << first);
    } else {
        second = (length >> (first - 2)) & 3;
    }
    const RunList result{.first = first, .second = second};
    return result;
}

// The smallest length a list holds.
[[nodiscard]] constexpr usize run_list_floor(const RunList list) noexcept {
    if (list.first < 2) {
        const usize exact = (static_cast<usize>(1) << list.first) + list.second;
        return exact;
    }
    const usize result = (4 + list.second) << (list.first - 2);
    return result;
}

static_assert(run_list_floor(run_list_of(1)) == 1 && run_list_floor(run_list_of(8)) == 8 &&
                  run_list_floor(run_list_of(64)) == 64,
              "page lengths are a list's smallest length");
static_assert(run_list_of(region_slices).first < run_first_levels && run_list_floor(run_list_of(region_slices)) == region_slices,
              "a whole region's run is a list's smallest length");

// The smallest length of the first list all of whose runs hold `need`
// slices: where fitting_list (region.cpp) starts looking. Requires
// 1 <= need < 2^14.
[[nodiscard]] constexpr usize fitting_floor(const usize need) noexcept {
    RunList list = run_list_of(need);
    if (run_list_floor(list) < need) {
        list.second = list.second + 1;
        if (list.second == run_second_levels) {
            list.first = list.first + 1;
            list.second = 0;
        }
    }
    const usize result = run_list_floor(list);
    return result;
}

// A page of one block takes a run of its slices plus its alignment's less
// one (take_run); at the largest size and alignment a page of one block
// may have (huge_threshold each), a new region's one free run must be in a
// list at or above the one fitting_list starts from. 64-bit: 1,023 slices
// against a run of 16,384; 32-bit: 127 against 256.
static_assert(fitting_floor(2 * (huge_threshold >> slice_shift) - 1) <= run_list_floor(run_list_of(region_slices)),
              "a page of one block, at any size and alignment it admits, fits a new region");

// The larger pages of one block wasm32 admits (layout.hpp, singleton_limit),
// aligned to at most a slice, so a run of their slices alone.
static_assert(fitting_floor(singleton_limit >> slice_shift) <= run_list_floor(run_list_of(region_slices)),
              "a page of one block up to singleton_limit fits a new region");

// A run of slices: `base` is its region, 0 when there is none, and `book`
// the region's book.
struct RunPlace final {
    uptr base{0};
    uptr book{0};
    usize slice{0};
};

// ---- huge mappings -------------------------------------------------------------------

inline constexpr usize huge_capacity = 4096;

// One block with a mapping to itself. `block` is the block's address while
// it is live and 0 otherwise; a release takes it with a compare-exchange,
// so a second release is refused.
//
// Where addresses are wide a mapping starts on a region boundary, reserves
// whole regions (address space that costs nothing until committed), and
// its directory cells name its record.
//
// On wasm32, where every reserved byte is linear memory, a mapping reserves
// only its own pages, aligned as its block asks (at least a host page), so
// it starts anywhere in a cell and shares cells with other mappings; a
// region still has its cell alone. Until 2026-12-27 it started on a region
// boundary too, and the rest of its last 16 MiB cell could be no other
// mapping's or region's: the fft tests on fixed memory (2905257a's count)
// had 340 MiB free in 9 ranges and still went to the break, each range
// holding no 16 MiB-aligned run of the size asked. Now the cell where a
// mapping starts lists its record in huge_starts (its directory cell reads
// cell_huge_first while the list is not empty), and a release, usable_size
// or resize finds the record by its start's cell, in at most
// huge_starts_per_cell steps. The bound: a block is huge on wasm32 only
// above huge_threshold (4 MiB) or aligned above it (8 MiB at least;
// layout.hpp, singleton_admits), and mappings do not overlap, so a 16 MiB
// cell holds at most 4 starts of the first kind and 2 of the second.
inline constexpr usize huge_starts_per_cell = 8;
static_assert(wide_addresses || (region_bytes / huge_threshold) + (region_bytes / (2 * huge_threshold)) <= huge_starts_per_cell,
              "a wasm32 cell's huge starts fit its list");
inline constexpr usize huge_start_cells = wide_addresses ? 1 : directory_cells;
struct HugeRecord final {
    std::atomic<uptr> block{0};
    usize reserved_bytes{0};
    // The bytes committed from the block's start: its usable size. Changed
    // only by the block's owner (resize_huge) and read by usable_size from
    // any thread, so atomic; relaxed, since the value is all either reads.
    std::atomic<usize> committed_bytes{0};
};

// ---- heaps ---------------------------------------------------------------------------

// Thread heaps alive at once (heap.hpp). A thread beyond this is served by
// the orphan heap.
inline constexpr usize heap_capacity = 1024;

// ---- the structure -------------------------------------------------------------------

inline constexpr u32 start_pending = 0;
inline constexpr u32 start_done = 1;
inline constexpr u32 start_refused = 2;

struct Structure final {
    Lock lock{};
    // start_pending until the first slow path; then start_done, or
    // start_refused when the host's page size is not usable.
    std::atomic<u32> started{start_pending};
    usize os_page{0};

    // Region slots: how many were ever used, the book of each (made when
    // the slot is first used, kept for the program's life), the free slots
    // (a stack of slot indices, pushed by retire_region), and the live
    // regions. A slot's book's header says whether it holds a region now
    // (RegionHeader::base). The book arena (layout.hpp): its reservation,
    // the books it holds, and how many are in use.
    usize region_count{0};
    uptr region_books[region_capacity]{};
    u16 free_region_slots[region_capacity]{};
    usize free_region_count{0};
    usize live_regions{0};
    uptr book_arena{0};
    usize book_arena_books{0};
    usize book_arena_used{0};
    // Regions retired since the start (a census, for the tests).
    usize retired_regions{0};

    // The free-run index: bit f of run_first_level set when some list of
    // first level f is not empty; bit s of run_second_level[f] set when list
    // (f, s) is not empty; run_heads the first run of each list.
    u32 run_first_level{0};
    u8 run_second_level[run_first_levels]{};
    u32 run_heads[run_first_levels][run_second_levels]{};

    // Abandoned pages that have free blocks, by class, linked through
    // PageMeta::next and previous (heap.cpp). abandoned_count mirrors each
    // list's length so that an empty list costs no lock.
    PageMeta* abandoned_first[class_count]{};
    std::atomic<u32> abandoned_count[class_count]{};

    // Thread heaps (heap.cpp): the table's reservation, how many slots were
    // ever committed, the free slots (a stack of slot indices), and the
    // next owner identity. An identity is issued once and never again; at
    // owner_unbound there are no more, and a new thread gets no heap.
    Heap* heap_table{nullptr};
    usize heap_slots_made{0};
    u16 free_heap_slots[heap_capacity]{};
    usize free_heap_count{0};
    u64 next_heap_owner{first_heap_owner};

    // Huge mappings: the records, how many were ever used, and the free
    // ones (a stack of record indices).
    HugeRecord huge[huge_capacity]{};
    usize huge_made{0};
    u16 free_huge_records[huge_capacity]{};
    usize free_huge_count{0};

    // wasm32: per directory cell, the records (index + 1; 0 for an empty
    // slot) of the huge mappings that start in it (above). Written under
    // the lock, with release; read without it, with acquire, through
    // std::atomic_ref as the directory is. One unused cell where addresses
    // are wide.
    u32 huge_starts[huge_start_cells][huge_starts_per_cell]{};
};

extern constinit Structure structure;

#if defined(STXLIB_STATE_PRIVATE)
// Releases every region, huge mapping and book and clears the directory
// (heap.cpp, release_module). The structure lock is held; the structure's
// own fields are reset by the caller after it lets go.
void release_regions_locked() noexcept;
#endif

// ---- operations ----------------------------------------------------------------------

// Releases a reservation made by os::reserve(bytes, alignment); stops the
// process (integrity_stop, released_unreserved) when the host shows the
// address is not one, since every address released is one the allocator
// recorded.
void release_reservation(void* address, usize bytes, usize alignment) noexcept;

// Reserves the book arena (layout.hpp) where memory is fixed
// (os::fixed_memory_bytes); nothing elsewhere. Called once, by the
// allocator's start, with the structure lock held. False when the host
// refuses it.
[[nodiscard]] bool reserve_book_arena() noexcept;

// Retires every wholly idle region ("Retiring a region", above) and
// returns how many. The structure lock is held. One test per region slot,
// and for each region retired a fixed number of table steps and one
// release.
usize retire_idle_regions() noexcept;

// How many regions are wholly idle now: retire_idle_regions' test, counted
// under the structure lock, nothing changed. A test's and a diagnostic's;
// one test per region slot.
[[nodiscard]] usize wholly_idle_regions() noexcept;

// Takes `count` slices whose first slice index is a multiple of
// `alignment_slices` (a power of two; 1 for no alignment), committing the
// units they touch and making a new region if no run fits. The structure
// lock is held. A RunPlace with base 0 when the host refuses memory or
// address space. A fixed number of table steps plus count / 16 + 1 unit
// steps, and three host commits per contiguous range of uncommitted units
// (one range for a run in fresh address space).
[[nodiscard]] RunPlace take_run(usize count, usize alignment_slices) noexcept;

// Gives back a run taken by take_run, whole, to the region whose book is
// `book`. The structure lock is held.
// A fixed number of steps per unit touched, plus one host decommit per
// contiguous range of units that go idle past the limit.
void give_run(uptr book, usize slice, usize count) noexcept;

// Extends the taken run [slice, slice + count) of the region with book `book` by
// the `extra` slices directly after it, if a free run starts there and
// holds them: takes them from that run, commits what they need and counts
// them as used, as take_run does. False, with the tables as they were (the
// slices free, units committed by a refused range committed and idle, as
// take_run leaves them), when no free run starts there, it is too short,
// or the host refuses. The structure lock is held. A fixed number of
// table steps plus extra / 16 + 1 unit steps.
[[nodiscard]] bool extend_run(uptr book, usize slice, usize count, usize extra) noexcept;

// Gives back the tail of the taken run [slice, slice + count), keeping its
// first `keep` slices (1 <= keep < count), as give_run gives a run back.
// The structure lock is held.
void shorten_run(uptr book, usize slice, usize count, usize keep) noexcept;

// Decommits every idle unit of every region. The structure lock is held.
// Proportional to the number of regions and their idle units; called only
// by trim.
void decommit_idle_units() noexcept;

// The test's control (tests/stx_minmallocpp_fixed_region_tests.cpp, R9):
// off, retire_idle_regions retires nothing. On by default.
void set_empty_region_release(bool on) noexcept;

#if defined(STXLIB_MINMALLOCPP_FIXED_REGION)
// The walk behind stxlib::fixed_region_census (include/stxlib/
// fixed_region.hpp): every region's pages by class, free runs, idle units
// and committed tables, and the huge mappings. Takes the lock.
void region_census(FixedRegionCensus& census) noexcept;
#endif

// A block of `bytes` in a mapping of its own, aligned to `alignment` (a
// power of two up to alignment_limit): on a region boundary (1 GiB) where
// addresses are wide; on wasm32 at the alignment or a host page, whichever
// is larger. Null when the host refuses, the records are all in use, or
// (wasm32) the cell's start list is full. One try: allocate_general
// retries after reclaim_after_refusal, which retires the wholly idle
// regions.
// Takes the lock.
[[nodiscard]] void* allocate_huge(usize bytes, usize alignment) noexcept;

// Releases the huge block that directory cell value `cell` names, if
// `address` is its start and it is live; false otherwise. Takes the lock.
[[nodiscard]] bool release_huge(uptr cell, uptr address) noexcept;

// resize_in_place (allocator.hpp) for the live huge block that directory
// cell value `cell` names when `address` is its start: its committed bytes
// grown within its reservation, or shrunk, to `bytes` rounded up to host
// pages; returns them, or 0, changing nothing, when `address` is not that
// block's start, the reservation is too small, or the host refuses.
// Requires 1 <= bytes <= largest_request. Takes no lock: the block is the
// caller's, and the record's other fields are fixed while it is live.
[[nodiscard]] usize resize_huge(uptr cell, uptr address, usize bytes) noexcept;

// The usable bytes of the live huge block that directory cell value `cell`
// names when `address` is its start; 0 otherwise. Takes no lock and
// changes nothing.
[[nodiscard]] usize huge_usable_size(uptr cell, uptr address) noexcept;

} // namespace stxlib::stx_minmallocpp
