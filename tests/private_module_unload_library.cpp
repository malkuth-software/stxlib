// The library side of tests/private_module_unload_tests.cpp: a module with
// its own private copy of STXlib (STXLIB_STATE_PRIVATE), loaded twice under
// two names, so that two copies live in one process at once. Each round
// allocates on several threads (a huge mapping among the blocks), keeps one
// block for good, as a never-destroyed static of a real module would
// (rule 1: termination releases nothing), checks that ManagedThread is
// refused (owner ruling B), and permits the release at the module's end
// (stxlib/module_release.hpp). The program then unloads the module and
// checks that nothing of it is left.

#include "stxlib/managed_thread.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/module_release.hpp"
#include "stxlib/threads.hpp"

#include <cstring>

namespace {

constexpr stxlib::usize churn_threads = 4;
constexpr stxlib::usize churn_blocks = 512;
// Above stx_minmallocpp's huge limit (512 slices of 64 KiB), so the round
// makes a mapping of its own; the host backend takes it from malloc.
constexpr stxlib::usize huge_bytes = static_cast<stxlib::usize>(40) << 20;

// Kept for good: the module's end must give it back.
void* kept_block = nullptr;

void churn(const stxlib::StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    int* const failed = static_cast<int*>(context);
    void* blocks[churn_blocks]{};
    for (stxlib::usize index = 0; index < churn_blocks; ++index) {
        const stxlib::usize size = 16 + (index * 97) % 4096;
        blocks[index] = stxlib::memory::allocate(size, 16);
        if (blocks[index] == nullptr) {
            *failed = 1;
            continue;
        }
        std::memset(blocks[index], 0x5a, size);
    }
    // Half go back now; the other half stay, as a thread's leftovers would.
    for (stxlib::usize index = 0; index < churn_blocks; index += 2) {
        if (blocks[index] != nullptr) stxlib::memory::release(blocks[index]);
    }
}

void never_runs(const stxlib::StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    static_cast<void>(context);
}

} // namespace

extern "C" __attribute__((visibility("default"))) int stxlib_private_module_round() noexcept {
    if (!stxlib::module_state_private()) return 1;
    stxlib::hold_module_release();
    // Ruling B: no ManagedThread, and so none of its handlers, in a guest.
    stxlib::ManagedThread managed;
    const stxlib::OperationStatus refused = managed.start(&never_runs, nullptr, stxlib::ManagedThreadBudget{});
    if (!refused.failed()) return 2;
    int failed = 0;
    stxlib::Thread threads[churn_threads];
    for (stxlib::usize index = 0; index < churn_threads; ++index) {
        stxlib::OperationResult<stxlib::Thread> started = stxlib::Thread::start(&churn, &failed);
        if (started.failed()) return 3;
        threads[index] = static_cast<stxlib::Thread&&>(*started.value());
    }
    for (stxlib::usize index = 0; index < churn_threads; ++index) {
        static_cast<void>(threads[index].join());
    }
    if (failed != 0) return 4;
    void* const huge = stxlib::memory::allocate(huge_bytes, 16);
    if (huge == nullptr) return 5;
    std::memset(huge, 0x33, 4096);
    kept_block = stxlib::memory::allocate(4096, 64);
    if (kept_block == nullptr) return 6;
    // Nothing of the module runs past this call.
    stxlib::permit_module_release();
    return 0;
}
