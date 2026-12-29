// Tests of stx_minmallocpp itself (src/state/stx_minmallocpp/allocator.hpp),
// linked directly into this program, so they run in every configuration,
// whatever backend stxlib_state has. Tested over the cases below, not
// proved (proofs/REPORT.md, stx_minmallocpp).
//
// What they exercise:
//   - every size class (one block of each class's size and of one byte
//     more than the class before it), the page kinds, alignments on both
//     sides of 64 KiB, pages of one block, and mappings of one block;
//   - blocks are distinct, do not overlap, and keep what was written;
//   - a page filled past its capacity (full pages abandoned, claimed again
//     by the release that follows);
//   - every refusal: null, an address that is not ours, an address in a
//     region's metadata, an address inside a block, the unused tail of a
//     page, and a second release, in the same thread and across threads;
//   - releases from another thread, a thread that exits holding blocks, a
//     thread that exits leaving a part-used page, and threads that hand
//     blocks round a ring;
//   - usable_size agrees with release: at least the request for every
//     live block at every size and alignment, and 0 for every address
//     release refuses, before and after the release;
//   - exhaustion and bad arguments as null; trim; mappings reserved and
//     released on several threads at once, never refused while the host
//     has room;
//   - on fixed memory (the one-thread web build: linear memory that never
//     grows), growth up to the memory's capacity and then a clean refusal:
//     null, the live blocks unchanged, and never while the break still has
//     room for any reservation the request could ask, nor while regions
//     left wholly idle hold it (idle_regions_are_room);
//   - wholly idle regions given back by trim on every host, and releases
//     of their addresses racing that refused (stale_releases_racing_retirement);
//   - capacity out and growth in place (allocate_at_least,
//     resize_in_place): their fixed rules on each kind of block, their
//     refusals, and long random sequences of allocations, resizes and
//     releases of every kind, alone and across threads that hand blocks
//     on, checked after every step for the class of bug each would show:
//     a reported size that is not usable_size's or is below the request, a
//     refused resize that changed the size, two live blocks that overlap,
//     and bytes of a block that changed (each block's bytes carry a mark
//     derived from its address, sampled every 16 bytes in its first 16 KiB
//     and every 16 KiB after, over all its usable bytes).

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/layout.hpp"
#include "state/stx_minmallocpp/os.hpp"
#include "state/stx_minmallocpp/region.hpp"

#include "test_support.hpp"
#include "threads_available.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstddef>
#include <functional>
#include <thread>
#include <utility>
#include <vector>

#if defined(__EMSCRIPTEN__)
#include <emscripten/heap.h>
#include <unistd.h>
#endif

