// stx_minmallocpp: allocate, release, trim and the thread-exit entries
// (allocator.hpp states the contract).
//
// Each of allocate and release is a short common path, compiled into the
// public function itself, that hands every other case to a general routine
// kept out of line. The common paths call nothing but that hand-over, so
// they keep no value across a call and need no saved registers.
//
// allocate's common path: a request with no alignment beyond a block's own
// and a size the classes hold. Take its class by arithmetic, load the
// class's current free word, and if it is not zero store it back without
// its lowest bit, count the block live, and return word_base + bit * block
// size. No lock and no atomic read-modify-write.
//
// release's common path: a block of a page the calling thread owns with
// nothing pending from other threads, which is not the page's last live
// block. One directory cell, one slice_head entry, the block's index by one
// multiply (its low bits say whether the address is a block's first byte),
// then test and set its free bit. Every step that can refuse does so before
// anything is written.
//
// Both read the calling thread's heap pointer once; in a shared library
// that is a call into the host's loader unless the build chooses otherwise
// (DESIGN.md 8, item 1). Measured on the M4: that read is not what a small
// call's time is made of (tests/stx_minmallocpp_floor_bench.cpp).

#include "state/stx_minmallocpp/allocator.hpp"

#include "state/stx_minmallocpp/allocator_ic_checks.hpp"
#include "state/stx_minmallocpp/heap.hpp"

#include <bit>

