// The ManagedThread range's map and each slot's arena: the pages
// src/core/managed_thread.cpp lays its slots, stacks and runs' blocks on.
// This file is the ManagedThread's cast zone (tools/cast_zones.toml,
// allocator): an address in the range becomes a pointer only here, as raw
// bytes (bytes_at, void_at); every typed object on them is made by
// placement new and reached through storage_as. Nothing else of the
// ManagedThread converts an integer to a pointer.

#include "core/fault_plan.hpp"
#include "core/managed_runtime.hpp"
#include "core/managed_slot.hpp"
#include "hosted/managed_thread_backend.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/memory.hpp"

#include <atomic>
#include <new>

namespace stxlib::managed {

namespace {

// Every slot's base is a page boundary: the range is reserved page-aligned
// and slot_bytes is a whole number of MiB.
constexpr usize page_alignment = 4096;

// The range's bounds, a write-once memo derived from
// ProcessState::managed_registry (AGENTS.md, "Hard boundaries": the same
// value in every module, set once): memory.cpp asks in_range on every
// release, which must not cost a call into stxlib_state.
constinit std::atomic<uptr> range_low{0};
constinit std::atomic<uptr> range_high{0};

void learn_range() noexcept {
    if (range_low.load(std::memory_order_acquire) != 0) return;
    const Registry* const known = registry();
    if (known != nullptr) remember_range(*known);
}

// The range's bytes at `address`: reserved pages of a slot, its arena or
// a run's stack.
unsigned char* bytes_at(const uptr address) noexcept {
    unsigned char* const result = reinterpret_cast<unsigned char*>(address);
    return result;
}

void* void_at(const uptr address) noexcept {
    void* const result = static_cast<void*>(bytes_at(address));
    return result;
}

} // namespace

uptr slot_base(const Registry& registry, const u32 index) noexcept {
    const uptr result = registry.slots_base + static_cast<uptr>(index) * static_cast<uptr>(registry.slot_bytes);
    return result;
}

void remember_range(const Registry& registry) noexcept {
    const uptr low = registry.slots_base;
    const uptr high = low + static_cast<uptr>(registry.slot_count) * static_cast<uptr>(registry.slot_bytes);
    range_high.store(high, std::memory_order_relaxed);
    range_low.store(low, std::memory_order_release);
}

// A slot's control pages start at its base, page-aligned, where
// instantiate placement-new'd its Slot.
Slot& slot_at(const Registry& registry, const u32 index) noexcept {
    Slot& result = *storage_as<Slot, page_alignment>(bytes_at(slot_base(registry, index)));
    return result;
}

bool slot_built(const Registry& registry, const u32 index) noexcept {
    const bool result = registry.built[index].load(std::memory_order_acquire) != 0;
    return result;
}

void* slot_address(const Registry& registry, const u32 index, const u64 offset) noexcept {
    void* const result = void_at(slot_base(registry, index) + static_cast<uptr>(offset));
    return result;
}

// One saved word of a run's stack, read as bytes (the frame record is the
// compiler's, never an object of ours). The caller checked that it lies
// inside the stack and is aligned.
uptr read_stack_word(const uptr address) noexcept {
    uptr result = 0;
    __builtin_memcpy(&result, bytes_at(address), sizeof(result));
    return result;
}

// ---- the arena -------------------------------------------------------------

namespace {

struct BlockHeader final {
    u32 epoch;
    u32 offset; // from the chunk's start to the block
    u64 chunk;  // the chunk's bytes (a class size, or a large run)
};
static_assert(sizeof(BlockHeader) == 16, "a block's header is 16 bytes");

constexpr u64 smallest_chunk = 32;

u64 round_up(const u64 value, const u64 step) noexcept { return (value + step - 1) / step * step; }

// The class whose chunk holds `need` bytes, or arena_class_count for large.
usize class_of(const u64 need) noexcept {
    u64 chunk = smallest_chunk;
    for (usize index = 0; index < arena_class_count; ++index) {
        if (need <= chunk) return index;
        chunk = chunk * 2;
    }
    return arena_class_count;
}

u64 class_bytes(const usize index) noexcept { return smallest_chunk << index; }

// Grows the committed part to cover [0, end). False when the arena is full
// or the host refuses.
bool cover(Arena& arena, const u64 end) noexcept {
    const u64 committed = arena.committed.load(std::memory_order_relaxed);
    if (end <= committed) return true;
    if (end > arena.bytes) return false;
    u64 target = round_up(end, arena_commit_step);
    if (target > arena.bytes) target = arena.bytes;
    if (!faults::commit_pages(void_at(arena.base + committed), target - committed)) return false;
    arena.committed.store(target, std::memory_order_release);
    return true;
}

void* cut_fresh(Arena& arena, const u64 chunk) noexcept {
    const u64 start = arena.bump;
    if (!cover(arena, start + chunk)) return nullptr;
    arena.bump = start + chunk;
    void* const result = void_at(arena.base + start);
    return result;
}

void* take_large(Arena& arena, const u64 chunk) noexcept {
    FreeRun** link = &arena.runs;
    while (*link != nullptr) {
        FreeRun* const run = *link;
        if ((*run).bytes < chunk) {
            link = &(*run).next;
            continue;
        }
        const u64 left = (*run).bytes - chunk;
        if (left >= arena_large_granule) {
            FreeRun* const rest = ::new (void_at(address_value(run) + chunk)) FreeRun{(*run).next, left};
            *link = rest;
        } else {
            *link = (*run).next;
        }
        return run;
    }
    void* const result = cut_fresh(arena, chunk);
    return result;
}

void give_back(Arena& arena, void* const raw, const u64 chunk) noexcept {
    const usize index = class_of(chunk);
    if (index < arena_class_count && class_bytes(index) == chunk) {
        *static_cast<void**>(raw) = arena.free_lists[index];
        arena.free_lists[index] = raw;
        return;
    }
    FreeRun* const run = ::new (raw) FreeRun{arena.runs, chunk};
    arena.runs = run;
}

// The header made at the block's cut (arena_cut), 16 bytes before the
// block, which is aligned to at least 16.
BlockHeader& header_of(const void* const block) noexcept {
    unsigned char* const bytes = bytes_at(address_value(block) - sizeof(BlockHeader));
    BlockHeader& result = *storage_as<BlockHeader, 16>(bytes);
    return result;
}

// A block handed back by the run itself (the run's thread, inside a
// critical section).
void release_local(Arena& arena, void* const block) noexcept {
    BlockHeader& header = header_of(block);
    const u64 chunk = header.chunk;
    void* const raw = void_at(address_value(block) - header.offset);
    arena.in_use.fetch_sub(chunk, std::memory_order_relaxed);
    give_back(arena, raw, chunk);
}

memory::SizedBlock arena_cut(Slot& slot, const usize size, usize alignment) noexcept {
    Arena& arena = slot.arena;
    if (alignment < 16) alignment = 16;
    const u64 need = static_cast<u64>(size) + static_cast<u64>(alignment);
    if (need < static_cast<u64>(size)) return memory::SizedBlock{};
    drain_remote(arena);
    const usize index = class_of(need);
    void* raw = nullptr;
    u64 chunk = 0;
    if (index < arena_class_count) {
        chunk = class_bytes(index);
        raw = arena.free_lists[index];
        if (raw != nullptr) {
            arena.free_lists[index] = *static_cast<void**>(raw);
        } else {
            raw = cut_fresh(arena, chunk);
        }
    } else {
        chunk = round_up(need, arena_large_granule);
        raw = take_large(arena, chunk);
    }
    if (raw == nullptr) return memory::SizedBlock{};
    const uptr start = address_value(raw);
    const uptr block = (start + sizeof(BlockHeader) + alignment - 1) & ~(static_cast<uptr>(alignment) - 1);
    BlockHeader& header = *::new (void_at(block - sizeof(BlockHeader)))
        BlockHeader{arena.epoch.load(std::memory_order_relaxed), static_cast<u32>(block - start), chunk};
    const u64 in_use = arena.in_use.fetch_add(chunk, std::memory_order_relaxed) + chunk;
    if (in_use > arena.peak.load(std::memory_order_relaxed)) arena.peak.store(in_use, std::memory_order_relaxed);
    const memory::SizedBlock result{void_at(block), static_cast<usize>(chunk - header.offset)};
    return result;
}

Slot* slot_of_address(const void* const address) noexcept {
    const Registry* const known = registry();
    if (known == nullptr) return nullptr;
    const uptr value = address_value(address);
    if (value < (*known).slots_base) return nullptr;
    const u64 index = static_cast<u64>(value - (*known).slots_base) / (*known).slot_bytes;
    if (index >= (*known).slot_count) return nullptr;
    if (!slot_built(*known, static_cast<u32>(index))) return nullptr;
    Slot& result = slot_at(*known, static_cast<u32>(index));
    return &result;
}

} // namespace

// The remote releases other threads pushed (each block's first word links
// the next).
void drain_remote(Arena& arena) noexcept {
    void* taken = arena.remote.exchange(nullptr, std::memory_order_acquire);
    while (taken != nullptr) {
        void* const next = *static_cast<void**>(taken);
        release_local(arena, taken);
        taken = next;
    }
}

// A taken slot's arena: from the floor the slot's last reclaim left
// (Registry::arena_floor) to the end of its pages, with the slot's
// generation as its epoch, which is new at every reuse (a Slot is made
// afresh at each start, so an epoch kept in it would restart).
void place_arena(Registry& registry, Slot& slot, const u32 generation) noexcept {
    const u64 floor = registry.arena_floor[slot.index].load(std::memory_order_acquire);
    Arena& arena = slot.arena;
    arena.base = slot_base(registry, slot.index) + static_cast<uptr>(arena_offset + floor);
    arena.bytes = registry.slot_bytes - arena_offset - floor;
    const u64 mark = registry.arena_wrap_mark[slot.index].load(std::memory_order_acquire);
    arena.wrapped_end = mark == 0 ? 0 : slot_base(registry, slot.index) + static_cast<uptr>(arena_offset + mark);
    arena.epoch.store(generation, std::memory_order_relaxed);
}

// Releases the whole arena: claimed first (closing, then no release in
// progress: managed_slot.hpp), then every page decommitted and every list
// emptied, and the slot's floor moved past the last byte this run cut, so
// the next runs hand out none of its addresses again until the arena wraps:
// back to its start only once the room left is less than the most any run
// of the slot cut, so the slot rotates across its whole reserved arena
// first. A stale release, of a block of this run that escaped its
// ProcessHeapScope (client misuse, as a write outside the arena), finds its
// address below a later run's floor and is dropped before its header is
// read; only after a wrap could it meet a later block at that address, and
// a dropped release there is counted apart (late_releases_in_wrap).
bool reclaim_arena(Registry& registry, Slot& slot, const bool wait) noexcept {
    Arena& arena = slot.arena;
    arena.closing.store(1, std::memory_order_seq_cst);
    while (arena.releasers.load(std::memory_order_seq_cst) != 0) {
        if (!wait) return false;
        managed_backend::sleep_for(Duration::microseconds(50));
    }
    const u64 committed = arena.committed.exchange(0, std::memory_order_acq_rel);
    if (committed != 0) managed_backend::decommit(void_at(arena.base), committed);
    const u64 whole = registry.slot_bytes - arena_offset;
    const u64 used = static_cast<u64>(arena.base - (slot_base(registry, slot.index) + static_cast<uptr>(arena_offset)));
    const u64 cut = round_up(arena.bump, arena_commit_step);
    u64 need = registry.arena_need[slot.index].load(std::memory_order_relaxed);
    if (need < cut) need = cut;
    if (need < arena_commit_step) need = arena_commit_step;
    registry.arena_need[slot.index].store(need, std::memory_order_relaxed);
    u64 floor = round_up(used + arena.bump, arena_commit_step);
    u64 mark = registry.arena_wrap_mark[slot.index].load(std::memory_order_relaxed);
    if (floor > whole || whole - floor < need) {
        mark = floor > whole ? whole : floor;
        floor = 0;
        registry.arena_wraps[slot.index].fetch_add(1, std::memory_order_relaxed);
    } else if (floor >= mark) {
        mark = 0;
    }
    registry.arena_wrap_mark[slot.index].store(mark, std::memory_order_release);
    registry.arena_floor[slot.index].store(floor, std::memory_order_release);
    arena.bump = 0;
    for (usize index = 0; index < arena_class_count; ++index) arena.free_lists[index] = nullptr;
    arena.runs = nullptr;
    arena.remote.store(nullptr, std::memory_order_relaxed);
    arena.in_use.store(0, std::memory_order_relaxed);
    return true;
}

usize arena_usable_size(const void* const address) noexcept {
    const BlockHeader& header = header_of(address);
    const usize result = static_cast<usize>(header.chunk - header.offset);
    return result;
}

Slot* allocating_slot() noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr) return nullptr;
    if ((*slot).heap_scope_depth != 0) return nullptr;
    if ((*slot).root_entered.load(std::memory_order_relaxed) != 0) return nullptr;
    return slot;
}

