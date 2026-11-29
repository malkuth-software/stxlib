// The allocator's first tagged allocation on several threads at once
// (src/state/allocator.cpp, process_value). The per-process value that tags
// every block is drawn on the first tagged allocation; the STXC batch's
// whole-set ThreadSanitizer run (2026-11-29) reported the function-local
// static that held it as a race, because macOS links the C++ runtime
// statically and the static's guard was invisible to TSan. The value is now
// an atomic drawn by a compare-exchange from undrawn.
//
// The program allocates nothing through STXlib before its workers start;
// they wait on one flag and then allocate together, so the first draw is
// contended whenever no static constructor allocated first. Two things are
// checked:
//   - under TSan, the run reports no race (the old static was reported);
//   - in every build, a block allocated on any worker is released on the
//     main thread: a worker that kept its own drawn value instead of the
//     winner's would have tagged its blocks with it, and release would refuse
//     them and end the process (memory.hpp, release), failing the test.
// Sampled, not proved: whether the draw was contended in a given run is not
// observable from here.

#include "stxlib/memory.hpp"

#include "test_support.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <thread>

namespace {

constexpr std::size_t worker_count = 8;
constexpr std::size_t blocks_per_worker = 4;
constexpr stxlib::usize block_bytes = 48;
constexpr stxlib::usize block_alignment = 16;

using Blocks = std::array<void*, blocks_per_worker>;

void run_worker(const std::atomic<bool>& go, Blocks& blocks) {
    while (!go.load(std::memory_order_acquire)) {
    }
    for (void*& block : blocks) block = stxlib::memory::allocate(block_bytes, block_alignment);
}

void first_draw_on_many_threads() {
    std::atomic<bool> go{false};
    std::array<Blocks, worker_count> blocks{};
    std::array<std::thread, worker_count> workers{};
    for (std::size_t index = 0; index < worker_count; ++index) {
        workers[index] = std::thread(run_worker, std::cref(go), std::ref(blocks[index]));
    }
    go.store(true, std::memory_order_release);
    for (std::thread& worker : workers) worker.join();
    for (const Blocks& owned : blocks) {
        for (void* const block : owned) CHECK(block != nullptr);
    }
    // Released here, not on the worker that allocated each: every tag must
    // carry the one value that won the draw.
    for (const Blocks& owned : blocks) {
        for (void* const block : owned) stxlib::memory::release(block);
    }
}

} // namespace

int main() {
    first_draw_on_many_threads();
    const int result = stxlib_tests::finish("allocator_first_draw_tests");
    return result;
}
