#pragma once

// stx_minmallocpp: a page's metadata, the book tables that hold it, and
// the operations on one page's blocks.
//
// A region's metadata is its book (layout.hpp gives the offsets), one
// table entry per slice of the region:
//
//   PageMeta         64 bytes per slice; a page's is at its first slice
//   RegionHeader     the region's units, its slot and its base (below)
//   slice_head       one u32 per slice: 0 when the slice is not part of a
//                    page; otherwise the region's directory cell and the
//                    index of the page's first slice (head_code, below)
//   run tables       length (u16), next and previous (u32) of free runs
//   free words       64 per slice
//   remote words     64 per slice
//
// Every slice of the region is data; nothing of the region's own memory
// is read or written by the allocator, so a region can be given back
// whole when it falls idle (region.hpp, "Retiring a region"), while its
// book, which a release of a stale address may still be reading, never is.
//
// The host hands these tables over as zero pages. Zero is the empty value
// of every table (not a page; no owner; on no list; no run; no free
// block), so a new region needs no initialising pass. The tables' types
// are implicit-lifetime (STXC B5): plain integers, TableWord (a plain
// integer reached through std::atomic_ref) and PageMeta (an aggregate of
// those, with no default member initialisers), each checked below. Their
// objects are created implicitly in the storage the host maps (P0593's
// treatment of the host's mapping calls), holding the bytes there, which
// are zero; where the library has std::start_lifetime_as_array,
// begin_table_lifetimes says so at each place a table's storage first
// appears (region.cpp), at no cost. A book that held a region before holds
// zero again in every table a region's start reads (region.cpp, retire). Assumption, stated once
// (proofs/REPORT.md): the zero representation of these integers and
// pointers is the value zero and the null pointer.
//
// A page's blocks. Block i of a page is at area + i * block_bytes, where
// area is the page's first slice's start. Its state is two bits, both
// outside the page:
//   free[i]    set: the block is free and its owner knows it;
//   remote[i]  set: a thread that does not own the page released the
//              block, and no owner has merged that yet.
// Both clear: the block is live. Both set never holds; finding it means a
// block was released twice, and stops the process.
//
// The allocator never reads or writes a block's memory, free or live.
//
// Who may touch what:
//   - free words, summary, live, and the links while the page is in a heap
//     queue: the page's owner only. Free words are atomics read and written
//     relaxed, so that a thread that does not own the page may read one
//     (to refuse a second release) without a data race.
//   - remote words: anyone sets bits with an atomic OR; the owner takes a
//     word with an atomic exchange.
//   - state: below.
//   - listed_in, and the links while the page is on an abandoned list:
//     under the structure lock (region.hpp).
//   - slices, block_bytes, divide_magic, capacity, words, class_index: set
//     when the page is made, constant until it is freed; except that a page
//     of one block changes slices and block_bytes when its block's owner
//     resizes it (heap.cpp, resize_singleton), under the structure lock,
//     with block_bytes written and read through block_bytes_of and
//     set_block_bytes (below), since usable_size reads it from any
//     thread.
//
// The links (next, previous) have one meaning: the page's neighbours on
// the one list it is on, which is its owner's class queue while it is
// owned and its class's abandoned list while listed_in says so.
//
// state = owner | (count << 48).
//
//   owner (48 bits)
//     0  no page here (what zero metadata holds); never claimable;
//     1  abandoned: a page with no owner, which any thread may claim;
//     2  the orphan heap (heap.hpp);
//     3  a thread freeing a page whose every block has been released;
//     4 and up: thread heaps. An identity is issued once and never again
//       (house style, section 3); at the last one a new thread is served
//       by the orphan heap instead.
//   count (16 bits), a hint that only ever makes someone look:
//     owned      pending_base minus the releases other threads have
//                announced since the owner last collected; so "owned and
//                nothing pending" is one value, owned_state(owner);
//     abandoned  the blocks not yet released, as far as announced: the
//                page's live count when it was abandoned, minus the
//                releases announced since. At 0 every block has been
//                released, and the thread that brought it there frees the
//                page.
//   The count can be off (a release announces after its bit was already
//   merged; a release announces to a page that was freed and made again in
//   between). It is never trusted: whoever acts on it first claims the
//   page and collects, and the bits decide.
//
// The protocol (heap.cpp) and why no release is lost: DESIGN.md 4.3.