void* arena_allocate(Slot& slot, const usize size, const usize alignment) noexcept {
    critical_enter(slot);
    const memory::SizedBlock block = arena_cut(slot, size, alignment);
    critical_leave(slot);
    return block.address;
}

memory::SizedBlock arena_allocate_at_least(Slot& slot, const usize size, const usize alignment) noexcept {
    critical_enter(slot);
    const memory::SizedBlock block = arena_cut(slot, size, alignment);
    critical_leave(slot);
    return block;
}

bool in_range(const void* const address) noexcept {
    learn_range();
    const uptr value = address_value(address);
    const uptr low = range_low.load(std::memory_order_acquire);
    if (low == 0 || value < low) return false;
    const bool result = value < range_high.load(std::memory_order_relaxed);
    return result;
}

// A release that arrives after its arena was reclaimed (or into a part of
// the slot that is no arena) is an escape the caller should have made from
// a ProcessHeapScope: counted and dropped. The committed bound is read
// before the header, so a header is read only from committed pages; a
// release racing the reclaim itself is the escape's risk
// (managed_thread.hpp, "Memory").
namespace {

// Inside the claim (arena_release): the bounds first, so a stale address
// (below this generation's floor, or past what is committed) is dropped
// before its header is read; then the epoch.
bool release_claimed(Slot& owner, void* const address) noexcept {
    Arena& arena = owner.arena;
    const uptr value = address_value(address);
    const u64 committed = arena.committed.load(std::memory_order_acquire);
    if (value < arena.base + sizeof(BlockHeader) || value >= arena.base + committed) return false;
    if (header_of(address).epoch != arena.epoch.load(std::memory_order_acquire)) return false;
    Slot* const caller = current_slot();
    if (caller == &owner && owner.root_entered.load(std::memory_order_relaxed) == 0) {
        critical_enter(owner);
        release_local(arena, address);
        critical_leave(owner);
        return true;
    }
    void* head = arena.remote.load(std::memory_order_relaxed);
    do {
        *static_cast<void**>(address) = head;
    } while (!arena.remote.compare_exchange_weak(head, address, std::memory_order_release, std::memory_order_relaxed));
    return true;
}

} // namespace

// A release counts itself in before it looks at the arena, and a reclaim
// claims the arena before it waits for no releasers (managed_slot.hpp, the
// Dekker pair): a release that finds the claim drops the block; one the
// reclaim finds in progress finishes before a page goes.
void arena_release(void* const address) noexcept {
    Slot* const owner = slot_of_address(address);
    if (owner == nullptr) return;
    Arena& arena = (*owner).arena;
    arena.releasers.fetch_add(1, std::memory_order_seq_cst);
    bool taken = false;
    if (arena.closing.load(std::memory_order_seq_cst) == 0) taken = release_claimed(*owner, address);
    arena.releasers.fetch_sub(1, std::memory_order_seq_cst);
    if (!taken) {
        arena.late_dropped.fetch_add(1, std::memory_order_relaxed);
        if (address_value(address) < arena.wrapped_end) arena.late_in_wrap.fetch_add(1, std::memory_order_relaxed);
    }
}

} // namespace stxlib::managed