namespace {

using stxlib::usize;
using stxlib::stx_minmallocpp::allocate;
using stxlib::stx_minmallocpp::allocate_at_least;
using stxlib::stx_minmallocpp::resize_in_place;
using stxlib::stx_minmallocpp::SizedBlock;
using stxlib::stx_minmallocpp::Release;
using stxlib::stx_minmallocpp::release;
using stxlib::stx_minmallocpp::usable_size;

[[nodiscard]] bool aligned_to(const void* const block, const usize alignment) {
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(block);
    const bool result = (address & static_cast<std::uintptr_t>(alignment - 1)) == 0;
    return result;
}

void round_trips() {
    const usize sizes[] = {0,     1,      15,     16,      17,      100,     128,     129,       160,
                           161,   1000,   4096,   8192,    8193,    60000,   65536,   65537,     300000,
                           524288, 524289, 600000, 5000000, 33554432, 33554433, 40000000};
    bool all_allocated = true;
    bool all_aligned = true;
    bool all_released = true;
    for (const usize size : sizes) {
        for (usize alignment = 1; alignment <= static_cast<usize>(1) << 21; alignment *= 4) {
            void* const block = allocate(size, alignment);
            if (block == nullptr) {
                all_allocated = false;
                continue;
            }
            if (!aligned_to(block, alignment) || !aligned_to(block, 16)) all_aligned = false;
            if (size != 0) {
                unsigned char* const bytes = static_cast<unsigned char*>(block);
                bytes[0] = 0x5a;
                bytes[size - 1] = 0xa5;
            }
            if (release(block) != Release::released) all_released = false;
        }
    }
    CHECK(all_allocated);
    CHECK(all_aligned);
    CHECK(all_released);
}

void every_class() {
    using stxlib::stx_minmallocpp::class_count;
    using stxlib::stx_minmallocpp::class_table;
    bool all_good = true;
    usize previous = 0;
    for (usize index = 0; index < class_count; ++index) {
        const usize block_bytes = class_table.shapes[index].block_bytes;
        // The class's largest and smallest request.
        unsigned char* const largest = static_cast<unsigned char*>(allocate(block_bytes, 16));
        unsigned char* const smallest = static_cast<unsigned char*>(allocate(previous + 1, 16));
        if (largest == nullptr || smallest == nullptr || largest == smallest) {
            all_good = false;
        } else {
            largest[0] = 1;
            largest[block_bytes - 1] = 2;
            smallest[previous] = 3;
            if (largest[0] != 1 || largest[block_bytes - 1] != 2 || smallest[previous] != 3) all_good = false;
        }
        if (largest != nullptr && release(largest) != Release::released) all_good = false;
        if (smallest != nullptr && release(smallest) != Release::released) all_good = false;
        previous = block_bytes;
    }
    CHECK(all_good);
}

// Allocates `count` blocks of `size`, checks they are distinct and do not
// overlap, fills each with its own byte, checks the fill, and releases
// them in the order `step` gives (a stride coprime to count).
void fill_and_drain(const usize size, const usize count, const usize step) {
    std::vector<unsigned char*> blocks(count, nullptr);
    bool all_allocated = true;
    for (usize index = 0; index < count; ++index) {
        blocks[index] = static_cast<unsigned char*>(allocate(size, 16));
        if (blocks[index] == nullptr) {
            all_allocated = false;
            continue;
        }
        std::memset(blocks[index], static_cast<int>(index & 0xff), size);
    }
    CHECK(all_allocated);
    if (!all_allocated) return;
    // As integers: ordering and subtracting pointers into different blocks
    // is not defined.
    std::vector<std::uintptr_t> sorted(count, 0);
    for (usize index = 0; index < count; ++index) {
        sorted[index] = reinterpret_cast<std::uintptr_t>(blocks[index]);
    }
    std::sort(sorted.begin(), sorted.end());
    bool apart = true;
    for (usize index = 1; index < count; ++index) {
        if (sorted[index] - sorted[index - 1] < size) apart = false;
    }
    CHECK(apart);
    bool kept = true;
    for (usize index = 0; index < count; ++index) {
        const unsigned char expected = static_cast<unsigned char>(index & 0xff);
        if (blocks[index][0] != expected || blocks[index][size - 1] != expected) kept = false;
    }
    CHECK(kept);
    bool all_released = true;
    usize position = 0;
    for (usize released = 0; released < count; ++released) {
        if (release(blocks[position]) != Release::released) all_released = false;
        position = (position + step) % count;
    }
    CHECK(all_released);
}

void pages_fill_and_drain() {
    // More blocks than one page holds, for a class of each page kind.
    fill_and_drain(16, 10000, 7);
    fill_and_drain(48, 5000, 3);
    fill_and_drain(1024, 300, 7);
    fill_and_drain(20000, 100, 3);
    fill_and_drain(200000, 40, 3);
    // More pages than a heap claims back of one class (64 small, 8
    // medium): the releases into the rest leave them abandoned.
    fill_and_drain(1024, 6000, 7);
    fill_and_drain(65536, 100, 7);
    // And again, so released pages and blocks are used a second time.
    fill_and_drain(16, 10000, 3);
    fill_and_drain(200000, 40, 7);
}

void refusals() {
    CHECK(release(nullptr) == Release::refused);
    int on_the_stack = 0;
    CHECK(release(&on_the_stack) == Release::refused);
    static int in_the_image = 0;
    CHECK(release(&in_the_image) == Release::refused);

    unsigned char* const block = static_cast<unsigned char*>(allocate(100, 16));
    CHECK(block != nullptr);
    if (block == nullptr) return;
    // Inside the block, and not a block start (blocks of this class are 112
    // bytes apart).
    CHECK(release(block + 8) == Release::refused);
    CHECK(release(block + 16) == Release::refused);
    // The region's metadata: its book (layout.hpp), the directory cell's
    // value, at its start and among its free words.
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(block);
    {
        using namespace stxlib::stx_minmallocpp;
        const stxlib::uptr cell = directory_cell(static_cast<usize>(address >> region_shift));
        CHECK(is_region_cell(cell));
        const stxlib::uptr book = book_of_cell(cell);
        CHECK(release(reinterpret_cast<void*>(book)) == Release::refused);
        CHECK(release(reinterpret_cast<void*>(book + book_free_offset)) == Release::refused);
    }
    // The unused tail of the page: 65,536 = 585 * 112 + 16.
    const std::uintptr_t page = address & ~static_cast<std::uintptr_t>(stxlib::stx_minmallocpp::slice_bytes - 1);
    CHECK(release(reinterpret_cast<void*>(page + 585 * 112)) == Release::refused);
    // Once, and not twice.
    CHECK(release(block) == Release::released);
    CHECK(release(block) == Release::refused);

    // A page of one block, and a mapping of one block.
    unsigned char* const alone = static_cast<unsigned char*>(allocate(600000, 16));
    unsigned char* const mapped = static_cast<unsigned char*>(allocate(40000000, 16));
    CHECK(alone != nullptr && mapped != nullptr);
    if (alone == nullptr || mapped == nullptr) return;
    CHECK(release(alone + 16) == Release::refused);
    CHECK(release(alone + stxlib::stx_minmallocpp::slice_bytes) == Release::refused);
    CHECK(release(alone) == Release::released);
    CHECK(release(alone) == Release::refused);
    CHECK(release(mapped + 4096) == Release::refused);
    CHECK(release(mapped) == Release::released);
    CHECK(release(mapped) == Release::refused);
}

// usable_size answers as release decides: a live block's start gives at
// least its request; every address release refuses gives 0.
void sizes_agree_with_release() {
    const usize sizes[] = {0, 1, 16, 17, 100, 129, 1000, 8193, 65537, 524289, 600000, 5000000, 40000000};
    bool live_sizes = true;
    bool refused_zero = true;
    for (const usize size : sizes) {
        for (usize alignment = 16; alignment <= static_cast<usize>(1) << 16; alignment *= 2) {
            unsigned char* const block = static_cast<unsigned char*>(allocate(size, alignment));
            if (block == nullptr) {
                live_sizes = false;
                continue;
            }
            const usize usable = usable_size(block);
            if (usable < size || usable == 0) live_sizes = false;
            if (usable_size(block + 16) != 0 || usable_size(block + 8) != 0) refused_zero = false;
            if (release(block) != Release::released) live_sizes = false;
            if (usable_size(block) != 0) refused_zero = false;
        }
    }
    CHECK(live_sizes);
    CHECK(refused_zero);
    int on_the_stack = 0;
    static int in_the_image = 0;
    CHECK(usable_size(nullptr) == 0);
    CHECK(usable_size(&on_the_stack) == 0);
    CHECK(usable_size(&in_the_image) == 0);
    unsigned char* const block = static_cast<unsigned char*>(allocate(100, 16));
    CHECK(block != nullptr);
    if (block == nullptr) return;
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(block);
    const std::uintptr_t region = address & ~static_cast<std::uintptr_t>(stxlib::stx_minmallocpp::region_bytes - 1);
    CHECK(usable_size(reinterpret_cast<void*>(region)) == 0);
    const std::uintptr_t page = address & ~static_cast<std::uintptr_t>(stxlib::stx_minmallocpp::slice_bytes - 1);
    CHECK(usable_size(reinterpret_cast<void*>(page + 585 * 112)) == 0);
    CHECK(usable_size(block) == 112);
    CHECK(release(block) == Release::released);
}

void bad_requests() {
    CHECK(allocate(16, 0) == nullptr);
    CHECK(allocate(16, 3) == nullptr);
    CHECK(allocate(16, static_cast<usize>(1) << 31) == nullptr);
    CHECK(allocate(stxlib::usize_max, 16) == nullptr);
    CHECK(allocate(stxlib::usize_max - 2, 4096) == nullptr);
    // More than any host maps: exhaustion is a null result. With 32-bit
    // addresses (wasm32) the largest request considered is 2 GiB less one
    // byte, and a mapping of nearly 2 GiB cannot be had beside the program
    // under Emscripten's default maximum memory of 2 GiB.
    if constexpr (stxlib::stx_minmallocpp::wide_addresses) {
        CHECK(allocate(stxlib::usize_max >> 4, 16) == nullptr);
    } else {
        CHECK(allocate(stxlib::stx_minmallocpp::largest_request - stxlib::stx_minmallocpp::slice_bytes, 16) == nullptr);
    }
    void* const still_works = allocate(64, 64);
    CHECK(still_works != nullptr);
    CHECK(release(still_works) == Release::released);
}

void large_alignments() {
    const usize alignments[] = {static_cast<usize>(1) << 17, static_cast<usize>(1) << 20, static_cast<usize>(1) << 24,
                                static_cast<usize>(1) << 26, static_cast<usize>(1) << 30};
    bool all_good = true;
    bool beyond_refused = true;
    for (const usize alignment : alignments) {
        // Above a region (16 MiB with 32-bit addresses) an alignment is
        // refused.
        if (alignment > stxlib::stx_minmallocpp::alignment_limit) {
            if (allocate(1, alignment) != nullptr) beyond_refused = false;
            continue;
        }
        void* const small = allocate(1, alignment);
        void* const large = allocate(3000000, alignment);
        if (small == nullptr || large == nullptr || !aligned_to(small, alignment) || !aligned_to(large, alignment)) {
            all_good = false;
        }
        if (small != nullptr && release(small) != Release::released) all_good = false;
        if (large != nullptr && release(large) != Release::released) all_good = false;
    }
    CHECK(all_good);
    CHECK(beyond_refused);
}

// ---- threads ----------------------------------------------------------------------

struct Batch final {
    std::vector<void*> blocks{};
    bool allocated{true};
};

void allocate_batch(Batch& batch, const usize size, const usize count) {
    batch.blocks.assign(count, nullptr);
    for (usize index = 0; index < count; ++index) {
        batch.blocks[index] = allocate(size, 16);
        if (batch.blocks[index] == nullptr) {
            batch.allocated = false;
            continue;
        }
        std::memset(batch.blocks[index], 0x3c, size);
    }
}

struct ReleaseTally final {
    usize released{0};
    usize refused{0};
};

void release_batch(const Batch& batch, ReleaseTally& tally) {
    for (void* const block : batch.blocks) {
        if (block == nullptr) continue;
        if (release(block) == Release::released) {
            tally.released = tally.released + 1;
        } else {
            tally.refused = tally.refused + 1;
        }
    }
}

void released_by_another_thread() {
    if (stxlib_tests::skipped_without_threads("stx_minmallocpp: released_by_another_thread")) return;
    // This thread allocates; another, which has no heap of its own,
    // releases. The pages that had filled were abandoned: the releases
    // leave them so, list each when its first block comes back, and free
    // each when its last does. The page still current here gets remote
    // bits, merged when this thread releases or allocates again.
    Batch batch{};
    allocate_batch(batch, 64, 20000);
    CHECK(batch.allocated);
    ReleaseTally tally{};
    std::thread other(release_batch, std::cref(batch), std::ref(tally));
    other.join();
    CHECK(tally.released == 20000 && tally.refused == 0);
    // A second release, from this thread, of blocks another thread released.
    CHECK(release(batch.blocks[0]) == Release::refused);
    CHECK(release(batch.blocks[19999]) == Release::refused);
    Batch again{};
    allocate_batch(again, 64, 20000);
    CHECK(again.allocated);
    ReleaseTally own{};
    release_batch(again, own);
    CHECK(own.released == 20000 && own.refused == 0);
}

void thread_exits_holding_blocks() {
    if (stxlib_tests::skipped_without_threads("stx_minmallocpp: thread_exits_holding_blocks")) return;
    // A thread allocates and exits; its pages are abandoned with every
    // block live. This thread releases them all, which claims the pages.
    Batch batch{};
    std::thread worker(allocate_batch, std::ref(batch), static_cast<usize>(256), static_cast<usize>(3000));
    worker.join();
    CHECK(batch.allocated);
    bool kept = true;
    for (void* const block : batch.blocks) {
        const unsigned char* const bytes = static_cast<const unsigned char*>(block);
        if (bytes == nullptr || bytes[0] != 0x3c || bytes[255] != 0x3c) kept = false;
    }
    CHECK(kept);
    ReleaseTally tally{};
    release_batch(batch, tally);
    CHECK(tally.released == 3000 && tally.refused == 0);
}

void allocate_and_release_half(Batch& batch, const usize size, const usize count) {
    allocate_batch(batch, size, count);
    for (usize index = 0; index < count; index += 2) {
        if (batch.blocks[index] != nullptr && release(batch.blocks[index]) == Release::released) {
            batch.blocks[index] = nullptr;
        }
    }
}

void thread_exits_leaving_part_used_pages() {
    if (stxlib_tests::skipped_without_threads("stx_minmallocpp: thread_exits_leaving_part_used_pages")) return;
    // The pages the worker leaves have free blocks: they go on the class's
    // abandoned list, and this thread's allocations of that class adopt
    // them.
    Batch left{};
    std::thread worker(allocate_and_release_half, std::ref(left), static_cast<usize>(512), static_cast<usize>(2000));
    worker.join();
    CHECK(left.allocated);
    Batch mine{};
    allocate_batch(mine, 512, 2000);
    CHECK(mine.allocated);
    // Nothing handed to this thread is a block the worker still holds.
    std::vector<std::uintptr_t> held{};
    for (void* const block : left.blocks) {
        if (block != nullptr) held.push_back(reinterpret_cast<std::uintptr_t>(block));
    }
    std::sort(held.begin(), held.end());
    bool disjoint = true;
    for (void* const block : mine.blocks) {
        if (std::binary_search(held.begin(), held.end(), reinterpret_cast<std::uintptr_t>(block))) disjoint = false;
    }
    CHECK(disjoint);
    ReleaseTally tally{};
    release_batch(mine, tally);
    release_batch(left, tally);
    CHECK(tally.released == 3000 && tally.refused == 0);
}

// One slot between two neighbours of the ring.
struct Slot final {
    std::atomic<void*> block{nullptr};
};

struct RingTally final {
    std::atomic<usize> failures{0};
};

// Allocates blocks and puts them in `out`; takes blocks from `in` and
// releases them. A block is released by the neighbour that took it, or by
// the thread that made it when the neighbour did not.
void ring_member(Slot& in, Slot& out, RingTally& tally, const usize rounds, const unsigned char mark) {
    for (usize round = 0; round < rounds; ++round) {
        const usize size = 16 + (round % 40) * 24;
        unsigned char* const made = static_cast<unsigned char*>(allocate(size, 16));
        if (made == nullptr) {
            static_cast<void>(tally.failures.fetch_add(1));
            continue;
        }
        made[0] = mark;
        made[size - 1] = mark;
        // What the neighbour did not take comes back and is released here;
        // nobody waits, so a member that finishes early blocks no one.
        void* const displaced = out.block.exchange(made);
        if (displaced != nullptr && release(displaced) != Release::released) static_cast<void>(tally.failures.fetch_add(1));
        void* const taken = in.block.exchange(nullptr);
        if (taken != nullptr && release(taken) != Release::released) static_cast<void>(tally.failures.fetch_add(1));
    }
}

void blocks_round_a_ring() {
    if (stxlib_tests::skipped_without_threads("stx_minmallocpp: blocks_round_a_ring")) return;
    constexpr usize members = 4;
    constexpr usize rounds = 50000;
    Slot slots[members]{};
    RingTally tally{};
    std::vector<std::thread> threads{};
    for (usize member = 0; member < members; ++member) {
        threads.emplace_back(ring_member, std::ref(slots[member]), std::ref(slots[(member + 1) % members]), std::ref(tally),
                             rounds, static_cast<unsigned char>(member + 1));
    }
    for (std::thread& thread : threads) thread.join();
    // What is still in the slots was allocated and never taken.
    bool drained = true;
    for (Slot& slot : slots) {
        void* const left = slot.block.exchange(nullptr);
        if (left != nullptr && release(left) != Release::released) drained = false;
    }
    CHECK(drained);
    CHECK(tally.failures.load() == 0);
}

// ---- capacity out and growth in place --------------------------------------------

// A block's bytes carry a mark derived from its address, written at the
// probe positions: every 16 bytes in the first 16 KiB, every 16 KiB after
// (one per host page on macOS arm64, so marking costs a page's memory, not
// its writes).
[[nodiscard]] usize next_probe(const usize at) {
    const usize result = at < 16384 ? at + 16 : at + 16384;
    return result;
}

[[nodiscard]] usize first_probe_at_or_after(const usize at) {
    if (at <= 16384) return (at + 15) & ~static_cast<usize>(15);
    const usize result = (at + 16383) & ~static_cast<usize>(16383);
    return result;
}

[[nodiscard]] unsigned char mark_of(const unsigned char* const block, const usize at) {
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(block);
    const unsigned char result = static_cast<unsigned char>((address >> 4) ^ (address >> 20) ^ (at >> 4) ^ 0x5a);
    return result;
}

void mark(unsigned char* const block, const usize from, const usize to) {
    for (usize at = first_probe_at_or_after(from); at < to; at = next_probe(at)) block[at] = mark_of(block, at);
}

[[nodiscard]] bool marked(const unsigned char* const block, const usize to) {
    for (usize at = 0; at < to; at = next_probe(at)) {
        if (block[at] != mark_of(block, at)) return false;
    }
    return true;
}

// The fixed rules: a class block keeps its class's size; a page of one
// block is whole slices, gives its tail back and takes it again; a mapping
// is whole host pages and grows within its reservation; every refusal is 0
// and changes nothing.
void growth_rules() {
    using stxlib::stx_minmallocpp::largest_request;
    using stxlib::stx_minmallocpp::slice_bytes;
    using stxlib::stx_minmallocpp::wide_addresses;
    const SizedBlock small = allocate_at_least(100, 16);
    CHECK(small.address != nullptr && small.bytes == 112 && usable_size(small.address) == 112);
    CHECK(resize_in_place(small.address, 112) == 112);
    CHECK(resize_in_place(small.address, 1) == 112);
    CHECK(resize_in_place(small.address, 0) == 112);
    CHECK(resize_in_place(small.address, 113) == 0 && usable_size(small.address) == 112);
    CHECK(resize_in_place(static_cast<unsigned char*>(small.address) + 16, 16) == 0);
    CHECK(release(small.address) == Release::released);
    CHECK(resize_in_place(small.address, 16) == 0);

    const SizedBlock alone = allocate_at_least(600000, 16);
    CHECK(alone.address != nullptr && alone.bytes == 10 * slice_bytes && usable_size(alone.address) == alone.bytes);
    unsigned char* const bytes = static_cast<unsigned char*>(alone.address);
    if (bytes == nullptr) return;
    mark(bytes, 0, alone.bytes);
    CHECK(resize_in_place(bytes, 100000) == 2 * slice_bytes && usable_size(bytes) == 2 * slice_bytes);
    // The tail just given back directly follows the page: it comes back.
    CHECK(resize_in_place(bytes, alone.bytes) == alone.bytes && usable_size(bytes) == alone.bytes);
    CHECK(marked(bytes, 2 * slice_bytes));
    CHECK(release(bytes + slice_bytes) == Release::refused);
    CHECK(resize_in_place(bytes + 3 * slice_bytes, 16) == 0);
    CHECK(resize_in_place(bytes, largest_request + 1) == 0 && usable_size(bytes) == alone.bytes);
    CHECK(release(bytes) == Release::released);
    CHECK(resize_in_place(bytes, alone.bytes) == 0 && usable_size(bytes) == 0);

    const SizedBlock mapped = allocate_at_least(40000000, 16);
    CHECK(mapped.address != nullptr && mapped.bytes >= 40000000 && mapped.bytes - 40000000 < 65536 &&
          usable_size(mapped.address) == mapped.bytes);
    unsigned char* const big = static_cast<unsigned char*>(mapped.address);
    if (big == nullptr) return;
    mark(big, 0, mapped.bytes);
    if constexpr (wide_addresses) {
        // A mapping grows in place within its region.
        const usize grown = resize_in_place(big, 80000000);
        CHECK(grown >= 80000000 && grown - 80000000 < 65536 && usable_size(big) == grown);
        mark(big, mapped.bytes, grown);
    } else {
        // Narrow addresses: a block this size is past singleton_limit, a
        // mapping that reserves just the bytes it commits (region.cpp,
        // huge_reservation), so it cannot grow in place to 80 MB.
        CHECK(resize_in_place(big, 80000000) == 0 && usable_size(big) == mapped.bytes);
    }
    const usize shrunk = resize_in_place(big, 34000000);
    CHECK(shrunk >= 34000000 && shrunk < 34000000 + 65536 && usable_size(big) == shrunk);
    CHECK(marked(big, shrunk));
    if constexpr (wide_addresses) {
        // A mapping reserves whole regions (1 GiB): it grows to exactly
        // that, and no further.
        constexpr usize gib = static_cast<usize>(1) << 30;
        CHECK(resize_in_place(big, gib + 1) == 0 && usable_size(big) == shrunk);
        CHECK(resize_in_place(big, gib) == gib && usable_size(big) == gib);
        CHECK(marked(big, shrunk));
    }
    CHECK(resize_in_place(big + 4096, 16) == 0);
    CHECK(release(big) == Release::released);
    CHECK(resize_in_place(big, 16) == 0);

    int on_the_stack = 0;
    CHECK(resize_in_place(nullptr, 16) == 0);
    CHECK(resize_in_place(&on_the_stack, 16) == 0);
    const SizedBlock refused = allocate_at_least(16, 3);
    CHECK(refused.address == nullptr && refused.bytes == 0);
    const SizedBlock too_large = allocate_at_least(largest_request + 1, 16);
    CHECK(too_large.address == nullptr && too_large.bytes == 0);
}

// Small deterministic generator (xorshift64*), so a failing sequence can be
// run again.
struct Draw final {
    std::uint64_t state;
    [[nodiscard]] std::uint64_t next() {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        const std::uint64_t result = state * 0x2545F4914F6CDD1DULL;
        return result;
    }
    [[nodiscard]] usize below(const usize limit) {
        const usize result = static_cast<usize>(next() % limit);
        return result;
    }
};

struct GrowthTally final {
    std::atomic<usize> failures{0};
    std::atomic<usize> class_kept{0};
    std::atomic<usize> single_grown{0};
    std::atomic<usize> single_refused{0};
    std::atomic<usize> single_shrunk{0};
    std::atomic<usize> huge_grown{0};
    std::atomic<usize> huge_shrunk{0};
    std::atomic<usize> capacity_refused{0};
    std::atomic<int> first_line{0};
};

// Fixed memory: the program's memory cannot grow past its size now (a
// one-thread web build, ALLOW_MEMORY_GROWTH=0: cmake/StxlibWebMemory.cmake).
// There, past the memory's capacity, a request is refused; with growth, the
// host grows and a request the test makes is never refused.
[[nodiscard]] bool memory_fixed() noexcept {
#if defined(__EMSCRIPTEN__)
    const usize now = static_cast<usize>(__builtin_wasm_memory_size(0)) * 65536;
    return emscripten_get_heap_max() <= now;
#else
    return false;
#endif
}

// The bytes the break can still move by: memory no reservation has taken,
// in one run. The break never moves back (minmallocpp_os_emscripten.cpp),
// so this only falls, whatever other threads do.
[[nodiscard]] usize room_above_break() noexcept {
#if defined(__EMSCRIPTEN__)
    const usize top = static_cast<usize>(reinterpret_cast<std::uintptr_t>(::sbrk(0)));
    const usize limit = emscripten_get_heap_max();
    return limit > top ? limit - top : 0;
#else
    return stxlib::usize_max;
#endif
}

// Whether a refusal of `size` at `alignment`, with `room` left above the
// break after it, is the fixed memory's capacity: only on fixed memory, and
// only when the break could not have held any reservation the request asks
// for, which is at most the request, a region of rounding and a region of
// alignment (alignment_limit is region_bytes) past a region the break's own
// alignment can waste. A refusal with more room is early: a defect.
[[nodiscard]] bool refusal_is_capacity(const usize size, const usize alignment, const usize room,
                                       const bool fixed) noexcept {
    using stxlib::stx_minmallocpp::region_bytes;
    if (!fixed) return false;
    const usize slack = 3 * region_bytes + (alignment > region_bytes ? alignment : 0);
    if (size > stxlib::usize_max - slack) return true;
    return room < size + slack;
}

// A null from allocate_at_least(size, alignment): counted as the capacity
// when it is one, else a failure, printed with `what`.
void judge_refusal(GrowthTally& tally, const char* const what, const usize size, const usize alignment, const int line) {
    const usize room = room_above_break();
    if (refusal_is_capacity(size, alignment, room, memory_fixed())) {
        static_cast<void>(tally.capacity_refused.fetch_add(1));
        return;
    }
    std::printf("%s: allocate_at_least(%zu, %zu) gave null with %zu bytes above the break\n", what, size, alignment, room);
    if (tally.failures.fetch_add(1) == 0) tally.first_line.store(line);
}

// Counts a failure and keeps the line of the first, for the report.
void report(const char* const name, const GrowthTally& tally) {
    std::printf("%s: in-class resizes %zu; pages of one block grown %zu, refused %zu, shrunk %zu; mappings grown %zu, "
                "shrunk %zu; allocations refused at the fixed memory's capacity %zu\n",
                name, tally.class_kept.load(), tally.single_grown.load(), tally.single_refused.load(),
                tally.single_shrunk.load(), tally.huge_grown.load(), tally.huge_shrunk.load(),
                tally.capacity_refused.load());
}

void fail_at(GrowthTally& tally, const int line) {
    if (tally.failures.fetch_add(1) == 0) tally.first_line.store(line);
}
#define fail(tally) fail_at((tally), __LINE__)

struct GrowthPlan final {
    std::uint64_t seed{1};
    usize steps{0};
    usize live_limit{0};
    // The most usable bytes live at once, and the largest request.
    usize budget{0};
    usize largest{0};
};

// A request size: mostly small, some pages of one block, a few mappings.
[[nodiscard]] usize drawn_size(Draw& draw, const usize largest) {
    const usize kind = draw.below(20);
    usize result = 1 + draw.below(4096);
    if (kind >= 10 && kind < 15) result = 4096 + draw.below(600000);
    if (kind >= 15 && kind < 19) result = 524289 + draw.below(8 * 1024 * 1024);
    if (kind == 19) result = 33554433 + draw.below(largest > 33554433 ? largest - 33554433 : 1);
    return result < largest ? result : largest;
}

// The live blocks' ranges never overlap.
[[nodiscard]] bool disjoint(std::vector<unsigned char*> live) {
    std::sort(live.begin(), live.end());
    for (usize index = 1; index < live.size(); ++index) {
        if (live[index - 1] + usable_size(live[index - 1]) > live[index]) return false;
    }
    return true;
}

// Releases a block after checking its marks. With no other thread
// allocating (`alone`), the address is then no block at all.
void release_checked(unsigned char* const block, GrowthTally& tally, const bool alone) {
    if (!marked(block, usable_size(block))) fail(tally);
    if (release(block) != Release::released) fail(tally);
    if (alone && (usable_size(block) != 0 || resize_in_place(block, 16) != 0)) fail(tally);
}

// What kind of block a live block is, from the allocator's own records: a
// mapping of its own (its directory cell is not a region's), a page of one
// block, or a block of a class.
enum class BlockKind : unsigned char { in_class, single, huge };

[[nodiscard]] BlockKind kind_of(const unsigned char* const block) {
    using namespace stxlib::stx_minmallocpp;
    const stxlib::uptr value = reinterpret_cast<stxlib::uptr>(block);
    const stxlib::uptr cell = directory_cell(static_cast<usize>(value >> region_shift));
    if (!is_region_cell(cell)) return BlockKind::huge;
    const stxlib::uptr book = book_of_cell(cell);
    const stxlib::uptr base = region_base_of(value);
    const stxlib::u32 code = slice_heads(book)[static_cast<usize>(value - base) >> slice_shift].load();
    const bool alone = page_metas(book)[head_of_code(code)].class_index == singleton_class;
    const BlockKind result = alone ? BlockKind::single : BlockKind::in_class;
    return result;
}

// One sequence: allocate_at_least, resize_in_place (grow, shrink, either
// side of the current size), release and trim, drawn at random; blocks
// taken from `in` join this thread's, and some are handed to `out`.
void run_growth(const GrowthPlan plan, GrowthTally& tally, Slot* const in, Slot* const out) {
    Draw draw{.state = plan.seed * 0x9E3779B97F4A7C15ULL + 1};
    std::vector<unsigned char*> live{};
    usize held = 0;
    for (usize step = 0; step < plan.steps; ++step) {
        if (in != nullptr) {
            unsigned char* const taken = static_cast<unsigned char*>(in->block.exchange(nullptr));
            if (taken != nullptr) {
                if (!marked(taken, usable_size(taken))) fail(tally);
                live.push_back(taken);
                held = held + usable_size(taken);
            }
        }
        const usize action = draw.below(100);
        if (action < 2) {
            stxlib::stx_minmallocpp::trim();
            continue;
        }
        if (live.empty() || (action < 40 && live.size() < plan.live_limit)) {
            const usize size = drawn_size(draw, plan.largest);
            if (held + size > plan.budget) continue;
            const usize alignment = draw.below(4) != 0 ? 16 : static_cast<usize>(1) << (4 + draw.below(18));
            const SizedBlock made = allocate_at_least(size, alignment);
            unsigned char* const block = static_cast<unsigned char*>(made.address);
            if (block == nullptr) {
                judge_refusal(tally, "growth step", size, alignment, __LINE__);
                continue;
            }
            if (made.bytes < size || made.bytes != usable_size(block) || !aligned_to(block, alignment)) {
                static const char* const kinds[] = {"in_class", "single", "huge"};
                const char* const broke = made.bytes < size                   ? "short"
                                          : made.bytes != usable_size(block) ? "usable size differs"
                                                                             : "misaligned";
                std::printf("growth step: allocate_at_least(%zu, %zu) %s: %zu bytes, usable %zu, kind %s, address mod 2^21 %zu\n",
                            size, alignment, broke, made.bytes, usable_size(block),
                            kinds[static_cast<unsigned>(kind_of(block))],
                            static_cast<usize>(reinterpret_cast<std::uintptr_t>(block) & ((static_cast<usize>(1) << 21) - 1)));
                fail(tally);
                continue;
            }
            mark(block, 0, made.bytes);
            live.push_back(block);
            held = held + made.bytes;
            continue;
        }
        const usize which = draw.below(live.size());
        unsigned char* const block = live[which];
        const usize before = usable_size(block);
        if (action < 75) {
            // Grow (to up to three times), shrink (to as little as an
            // eighth), or a size near the current one.
            const usize how = draw.below(3);
            usize wanted = before + 1 + draw.below(before * 2);
            if (how == 1) wanted = 1 + before / 8 + draw.below(before);
            if (how == 2) wanted = before > 64 ? before - 32 + draw.below(64) : 1 + draw.below(128);
            if (wanted > before && held + wanted - before > plan.budget) continue;
            const usize after = resize_in_place(block, wanted);
            const usize reported = usable_size(block);
            const BlockKind kind = kind_of(block);
            const bool huge = kind == BlockKind::huge;
            const bool single = kind == BlockKind::single;
            if (after == 0) {
                if (reported != before) fail(tally);
                if (single && wanted > before) static_cast<void>(tally.single_refused.fetch_add(1));
                continue;
            }
            if (after < wanted || after != reported) fail(tally);
            const usize kept = after < before ? after : before;
            if (!marked(block, kept)) fail(tally);
            if (after > before) mark(block, before, after);
            held = held + after - before;
            if (kind == BlockKind::in_class) {
                if (after != before) fail(tally);
                static_cast<void>(tally.class_kept.fetch_add(1));
            } else if (single) {
                static_cast<void>((after > before ? tally.single_grown : tally.single_shrunk).fetch_add(1));
            } else if (huge && after != before) {
                static_cast<void>((after > before ? tally.huge_grown : tally.huge_shrunk).fetch_add(1));
            }
        } else if (out != nullptr && action < 82) {
            unsigned char* const displaced = static_cast<unsigned char*>(out->block.exchange(block));
            live[which] = live.back();
            live.pop_back();
            held = held - before;
            if (displaced != nullptr) {
                // Its neighbour did not take it: it comes back here.
                live.push_back(displaced);
                held = held + usable_size(displaced);
            }
        } else {
            release_checked(block, tally, out == nullptr);
            live[which] = live.back();
            live.pop_back();
            held = held - before;
        }
        if (!disjoint(live)) fail(tally);
    }
    for (unsigned char* const block : live) release_checked(block, tally, out == nullptr);
}

// The random sequences above grow a block in place only when its
// neighbourhood allows, so whether they grow a mapping or a page of one
// block at all depends on what earlier tests and other threads left. On
// wasm32 that can be never: there a mapping reserves exactly the bytes it
// first commits (region.cpp, huge_reservation), so it grows only back into
// a tail it gave up, and a block reaches a mapping below singleton_limit
// only through an alignment above a slice. The two growths below are sure
// on every target once their block is made, so the checks that growth
// happened do not hang on prior state; and the block is made whenever the
// host has the address space and memory for it, whatever other threads
// reserve and release at the same time (os.hpp, reserve;
// mapping_traffic_never_refused below).

// A mapping of its own grows back into the tail it gave up: its
// reservation is its own, so no other thread can take that tail. 34 MiB
// is past huge_threshold where addresses are wide; the alignment of two
// slices makes it a mapping on wasm32 too (layout.hpp, singleton_admits).
void force_mapping_growth(GrowthTally& tally) {
    using stxlib::stx_minmallocpp::slice_bytes;
    const SizedBlock made = allocate_at_least(static_cast<usize>(34) * 1024 * 1024, 2 * slice_bytes);
    unsigned char* const block = static_cast<unsigned char*>(made.address);
    if (block == nullptr) {
        judge_refusal(tally, "force_mapping_growth", static_cast<usize>(34) * 1024 * 1024, 2 * slice_bytes, __LINE__);
        return;
    }
    if (kind_of(block) != BlockKind::huge) {
        static const char* const kinds[] = {"in_class", "single", "huge"};
        std::printf("force_mapping_growth: allocate_at_least(34 MiB, two slices) gave a block of kind %s, %zu bytes\n",
                    kinds[static_cast<unsigned>(kind_of(block))], made.bytes);
        fail(tally);
        static_cast<void>(release(block));
        return;
    }
    mark(block, 0, made.bytes);
    const usize shrunk = resize_in_place(block, made.bytes / 2);
    if (shrunk == 0 || shrunk >= made.bytes || !marked(block, shrunk)) fail(tally);
    if (shrunk != 0 && shrunk < made.bytes) static_cast<void>(tally.huge_shrunk.fetch_add(1));
    const usize grown = resize_in_place(block, made.bytes);
    if (grown != made.bytes || usable_size(block) != made.bytes) fail(tally);
    if (grown == made.bytes) {
        static_cast<void>(tally.huge_grown.fetch_add(1));
        mark(block, shrunk, grown);
    }
    release_checked(block, tally, false);
}

// A page of one block takes back the tail it just gave up, which directly
// follows it (growth_rules). Only with no other thread allocating is that
// tail sure to be free still, so this runs alone.
void force_single_growth(GrowthTally& tally) {
    using stxlib::stx_minmallocpp::slice_bytes;
    const SizedBlock made = allocate_at_least(600000, 16);
    unsigned char* const block = static_cast<unsigned char*>(made.address);
    if (block == nullptr) {
        judge_refusal(tally, "force_single_growth", 600000, 16, __LINE__);
        return;
    }
    if (kind_of(block) != BlockKind::single) {
        fail(tally);
        if (block != nullptr) static_cast<void>(release(block));
        return;
    }
    mark(block, 0, made.bytes);
    const usize shrunk = resize_in_place(block, 100000);
    if (shrunk != 2 * slice_bytes || !marked(block, shrunk)) fail(tally);
    if (shrunk != 0 && shrunk < made.bytes) static_cast<void>(tally.single_shrunk.fetch_add(1));
    const usize grown = resize_in_place(block, made.bytes);
    if (grown != made.bytes || usable_size(block) != made.bytes) fail(tally);
    if (grown == made.bytes) {
        static_cast<void>(tally.single_grown.fetch_add(1));
        mark(block, shrunk, grown);
    }
    release_checked(block, tally, true);
}

// A member of growth_across_threads: a sure growth of a mapping while the
// others run, then its random sequence.
void grow_among_others(const GrowthPlan plan, GrowthTally& tally, Slot* const in, Slot* const out) {
    force_mapping_growth(tally);
    run_growth(plan, tally, in, out);
}

void growth_sequences() {
    GrowthTally tally{};
    const GrowthPlan plan{.seed = 7, .steps = 6000, .live_limit = 64, .budget = 768 * 1024 * 1024, .largest = 72 * 1024 * 1024};
    run_growth(plan, tally, nullptr, nullptr);
    force_mapping_growth(tally);
    force_single_growth(tally);
    report("growth sequences", tally);
    if (tally.failures.load() != 0) std::printf("growth sequences: %zu failures, the first at line %d\n", tally.failures.load(), tally.first_line.load());
    CHECK(tally.failures.load() == 0);
    // Every kind was resized in place, not only refused.
    CHECK(tally.class_kept.load() != 0);
    CHECK(tally.single_grown.load() != 0 && tally.single_shrunk.load() != 0);
    CHECK(tally.huge_grown.load() != 0 && tally.huge_shrunk.load() != 0);
}

// The same sequences on four threads at once, each handing some blocks to
// the next (which resizes and releases them: a block's owner may be any
// thread), so resizes race allocations, releases (local and remote) and
// trims of neighbouring pages in the same regions. Overlap is checked
// through the marks here: a block another thread's block overlaps has its
// bytes changed.
void growth_across_threads() {
    if (stxlib_tests::skipped_without_threads("stx_minmallocpp: growth_across_threads")) return;
    constexpr usize members = 4;
    GrowthTally tally{};
    Slot slots[members]{};
    std::vector<std::thread> threads{};
    for (usize member = 0; member < members; ++member) {
        const GrowthPlan plan{.seed = 100 + member, .steps = 3000, .live_limit = 24, .budget = 160 * 1024 * 1024,
                              .largest = 40 * 1024 * 1024};
        threads.emplace_back(grow_among_others, plan, std::ref(tally), &slots[member], &slots[(member + 1) % members]);
    }
    for (std::thread& thread : threads) thread.join();
    report("growth across threads", tally);
    GrowthTally left{};
    for (Slot& slot : slots) {
        unsigned char* const block = static_cast<unsigned char*>(slot.block.exchange(nullptr));
        if (block != nullptr) release_checked(block, left, true);
    }
    force_single_growth(tally);
    if (tally.failures.load() != 0) std::printf("growth across threads: %zu failures, the first at line %d\n", tally.failures.load(), tally.first_line.load());
    CHECK(tally.failures.load() == 0 && left.failures.load() == 0);
    CHECK(tally.single_grown.load() != 0 && tally.huge_grown.load() != 0);
}

// Mappings reserved and released on several threads at once: every
// request the host can meet is met. A reservation that another thread's
// reservation can make fail (a reserve that loses the address it chose,
// a bounded number of tries running out) shows here as a null. Every
// request is a mapping on every target, and a small one: aligned above
// huge_threshold, which no page of one block takes (layout.hpp,
// singleton_admits), with a size of a few slices. A mapping starts on a
// region boundary where addresses are wide, and at its own alignment (8 or
// 16 MiB here) on wasm32, so the reservations compete for the same aligned
// addresses as large ones do, while on wasm32, where each reservation is
// zeroed whole, the zeroing stays a few slices. Each thread holds at most
// two, so the host's memory is never what runs out, and the sizes and
// alignments vary so that the reservations differ. Where addresses are
// wide each mapping reserves a whole region, so the rounds are many, for
// races enough to lose; on wasm32 the break is the one contended place,
// and fewer do.
struct MappingTraffic final {
    std::atomic<usize> waiting{0};
    std::atomic<usize> nulls{0};
    std::atomic<usize> not_huge{0};
};

// One thread of mapping_traffic_never_refused: waits for the others, then
// takes a mapping and gives back the one before, `rounds` times.
void map_among_others(const usize seed, const usize rounds, MappingTraffic& traffic) {
    using stxlib::stx_minmallocpp::huge_threshold;
    using stxlib::stx_minmallocpp::slice_bytes;
    static_cast<void>(traffic.waiting.fetch_sub(1));
    while (traffic.waiting.load() != 0) std::this_thread::yield();
    void* held = nullptr;
    for (usize round = 0; round < rounds; ++round) {
        const usize size = slice_bytes + 1 + ((seed * 7919 + round * 104729) % (4 * slice_bytes));
        const usize alignment = (round % 2 == 0) ? 2 * huge_threshold : 4 * huge_threshold;
        const SizedBlock made = allocate_at_least(size, alignment);
        if (made.address == nullptr) {
            if (traffic.nulls.fetch_add(1) == 0) std::printf("mapping traffic: allocate_at_least(%zu, %zu) gave null\n", size, alignment);
            continue;
        }
        if (kind_of(static_cast<unsigned char*>(made.address)) != BlockKind::huge) static_cast<void>(traffic.not_huge.fetch_add(1));
        if (held != nullptr) static_cast<void>(release(held));
        held = made.address;
    }
    if (held != nullptr) static_cast<void>(release(held));
}

void mapping_traffic_never_refused() {
    if (stxlib_tests::skipped_without_threads("stx_minmallocpp: mapping_traffic_never_refused")) return;
    constexpr usize members = 6;
    constexpr usize rounds = stxlib::stx_minmallocpp::wide_addresses ? 200 : 50;
    static_assert(4 * stxlib::stx_minmallocpp::huge_threshold <= stxlib::stx_minmallocpp::alignment_limit,
                  "the alignments asked are ones allocate accepts");
    MappingTraffic traffic{};
    traffic.waiting.store(members);
    std::vector<std::thread> threads{};
    for (usize index = 0; index < members; ++index) threads.emplace_back(map_among_others, index, rounds, std::ref(traffic));
    for (std::thread& thread : threads) thread.join();
    CHECK(traffic.nulls.load() == 0);
    CHECK(traffic.not_huge.load() == 0);
}

// The fixed memory's contract, and the judge the growth sequences use. The
// negative control: a refusal while the break has room for the request is
// early, on fixed memory as with growth, so the sequences fail on one; and
// with growth no refusal is ever the capacity. On fixed memory, a request
// past all the room left is refused cleanly: null, a block made before it
// keeps its bytes and is released as before, and a request that fits is
// still met afterwards.
void fixed_memory_refuses_cleanly() {
    using stxlib::stx_minmallocpp::region_bytes;
    using stxlib::stx_minmallocpp::slice_bytes;
    const usize room = room_above_break();
    CHECK(!refusal_is_capacity(slice_bytes, 16, 4 * region_bytes + slice_bytes, true));
    CHECK(!refusal_is_capacity(slice_bytes, 16, 0, false));
    CHECK(refusal_is_capacity(slice_bytes, 16, region_bytes, true));
    if (!memory_fixed()) return;
    // Run first, while the memory is mostly unreserved: the judge calls a
    // refusal of a slice now early.
    CHECK(room >= 4 * region_bytes + slice_bytes);
    CHECK(!refusal_is_capacity(slice_bytes, 16, room, true));
    const SizedBlock kept = allocate_at_least(4 * slice_bytes, 16);
    unsigned char* const before = static_cast<unsigned char*>(kept.address);
    CHECK(before != nullptr);
    if (before == nullptr) return;
    mark(before, 0, kept.bytes);
    const usize past = room_above_break() + region_bytes;
    const SizedBlock refused = allocate_at_least(past, 16);
    CHECK(refused.address == nullptr);
    if (refused.address != nullptr) static_cast<void>(release(refused.address));
    CHECK(refusal_is_capacity(past, 16, room_above_break(), true));
    CHECK(marked(before, kept.bytes));
    CHECK(usable_size(before) == kept.bytes);
    void* const after = allocate(slice_bytes, 16);
    CHECK(after != nullptr);
    if (after != nullptr) CHECK(release(after) == Release::released);
    CHECK(release(before) == Release::released);
}

void trim_then_use() {
    stxlib::stx_minmallocpp::trim();
    fill_and_drain(96, 4000, 7);
    stxlib::stx_minmallocpp::trim();
    void* const block = allocate(32, 16);
    CHECK(block != nullptr);
    CHECK(release(block) == Release::released);
}

// ---- idle regions (region.hpp, "Retiring a region") ------------------------

// The class: memory the allocator holds but does not use is room for the
// next request. A region whose slices are all free again is given back
// whole (by trim, and when the host refuses a mapping's reservation, which
// is then tried once more), so on fixed memory a request is never refused
// while idle regions hold the room it needs; and a release of an address
// in a region given back reads only the region's book, which is never
// given back, and is refused.
//
// fill_regions makes pages of one block (1 MiB, past the largest class,
// and below a mapping on every target: layout.hpp, singleton_limit) until
// the allocator has added `regions` regions, or, with `regions` 0, until it
// refuses one. Each new region then holds only these pages: a region is
// added only when no free run fits, and nothing else allocates meanwhile
// (the vector's room is taken first).
[[nodiscard]] std::vector<void*> fill_regions(const usize regions, const usize cap) {
    std::vector<void*> pages{};
    pages.reserve(cap);
    const usize start = stxlib::stx_minmallocpp::structure.live_regions;
    for (usize index = 0; index < cap; ++index) {
        if (regions != 0 && stxlib::stx_minmallocpp::structure.live_regions >= start + regions && index % 4 == 3) break;
        void* const page = allocate(static_cast<usize>(1) << 20, 16);
        if (page == nullptr) break;
        pages.push_back(page);
    }
    return pages;
}

// The allocator's memory, modelled in region-sized units: each unit is
// free (the break's, or released), a region with live pages, or a region
// wholly idle. A mapping of `need` units takes one run of free units.
struct IdleModel final {
    enum class Unit : unsigned char { free, used, idle };
    std::vector<Unit> units{};
    bool retires{false};

