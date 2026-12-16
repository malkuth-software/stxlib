// Tests of stxlib::memory (round trips, alignment, refusals, the growth
// calls) and of the owners that grow through them (Vector, Utf8String).
// The must-end cases of the ownership tags are in death_tests.cpp. Tested over the grid
// below, not proved (proofs/REPORT.md).

#include "stxlib/memory.hpp"
#include "stxlib/text.hpp"
#include "stxlib/vector.hpp"

#include "test_support.hpp"

#include <cstdint>
#include <cstring>

namespace {

using stxlib::usize;

void round_trips_keep_alignment() {
    bool all_allocated = true;
    bool all_aligned = true;
    for (usize alignment = 1; alignment <= 4096; alignment *= 2) {
        for (usize size = 0; size <= 300; size += 37) {
            void* const block = stxlib::memory::allocate(size, alignment);
            if (block == nullptr) {
                all_allocated = false;
                continue;
            }
            const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(block);
            if ((address & static_cast<std::uintptr_t>(alignment - 1)) != 0) all_aligned = false;
            std::memset(block, 0x5a, size);
            stxlib::memory::release(block);
        }
    }
    CHECK(all_allocated);
    CHECK(all_aligned);
}

void zero_sizes_are_unique() {
    void* const first = stxlib::memory::allocate(0, 8);
    void* const second = stxlib::memory::allocate(0, 8);
    CHECK(first != nullptr && second != nullptr && first != second);
    stxlib::memory::release(first);
    stxlib::memory::release(second);
}

// Zero-size and tiny blocks at large alignments, and the last block of a
// filled page: none of these is refused (a refusal would end the process
// in a tagged build). Kept from the C mimalloc backend's edge cases (smi's
// mimalloc audit, A1 and A2) as edge cases of every backend.
void edge_blocks_release() {
    for (stxlib::usize shift = 15; shift <= 21; ++shift) {
        const stxlib::usize alignment = static_cast<stxlib::usize>(1) << shift;
        void* const empty = stxlib::memory::allocate(0, alignment);
        void* const one = stxlib::memory::allocate(1, alignment);
        CHECK(empty != nullptr && one != nullptr);
        stxlib::memory::release(empty);
        stxlib::memory::release(one);
    }
    constexpr stxlib::usize filled = 4100;
    static void* blocks[filled]{};
    bool all_allocated = true;
    for (stxlib::usize index = 0; index < filled; ++index) {
        blocks[index] = stxlib::memory::allocate(0, 16);
        if (blocks[index] == nullptr) all_allocated = false;
    }
    CHECK(all_allocated);
    for (stxlib::usize index = 0; index < filled; ++index) stxlib::memory::release(blocks[index]);
    // An alignment above PTRDIFF_MAX is refused, not wrapped (A6): usize's
    // top bit at every width (a fixed << 63 is past usize's width on wasm32).
    CHECK(stxlib::memory::allocate(16, static_cast<stxlib::usize>(1) << (sizeof(stxlib::usize) * 8 - 1)) == nullptr);
}

void refusals() {
    CHECK(stxlib::memory::allocate(16, 0) == nullptr);
    CHECK(stxlib::memory::allocate(16, 3) == nullptr);
    CHECK(stxlib::memory::allocate(16, 24) == nullptr);
    CHECK(stxlib::memory::allocate(stxlib::usize_max, 16) == nullptr);
    // Refused before the host allocator is asked, in both modes (a sanitizer
    // would otherwise report the huge request itself).
    CHECK(stxlib::memory::allocate(stxlib::usize_max - 2, 4096) == nullptr);
    stxlib::memory::release(nullptr);
#if defined(STXLIB_EXPECT_STX_MINMALLOCPP)
    CHECK(stxlib::memory::backend() == stxlib::memory::Backend::stx_minmallocpp);
#else
    CHECK(stxlib::memory::backend() == stxlib::memory::Backend::host);
#endif
}

// Whether `bytes` bytes at `block` all hold `value`.
bool holds_all(const void* const block, const usize bytes, const unsigned char value) {
    const unsigned char* const at = static_cast<const unsigned char*>(block);
    for (usize index = 0; index < bytes; ++index) {
        if (at[index] != value) return false;
    }
    return true;
}

// The growth calls' contract, over class sizes, pages of one block and
// mappings: allocate_at_least gives at least the size, aligned, every byte
// writable; resize_in_place gives 0 or at least the size asked, and keeps
// the bytes both sizes share; the host backend gives the size asked and
// never resizes. The class of bug: a capacity the block does not hold, or
// a resize that loses or moves contents.
void growth_calls_keep_their_contract() {
    const usize sizes[] = {0, 1, 15, 16, 17, 100, 128, 129, 1000, 4096, 40000, 300000, 600000, 5000000};
    bool sized = true;
    bool aligned = true;
    bool kept = true;
    bool resized = true;
    bool host_exact = true;
    for (const usize size : sizes) {
        for (usize alignment = 1; alignment <= 256; alignment *= 16) {
            const stxlib::memory::SizedBlock block = stxlib::memory::allocate_at_least(size, alignment);
            if (block.address == nullptr || block.bytes < size) {
                sized = false;
                continue;
            }
            if ((reinterpret_cast<std::uintptr_t>(block.address) & (alignment - 1)) != 0) aligned = false;
            if (stxlib::memory::backend() == stxlib::memory::Backend::host && block.bytes != size) host_exact = false;
            std::memset(block.address, 0x3c, block.bytes);
            const usize targets[] = {size * 2 + 1, size + 4096, size / 2, size * 8 + 64};
            usize live = block.bytes;
            for (const usize target : targets) {
                const usize after = stxlib::memory::resize_in_place(block.address, target);
                if (stxlib::memory::backend() == stxlib::memory::Backend::host && after != 0) host_exact = false;
                if (after == 0) {
                    if (!holds_all(block.address, live, 0x3c)) kept = false;
                    continue;
                }
                if (after < target) resized = false;
                const usize shared = live < after ? live : after;
                if (!holds_all(block.address, shared, 0x3c)) kept = false;
                std::memset(block.address, 0x3c, after);
                live = after;
            }
            stxlib::memory::release(block.address);
        }
    }
    CHECK(sized);
    CHECK(aligned);
    CHECK(kept);
    CHECK(resized);
    CHECK(host_exact);
    const stxlib::memory::SizedBlock refused = stxlib::memory::allocate_at_least(16, 3);
    CHECK(refused.address == nullptr && refused.bytes == 0);
    CHECK(stxlib::memory::allocate_at_least(stxlib::usize_max, 16).address == nullptr);
    CHECK(stxlib::memory::resize_in_place(nullptr, 64) == 0);
}

// Owners that grow in place keep their contents and their aliasing rules:
// a Vector grown by single appends and by append_copies of its own
// elements, and a Utf8String appended to from outside and from itself,
// over sizes that cross class, page and mapping growth.
void owners_grow_through_the_calls() {
    stxlib::Vector<stxlib::u32> numbers;
    bool appended = true;
    for (stxlib::u32 value = 0; value < 300000; ++value) {
        if (numbers.push_copy(value).failed()) appended = false;
        if (numbers.capacity() < numbers.count()) appended = false;
    }
    CHECK(appended);
    bool ordered = numbers.count() == 300000;
    for (usize index = 0; ordered && index < numbers.count(); ++index) {
        if (numbers[index] != static_cast<stxlib::u32>(index)) ordered = false;
    }
    CHECK(ordered);
    const usize before = numbers.count();
    CHECK(numbers.append_copies(numbers.view()).succeeded());
    bool doubled = numbers.count() == before * 2;
    for (usize index = 0; doubled && index < before; ++index) {
        if (numbers[before + index] != numbers[index]) doubled = false;
    }
    CHECK(doubled);
    stxlib::Vector<stxlib::u64> held;
    CHECK(held.push_copy(7).succeeded());
    bool aliased = true;
    for (usize step = 0; step < 5000; ++step) {
        if (held.emplace(held[0]).failed() || held[held.count() - 1] != 7) aliased = false;
    }
    CHECK(aliased);

    stxlib::Utf8String text;
    bool grown = true;
    for (usize step = 0; step < 20000; ++step) {
        if (text.append(stxlib::TextView("abc")).failed()) grown = false;
    }
    CHECK(grown && text.count() == 60000 && text.capacity() >= text.count());
    const usize length = text.count();
    CHECK(text.append(text.view()).succeeded() && text.count() == length * 2);
    bool same = true;
    for (usize index = 0; same && index < text.count(); ++index) {
        if (text.c_text()[index] != "abc"[index % 3]) same = false;
    }
    CHECK(same && text.c_text()[text.count()] == '\0');
}

} // namespace

int main() {
    round_trips_keep_alignment();
    zero_sizes_are_unique();
    edge_blocks_release();
    refusals();
    growth_calls_keep_their_contract();
    owners_grow_through_the_calls();
    const int status = stxlib_tests::finish("stxlib memory");
    return status;
}
