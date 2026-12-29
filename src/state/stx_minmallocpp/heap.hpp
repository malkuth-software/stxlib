#pragma once

// stx_minmallocpp: thread heaps and the slow paths.
//
// A heap is what one thread allocates from without a lock: for each size
// class, the current page's current free word (ClassEntry, all the fast
// path reads) and a queue of the pages the heap owns in that class.
//
// Which heap a thread uses is one trivially destructible thread_local
// pointer (the owner's rule: every thread_local is trivially destructible).
// It names one of:
//   - unbound_heap: the thread has not allocated yet. Its entries all name
//     the empty word, so the first allocation falls to the slow path with
//     no test, and the slow path gives the thread a heap of its own;
//   - a heap of the table: the thread's own, from its first allocation to
//     its exit hook;
//   - ended_heap: the thread's exit hook has run, or the thread could not
//     be given a heap. From then on the thread allocates from the orphan
//     heap, under a lock. Nothing is initialised again and nothing leaks
//     (the mimalloc audit's A4/C2).
// unbound_heap and ended_heap own nothing and are never written.
//
// Heaps live in a table of their own that is never unmapped. A slot is
// used again by a later thread, with a new owner identity: an identity is
// issued once and never again.
//
// Ownership (mimalloc v3's rule: a page is owned only while its owner will
// visit it).
//   - A heap owns the pages it allocates from: fresh ones, and abandoned
//     ones it adopts when it needs a page of the class.
//   - A page with no free block is abandoned by its owner the moment the
//     owner finds it so. Thread exit abandons every page.
//   - A release into an abandoned page claims it for the releasing
//     thread's heap only if that heap is allocating that class and holds
//     less than keep_slices (4 MiB) of pages of it; then the thread's later
//     releases into the page take the fast path. Otherwise the release leaves the
//     page abandoned: it sets the block's remote bit, counts the release in
//     the page's state, puts the page on its class's abandoned list if it
//     was full, and frees the page if that release was its last.
//   So a thread that only releases owns nothing and takes no lock, and what
//   a heap holds without visiting is at most 4 MiB per class (64 pages of
//   small blocks, 8 of medium, 1 of large). The first measurement (M4,
//   2026-11-15) had this at 8 pages: a program with 100,000 live blocks of
//   mixed sizes then left most of its pages abandoned and paid a claim and
//   an abandon for almost every allocation.
//
// Bounds (region.hpp gives the structure's): refill looks at no more than
// 64 words of one page, takes the first page of a queue, pops at most
// adopt_attempts pages from an abandoned list, or takes one run from the
// index. Its retries, and those of abandon and claim, happen only when
// another thread completed a step on the same page in between. Thread exit
// and trim are proportional to the pages the heap owns.

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/region.hpp"