    [[nodiscard]] usize longest_free() const {
        usize best = 0;
        usize run = 0;
        for (const Unit unit : units) {
            run = unit == Unit::free ? run + 1 : 0;
            best = run > best ? run : best;
        }
        return best;
    }

    // The fill: a region in every unit, its pages live.
    void fill() {
        for (Unit& unit : units) unit = Unit::used;
    }

    // Every page released: every region wholly idle.
    void release_all() {
        for (Unit& unit : units) {
            if (unit == Unit::used) unit = Unit::idle;
        }
    }

    // A mapping: refused by the host when no free run holds it; then, if
    // the allocator retires, its idle regions become free and the host is
    // asked once more.
    [[nodiscard]] bool map(const usize need) {
        if (longest_free() >= need) return true;
        if (!retires) return false;
        for (Unit& unit : units) {
            if (unit == Unit::idle) unit = Unit::free;
        }
        const bool result = longest_free() >= need;
        return result;
    }
};

// The fill, the release of every page and the mapping, on the model: met
// when the allocator retires, refused when it keeps its regions.
[[nodiscard]] bool model_idle_request(const usize memory, const usize need, const bool retires) {
    IdleModel model{};
    model.units.assign(memory, IdleModel::Unit::free);
    model.retires = retires;
    model.fill();
    model.release_all();
    const bool result = model.map(need);
    return result;
}

// The pages a fill on fixed memory may make: every MiB of the memory.
[[nodiscard]] usize memory_pages() noexcept {
#if defined(__EMSCRIPTEN__)
    const usize result = static_cast<usize>(emscripten_get_heap_max() >> 20) + 1;
    return result;
#else
    return 8192;
#endif
}

// On every host: the regions a fill adds are given back by trim once their
// pages are released, and a release or usable_size of one of those pages
// afterwards is refused, the directory cell reading not ours. On fixed
// memory, run after the growth phases (reservations_zeroed_once's
// situation, where 48 MiB and four slices were refused with most of the
// memory in idle regions): fill the memory to the refusal, release
// everything, and the same request is met with no trim, by the regions the
// refusal retires; refused only if, after that, no free range holds it.
// The negative control: the same fill on the never-retiring model refuses
// the request (so the check fails on an allocator that keeps its regions),
// and on the retiring model meets it.
void idle_regions_are_room() {
    namespace mm = stxlib::stx_minmallocpp;
    using mm::region_bytes;
    using mm::slice_bytes;
    const usize bytes = static_cast<usize>(48) * 1024 * 1024 + 4 * slice_bytes;
    const usize need_units = (bytes + region_bytes - 1) / region_bytes;
    CHECK(!model_idle_request(18, need_units, false));
    CHECK(model_idle_request(18, need_units, true));

    const bool fixed = memory_fixed();
    std::vector<void*> pages = fill_regions(fixed ? 0 : 1, memory_pages());
    CHECK(!pages.empty());
    void* const witness = pages.empty() ? nullptr : pages.back();
    for (void* const page : pages) CHECK(release(page) == Release::released);
    const usize idle = mm::wholly_idle_regions();
    CHECK(idle >= 1);

    if (fixed) {
        const usize retired_before = mm::structure.retired_regions;
        const usize room_before = room_above_break();
        void* const block = allocate(bytes, 16);
        if (block == nullptr) {
#if defined(__EMSCRIPTEN__)
            const mm::os::ReserveCounts now = mm::os::reserve_counts();
            const bool early = now.largest_listed >= bytes || room_above_break() >= bytes;
            std::printf("idle_regions_are_room: %zu bytes refused; %zu regions were idle, %zu retired; free list "
                        "largest %zu; room above the break %zu (before %zu)\n",
                        bytes, idle, mm::structure.retired_regions - retired_before, now.largest_listed,
                        room_above_break(), room_before);
            CHECK(!early);
            CHECK(mm::structure.retired_regions > retired_before);
#endif
        } else {
            if (room_before < bytes) CHECK(mm::structure.retired_regions > retired_before);
            CHECK(usable_size(block) >= bytes);
            CHECK(release(block) == Release::released);
        }
    }

    const usize retired_before_trim = mm::structure.retired_regions;
    const usize idle_before_trim = mm::wholly_idle_regions();
    mm::trim();
    CHECK(mm::structure.retired_regions >= retired_before_trim + idle_before_trim);
    CHECK(mm::wholly_idle_regions() == 0);
    if (witness != nullptr) {
        const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(witness);
        const stxlib::uptr cell = mm::directory_cell(static_cast<usize>(address >> mm::region_shift));
        if (!mm::is_region_cell(cell)) {
            CHECK(release(witness) == Release::refused);
            CHECK(usable_size(witness) == 0);
        }
    }
    // A region is added again where one was given back, and serves.
    void* const again = allocate(static_cast<usize>(1) << 20, 16);
    CHECK(again != nullptr);
    if (again != nullptr) CHECK(release(again) == Release::released);
}

// A release's reads, modelled: the address space as ranges, each given
// back or not; a region's range, and, in the book layout, its book's. A
// release reads the cell (which names the region), then the head, from
// the region's own first slices in the old layout and from the book in
// the new. Retirement clears the cell and gives back the region's range;
// a book is never given back.
struct StaleModel final {
    bool region_given_back{false};
    bool book_given_back{false};
    bool cell_names_region{true};
    bool read_given_back{false};

