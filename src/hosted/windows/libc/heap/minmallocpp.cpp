// The C library's heap over stx_minmallocpp (src/state/stx_minmallocpp),
// STXlib's own allocator, over VirtualAlloc (STUDY.md 2.2, decision 3).
//
// This image's own copy: libc/CMakeLists.txt compiles the allocator's
// sources into stxlib_libc with its namespace renamed
// (stx_minmallocpp=stxlib_libc_minmallocpp) and its thread-exit TLS callback
// renamed (STXLIB_MINMALLOCPP_TLS_CALLBACK), so an image that also links
// stxlib_state statically holds two independent allocators, never one
// mixed from objects built with different options. Per image, as the C
// library's other state: a block is released by the image that allocated
// it (README.md, "Heap"). The allocator aligns each block itself and
// refuses, from its own records, any address that is not a live block's
// start (allocator.hpp), so every check memory.cpp makes is the
// allocator's.
//
// Process end. Once ExitProcess has stopped the other threads, the
// allocator takes no lock (a stopped thread may hold one for ever) and
// serves only what the calling thread has cached: the thread that runs the
// modules' DLL_PROCESS_DETACH has often never allocated in this image, so
// every allocation would fail there. The C library's own work at detach
// cannot take that as exhaustion: fopen, a stream's buffer, a descriptor
// block are made with malloc, and a static destructor that opens a file
// would find fopen failing. So an allocation the allocator returns null for
// once the process is ending is served from the exit arena below: one
// reservation of this image's, made at the first such allocation, handed
// out in address order and never reused. It needs no lock, because only
// the exiting thread runs from then on (allocator.hpp, "Process end"), and
// it touches nothing a stopped thread may have left half-written. Each
// block has a record (start, size, live) in the arena's record table, not
// below the block, so release and usable_size refuse an address that is
// not a live arena block's start as the allocator does for its own: a
// block released twice, or one from another image, still ends the process
// (memory.cpp). The arena's memory goes with the process (termination
// releases nothing).

#include "heap/heap.hpp"

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/os.hpp"

#include <atomic>
#include <stdint.h>

#if !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <windows.h>

