// The exception runtime's reserve (src/hosted/exceptions/reserve.hpp): no
// block is ever held twice, every block comes back, and a request it cannot
// meet is refused. Several threads take and give back at once, each marking
// the blocks it holds.

#include "hosted/exceptions/reserve.hpp"

#include <cstdio>
#include <thread>

namespace {

using stxlib::u32;
using stxlib::usize;
using stxlib::exceptions::Reserve;

constexpr u32 thread_count = 8;
constexpr u32 rounds = 20000;
constexpr u32 held_at_once = 6; // over the threads, more than the blocks

constinit Reserve shared_reserve{};
constinit std::atomic<u32> holders[Reserve::block_count]{};
constinit std::atomic<u32> failures{0};

void check(const bool holds, const char* const what) noexcept {
    if (holds) return;
    failures.fetch_add(1);
    std::fprintf(stderr, "failed: %s\n", what);
}

void take_and_give(const u32 number) noexcept {
    for (u32 round = 0; round < rounds; ++round) {
        u32 slots[held_at_once]{};
        for (u32 index = 0; index < held_at_once; ++index) {
            u32 slot = 0;
            void* const block = shared_reserve.take(Reserve::block_bytes, slot);
            if (block == nullptr) {
                if (slot != 0) check(false, "a refused request names a slot");
                continue;
            }
            if (holders[slot - 1].exchange(number) != 0) check(false, "two holders of one block");
            slots[index] = slot;
        }
        for (const u32 slot : slots) {
            if (slot == 0) continue;
            if (holders[slot - 1].exchange(0) != number) check(false, "another thread took a held block");
            shared_reserve.give_back(slot);
        }
    }
}

// Every block, each its own, then none.
void check_whole() noexcept {
    void* blocks[Reserve::block_count]{};
    u32 slots[Reserve::block_count]{};
    for (u32 index = 0; index < Reserve::block_count; ++index) {
        blocks[index] = shared_reserve.take(1, slots[index]);
        check(blocks[index] != nullptr, "a free block was refused");
        check(reinterpret_cast<stxlib::uptr>(blocks[index]) % 16 == 0, "a block is not aligned");
        for (u32 before = 0; before < index; ++before) check(blocks[before] != blocks[index], "one block given twice");
    }
    u32 slot = 1;
    check(shared_reserve.take(1, slot) == nullptr && slot == 0, "a block from a full reserve");
    for (const u32 taken : slots) {
        if (taken != 0) shared_reserve.give_back(taken);
    }
    check(shared_reserve.take(Reserve::block_bytes + 1, slot) == nullptr && slot == 0, "a request over the block size");
}

} // namespace

int main() {
    check_whole();
    std::thread threads[thread_count];
    for (u32 index = 0; index < thread_count; ++index) threads[index] = std::thread(take_and_give, index + 1);
    for (std::thread& thread : threads) thread.join();
    check_whole();
    return failures.load() == 0 ? 0 : 1;
}