    void retire() {
        cell_names_region = false;
        region_given_back = true;
    }

    // The head read, with the cell the release read before.
    void read_head(const bool tables_in_region) {
        const bool range_given_back = tables_in_region ? region_given_back : book_given_back;
        if (range_given_back) read_given_back = true;
    }
};

// The race's schedule (the cell read, the region retired, the head read)
// on a layout. Returns whether the release read a range given back.
[[nodiscard]] bool model_stale_release_reads_released(const bool tables_in_region) {
    StaleModel model{};
    const bool saw_region = model.cell_names_region;
    model.retire();
    if (saw_region) model.read_head(tables_in_region);
    const bool result = model.read_given_back;
    return result;
}

struct RaceShared final {
    std::vector<void*> stale{};
    std::atomic<bool> stop{false};
    std::atomic<usize> releases{0};
    std::atomic<usize> wrong{0};
};

void release_stale_until_stopped(RaceShared& shared) {
    while (!shared.stop.load(std::memory_order_acquire)) {
        for (void* const address : shared.stale) {
            if (release(address) != Release::refused) static_cast<void>(shared.wrong.fetch_add(1));
            if (usable_size(address) != 0) static_cast<void>(shared.wrong.fetch_add(1));
            static_cast<void>(shared.releases.fetch_add(1, std::memory_order_relaxed));
        }
    }
}

// Releases (second releases, a client's error the contract refuses) of
// pages of regions that trim is retiring, on three threads at once, over
// eight rounds: every one refused, usable_size 0, nothing read from a range
// given back (a read there faults where the host unmaps it, and ASan sees
// it on the web), and the regions are given back. Each round's pages are made, and released, before its
// threads start, and the next round's after they stop, so no stale
// address is a live block's again while it is released. The negative
// control: the same schedule on the old layout's model reads the released
// range, and on the book layout's does not.
void stale_releases_racing_retirement() {
    namespace mm = stxlib::stx_minmallocpp;
    CHECK(model_stale_release_reads_released(true));
    CHECK(!model_stale_release_reads_released(false));
    if (stxlib_tests::skipped_without_threads("stale_releases_racing_retirement")) return;
    const usize cap = memory_pages();
    usize retired = 0;
    for (usize round = 0; round < 8; ++round) {
        RaceShared shared{};
        shared.stale = fill_regions(1, cap);
        CHECK(!shared.stale.empty());
        for (void* const page : shared.stale) CHECK(release(page) == Release::released);
        const usize before = mm::structure.retired_regions;
        std::vector<std::thread> threads{};
        for (usize index = 0; index < 3; ++index) {
            threads.emplace_back([&shared]() { release_stale_until_stopped(shared); });
        }
        while (shared.releases.load(std::memory_order_relaxed) < shared.stale.size()) std::this_thread::yield();
        mm::trim();
        const usize after_trim = shared.releases.load(std::memory_order_relaxed);
        while (shared.releases.load(std::memory_order_relaxed) < after_trim + 3 * shared.stale.size()) {
            std::this_thread::yield();
        }
        shared.stop.store(true, std::memory_order_release);
        for (std::thread& thread : threads) thread.join();
        CHECK(shared.wrong.load() == 0);
        retired = retired + (mm::structure.retired_regions - before);
    }
    CHECK(retired >= 1);
}

#if defined(__EMSCRIPTEN__)
// wasm32 (minmallocpp_os_emscripten.cpp): every reserved byte is linear
// memory for the program's life. A region's reservation is exactly
// region_bytes (16 MiB), never more; memory fresh from the break is never
// zeroed (it has never been written); a range the allocator released is
// zeroed when it is reserved again, once and whole, and then reads zero.
void reservations_zeroed_once() {
    namespace os = stxlib::stx_minmallocpp::os;
    using stxlib::stx_minmallocpp::region_bytes;
    using stxlib::stx_minmallocpp::singleton_limit;
    using stxlib::stx_minmallocpp::slice_bytes;
    // Pages of one block (1 MiB, past the largest class) until regions are
    // added: each reservation is one region.
    const os::ReserveCounts start = os::reserve_counts();
    std::vector<void*> pages{};
    for (usize index = 0; index < 512 && os::reserve_counts().reservations == start.reservations; ++index) {
        void* const page = allocate(static_cast<usize>(1) << 20, 16);
        CHECK(page != nullptr);
        if (page != nullptr) pages.push_back(page);
    }
    const os::ReserveCounts regions = os::reserve_counts();
    const usize added = regions.reservations - start.reservations;
    CHECK(added >= 1);
    CHECK(regions.reserved_bytes - start.reserved_bytes == added * region_bytes);
    CHECK(region_bytes == static_cast<usize>(16) * 1024 * 1024);
    for (void* const page : pages) CHECK(release(page) == Release::released);

    // A mapping of its own (past singleton_limit). When it comes from the
    // break (the break moved past it), it is not zeroed; earlier tests may
    // have left a written range that holds it, which is zeroed.
    const usize bytes = static_cast<usize>(48) * 1024 * 1024 + 4 * slice_bytes;
    static_assert(static_cast<usize>(48) * 1024 * 1024 > singleton_limit, "the block is a mapping");
    const os::ReserveCounts before = os::reserve_counts();
    const std::uintptr_t top = reinterpret_cast<std::uintptr_t>(::sbrk(0));
    void* const first = allocate(bytes, 16);
    CHECK(first != nullptr);
    if (first == nullptr) {
        // Where the room went: the regions (never given back), what reserve
        // has done, and the free list's ranges.
        const os::ReserveCounts now = os::reserve_counts();
        const std::uintptr_t break_now = reinterpret_cast<std::uintptr_t>(::sbrk(0));
        std::printf("reservations_zeroed_once: %zu bytes refused; regions %zu (%zu bytes); reservations %zu "
                    "(%zu bytes, largest %zu); free list %zu ranges, %zu bytes, largest %zu; unrecorded %zu; "
                    "break %zu, room above it %zu\n",
                    bytes, stxlib::stx_minmallocpp::structure.live_regions,
                    stxlib::stx_minmallocpp::structure.live_regions * region_bytes, now.reservations,
                    now.reserved_bytes, now.largest_reservation, now.listed_ranges, now.listed_bytes,
                    now.largest_listed, now.unrecorded_bytes, static_cast<usize>(break_now), room_above_break());
        return;
    }
    const os::ReserveCounts fresh = os::reserve_counts();
    CHECK(fresh.reservations == before.reservations + 1);
    if (reinterpret_cast<std::uintptr_t>(first) >= top) {
        CHECK(fresh.zeroed_reservations == before.zeroed_reservations && fresh.zeroed_bytes == before.zeroed_bytes);
    } else {
        CHECK(fresh.zeroed_reservations == before.zeroed_reservations + 1);
    }
    std::memset(first, 0x5a, bytes);
    CHECK(release(first) == Release::released);
    // Again: the written range comes back from the free list, zeroed once.
    void* const again = allocate(bytes, 16);
    CHECK(again != nullptr);
    if (again == nullptr) return;
    const os::ReserveCounts reused = os::reserve_counts();
    CHECK(reused.reservations == fresh.reservations + 1);
    CHECK(reused.zeroed_reservations == fresh.zeroed_reservations + 1);
    CHECK(reused.zeroed_bytes - fresh.zeroed_bytes == reused.reserved_bytes - fresh.reserved_bytes);
    const unsigned char* const read = static_cast<const unsigned char*>(again);
    bool zero = true;
    for (usize at = 0; at < bytes; at += 4093) {
        if (read[at] != 0) zero = false;
    }
    CHECK(zero && read[bytes - 1] == 0);
    CHECK(release(again) == Release::released);
}
#endif

#if defined(__EMSCRIPTEN__)
// The free list's class: a released range is never lost for good, however
// many ranges the list holds at once, so a pattern of releases that leaves
// more separate ranges than any fixed capacity, repeated, keeps linear
// memory flat. Each round reserves `runs` ranges of 64 KiB, releases every
// other one (`runs` / 2 separate ranges, each between two still held), then
// the rest. After the first round every later one is met from the list.
//
// The negative control replays the same rounds on a model of the list as it
// was until 2026-12-27 (an array of 256 ranges, a range that finds it full
// left out) and on the same model with no capacity: the capped model's
// break moves on every round, which the check below would fail; the
// uncapped one's stays, which shows the model replays the pattern right.
struct ModelList final {
    std::vector<std::pair<usize, usize>> ranges{};
    usize capacity{0};
    usize top{0};