#include "state/stx_minmallocpp/layout.hpp"
#include "state/stx_minmallocpp/os.hpp"
#include "stxlib/types.hpp"

#include <atomic>
#include <bit>
#include <memory>
#include <new>
#include <type_traits>

namespace stxlib::stx_minmallocpp {

static_assert(sizeof(std::atomic<u32>) == sizeof(u32) && sizeof(std::atomic<u64>) == sizeof(u64),
              "stx_minmallocpp: atomics have the integer's size");
// ESBMC's atomics model has no is_always_lock_free: its harnesses
// (proofs/esbmc) define STXLIB_PROOF_ESBMC. Every real build still checks
// it.
#if !defined(STXLIB_PROOF_ESBMC)
static_assert(std::atomic<u32>::is_always_lock_free && std::atomic<u64>::is_always_lock_free &&
                  std::atomic<uptr>::is_always_lock_free,
              "stx_minmallocpp: atomics are lock free");
#endif

// ---- table words ------------------------------------------------------------------

// A word of a region table that more than one thread reaches: a plain
// integer, so the tables are implicit-lifetime and need no constructor run
// over them (an array of std::atomic would need one per element, dirtying
// every table page of a new region: about 1.3 MiB). Every access goes
// through std::atomic_ref, with std::atomic's member names, so the
// protocol reads as it did. Copying one is never done.
template <typename Value>
struct TableWord final {
#if !defined(STXLIB_PROOF_ESBMC)
    static_assert(std::atomic_ref<Value>::is_always_lock_free, "stx_minmallocpp: a table word is lock free");
#endif
    Value value;