namespace stxlib::stx_minmallocpp {

namespace {

// Every allocate the common path does not take: a bad argument, a size of
// zero, an alignment above a block's own, a size above the classes.
[[gnu::noinline]] void* allocate_general_once(Heap& heap, const usize size, const usize alignment) noexcept {
    const usize request = size == 0 ? 1 : size;
    if (alignment <= class_alignment_limit) {
        // The class of the size rounded up to the alignment has a block
        // size that is a multiple of the alignment (layout.hpp), so the
        // block is aligned with no further step.
        const usize unit = alignment < block_alignment ? block_alignment : alignment;
        const usize rounded = round_up(request, unit);
        if (rounded <= class_served_limit) {
            void* const block = allocate_class_with(heap, class_of(rounded));
            return block;
        }
    }
    if (singleton_admits(request, alignment)) {
        void* const alone = allocate_singleton(request, alignment);
        return alone;
    }
    // allocate_huge takes a lock (allocator.hpp, "Process end"); refill and
    // allocate_singleton make the same test themselves.
    if (os::process_ending()) return nullptr;
    if (!ensure_started()) return nullptr;
    // A mapping starts on a region boundary where addresses are wide (1
    // GiB, which meets every alignment allocate accepts), and at its own
    // alignment on wasm32 (region.hpp, "huge mappings").
    void* const mapped = allocate_huge(request, alignment);
    return mapped;
}

// Whether allocate_general_once serves the request from a class (whose
// refill retries a refusal itself).
[[nodiscard]] bool served_by_class(const usize size, const usize alignment) noexcept {
    if (alignment > class_alignment_limit) return false;
    const usize request = size == 0 ? 1 : size;
    const usize unit = alignment < block_alignment ? block_alignment : alignment;
    const bool result = round_up(request, unit) <= class_served_limit;
    return result;
}

// allocate_general_once, and for a page of one block or a huge mapping once
// more after a refusal, with what the heap and the regions held unused
// given back (heap.hpp, reclaim_after_refusal).
[[gnu::noinline]] void* allocate_general(Heap& heap, const usize size, const usize alignment) noexcept {
    if (!ic::admits_allocate(size, alignment)) return nullptr;
    void* const block = allocate_general_once(heap, size, alignment);
    if (block != nullptr || served_by_class(size, alignment) || os::process_ending() || !ensure_started()) {
        return block;
    }
    reclaim_after_refusal();
    void* retried = allocate_general_once(*current_heap, size, alignment);
    // On wasm32 a block up to singleton_limit is a page of one block, which
    // needs one free run inside a region; when the regions' free runs are
    // all shorter (units released here and there, the zone's regions all
    // made), the commit the trim gave back cannot be used there. The same
    // block as a mapping of its own may still fit the block's address space
    // outside the regions (the slack beside the zone, a released region's
    // room), so it is asked for there before the refusal stands. Where
    // addresses are wide a page of one block is never larger than
    // huge_threshold and every larger block is a mapping already.
    if constexpr (!wide_addresses) {
        const usize request = size == 0 ? 1 : size;
        if (retried == nullptr && singleton_admits(request, alignment) && request > class_served_limit &&
            alignment <= alignment_limit) {
            retried = allocate_huge(request, alignment);
        }
    }
    if (retried == nullptr) note_refused_request(size);
    return retried;
}

// allocate's common path. Class sizes are multiples of 16, so the class of
// the size itself is the class of the size rounded up to 16. Forced inline:
// it is the body of both allocate and allocate_with.
[[gnu::always_inline]] inline void* allocate_common(Heap& heap, const usize size, const usize alignment) noexcept {
    if (alignment <= block_alignment && size != 0 && size <= class_served_limit && std::has_single_bit(alignment)) {
        const usize class_index = class_of(size);
        ClassEntry& entry = heap.entries[class_index];
        TableWord<u64>& cell = *entry.word;
        const u64 word = cell.load(std::memory_order_relaxed);
        if (word != 0) {
            void* const block = take_from(entry, cell, word);
            return block;
        }
        void* const refilled = refill(heap, class_index);
        return refilled;
    }
    void* const other = allocate_general(heap, size, alignment);
    return other;
}

// Every release the common path does not finish: an address in a huge
// mapping, a page that is not the caller's or has releases pending, a block
// that is already free. It decides everything again from the address, so
// the common path hands over nothing but the address.
[[gnu::noinline]] Release release_general(Heap& heap, void* const address) noexcept {
    // A huge release, a release into another thread's page and an emptied
    // page may each take a lock: from the process's end on, the block stays
    // where it is (allocator.hpp, "Process end"). usable_size's tests take
    // no lock, so an address that is no live block of this allocator (one
    // from another image's copy, or one released already) is still
    // refused then.
    if (os::process_ending()) {
        const Release ending = usable_size(address) != 0 ? Release::released : Release::refused;
        return ending;
    }
    const uptr value = reinterpret_cast<uptr>(address);
    if ((value >> address_bits) != 0) return Release::refused;
    const usize cell_index = static_cast<usize>(value >> region_shift);
    const uptr cell = directory_cell(cell_index);
    if (!is_region_cell(cell)) {
        if (cell == cell_none) return Release::refused;
        const Release huge = release_huge(cell, value) ? Release::released : Release::refused;
        return huge;
    }
    const uptr book = book_of_cell(cell);
    const uptr base = region_base_of(value);
    const usize slice = static_cast<usize>(value - base) >> slice_shift;
    STX_MINMALLOCPP_STEP();
    const u32 code = slice_heads(book)[slice].load(std::memory_order_acquire);
    // No page there, or one of the region that holds this book now, at
    // another address (page.hpp, head_code).
    if (!head_code_names(code, cell_index)) return Release::refused;
    const usize head = head_of_code(code);
    PageMeta& page = page_metas(book)[head];
    const u64 offset = value - (base + (static_cast<uptr>(head) << slice_shift));
    const u64 scaled = offset * page.divide_magic;
    const u64 index = scaled >> divide_shift;
    // Only a block's first byte passes: an address inside a block, or in
    // the unused tail of a page, is not a block.
    if (!block_starts_at(scaled, page.divide_magic) || index >= page.capacity) return Release::refused;
    const usize word = static_cast<usize>(index / word_bits);
    const u64 bit = static_cast<u64>(1) << (index % word_bits);
    TableWord<u64>& free_cell = free_words(book, head)[word];
    STX_MINMALLOCPP_STEP();
    const u64 state = page.state.load(std::memory_order_relaxed);
    if (state != heap.clean_state) {
        if (owner_of_state(state) != heap.owner) {
            const Release remote = release_remote(heap, page, free_cell, remote_words(book, head)[word], bit);
            return remote;
        }
        // Mine, with releases from other threads pending: merge them first,
        // so that a block another thread already released is seen as free
        // below and its second release is refused.
        collect(page, heap.owner);
    }
    const u64 known = free_cell.load(std::memory_order_relaxed);
    if ((known & bit) != 0) {
        // Refused. The merge above may have emptied the page.
        if (page.live == 0) release_emptied(heap, page);
        return Release::refused;
    }
    STX_MINMALLOCPP_STEP();
    free_cell.store(known | bit, std::memory_order_relaxed);
    page.summary = page.summary | (static_cast<u64>(1) << word);
    page.live = page.live - 1;
    if (page.live == 0) release_emptied(heap, page);
    return Release::released;
}

// The common path released a page's last live block.
[[gnu::noinline]] Release release_last(Heap& heap, PageMeta& page) noexcept {
    // The block is free already; only the page's return, which may take a
    // lock, is left out at the process's end.
    if (os::process_ending()) return Release::released;
    release_emptied(heap, page);
    return Release::released;
}

// release's common path. Forced inline: it is the body of both release and
// release_with. It writes nothing before its last test.
[[gnu::always_inline]] inline Release release_common(Heap& heap, void* const address) noexcept {
    const uptr value = reinterpret_cast<uptr>(address);
    if ((value >> address_bits) != 0) return Release::refused;
    const usize cell_index = static_cast<usize>(value >> region_shift);
    const uptr cell = directory_cell(cell_index);
    if (!is_region_cell(cell)) {
        const Release other = release_general(heap, address);
        return other;
    }
    // The same loads as before books left the region: the cell, the head,
    // the page; the book is the cell's value, not the region's base.
    const uptr book = book_of_cell(cell);
    const uptr base = region_base_of(value);
    const usize slice = static_cast<usize>(value - base) >> slice_shift;
    STX_MINMALLOCPP_STEP();
    const u32 code = slice_heads(book)[slice].load(std::memory_order_acquire);
    if (!head_code_names(code, cell_index)) return Release::refused;
    const usize head = head_of_code(code);
    PageMeta& page = page_metas(book)[head];
    const u64 offset = value - (base + (static_cast<uptr>(head) << slice_shift));
    const u64 scaled = offset * page.divide_magic;
    const u64 index = scaled >> divide_shift;
    if (!block_starts_at(scaled, page.divide_magic) || index >= page.capacity) return Release::refused;
    const usize word = static_cast<usize>(index / word_bits);
    const u64 bit = static_cast<u64>(1) << (index % word_bits);
    TableWord<u64>& free_cell = free_words(book, head)[word];
    STX_MINMALLOCPP_STEP();
    // One test: the page is mine and nothing is pending.
    if (page.state.load(std::memory_order_relaxed) != heap.clean_state) {
        const Release other = release_general(heap, address);
        return other;
    }
    const u64 known = free_cell.load(std::memory_order_relaxed);
    if ((known & bit) != 0) {
        const Release twice = release_general(heap, address);
        return twice;
    }
    STX_MINMALLOCPP_STEP();
    free_cell.store(known | bit, std::memory_order_relaxed);
    page.summary = page.summary | (static_cast<u64>(1) << word);
    page.live = page.live - 1;
    if (page.live == 0) {
        const Release last = release_last(heap, page);
        return last;
    }
    return Release::released;
}

// Where usable_size and resize_in_place find a block: its page, or the
// directory cell of the huge mapping it may start, or neither.
struct Located final {
    PageMeta* page{nullptr};
    uptr base{0};
    uptr book{0};
    usize head{0};
    uptr cell{cell_none};
};

// release_general's tests, reading only: the address names a block's first
// byte, and the block is neither free nor pending in a remote word. For an
// address in a huge mapping only the cell, which the mapping's record
// decides on.
[[nodiscard]] Located locate_live(const uptr value) noexcept {
    const Located none{};
    if (value == 0 || (value >> address_bits) != 0) return none;
    const usize cell_index = static_cast<usize>(value >> region_shift);
    const uptr cell = directory_cell(cell_index);
    if (cell == cell_none) return none;
    if (!is_region_cell(cell)) {
        const Located huge{.cell = cell};
        return huge;
    }
    const uptr book = book_of_cell(cell);
    const uptr base = region_base_of(value);
    const usize slice = static_cast<usize>(value - base) >> slice_shift;
    const u32 code = slice_heads(book)[slice].load(std::memory_order_acquire);
    if (!head_code_names(code, cell_index)) return none;
    const usize head = head_of_code(code);
    PageMeta& page = page_metas(book)[head];
    const u64 offset = value - (base + (static_cast<uptr>(head) << slice_shift));
    const u64 scaled = offset * page.divide_magic;
    const u64 index = scaled >> divide_shift;
    if (!block_starts_at(scaled, page.divide_magic) || index >= page.capacity) return none;
    const usize word = static_cast<usize>(index / word_bits);
    const u64 bit = static_cast<u64>(1) << (index % word_bits);
    const u64 free_bits = free_words(book, head)[word].load(std::memory_order_relaxed);
    const u64 remote_bits = remote_words(book, head)[word].load(std::memory_order_relaxed);
    if (((free_bits | remote_bits) & bit) != 0) return none;
    const Located found{.page = &page, .base = base, .book = book, .head = head, .cell = cell};
    return found;
}

// allocate_at_least's slow paths, out of line as allocate's are, so its
// common path keeps nothing across a call: the class's size beside a
// refilled block, and usable_size's answer beside any other.
[[gnu::noinline]] SizedBlock sized_refill(Heap& heap, const usize class_index) noexcept {
    void* const block = refill(heap, class_index);
    const usize bytes = block != nullptr ? class_table.shapes[class_index].block_bytes : 0;
    const SizedBlock result{.address = block, .bytes = bytes};
    return result;
}

[[gnu::noinline]] SizedBlock sized_general(Heap& heap, const usize size, const usize alignment) noexcept {
    void* const block = allocate_general(heap, size, alignment);
    const SizedBlock result{.address = block, .bytes = usable_size(block)};
    return result;
}

} // namespace

void* allocate_class_with(Heap& heap, const usize class_index) noexcept {
    void* const ready = take_block(heap.entries[class_index]);
    if (ready != nullptr) return ready;
    void* const block = refill(heap, class_index);
    return block;
}

void* allocate_with(Heap& heap, const usize size, const usize alignment) noexcept {
    void* const block = allocate_common(heap, size, alignment);
    return block;
}

Release release_with(Heap& heap, void* const address) noexcept {
    const Release outcome = release_common(heap, address);
    return outcome;
}

void* allocate(const usize size, const usize alignment) noexcept {
    void* const block = allocate_common(*current_heap, size, alignment);
    return block;
}

Release release(void* const address) noexcept {
    const Release outcome = release_common(*current_heap, address);
    return outcome;
}

SizedBlock allocate_at_least(const usize size, const usize alignment) noexcept {
    Heap& heap = *current_heap;
    if (alignment <= block_alignment && size != 0 && size <= class_served_limit && std::has_single_bit(alignment)) {
        const usize class_index = class_of(size);
        ClassEntry& entry = heap.entries[class_index];
        TableWord<u64>& cell = *entry.word;
        const u64 word = cell.load(std::memory_order_relaxed);
        if (word != 0) {
            void* const block = take_from(entry, cell, word);
            const SizedBlock taken{.address = block, .bytes = entry.block_bytes};
            return taken;
        }
        const SizedBlock refilled = sized_refill(heap, class_index);
        return refilled;
    }
    const SizedBlock other = sized_general(heap, size, alignment);
    return other;
}

usize resize_in_place(void* const address, const usize size) noexcept {
    if (size > largest_request) return 0;
    const usize request = size == 0 ? 1 : size;
    const uptr value = reinterpret_cast<uptr>(address);
    const Located found = locate_live(value);
    if (is_huge_cell(found.cell)) {
        const usize huge = resize_huge(found.cell, value, request);
        return huge;
    }
    if (found.page == nullptr) return 0;
    PageMeta& page = *found.page;
    if (page.class_index != singleton_class) {
        // A class block's size is its class's, fixed.
        const usize bytes = static_cast<usize>(page.block_bytes);
        const usize result = request <= bytes ? bytes : 0;
        return result;
    }
    const usize resized = resize_singleton(page, found.base, found.book, found.head, request);
    return resized;
}

// The page's block size, or the huge block's committed bytes, of a live
// block (locate_live).
usize usable_size(const void* const address) noexcept {
    const uptr value = reinterpret_cast<uptr>(address);
    const Located found = locate_live(value);
    if (is_huge_cell(found.cell)) {
        const usize huge = huge_usable_size(found.cell, value);
        return huge;
    }
    if (found.page == nullptr) return 0;
    const usize bytes = static_cast<usize>(block_bytes_of(*found.page));
    return bytes;
}

void trim() noexcept {
    if (os::process_ending()) return;
    Heap& heap = *current_heap;
    if (heap.owner == owner_unbound) {
        trim_orphan();
        return;
    }
    trim_heap(heap);
}

void end_thread() noexcept {
    Heap* heap = current_heap;
    if (heap == &unbound_heap) {
        // The pointer reads as a fresh thread's either because the thread
        // never allocated or because the host freed its thread_local
        // storage while the thread still has a heap (os.hpp,
        // armed_context; macOS dyld, from a key destructor of its own).
        // The host still holds the heap the thread armed: give that up, so
        // that marking the thread ended below does not lose it (the
        // security audit's A-stxlib-allocator-state-01-F4).
        void* const armed = os::armed_context();
        if (armed != nullptr) heap = static_cast<Heap*>(armed);
    }
    current_heap = &ended_heap;
    os::mark_thread_ended();
    if ((*heap).owner == owner_unbound) return;
    // retire_heap takes locks (allocator.hpp, "Process end").
    if (os::process_ending()) return;
    retire_heap(*heap);
}

void thread_ending(void* const context) noexcept {
    // The host layer passes the heap the thread armed, or null where the
    // host's hook runs for every thread (Windows); then the thread's
    // pointer says whether it has one. A thread with no heap of its own
    // has nothing to give up.
    Heap* const heap = context != nullptr ? static_cast<Heap*>(context) : current_heap;
    if ((*heap).owner == owner_unbound) {
        current_heap = &ended_heap;
        return;
    }
    current_heap = &ended_heap;
    if (os::process_ending()) return;
    retire_heap(*heap);
}

} // namespace stxlib::stx_minmallocpp