    usize take(const usize bytes) {
        for (usize index = 0; index < ranges.size(); ++index) {
            const usize begin = ranges[index].first;
            const usize end = ranges[index].second;
            if (end - begin < bytes) continue;
            ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(index));
            if (end - begin > bytes) give(begin + bytes, end);
            return begin;
        }
        const usize at = top;
        top = top + bytes;
        return at;
    }

    void give(const usize begin, const usize end) {
        usize index = 0;
        while (index < ranges.size() && ranges[index].first < begin) index = index + 1;
        const bool before = index > 0 && ranges[index - 1].second == begin;
        const bool after = index < ranges.size() && ranges[index].first == end;
        if (before && after) {
            ranges[index - 1].second = ranges[index].second;
            ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(index));
        } else if (before) {
            ranges[index - 1].second = end;
        } else if (after) {
            ranges[index].first = begin;
        } else if (ranges.size() < capacity) {
            ranges.insert(ranges.begin() + static_cast<std::ptrdiff_t>(index), std::pair<usize, usize>{begin, end});
        }
    }
};

constexpr usize churn_runs = 600;
constexpr usize churn_bytes = static_cast<usize>(64) * 1024;
constexpr usize churn_rounds = 4;

// The model's break after each round.
[[nodiscard]] std::vector<usize> model_rounds(const usize capacity) {
    ModelList list{};
    list.capacity = capacity;
    std::vector<usize> tops{};
    std::vector<usize> held(churn_runs);
    for (usize round = 0; round < churn_rounds; ++round) {
        for (usize run = 0; run < churn_runs; ++run) held[run] = list.take(churn_bytes);
        for (usize run = 1; run < churn_runs; run += 2) list.give(held[run], held[run] + churn_bytes);
        for (usize run = 0; run < churn_runs; run += 2) list.give(held[run], held[run] + churn_bytes);
        tops.push_back(list.top);
    }
    return tops;
}