    [[nodiscard]] Value load(const std::memory_order order = std::memory_order_seq_cst) const noexcept {
        // atomic_ref<const Value> is C++26; a load writes nothing.
        const std::atomic_ref<Value> cell(const_cast<Value&>(value));
        const Value result = cell.load(order);
        return result;
    }
    void store(const Value desired, const std::memory_order order = std::memory_order_seq_cst) noexcept {
        const std::atomic_ref<Value> cell(value);
        cell.store(desired, order);
    }
    Value exchange(const Value desired, const std::memory_order order = std::memory_order_seq_cst) noexcept {
        const std::atomic_ref<Value> cell(value);
        const Value result = cell.exchange(desired, order);
        return result;
    }
    Value fetch_or(const Value bits, const std::memory_order order = std::memory_order_seq_cst) noexcept {
        const std::atomic_ref<Value> cell(value);
        const Value result = cell.fetch_or(bits, order);
        return result;
    }
    Value fetch_sub(const Value amount, const std::memory_order order = std::memory_order_seq_cst) noexcept {
        const std::atomic_ref<Value> cell(value);
        const Value result = cell.fetch_sub(amount, order);
        return result;
    }
    bool compare_exchange_strong(Value& expected, const Value desired,
                                 const std::memory_order order = std::memory_order_seq_cst) noexcept {
        const std::atomic_ref<Value> cell(value);
        const bool result = cell.compare_exchange_strong(expected, desired, order);
        return result;
    }
};

static_assert(sizeof(TableWord<u32>) == sizeof(u32) && sizeof(TableWord<u64>) == sizeof(u64) &&
                  alignof(TableWord<u64>) == alignof(u64),
              "stx_minmallocpp: a table word is its integer");
static_assert(std::is_trivially_default_constructible_v<TableWord<u64>> &&
                  std::is_trivially_destructible_v<TableWord<u64>>,
              "stx_minmallocpp: a table word is implicit-lifetime");
#if !defined(STXLIB_PROOF_ESBMC)
static_assert(std::atomic_ref<u32>::is_always_lock_free && std::atomic_ref<u64>::is_always_lock_free &&
                  std::atomic_ref<u64>::required_alignment <= alignof(u64) &&
                  std::atomic_ref<u32>::required_alignment <= alignof(u32),
              "stx_minmallocpp: a table word is a lock-free atomic in place");
#endif

// Says that the `count` objects of an implicit-lifetime table type at
// `address`, in storage the host has just mapped or committed and nothing
// uses yet, begin their lifetimes holding the bytes there. With
// std::start_lifetime_as_array this is that call, which compiles to
// nothing; without it the host's mapping is what creates them (above).
template <typename Object>
inline void begin_table_lifetimes(const uptr address, const usize count) noexcept {
    static_assert(std::is_trivially_default_constructible_v<Object> && std::is_trivially_destructible_v<Object>,
                  "stx_minmallocpp: a table type is implicit-lifetime");
#if defined(__cpp_lib_start_lifetime_as)
    static_cast<void>(std::start_lifetime_as_array<Object>(reinterpret_cast<void*>(address), count));
#else
    static_cast<void>(address);
    static_cast<void>(count);
#endif
}

// ---- checks ------------------------------------------------------------------------

// The allocator's entry and exit conditions, compiled in when
// STXLIB_STX_MINMALLOCPP_CHECKS is defined (the direct tests always; a
// Debug stxlib_state). A failed check records where and stops the process.
// The conditions are the ones the exit tables state (proofs/
// stx_minmallocpp_graph.md).
[[noreturn]] void check_failed(const char* file, i32 line) noexcept;

#if defined(STXLIB_STX_MINMALLOCPP_CHECKS)
#define STX_MINMALLOCPP_CHECK(condition)                                                         \
    ((condition) ? static_cast<void>(0) : ::stxlib::stx_minmallocpp::check_failed(__FILE__, __LINE__))
#else
#define STX_MINMALLOCPP_CHECK(condition) static_cast<void>(0)
#endif

// ---- steps -------------------------------------------------------------------------

// A mark before each operation on memory that another thread may touch at
// the same time (the atomic steps of proofs/stx_minmallocpp_graph.md,
// section 5). In every ordinary build it is nothing. In the interleaving
// checker's build (tests/stx_minmallocpp_interleave.cpp,
// STXLIB_STX_MINMALLOCPP_INTERLEAVE) it hands control to the checker, which
// decides which thread takes its next step, so that every ordering of the
// steps can be run through this code itself.
#if defined(STXLIB_STX_MINMALLOCPP_INTERLEAVE)
// The calling thread is about to take a step.
void interleave_step() noexcept;
// The calling thread cannot go on until another thread has taken a step
// (it found a lock held).
void interleave_blocked() noexcept;
#define STX_MINMALLOCPP_STEP() ::stxlib::stx_minmallocpp::interleave_step()
#else
#define STX_MINMALLOCPP_STEP() static_cast<void>(0)
#endif

// ---- the lock --------------------------------------------------------------------

// A spin lock for the allocator's structure (region.hpp) and the orphan
// heap (heap.cpp). Zero is unlocked. What a holder may do while holding
// each is stated where the lock is declared; a waiter's wait is the
// holder's bound, not a constant. Waiters yield, which is not a
// cancellation point. Not reentrant. Lock order, wherever both are held:
// the orphan lock first, then the structure lock. From the process's end on
// (os::process_ending), no path takes either: a holder may be a thread the
// host has stopped for good (allocator.hpp, "Process end"), and the tests
// are made at the entries (refill, allocate_singleton, allocate_general's
// huge path, release_general, release_last, trim, end_thread,
// thread_ending), before any lock.
struct Lock final {
    std::atomic<u32> held{0};
};

class LockScope final {
public:
    explicit LockScope(Lock& target) noexcept : target_(target) {
#if defined(STXLIB_STX_MINMALLOCPP_INTERLEAVE)
        // Taking the lock is a step; finding it held hands the turn on.
        for (;;) {
            interleave_step();
            if (target_.held.exchange(1, std::memory_order_acquire) == 0) break;
            interleave_blocked();
        }
#else
        while (target_.held.exchange(1, std::memory_order_acquire) != 0) {
            while (target_.held.load(std::memory_order_relaxed) != 0) {
                os::yield();
            }
        }
#endif
    }
    ~LockScope() { target_.held.store(0, std::memory_order_release); }
    LockScope(const LockScope&) = delete;
    LockScope& operator=(const LockScope&) = delete;

private:
    Lock& target_;
};

// ---- owners and state --------------------------------------------------------------

inline constexpr u64 owner_none = 0;
inline constexpr u64 owner_abandoned = 1;
inline constexpr u64 owner_orphan = 2;
inline constexpr u64 owner_freeing = 3;
inline constexpr u64 first_heap_owner = 4;
inline constexpr u64 owner_bits = 48;
inline constexpr u64 owner_mask = (static_cast<u64>(1) << owner_bits) - 1;
// The identity of a heap that owns nothing (heap.hpp: the unbound and the
// ended sentinels), and the end of the identities: no page ever names it,
// so "this page is mine" is false for every page such a heap looks at.
inline constexpr u64 owner_unbound = owner_mask;
inline constexpr u64 count_unit = static_cast<u64>(1) << owner_bits;
// An owned page's count with nothing pending. A page has at most 4,096
// blocks and each can be announced once between two collects, so the count
// stays above zero.
inline constexpr u64 pending_base = 8191;
static_assert(page_blocks_limit <= pending_base, "an owned page's count cannot reach zero");

[[nodiscard]] constexpr u64 owned_state(const u64 owner) noexcept {
    const u64 result = owner | (pending_base << owner_bits);
    return result;
}

[[nodiscard]] constexpr u64 abandoned_state(const u64 live) noexcept {
    const u64 result = owner_abandoned | (live << owner_bits);
    return result;
}

[[nodiscard]] constexpr u64 owner_of_state(const u64 state) noexcept {
    const u64 result = state & owner_mask;
    return result;
}

[[nodiscard]] constexpr u64 count_of_state(const u64 state) noexcept {
    const u64 result = state >> owner_bits;
    return result;
}

// ---- PageMeta ------------------------------------------------------------------------

// No default member initialisers: PageMeta is implicit-lifetime, its
// objects created in the zero pages of the region's table (above). A value
// built in code is value-initialised (`PageMeta{}`), which zeroes it.
struct alignas(64) PageMeta final {
    TableWord<u64> state;
    // The block size, and ceil(2^42 / block_bytes) (1 for a page of one
    // block, which starts the page).
    u64 block_bytes;
    u64 divide_magic;
    // Blocks in the page, and how many of them are live as far as the owner
    // has merged.
    u32 capacity;
    u32 live;
    // Bit w clear: free word w is zero. A set bit promises nothing.
    u64 summary;
    // The page's length in slices.
    u32 slices;
    // The size class, or singleton_class.
    u16 class_index;
    // Bitmap words in use, 1 to 64.
    u8 words;
    // 0: on no abandoned list. Otherwise 1 + the class whose list holds it.
    u8 listed_in;
    // The page's neighbours on the one list it is on.
    PageMeta* next;
    PageMeta* previous;
};

static_assert(sizeof(PageMeta) == 64 && alignof(PageMeta) == 64, "stx_minmallocpp: PageMeta is one cache line");
static_assert(std::is_trivially_default_constructible_v<PageMeta> && std::is_trivially_destructible_v<PageMeta>,
              "stx_minmallocpp: PageMeta is implicit-lifetime");

// A page of one block's block_bytes, which its owner may change while
// other threads read it (usable_size): relaxed atomic accesses of the plain
// field, so neither side races; the value is all either reads.
[[nodiscard]] inline u64 block_bytes_of(const PageMeta& page) noexcept {
    const std::atomic_ref<u64> cell(const_cast<u64&>(page.block_bytes));
    const u64 result = cell.load(std::memory_order_relaxed);
    return result;
}

inline void set_block_bytes(PageMeta& page, const u64 bytes) noexcept {
    const std::atomic_ref<u64> cell(page.block_bytes);
    cell.store(bytes, std::memory_order_relaxed);
}

// ---- the book's tables -------------------------------------------------------------

static_assert(sizeof(PageMeta) == page_meta_bytes, "stx_minmallocpp: the book's PageMeta table is laid out for it");

// The slices that hold `bytes` of a table.
[[nodiscard]] constexpr usize table_slices(const usize bytes) noexcept {
    const usize result = (bytes + slice_bytes - 1) / slice_bytes;
    return result;
}

// Slice 0 of a region's book's header (layout.hpp). add_region constructs
// it (placement new, so its lifetime begins; STXC B5) in the book's eager
// part, committed and zero, or as retirement left it; the initialisers
// below write zeros, on a page add_region writes anyway.
struct RegionHeader final {
    // The region's base while the book holds a region, and 0 while it
    // holds none (its slot is free: region.cpp, retire_region). Written
    // under the structure lock; read by a page's owner (place_of), for
    // whom a region with a live page is fixed.
    uptr base{0};
    // Allocated slices in each unit, 0 to 16.
    u8 unit_used[region_units]{};
    // Bit set: the unit's data is committed (one word holds a 32-bit
    // region's 16 units).
    u64 unit_committed[(region_units + word_bits - 1) / word_bits]{};
    // Committed units with no slice allocated.
    u32 idle_units{0};
    // The region's slot, whose book this is (Structure::region_books).
    u32 index{0};
};

static_assert(sizeof(RegionHeader) <= book_header_bytes, "the region header fits its place in the book");
static_assert(region_slices * sizeof(u32) <= book_lengths_offset - book_heads_offset, "slice_head fits its table");
static_assert(region_slices * sizeof(u16) <= book_nexts_offset - book_lengths_offset, "the run lengths fit their table");

// The region that holds `address`, which is inside one: its base (1 GiB
// aligned; 32-bit: 16 MiB).
[[nodiscard]] constexpr uptr region_base_of(const uptr address) noexcept {
    const uptr result = address & ~static_cast<uptr>(region_bytes - 1);
    return result;
}

// The tables' objects exist where the host mapped them (above); these
// name them from the book's address. A book is aligned to book_alignment
// (os::reserve's alignment, or the arena's stride), so each table is
// aligned to its type where its offset is.
static_assert(book_alignment % alignof(PageMeta) == 0 && book_alignment % alignof(RegionHeader) == 0 &&
                  book_alignment % alignof(TableWord<u64>) == 0,
              "a book is aligned for every table in it");
static_assert(book_metas_offset % alignof(PageMeta) == 0 && book_header_offset % alignof(RegionHeader) == 0 &&
                  book_heads_offset % alignof(TableWord<u32>) == 0 && book_free_offset % alignof(TableWord<u64>) == 0 &&
                  book_remote_offset % alignof(TableWord<u64>) == 0,
              "each table starts aligned to its type");
[[nodiscard]] inline RegionHeader& header_of(const uptr book) noexcept {
    // Laundered, so it names the object add_region constructed.
    RegionHeader* const header = std::launder(reinterpret_cast<RegionHeader*>(book + book_header_offset));
    return *header;
}

[[nodiscard]] inline TableWord<u32>* slice_heads(const uptr book) noexcept {
    TableWord<u32>* const result = reinterpret_cast<TableWord<u32>*>(book + book_heads_offset);
    return result;
}

[[nodiscard]] inline PageMeta* page_metas(const uptr book) noexcept {
    PageMeta* const result = reinterpret_cast<PageMeta*>(book + book_metas_offset);
    return result;
}

// The 64 free words, and the 64 remote words, of the page whose first slice
// is `head`.
[[nodiscard]] inline TableWord<u64>* free_words(const uptr book, const usize head) noexcept {
    const uptr address = book + book_free_offset + head * page_words * sizeof(u64);
    TableWord<u64>* const result = reinterpret_cast<TableWord<u64>*>(address);
    return result;
}

[[nodiscard]] inline TableWord<u64>* remote_words(const uptr book, const usize head) noexcept {
    const uptr address = book + book_remote_offset + head * page_words * sizeof(u64);
    TableWord<u64>* const result = reinterpret_cast<TableWord<u64>*>(address);
    return result;
}

// A slice head: the region's directory cell above head_bits, the page's
// first slice below. A book is used by one region at a time but by any
// region over the program's life, so the cell says which one wrote the
// entry: a release reading the book of a region that was retired, and
// whose slot was taken by a region at another address, finds a cell that
// is not its address's and refuses (allocator.cpp). No region is ever at
// cell 0, which would hold address 0 (add_region refuses it), so a
// page's code is never 0, and 0 is "not part of a page".
inline constexpr usize head_bits = region_shift - slice_shift; // 14 (32-bit: 8)
static_assert((static_cast<usize>(1) << head_bits) == region_slices, "a slice index fits below the cell");
static_assert(directory_cells <= (static_cast<usize>(1) << (32 - head_bits)), "a cell fits above the slice index");

[[nodiscard]] constexpr u32 head_code(const uptr base, const usize head) noexcept {
    const u32 result = static_cast<u32>(((base >> region_shift) << head_bits) | head);
    return result;
}

// Whether `code` is a page's head written by the region at directory cell
// `cell`; 0 (no page) never is, since no region is at cell 0.
[[nodiscard]] constexpr bool head_code_names(const u32 code, const usize cell) noexcept {
    const bool result = static_cast<usize>(code >> head_bits) == cell;
    return result;
}

[[nodiscard]] constexpr usize head_of_code(const u32 code) noexcept {
    const usize result = static_cast<usize>(code) & (region_slices - 1);
    return result;
}

// Where a page is, from its PageMeta's own address: the PageMeta table is
// at the start of a book aligned to more than its size (layout.hpp), so the
// address gives the book and the slice; the book's header gives the
// region. For a page the caller owns, or may act on as the one that
// emptied it, whose region is therefore fixed.
struct PagePlace final {
    uptr base{0};
    uptr book{0};
    usize head{0};
};

[[nodiscard]] inline PagePlace place_of(const PageMeta& page) noexcept {
    const uptr address = reinterpret_cast<uptr>(&page);
    const uptr book = address & ~static_cast<uptr>(book_alignment - 1);
    const usize head = static_cast<usize>(address - book - book_metas_offset) / sizeof(PageMeta);
    const PagePlace result{.base = header_of(book).base, .book = book, .head = head};
    return result;
}

// The address of the page's first block.
[[nodiscard]] constexpr uptr area_of(const PagePlace place) noexcept {
    const uptr result = place.base + (static_cast<uptr>(place.head) << slice_shift);
    return result;
}

// ---- block arithmetic ---------------------------------------------------------------

// The index of the block that contains byte `offset` of a page:
// floor(offset / block_bytes), without a division. Exact for
// offset < 2^22 and 16 <= block_bytes <= 2^19: with
// magic = ceil(2^42 / block_bytes), offset * (magic - 2^42 / block_bytes)
// < 2^22 <= 2^42 / block_bytes, and offset * magic < 2^61. A page of one
// block has magic 1 and offsets below a region (2^30), far below 2^42, so its index is 0 for every
// offset.
[[nodiscard]] constexpr u64 block_index(const u64 offset, const u64 divide_magic) noexcept {
    const u64 result = (offset * divide_magic) >> divide_shift;
    return result;
}

// Whether a byte offset is a block's first byte, from the same product
// `scaled` = offset * magic: the low 42 bits are below the magic exactly
// when block_bytes divides the offset. Why, with magic * block_bytes =
// 2^42 + r, 0 <= r < block_bytes, and offset = q * block_bytes + s:
// scaled = q * 2^42 + q * r + s * magic. For s = 0 the low bits are q * r,
// below 2^22 and so below the magic (at least 2^23). For s > 0 they are at
// least the magic and cannot wrap past 2^42 back below it, because
// q * r + s * magic < 2^42 + (q + 1) * r and (q + 1) * r is below the
// magic. A page of one block (magic 1): the low bits are the offset, below
// 1 only at 0. tests/stx_minmallocpp_tests.cpp checks it against the
// remainder for every class and every offset of its page.
inline constexpr u64 divide_mask = (static_cast<u64>(1) << divide_shift) - 1;

[[nodiscard]] constexpr bool block_starts_at(const u64 scaled, const u64 divide_magic) noexcept {
    const bool result = (scaled & divide_mask) < divide_magic;
    return result;
}

// ---- the owner's operations on one page ------------------------------------------

// What the allocator found contradicted before it stopped the process;
// kept for a debugger or a core file (integrity_stop, heap.cpp).
enum class Integrity : u32 {
    whole = 0,
    // A remote bit and a free bit name the same block: released twice.
    released_twice = 1,
    // A page being made found remote bits left by a release of a block of
    // the page that was there before.
    released_into_freed_page = 2,
    // More blocks were merged than were live.
    live_count = 3,
    // An entry or exit check failed (check_failed).
    check = 4,
    // A release of a reservation the host shows is not one
    // (release_reservation, region.cpp).
    released_unreserved = 5,
};

[[noreturn]] void integrity_stop(Integrity what) noexcept;

// The owner's view of a page is whole: every block is free or counted
// live, and the summary covers every non-zero free word. At most 64 words.
// For the checks; the owner only.
[[nodiscard]] inline bool page_whole(const PageMeta& page) noexcept {
    const PagePlace place = place_of(page);
    const TableWord<u64>* const free_cells = free_words(place.book, place.head);
    usize free_blocks = 0;
    bool covered = true;
    for (usize word = 0; word < page.words; ++word) {
        const u64 bits = free_cells[word].load(std::memory_order_relaxed);
        free_blocks = free_blocks + static_cast<usize>(std::popcount(bits));
        if (bits != 0 && ((page.summary >> word) & 1) == 0) covered = false;
    }
    const bool result = covered && free_blocks + page.live == page.capacity;
    return result;
}

// Merges every release other threads made into the page's free words. The
// caller owns the page as `owner`. The state is set back to "nothing
// pending" first, so a release that sets its bit after its word is taken
// announces again and is merged by a later collect. At most 64 words.
//
// The test of each remote word before its exchange is sequentially
// consistent, as the state store before it and release_remote's fetch_or
// and state load are (the security audit's
// A-stxlib-allocator-state-01-F1). Relaxed, it could be satisfied before
// the store on arm64: it would read 0 for a bit set just before the store,
// while that release's state load, ordered after its own fetch_or, reads
// the state from before the store and so does not announce again; the
// block would stay unmerged until some later release announces. With both
// sides sequentially consistent, either the test sees the bit or the
// release sees the cleared state and announces.
inline void collect(PageMeta& page, const u64 owner) noexcept {
    STX_MINMALLOCPP_CHECK(owner_of_state(page.state.load()) == owner);
    STX_MINMALLOCPP_STEP();
    page.state.store(owned_state(owner));
    const PagePlace place = place_of(page);
    TableWord<u64>* const free_cells = free_words(place.book, place.head);
    TableWord<u64>* const remote_cells = remote_words(place.book, place.head);
    const usize words = page.words;
    for (usize word = 0; word < words; ++word) {
        STX_MINMALLOCPP_STEP();
        if (remote_cells[word].load() == 0) continue;
        STX_MINMALLOCPP_STEP();
        const u64 released = remote_cells[word].exchange(0);
        const u64 known = free_cells[word].load(std::memory_order_relaxed);
        if ((known & released) != 0) integrity_stop(Integrity::released_twice);
        const u32 count = static_cast<u32>(std::popcount(released));
        if (count > page.live) integrity_stop(Integrity::live_count);
        free_cells[word].store(known | released, std::memory_order_relaxed);
        page.summary = page.summary | (static_cast<u64>(1) << word);
        page.live = page.live - count;
    }
    STX_MINMALLOCPP_CHECK(page_whole(page));
}

// ---- the empty sentinels -----------------------------------------------------------

// What a heap's class entry names when the class has no current page: a
// word that is always zero, so the fast path falls to the slow path with no
// test of its own, and a page nobody writes (the fast path writes a page
// only after it found a non-zero word).
inline constinit TableWord<u64> empty_word{0};
inline constinit PageMeta empty_page{};

} // namespace stxlib::stx_minmallocpp