namespace stxlib::windows_libc::heap {

namespace {

// One exit-arena block. live turns false at its release; the record stays.
struct ExitBlock final {
    uintptr_t start;
    size_t bytes;
    bool live;
};

// The blocks' address space and the record table's length. Detach code
// makes few allocations: a stream or two, a buffer, a path. Both are
// reserved at once and committed as used, so the unused part costs address
// space only.
constexpr size_t exit_block_bytes = static_cast<size_t>(256) << 20;
constexpr size_t exit_record_capacity = 16384;
constexpr size_t exit_record_bytes = exit_record_capacity * sizeof(ExitBlock);

// The arena's state. Only the exiting thread writes it, but release and
// usable_size read exit_blocks on any thread before the process ends, so
// each is an atomic: exit_blocks (the first block byte, 0 until the arena
// is reserved) is published last, with release order, and the rest are
// read after it.
constinit std::atomic<uintptr_t> exit_blocks{0};
constinit std::atomic<uintptr_t> exit_end{0};
// The first byte after the last block.
constinit std::atomic<uintptr_t> exit_cursor{0};
constinit std::atomic<ExitBlock*> exit_records{nullptr};
constinit std::atomic<size_t> exit_count{0};

bool commit(const uintptr_t start, const size_t bytes) noexcept {
    const bool result = VirtualAlloc(reinterpret_cast<void*>(start), bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
    return result;
}

// The record table, then the blocks, in one reservation. False when the host
// refuses it; a later allocation asks again.
bool exit_arena_reserved() noexcept {
    if (exit_blocks.load(std::memory_order_relaxed) != 0) return true;
    void* const span = VirtualAlloc(nullptr, exit_record_bytes + exit_block_bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (span == nullptr) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(span);
    exit_records.store(static_cast<ExitBlock*>(span), std::memory_order_relaxed);
    exit_end.store(base + exit_record_bytes + exit_block_bytes, std::memory_order_relaxed);
    exit_cursor.store(base + exit_record_bytes, std::memory_order_relaxed);
    exit_blocks.store(base + exit_record_bytes, std::memory_order_release);
    return true;
}

// `bytes` at `alignment` from the arena, or null when it is full or the
// host refuses memory. Called only once the process is ending.
void* exit_allocate(const size_t bytes, const size_t alignment) noexcept {
    if (!exit_arena_reserved()) return nullptr;
    const size_t count = exit_count.load(std::memory_order_relaxed);
    if (count == exit_record_capacity) return nullptr;
    // A zero-byte request takes one, so every block has its own start.
    const size_t request = bytes == 0 ? 1 : bytes;
    const uintptr_t mask = static_cast<uintptr_t>(alignment) - 1;
    const uintptr_t end = exit_end.load(std::memory_order_relaxed);
    const uintptr_t cursor = exit_cursor.load(std::memory_order_relaxed);
    if (cursor > end - mask) return nullptr;
    const uintptr_t start = (cursor + mask) & ~mask;
    if (request > end - start) return nullptr;
    ExitBlock* const record = exit_records.load(std::memory_order_relaxed) + count;
    if (!commit(reinterpret_cast<uintptr_t>(record), sizeof(ExitBlock))) return nullptr;
    if (!commit(start, request)) return nullptr;
    *record = ExitBlock{start, request, true};
    exit_count.store(count + 1, std::memory_order_relaxed);
    exit_cursor.store(start + request, std::memory_order_relaxed);
    void* const block = reinterpret_cast<void*>(start);
    return block;
}

// Whether `block` lies in the arena's block space; then the arena, not the
// allocator, decides about it.
bool in_exit_arena(const void* const block) noexcept {
    const uintptr_t blocks = exit_blocks.load(std::memory_order_acquire);
    const uintptr_t address = reinterpret_cast<uintptr_t>(block);
    const bool result = blocks != 0 && address >= blocks && address < exit_end.load(std::memory_order_relaxed);
    return result;
}

// The record of the arena block that starts at `block`, or null. Blocks are
// handed out in address order, so the table is sorted by start.
ExitBlock* exit_record_of(const void* const block) noexcept {
    const uintptr_t address = reinterpret_cast<uintptr_t>(block);
    ExitBlock* const records = exit_records.load(std::memory_order_relaxed);
    size_t low = 0;
    size_t high = exit_count.load(std::memory_order_relaxed);
    while (low < high) {
        const size_t middle = low + (high - low) / 2;
        const uintptr_t start = records[middle].start;
        if (start == address) return records + middle;
        if (start < address) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return nullptr;
}

// A ManagedThread's arena (STXlib's src/core/managed_runtime.hpp,
// LibcArenaCalls), registered by STXlib's core when the range is reserved,
// so that malloc on a run is the run's and goes at its kill. By pointer: the
// C library's image does not link STXlib's core. Written once, before any
// run starts.
struct ArenaCalls final {
    void* (*allocate)(size_t size, size_t alignment) noexcept;
    bool (*release)(void* address) noexcept;
    size_t (*usable_size)(const void* address) noexcept;
};

constinit std::atomic<const ArenaCalls*> arena_calls{nullptr};

}  // namespace

void* allocate(const size_t bytes, const size_t alignment) noexcept {
    void* const block = stx_minmallocpp::allocate(bytes, alignment);
    if (block != nullptr || !stx_minmallocpp::os::process_ending()) return block;
    void* const late = exit_allocate(bytes, alignment);
    return late;
}

void* allocate_for_caller(const size_t bytes, const size_t alignment) noexcept {
    const ArenaCalls* const arena = arena_calls.load(std::memory_order_acquire);
    if (arena != nullptr) {
        void* const run_block = (*arena).allocate(bytes, alignment);
        if (run_block != nullptr) return run_block;
    }
    void* const block = allocate(bytes, alignment);
    return block;
}

bool release(void* const block) noexcept {
    const ArenaCalls* const arena = arena_calls.load(std::memory_order_acquire);
    if (arena != nullptr && (*arena).release(block)) return true;
    if (in_exit_arena(block)) {
        ExitBlock* const record = exit_record_of(block);
        if (record == nullptr || !(*record).live) return false;
        (*record).live = false;
        return true;
    }
    const bool result = stx_minmallocpp::release(block) == stx_minmallocpp::Release::released;
    return result;
}

size_t usable_size(const void* const block) noexcept {
    const ArenaCalls* const arena = arena_calls.load(std::memory_order_acquire);
    if (arena != nullptr) {
        const size_t run_bytes = (*arena).usable_size(block);
        if (run_bytes != 0) return run_bytes;
    }
    if (in_exit_arena(block)) {
        const ExitBlock* const record = exit_record_of(block);
        const size_t arena_bytes = record != nullptr && (*record).live ? (*record).bytes : 0;
        return arena_bytes;
    }
    const size_t bytes = stx_minmallocpp::usable_size(block);
    return bytes;
}

}  // namespace stxlib::windows_libc::heap

extern "C" void stxlib_libc_set_arena_calls(const void* const calls) noexcept {
    stxlib::windows_libc::heap::arena_calls.store(
        static_cast<const stxlib::windows_libc::heap::ArenaCalls*>(calls), std::memory_order_release);
}