void free_list_never_loses_ranges() {
    namespace os = stxlib::stx_minmallocpp::os;
    // The negative control first: the old capacity leaks on this pattern.
    const std::vector<usize> capped = model_rounds(256);
    const std::vector<usize> uncapped = model_rounds(churn_runs * 2);
    CHECK(capped.back() > capped.front());
    CHECK(uncapped.back() == uncapped.front());

    // The real list. The vector is made first, so that nothing else moves
    // the break while the rounds run (Emscripten's malloc takes from it too).
    std::vector<void*> held(churn_runs, nullptr);
    const os::ReserveCounts start = os::reserve_counts();
    std::vector<std::uintptr_t> tops(churn_rounds, 0);
    bool all_made = true;
    for (usize round = 0; round < churn_rounds; ++round) {
        for (usize run = 0; run < churn_runs; ++run) {
            held[run] = os::reserve(churn_bytes, 16);
            if (held[run] == nullptr) all_made = false;
        }
        for (usize run = 1; run < churn_runs; run += 2) {
            if (held[run] != nullptr) static_cast<void>(os::release(held[run], churn_bytes, 16));
        }
        for (usize run = 0; run < churn_runs; run += 2) {
            if (held[run] != nullptr) static_cast<void>(os::release(held[run], churn_bytes, 16));
        }
        tops[round] = reinterpret_cast<std::uintptr_t>(::sbrk(0));
    }
    const os::ReserveCounts end = os::reserve_counts();
    CHECK(all_made);
    // After the first round the break never moves: every range came back.
    CHECK(tops.back() == tops.front());
    CHECK(end.unrecorded_bytes == start.unrecorded_bytes);
    // Merged again: the rounds leave no more ranges than they found, plus
    // the one their memory became.
    CHECK(end.listed_ranges <= start.listed_ranges + 1);
    if (tops.back() != tops.front()) {
        std::printf("free list: the break moved by %zu bytes after the first round\n",
                    static_cast<usize>(tops.back() - tops.front()));
    }
}