namespace stxlib::stx_minmallocpp {

inline constexpr u32 adopt_attempts = 4;
inline constexpr usize keep_slices = 64;

// All the allocate fast path reads for a class. With no current page the
// entry names the empty word and the empty page.
struct ClassEntry final {
    // The free word being allocated from.
    TableWord<u64>* word{&empty_word};
    // The address of the block that bit 0 of that word stands for.
    uptr word_base{0};
    usize block_bytes{0};
    PageMeta* page{&empty_page};
};

// The pages a heap owns in one class, the current page among them.
struct ClassQueue final {
    PageMeta* first{nullptr};
    PageMeta* last{nullptr};
    u32 pages{0};
};

struct alignas(64) Heap final {
    // The identity pages name as their owner: owner_unbound for the two
    // sentinels, owner_orphan, or an identity issued by acquire (heap.cpp).
    u64 owner{owner_unbound};
    // owned_state(owner): the state of a page that is this heap's with
    // nothing pending, kept so that release compares one loaded value.
    u64 clean_state{owned_state(owner_unbound)};
    ClassEntry entries[class_count]{};
    ClassQueue queues[class_count]{};
};

extern constinit Heap unbound_heap;
extern constinit Heap ended_heap;
extern constinit thread_local Heap* current_heap;

// The lowest free block of `word`, the non-zero value just loaded from
// `cell`, the entry's current free word: stores the word back without that
// bit, counts the block live, and returns its address. One store, an
// increment and a multiply; no lock and no atomic read-modify-write.
[[nodiscard]] inline void* take_from(ClassEntry& entry, TableWord<u64>& cell, const u64 word) noexcept {
    cell.store(word & (word - 1), std::memory_order_relaxed);
    PageMeta& page = *entry.page;
    page.live = page.live + 1;
    const uptr bit = static_cast<uptr>(std::countr_zero(word));
    const uptr address = entry.word_base + bit * entry.block_bytes;
    void* const block = reinterpret_cast<void*>(address);
    return block;
}

// The lowest free block of the entry's current word, or null when that word
// is zero.
[[nodiscard]] inline void* take_block(ClassEntry& entry) noexcept {
    TableWord<u64>& cell = *entry.word;
    const u64 word = cell.load(std::memory_order_relaxed);
    if (word == 0) return nullptr;
    void* const block = take_from(entry, cell, word);
    return block;
}

// A block of class `class_index` when the heap's current word is empty.
// Gives an unbound thread its heap first, and serves a thread without one
// from the orphan heap. Null when the host refuses memory.
[[nodiscard]] void* refill(Heap& heap, usize class_index) noexcept;

// A block of `bytes` in a page of its own inside a region, aligned to
// `alignment` (a power of two up to huge_threshold). Requires
// 1 <= bytes <= huge_threshold. Null when the host refuses memory.
[[nodiscard]] void* allocate_singleton(usize bytes, usize alignment) noexcept;

// resize_in_place (allocator.hpp) for a page of one block whose block is
// live and the caller's: the page whose first slice is `head` in the
// region at `base`, whose book is `book`. Requires 1 <= bytes <= largest_request. Takes the
// structure lock when the page's length changes.
[[nodiscard]] usize resize_singleton(PageMeta& page, uptr base, uptr book, usize head, usize bytes) noexcept;

// False until the first slow path has read the host's page size and
// reserved the heap table, and for ever if the page size is not usable.
[[nodiscard]] bool ensure_started() noexcept;

// Releases block `bit` of the word pair (free_cell, remote_cell) of a page
// the calling heap does not own (heap.hpp's ownership rules say what
// follows). Refused when the block is already free or already released.
[[nodiscard]] Release release_remote(Heap& heap, PageMeta& page, TableWord<u64>& free_cell,
                                     TableWord<u64>& remote_cell, u64 bit) noexcept;

// The owner found that a page of its own has no live block. Frees the page
// unless it is the current page of its class and no longer than a medium
// page (512 KiB), which stays for the next allocation.
void release_emptied(Heap& heap, PageMeta& page) noexcept;

// Merges remote releases into every page of the heap and frees its empty
// pages, the current ones included, then returns idle memory to the host.
// Proportional to the pages owned and to the number of regions.
void trim_heap(Heap& heap) noexcept;

// The same for the orphan heap, under its lock: for a thread without a heap.
void trim_orphan() noexcept;

// After the host refused memory (a commit past a fixed region's budget, or
// the host's own refusal): trims the calling thread's heap, or the orphan
// heap for a thread without one, so the empty pages it holds and every
// region's idle units (region.hpp, "Commit units": up to idle_unit_limit
// committed and unused per region, half of a wasm32 region) are returned
// to the host before the allocation is refused. The slow paths that end in
// a refusal (refill; allocate_general in allocator.cpp) call it and try
// once more. Proportional to the pages owned and the number of regions, on
// a refusal only.
void reclaim_after_refusal() noexcept;

// Abandons every page of the heap and frees its slot. The thread's exit.
void retire_heap(Heap& heap) noexcept;

#if defined(STXLIB_STATE_PRIVATE)
// A private module's end (stxlib/module_release.hpp): every region, huge
// mapping and the heap table go back to the host at once, the directory,
// the structure and the static heaps start again as constant
// initialisation left them, the calling thread is unbound and the
// thread-exit key is deleted. A later allocation starts the allocator
// again. Nothing else of the module runs by then; the locks are taken in
// their order (orphan, then structure) only so that the tables are read
// whole.
void release_module() noexcept;
#endif

// allocate and release (allocator.hpp) for a caller that already has the
// calling thread's heap, and allocate for one that also has the size class:
// what the public calls do after they read the thread's pointer. `heap` is
// the calling thread's own (or a sentinel); passing another thread's is
// undefined. Measured apart from the public calls by
// tests/stx_minmallocpp_floor_bench.cpp.
[[nodiscard]] void* allocate_with(Heap& heap, usize size, usize alignment) noexcept;
[[nodiscard]] void* allocate_class_with(Heap& heap, usize class_index) noexcept;
[[nodiscard]] Release release_with(Heap& heap, void* address) noexcept;

} // namespace stxlib::stx_minmallocpp