// The class of aligned reservations stranding memory (2905257a's count: the
// fft tests' break climbed to the 512 MiB ceiling with 340 MiB free, each
// free range holding no run at the 16 MiB alignment every mapping then
// asked): large mappings of varying sizes at alignments above a slice, made
// and released in a sliding window over many rounds, keep the break within
// the peak of live bytes and a fixed slack (two regions). The pattern is
// the same in the models below and in the allocator.
//
// Negative controls, on a model of the list: one that always takes an
// aligned reservation from the break fails the bound, and so does one that
// takes from the list but aligns every mapping to a region (wasm32's
// mappings until 2026-12-27); the first-fit list at each mapping's own
// alignment, as the host layer and region.cpp now do it, passes.
constexpr usize aligned_rounds = 240;
constexpr usize aligned_window = 3;
constexpr usize aligned_slack = 2 * stxlib::stx_minmallocpp::region_bytes;

struct AlignedRequest final {
    usize bytes{0};
    usize alignment{0};
};

// Round `round`'s request: above huge_threshold (4 MiB on wasm32) and up to
// about 26 MiB, in whole 64 KiB pages, at 128 KiB to 1 MiB, so that every
// one is a mapping of its own (layout.hpp, singleton_admits).
[[nodiscard]] std::vector<AlignedRequest> aligned_requests() {
    std::vector<AlignedRequest> requests{};
    unsigned long long seed = 12345;
    constexpr usize mib = static_cast<usize>(1) << 20;
    constexpr usize alignments[4] = {128 * 1024, 256 * 1024, mib, 128 * 1024};
    for (usize round = 0; round < aligned_rounds; ++round) {
        seed = (seed * 1103515245ULL + 12345ULL) & 0x7fffffffULL;
        const usize raw = 4 * mib + 65536 + static_cast<usize>((seed >> 8) % (22 * mib));
        const usize bytes = (raw + 65535) & ~static_cast<usize>(65535);
        requests.push_back(AlignedRequest{.bytes = bytes, .alignment = alignments[(seed >> 4) % 4]});
    }
    return requests;
}

enum class AlignedModel : unsigned char { first_fit, region_aligned, break_only };

struct AlignedOutcome final {
    usize grown{0};
    usize peak{0};
};

// An aligned run of `bytes` from the model: the first range that holds
// one, else the break (and only the break for break_only).
[[nodiscard]] usize model_take(ModelList& list, const AlignedModel model, const usize bytes, const usize alignment) {
    if (model != AlignedModel::break_only) {
        for (usize index = 0; index < list.ranges.size(); ++index) {
            const usize begin = list.ranges[index].first;
            const usize end = list.ranges[index].second;
            const usize start = (begin + alignment - 1) & ~(alignment - 1);
            if (start + bytes > end) continue;
            list.ranges.erase(list.ranges.begin() + static_cast<std::ptrdiff_t>(index));
            if (start > begin) list.give(begin, start);
            if (start + bytes < end) list.give(start + bytes, end);
            return start;
        }
    }
    const usize start = (list.top + alignment - 1) & ~(alignment - 1);
    if (start > list.top) list.give(list.top, start);
    list.top = start + bytes;
    return start;
}

// The pattern on a model of the host's list: the break's growth and the
// peak of live bytes.
[[nodiscard]] AlignedOutcome model_aligned(const AlignedModel model) {
    ModelList list{};
    list.capacity = ~static_cast<usize>(0);
    const usize base = static_cast<usize>(32) * 1024 * 1024 + 5 * 65536;
    list.top = base;
    std::vector<std::pair<usize, usize>> live{};
    AlignedOutcome outcome{};
    for (const AlignedRequest request : aligned_requests()) {
        const usize alignment =
            model == AlignedModel::region_aligned ? stxlib::stx_minmallocpp::region_bytes : request.alignment;
        live.emplace_back(model_take(list, model, request.bytes, alignment), request.bytes);
        usize held = 0;
        for (const std::pair<usize, usize>& block : live) held = held + block.second;
        if (held > outcome.peak) outcome.peak = held;
        if (live.size() > aligned_window) {
            list.give(live.front().first, live.front().first + live.front().second);
            live.erase(live.begin());
        }
    }
    outcome.grown = list.top - base;
    return outcome;
}

[[nodiscard]] bool within_aligned_bound(const AlignedOutcome outcome) {
    const bool result = outcome.grown <= outcome.peak + aligned_slack;
    return result;
}

void aligned_reservations_reuse_free_ranges() {
    using namespace stxlib::stx_minmallocpp;
    CHECK(within_aligned_bound(model_aligned(AlignedModel::first_fit)));
    CHECK(!within_aligned_bound(model_aligned(AlignedModel::region_aligned)));
    CHECK(!within_aligned_bound(model_aligned(AlignedModel::break_only)));

    // The allocator. Everything this keeps is made before the first
    // measure, so that nothing else moves the break while it runs.
    const std::vector<AlignedRequest> requests = aligned_requests();
    std::vector<SizedBlock> live{};
    live.reserve(aligned_window + 2);
    const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(::sbrk(0));
    usize peak = 0;
    usize nulls = 0;
    usize not_huge = 0;
    for (const AlignedRequest request : requests) {
        const SizedBlock made = allocate_at_least(request.bytes, request.alignment);
        if (made.address == nullptr) {
            nulls = nulls + 1;
            continue;
        }
        if (kind_of(static_cast<unsigned char*>(made.address)) != BlockKind::huge) not_huge = not_huge + 1;
        if ((reinterpret_cast<std::uintptr_t>(made.address) & (request.alignment - 1)) != 0) nulls = nulls + 1;
        live.push_back(made);
        usize held = 0;
        for (const SizedBlock& block : live) held = held + block.bytes;
        if (held > peak) peak = held;
        if (live.size() > aligned_window) {
            CHECK(release(live.front().address) == Release::released);
            live.erase(live.begin());
        }
    }
    const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(::sbrk(0));
    for (const SizedBlock& block : live) CHECK(release(block.address) == Release::released);
    const AlignedOutcome real{.grown = static_cast<usize>(end - start), .peak = peak};
    CHECK(nulls == 0);
    CHECK(not_huge == 0);
    CHECK(within_aligned_bound(real));
    if (!within_aligned_bound(real)) {
        std::printf("aligned reservations: the break grew %zu bytes for a peak of %zu live\n", real.grown, real.peak);
    }
}
#endif

} // namespace

int main() {
    fixed_memory_refuses_cleanly();
#if defined(__EMSCRIPTEN__)
    aligned_reservations_reuse_free_ranges();
#endif
    round_trips();
    every_class();
    pages_fill_and_drain();
    refusals();
    sizes_agree_with_release();
    bad_requests();
    large_alignments();
    released_by_another_thread();
    thread_exits_holding_blocks();
    thread_exits_leaving_part_used_pages();
    blocks_round_a_ring();
    trim_then_use();
    growth_rules();
    growth_sequences();
    growth_across_threads();
    mapping_traffic_never_refused();
    idle_regions_are_room();
    stale_releases_racing_retirement();
#if defined(__EMSCRIPTEN__)
    reservations_zeroed_once();
    free_list_never_loses_ranges();
#endif
    const int status = stxlib_tests::finish("stxlib stx_minmallocpp");
    return status;
}
