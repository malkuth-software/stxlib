// ManagedThread (include/stxlib/managed_thread.hpp): the range, the slots,
// the arena, the ledger, the robust locks, the supervisor and the root,
// over the family's module (hosted/managed_thread_backend.hpp). The
// protocol between the supervisor, the owner and the run is the one
// src/core/managed_slot.hpp states and proofs/genmc/stxlib_managed_thread.c
// checks; each step below names its part.
//
// The supervisor (the "zero-critical immune system", owner 2026-12-20): one
// thread for the process, started at instantiation, whose memory is the
// registry's pages reserved with the range. It reads and writes the slots'
// atomics only, takes no lock, allocates nothing after its start, and
// never waits on a run: a look at every slot, then a sleep, for the
// process's life.

#include "stxlib/managed_thread.hpp"

#include "core/managed_runtime.hpp"
#include "core/managed_slot.hpp"
#include "hosted/managed_thread_backend.hpp"
#include "hosted/atomic_wait_backend.hpp"
#include "state/state.hpp"
#include "stxlib/fail_fast.hpp"
#include "stxlib/memory.hpp"

#include <atomic>
#include <new>

#if !defined(STXLIB_MANAGED_THREAD_SLOTS)
#if defined(__EMSCRIPTEN__)
#define STXLIB_MANAGED_THREAD_SLOTS 2
#else
#define STXLIB_MANAGED_THREAD_SLOTS 8
#endif
#endif
#if !defined(STXLIB_MANAGED_THREAD_SLOT_MIB)
#if defined(__EMSCRIPTEN__)
#define STXLIB_MANAGED_THREAD_SLOT_MIB 32
#else
#define STXLIB_MANAGED_THREAD_SLOT_MIB 256
#endif
#endif

#if defined(STXLIB_OWN_MSVC_RUNTIME)
// STXlib's own C library (src/hosted/windows/libc/heap/minmallocpp.cpp).
extern "C" void stxlib_libc_set_arena_calls(const void* calls) noexcept;
#endif

namespace stxlib {

namespace managed {

namespace {

constexpr Operation start_operation = "stxlib.managed_thread.start";
constexpr Operation instantiate_operation = "stxlib.managed_thread.instantiate";

// The range's bounds, a write-once memo derived from
// ProcessState::managed_registry (AGENTS.md, "Hard boundaries": the same
// value in every module, set once): memory.cpp asks in_range on every
// release, which must not cost a call into stxlib_state.
constinit std::atomic<uptr> range_low{0};
constinit std::atomic<uptr> range_high{0};

// The tombstone a reclaimed run's anchor points at (managed_slot.hpp).
constinit unsigned char tombstone_byte = 0;

i64 now_ns() noexcept {
    const i64 result = IntervalTime::now().count_nanoseconds();
    return result;
}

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

void learn_range() noexcept {
    if (range_low.load(std::memory_order_acquire) != 0) return;
    const Registry* const known = registry();
    if (known != nullptr) remember_range(*known);
}

} // namespace

Registry* registry() noexcept {
    void* const published = state::current_process().managed_registry.load(std::memory_order_acquire);
    Registry* const result = static_cast<Registry*>(published);
    return result;
}

Slot& slot_at(const Registry& registry, const u32 index) noexcept {
    Slot& result = *reinterpret_cast<Slot*>(slot_base(registry, index));
    return result;
}

void* tombstone() noexcept { return &tombstone_byte; }

Slot* current_slot() noexcept {
    void* const held = state::current_flags().managed;
    if (held == nullptr || held == &tombstone_byte) return nullptr;
    Slot* const result = static_cast<Slot*>(held);
    return result;
}

// ---- critical sections ----------------------------------------------------

namespace {

[[noreturn]] void park_for_termination() noexcept {
    // The supervisor announced the Worker's termination (web): stop before
    // touching anything shared, and wait to be terminated.
    for (;;) managed_backend::sleep_for(Duration::milliseconds(1000));
}

// A preempt left pending is taken at the first point where both depths are
// zero (managed_runtime.hpp).
void take_pending(Slot& slot) noexcept {
    if (slot.pending.load(std::memory_order_relaxed) == 0) return;
    if (slot.runtime_depth.load(std::memory_order_relaxed) != 0) return;
    if (slot.plain_count.load(std::memory_order_relaxed) != 0) return;
    if (slot.root_entered.load(std::memory_order_seq_cst) != 0) return;
    if (slot.condemned.load(std::memory_order_seq_cst) == 0) return;
    slot.root_kind.store(static_cast<u8>(ManagedThreadState::killed), std::memory_order_relaxed);
    managed_backend::enter_root(slot);
}

} // namespace

// Web (managed_slot.hpp, terminating): the depth is raised first, then the
// announcement read; the supervisor announces first, then reads the
// depth. Under seq_cst one of the two sees the other's write.
void critical_enter(Slot& slot) noexcept {
    slot.runtime_depth.fetch_add(1, std::memory_order_seq_cst);
    if (slot.terminating.load(std::memory_order_seq_cst) == 0) return;
    // Back out first, so the supervisor's next look reads depth zero.
    slot.runtime_depth.fetch_sub(1, std::memory_order_seq_cst);
    park_for_termination();
}

void critical_leave(Slot& slot) noexcept {
    const u32 previous = slot.runtime_depth.fetch_sub(1, std::memory_order_seq_cst);
    if (previous == 1) take_pending(slot);
}

// Web only: a Worker is terminated at any instruction, so a run counts the
// lock before it takes it (the same pair as critical_enter's), and a run
// waiting for a Mutex is not terminated. Elsewhere the count follows the
// acquisition: a preempt that lands in the host's wait leaves the lock
// untaken.
void plain_lock_entering() noexcept {
    if (!managed_backend::terminates_workers()) return;
    Slot* const slot = current_slot();
    if (slot == nullptr) return;
    (*slot).plain_count.fetch_add(1, std::memory_order_seq_cst);
    if ((*slot).terminating.load(std::memory_order_seq_cst) == 0) return;
    (*slot).plain_count.fetch_sub(1, std::memory_order_seq_cst);
    park_for_termination();
}

void plain_lock_taken(void* const mutex) noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr) return;
    u32 held = 0;
    if (managed_backend::terminates_workers()) {
        held = (*slot).plain_count.load(std::memory_order_relaxed) - 1;
    } else {
        held = (*slot).plain_count.fetch_add(1, std::memory_order_seq_cst);
    }
    if (held < lock_capacity) (*slot).plain_held[held] = mutex;
}

void plain_lock_released(void* const mutex) noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr) return;
    const u32 held = (*slot).plain_count.load(std::memory_order_relaxed);
    if (held == 0) return;
    // Locks are let go in any order: the released one is swapped with the
    // last, so the first `held - 1` entries stay the held ones.
    const u32 kept = held < lock_capacity ? held : static_cast<u32>(lock_capacity);
    for (u32 index = 0; index < kept; ++index) {
        if ((*slot).plain_held[index] != mutex) continue;
        (*slot).plain_held[index] = (*slot).plain_held[kept - 1];
        (*slot).plain_held[kept - 1] = nullptr;
        break;
    }
    (*slot).plain_count.store(held - 1, std::memory_order_seq_cst);
    if (held == 1) take_pending(*slot);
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
    if (!managed_backend::commit(reinterpret_cast<void*>(arena.base + committed), target - committed)) return false;
    arena.committed.store(target, std::memory_order_release);
    return true;
}

void* cut_fresh(Arena& arena, const u64 chunk) noexcept {
    const u64 start = arena.bump;
    if (!cover(arena, start + chunk)) return nullptr;
    arena.bump = start + chunk;
    void* const result = reinterpret_cast<void*>(arena.base + start);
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
            FreeRun* const rest = reinterpret_cast<FreeRun*>(reinterpret_cast<uptr>(run) + chunk);
            (*rest).next = (*run).next;
            (*rest).bytes = left;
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
    FreeRun* const run = static_cast<FreeRun*>(raw);
    (*run).next = arena.runs;
    (*run).bytes = chunk;
    arena.runs = run;
}

BlockHeader& header_of(void* const block) noexcept {
    BlockHeader& result = *reinterpret_cast<BlockHeader*>(reinterpret_cast<uptr>(block) - sizeof(BlockHeader));
    return result;
}

// A block handed back by the run itself (the run's thread, inside a
// critical section).
void release_local(Arena& arena, void* const block) noexcept {
    BlockHeader& header = header_of(block);
    const u64 chunk = header.chunk;
    void* const raw = reinterpret_cast<void*>(reinterpret_cast<uptr>(block) - header.offset);
    arena.in_use.fetch_sub(chunk, std::memory_order_relaxed);
    give_back(arena, raw, chunk);
}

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
    const uptr start = reinterpret_cast<uptr>(raw);
    const uptr block = (start + sizeof(BlockHeader) + alignment - 1) & ~(static_cast<uptr>(alignment) - 1);
    BlockHeader& header = header_of(reinterpret_cast<void*>(block));
    header.epoch = arena.epoch.load(std::memory_order_relaxed);
    header.offset = static_cast<u32>(block - start);
    header.chunk = chunk;
    const u64 in_use = arena.in_use.fetch_add(chunk, std::memory_order_relaxed) + chunk;
    if (in_use > arena.peak.load(std::memory_order_relaxed)) arena.peak.store(in_use, std::memory_order_relaxed);
    const memory::SizedBlock result{reinterpret_cast<void*>(block), static_cast<usize>(chunk - header.offset)};
    return result;
}

// Releases the whole arena: every page decommitted, every list emptied, the
// epoch raised so a late release is recognised.
void reclaim_arena(Arena& arena) noexcept {
    const u64 committed = arena.committed.exchange(0, std::memory_order_acq_rel);
    arena.epoch.fetch_add(1, std::memory_order_acq_rel);
    if (committed != 0) managed_backend::decommit(reinterpret_cast<void*>(arena.base), committed);
    arena.bump = 0;
    for (usize index = 0; index < arena_class_count; ++index) arena.free_lists[index] = nullptr;
    arena.runs = nullptr;
    arena.remote.store(nullptr, std::memory_order_relaxed);
    arena.in_use.store(0, std::memory_order_relaxed);
}

Slot* slot_of_address(const void* const address) noexcept {
    const Registry* const known = registry();
    if (known == nullptr) return nullptr;
    const uptr value = reinterpret_cast<uptr>(address);
    if (value < (*known).slots_base) return nullptr;
    const u64 index = static_cast<u64>(value - (*known).slots_base) / (*known).slot_bytes;
    if (index >= (*known).slot_count) return nullptr;
    Slot& result = slot_at(*known, static_cast<u32>(index));
    return &result;
}

} // namespace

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
    const uptr value = reinterpret_cast<uptr>(address);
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
void arena_release(void* const address) noexcept {
    Slot* const owner = slot_of_address(address);
    if (owner == nullptr) return;
    Arena& arena = (*owner).arena;
    const uptr value = reinterpret_cast<uptr>(address);
    const u64 committed = arena.committed.load(std::memory_order_acquire);
    if (value < arena.base + sizeof(BlockHeader) || value >= arena.base + committed) {
        arena.late_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (header_of(address).epoch != arena.epoch.load(std::memory_order_acquire)) {
        arena.late_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Slot* const caller = current_slot();
    if (caller == owner && (*owner).root_entered.load(std::memory_order_relaxed) == 0) {
        critical_enter(*owner);
        release_local(arena, address);
        critical_leave(*owner);
        return;
    }
    void* head = arena.remote.load(std::memory_order_relaxed);
    do {
        *static_cast<void**>(address) = head;
    } while (!arena.remote.compare_exchange_weak(head, address, std::memory_order_release, std::memory_order_relaxed));
}

namespace {

void* libc_allocate(const usize size, const usize alignment) noexcept {
    Slot* const slot = allocating_slot();
    if (slot == nullptr) return nullptr;
    void* const result = arena_allocate(*slot, size, alignment);
    return result;
}

bool libc_release(void* const address) noexcept {
    if (!in_range(address)) return false;
    arena_release(address);
    return true;
}

usize libc_usable_size(const void* const address) noexcept {
    if (!in_range(address)) return 0;
    void* const block = const_cast<void*>(address);
    const BlockHeader& header = header_of(block);
    const usize result = static_cast<usize>(header.chunk - header.offset);
    return result;
}

} // namespace

const LibcArenaCalls libc_arena_calls{
    .allocate = &libc_allocate,
    .release = &libc_release,
    .usable_size = &libc_usable_size,
};

// ---- the ledger -------------------------------------------------------------

namespace {

constexpr u8 deleted_entry = 0xff;
// Taken and closed by a root; kept with its value until the reclaim ends,
// so a closer on another thread racing the root learns not to close.
constexpr u8 closed_by_root = 0xfe;

usize ledger_home(const u8 kind, const u64 value) noexcept {
    u64 mixed = value * 0x9e3779b97f4a7c15ULL + kind;
    mixed ^= mixed >> 29;
    const usize result = static_cast<usize>(mixed % ledger_capacity);
    return result;
}

// The root's part: every entry still open is taken (one exchange, so a
// closer on another thread and the root never both close it) and closed.
void close_ledger(Slot& slot) noexcept {
    u32 closed = 0;
    for (usize index = 0; index < ledger_capacity; ++index) {
        LedgerEntry& entry = slot.ledger[index];
        const u8 seen = entry.kind.load(std::memory_order_acquire);
        if (seen == 0 || seen == deleted_entry || seen == closed_by_root) continue;
        const u64 value = entry.value.load(std::memory_order_relaxed);
        const u64 extent = entry.extent.load(std::memory_order_relaxed);
        u8 expected = seen;
        if (!entry.kind.compare_exchange_strong(expected, closed_by_root, std::memory_order_acq_rel)) continue;
        managed_backend::close_ledger_entry(seen, value, extent);
        closed = closed + 1;
    }
    slot.ledger_count.store(0, std::memory_order_relaxed);
    slot.ledger_closed_at_kill.store(closed, std::memory_order_relaxed);
}

// Removes (kind, value) from one slot's table; true when it was there.
bool remove_entry(Slot& slot, const u8 key, const u64 value) noexcept {
    const usize home = ledger_home(key, value);
    for (usize step = 0; step < ledger_capacity; ++step) {
        LedgerEntry& entry = slot.ledger[(home + step) % ledger_capacity];
        const u8 seen = entry.kind.load(std::memory_order_acquire);
        if (seen == 0) return false;
        if (seen != key || entry.value.load(std::memory_order_relaxed) != value) continue;
        u8 expected = seen;
        if (!entry.kind.compare_exchange_strong(expected, deleted_entry, std::memory_order_acq_rel)) return false;
        slot.ledger_count.fetch_sub(1, std::memory_order_relaxed);
        return true;
    }
    return false;
}

// Whether a root, now reclaiming, closed (kind, value).
bool closed_by_reclaim(Slot& slot, const u8 key, const u64 value) noexcept {
    if (slot.root_entered.load(std::memory_order_acquire) == 0) return false;
    if (slot.reclaimed_done.load(std::memory_order_acquire) != 0) return false;
    const usize home = ledger_home(key, value);
    for (usize step = 0; step < ledger_capacity; ++step) {
        LedgerEntry& entry = slot.ledger[(home + step) % ledger_capacity];
        const u8 seen = entry.kind.load(std::memory_order_acquire);
        if (seen == 0) return false;
        if (seen == closed_by_root && entry.value.load(std::memory_order_relaxed) == value) return true;
    }
    return false;
}

} // namespace

void ledger_opened(const LedgerKind kind, const u64 value, const u64 extent) noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr || (*slot).heap_scope_depth != 0) return;
    if ((*slot).root_entered.load(std::memory_order_relaxed) != 0) return;
    const u8 key = static_cast<u8>(kind);
    const usize home = ledger_home(key, value);
    for (usize step = 0; step < ledger_capacity; ++step) {
        LedgerEntry& entry = (*slot).ledger[(home + step) % ledger_capacity];
        const u8 seen = entry.kind.load(std::memory_order_relaxed);
        if (seen != 0 && seen != deleted_entry) continue;
        entry.value.store(value, std::memory_order_relaxed);
        entry.extent.store(extent, std::memory_order_relaxed);
        entry.kind.store(key, std::memory_order_release);
        (*slot).ledger_count.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    (*slot).ledger_untracked.fetch_add(1, std::memory_order_relaxed);
}

// The caller's own run first (the usual case: a run closing what it
// opened); otherwise every live run, since a run may hand a handle it
// opened to another thread. A run being reclaimed whose entry is gone may
// have closed the handle: then the caller must not.
bool ledger_closed(const LedgerKind kind, const u64 value) noexcept {
    const u8 key = static_cast<u8>(kind);
    Slot* const own = current_slot();
    if (own != nullptr && (*own).root_entered.load(std::memory_order_relaxed) == 0) {
        if (remove_entry(*own, key, value)) return true;
    }
    Registry* const known = registry();
    if (known == nullptr) return true;
    for (u32 index = 0; index < (*known).slot_count; ++index) {
        Slot& slot = slot_at(*known, index);
        if (&slot == own) continue;
        if (slot.phase.load(std::memory_order_acquire) != static_cast<u32>(Phase::live)) continue;
        if (remove_entry(slot, key, value)) return true;
        if (closed_by_reclaim(slot, key, value)) return false;
    }
    return true;
}

// ---- the blocking edge -------------------------------------------------------

i64 condemn_wake() noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr) return -1;
    const i64 result = (*slot).wake.load(std::memory_order_acquire);
    return result;
}

bool condemned_now(const Slot& slot) noexcept {
    const bool result = slot.condemned.load(std::memory_order_seq_cst) != 0;
    return result;
}

void yield_if_condemned() noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr) return;
    if ((*slot).condemned.load(std::memory_order_seq_cst) == 0) return;
    (*slot).pending.store(1, std::memory_order_relaxed);
    take_pending(*slot);
}

// ---- robust locks ------------------------------------------------------------

} // namespace managed

struct RobustMutexAccess final {
    static void break_held(RobustMutex& mutex) noexcept {
        __atomic_store_n(&mutex.broken_, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&mutex.holder_slot_, 0U, __ATOMIC_RELAXED);
        const u32 previous = __atomic_exchange_n(&mutex.word_, 0U, __ATOMIC_RELEASE);
        if (previous == 2) atomic_wait_backend::wake_one(&mutex.word_);
    }
};

namespace managed {

namespace {

void note_robust_taken(Slot& slot, RobustMutex& mutex) noexcept {
    const u32 held = slot.robust_count.load(std::memory_order_relaxed);
    if (held < lock_capacity) slot.robust_held[held] = &mutex;
    slot.robust_count.store(held + 1, std::memory_order_relaxed);
}

void note_robust_released(Slot& slot, RobustMutex& mutex) noexcept {
    const u32 held = slot.robust_count.load(std::memory_order_relaxed);
    if (held == 0) return;
    const u32 kept = held < lock_capacity ? held : static_cast<u32>(lock_capacity);
    for (u32 index = 0; index < kept; ++index) {
        if (slot.robust_held[index] != &mutex) continue;
        slot.robust_held[index] = slot.robust_held[kept - 1];
        slot.robust_held[kept - 1] = nullptr;
        break;
    }
    slot.robust_count.store(held - 1, std::memory_order_relaxed);
}

// The root's part (managed_thread.hpp, "Locks"): every RobustMutex the run
// held is broken and let go; every Mutex it held (a crash: a preempt never
// cuts a held Mutex) is marked broken and let go on this, its own, thread.
// The web's supervisor cannot let go of a host mutex for another thread, so
// there a Mutex stays held, marked broken.
void break_locks(Slot& slot, const bool on_run_thread) noexcept {
    u32 broken = 0;
    const u32 robust = slot.robust_count.load(std::memory_order_relaxed);
    const u32 robust_kept = robust < lock_capacity ? robust : static_cast<u32>(lock_capacity);
    for (u32 index = 0; index < robust_kept; ++index) {
        RobustMutex* const mutex = slot.robust_held[index];
        if (mutex == nullptr) continue;
        RobustMutexAccess::break_held(*mutex);
        slot.robust_held[index] = nullptr;
        broken = broken + 1;
    }
    slot.robust_count.store(0, std::memory_order_relaxed);
    const u32 plain = slot.plain_count.load(std::memory_order_relaxed);
    const u32 plain_kept = plain < lock_capacity ? plain : static_cast<u32>(lock_capacity);
    for (u32 index = plain_kept; index > 0; --index) {
        void* const mutex = slot.plain_held[index - 1];
        if (mutex == nullptr) continue;
        detail::break_plain_mutex(mutex, on_run_thread);
        slot.plain_held[index - 1] = nullptr;
        broken = broken + 1;
    }
    slot.plain_count.store(0, std::memory_order_relaxed);
    slot.locks_broken.store(broken, std::memory_order_relaxed);
}

// ---- the root ----------------------------------------------------------------

// Clears one holder bit; the last clears the slot (managed_slot.hpp,
// holders): its pages go back and its generation moves on.
void drop_holder(Slot& slot, const u32 bit) noexcept {
    const u32 previous = slot.holders.fetch_and(~bit, std::memory_order_acq_rel);
    if ((previous & ~bit) != 0) return;
    Registry* const known = registry();
    const u32 index = slot.index;
    // The control pages stay committed for the process's life (the
    // supervisor reads every slot's atomics at every look); the stacks go,
    // and the arena went at the reclaim.
    slot.phase.store(static_cast<u32>(Phase::free), std::memory_order_release);
    managed_backend::decommit(reinterpret_cast<void*>(slot_base(*known, index) + control_bytes), stack_bytes);
    (*known).generations[index].fetch_add(1, std::memory_order_acq_rel);
}

// The final state of a run that reached its root: the cause it was jumped
// with, or, after the entry returned, ended unless a condemn won first.
ManagedThreadState settle(Slot& slot, const ManagedThreadState cause) noexcept {
    u8 expected = static_cast<u8>(ManagedThreadState::running);
    if (cause == ManagedThreadState::ended) {
        if (slot.state.compare_exchange_strong(expected, static_cast<u8>(ManagedThreadState::ended),
                                               std::memory_order_acq_rel)) {
            slot.reason.store(static_cast<u8>(ManagedThreadReason::returned), std::memory_order_relaxed);
            return ManagedThreadState::ended;
        }
        // Condemned while returning: killed, as condemned.
        slot.state.store(static_cast<u8>(ManagedThreadState::killed), std::memory_order_release);
        return ManagedThreadState::killed;
    }
    if (cause == ManagedThreadState::crashed) {
        slot.reason.store(static_cast<u8>(ManagedThreadReason::crash), std::memory_order_relaxed);
    }
    slot.state.store(static_cast<u8>(cause), std::memory_order_release);
    return cause;
}

// The cleanup, after the jump or the entry's return, on the run's thread
// (or the supervisor's, on the web: on_run_thread false).
void finish(Slot& slot, const ManagedThreadState cause, const bool on_run_thread) noexcept {
    if (slot.root_entered.exchange(1, std::memory_order_seq_cst) != 0) {
        // A second entry (a crash inside the cleanup): the slot is being
        // reclaimed already; this thread stops here.
        for (;;) managed_backend::sleep_for(Duration::milliseconds(1000));
    }
    // From here every allocation is the process heap's.
    slot.heap_scope_depth = 1;
    // The final state is decided first (a condemn racing the entry's return
    // decides it once, settle's compare-exchange), for the owner's hook; the
    // owner sees it only once everything is released (state(), reclaimed()).
    const ManagedThreadState final_state = settle(slot, cause);
    // The locks go first, so the owner's hook can take what the run held
    // (it finds it torn) instead of waiting on itself.
    break_locks(slot, on_run_thread);
    if (slot.reclaimed != nullptr) slot.reclaimed(slot.context, final_state);
    close_ledger(slot);
    // A run that returned keeps the blocks it handed out alive: its arena
    // drains (the supervisor takes their releases, look_at) and is
    // reclaimed when the last comes back. A kill or a crash reclaims it now.
    if (final_state == ManagedThreadState::ended && slot.arena.in_use.load(std::memory_order_acquire) != 0) {
        slot.holders.fetch_or(arena_holds, std::memory_order_acq_rel);
    } else {
        reclaim_arena(slot.arena);
    }
    slot.finished_ns.store(now_ns(), std::memory_order_relaxed);
    managed_backend::release_condemn_wake(slot);
    slot.reclaimed_done.store(1, std::memory_order_seq_cst);
    if (on_run_thread) state::current_flags().managed = tombstone();
}

// The run's last act on its slot: wait until no preempt is being sent (the
// Dekker pair with the supervisor's signalling), then say the thread no
// longer needs the slot.
void leave(Slot& slot) noexcept {
    while (slot.signalling.load(std::memory_order_seq_cst) != 0) {
        managed_backend::sleep_for(Duration::microseconds(50));
    }
    managed_backend::leaving(slot);
    slot.thread_gone.store(1, std::memory_order_seq_cst);
}

} // namespace

void root(Slot& slot) noexcept {
    const ManagedThreadState cause = static_cast<ManagedThreadState>(slot.root_kind.load(std::memory_order_relaxed));
    finish(slot, cause, true);
    leave(slot);
}

void reclaim_from_supervisor(Slot& slot) noexcept {
    finish(slot, ManagedThreadState::killed, false);
    slot.thread_gone.store(1, std::memory_order_seq_cst);
}

bool take_preempt(Slot& slot, const uptr pc, const uptr sp, const uptr frame) noexcept {
    if (slot.root_entered.load(std::memory_order_seq_cst) != 0) return false;
    slot.preempt_pc.store(pc, std::memory_order_relaxed);
    slot.preempt_sp.store(sp, std::memory_order_relaxed);
    u32 count = 0;
    uptr walk = frame;
    while (count < managed_stack_sample_capacity && walk >= slot.stack_low && walk + 16 <= slot.stack_high &&
           (walk & 7U) == 0) {
        const uptr next = *reinterpret_cast<const uptr*>(walk);
        const uptr returned = *reinterpret_cast<const uptr*>(walk + 8);
        slot.sample[count].store(returned, std::memory_order_relaxed);
        count = count + 1;
        if (next <= walk) break;
        walk = next;
    }
    slot.sample_count.store(count, std::memory_order_relaxed);
    if (slot.condemned.load(std::memory_order_seq_cst) == 0) return false;
    if (slot.runtime_depth.load(std::memory_order_relaxed) != 0 || slot.plain_count.load(std::memory_order_relaxed) != 0) {
        slot.pending.store(1, std::memory_order_relaxed);
        return false;
    }
    slot.root_kind.store(static_cast<u8>(ManagedThreadState::killed), std::memory_order_relaxed);
    return true;
}

bool take_crash(Slot& slot, const i64 code, const uptr address, const uptr pc, const uptr sp) noexcept {
    if (slot.root_entered.load(std::memory_order_seq_cst) != 0) return false;
    if (slot.runtime_depth.load(std::memory_order_relaxed) != 0) return false;
    slot.crash_code.store(code, std::memory_order_relaxed);
    slot.crash_address.store(address, std::memory_order_relaxed);
    slot.crash_pc.store(pc, std::memory_order_relaxed);
    slot.preempt_pc.store(pc, std::memory_order_relaxed);
    slot.preempt_sp.store(sp, std::memory_order_relaxed);
    slot.root_kind.store(static_cast<u8>(ManagedThreadState::crashed), std::memory_order_relaxed);
    return true;
}

// ---- the run's thread ------------------------------------------------------------

} // namespace managed

void managed_backend::run_slot(managed::Slot& slot) noexcept {
    state::ThreadFlags& flags = state::current_flags();
    state::note_current_stack();
    slot.stack_low = flags.stack_low;
    slot.stack_high = flags.stack_high;
    slot.heartbeat_ns.store(managed::now_ns(), std::memory_order_relaxed);
    flags.managed = &slot;
    slot.entry(slot.stop, slot.context);
    managed::finish(slot, ManagedThreadState::ended, true);
    managed::leave(slot);
}

namespace managed {

namespace {

// ---- the supervisor --------------------------------------------------------------

constexpr Duration busy_look = Duration::milliseconds(2);
constexpr Duration idle_look = Duration::milliseconds(10);
constexpr Duration unkillable_look = Duration::milliseconds(100);

// condemn() and the supervisor's budgets: one running -> preempting
// compare-exchange decides the reason; the flag and the stop follow.
void condemn_slot(Slot& slot, const ManagedThreadReason reason) noexcept {
    u8 expected = static_cast<u8>(ManagedThreadState::running);
    if (slot.state.compare_exchange_strong(expected, static_cast<u8>(ManagedThreadState::preempting),
                                           std::memory_order_acq_rel)) {
        slot.reason.store(static_cast<u8>(reason), std::memory_order_relaxed);
        slot.condemned_ns.store(now_ns(), std::memory_order_relaxed);
    }
    slot.stop.request();
    if (slot.condemned.exchange(1, std::memory_order_seq_cst) == 0) managed_backend::signal_condemn_wake(slot);
}

void check_budgets(Slot& slot, const i64 now) noexcept {
    const ManagedThreadBudget& budget = slot.budget;
    const i64 deadline = budget.deadline.count_nanoseconds();
    if (deadline > 0 && now - slot.started_ns.load(std::memory_order_relaxed) > deadline) {
        condemn_slot(slot, ManagedThreadReason::deadline);
        return;
    }
    const i64 heartbeat = budget.heartbeat.count_nanoseconds();
    if (heartbeat > 0 && now - slot.heartbeat_ns.load(std::memory_order_relaxed) > heartbeat) {
        condemn_slot(slot, ManagedThreadReason::heartbeat_missed);
    }
}

// One preempt attempt, between the signalling stores (the Dekker pair with
// leave()).
void send_preempt(Slot& slot) noexcept {
    if (managed_backend::terminates_workers()) {
        if (slot.worker_terminate_sent.load(std::memory_order_relaxed) == 0) {
            // Announce, then read the depths (critical_enter's pair).
            slot.terminating.store(1, std::memory_order_seq_cst);
            if (slot.runtime_depth.load(std::memory_order_seq_cst) != 0 ||
                slot.plain_count.load(std::memory_order_seq_cst) != 0) {
                slot.terminating.store(0, std::memory_order_seq_cst);
                return;
            }
            if (managed_backend::terminate_worker(slot)) {
                slot.worker_terminate_sent.store(1, std::memory_order_relaxed);
            }
        }
        if (managed_backend::terminated(slot) && slot.reclaimed_done.load(std::memory_order_acquire) == 0) {
            reclaim_from_supervisor(slot);
        }
        return;
    }
    slot.signalling.store(1, std::memory_order_seq_cst);
    if (slot.root_entered.load(std::memory_order_seq_cst) == 0) {
        static_cast<void>(managed_backend::preempt(slot));
        slot.preempt_attempts.fetch_add(1, std::memory_order_relaxed);
    }
    slot.signalling.store(0, std::memory_order_seq_cst);
}

void look_at(Registry& known, Slot& slot, const i64 now, bool& busy) noexcept {
    if (slot.phase.load(std::memory_order_acquire) != static_cast<u32>(Phase::live)) return;
    const ManagedThreadState state = static_cast<ManagedThreadState>(slot.state.load(std::memory_order_acquire));
    if (state == ManagedThreadState::running) {
        check_budgets(slot, now);
        slot.cpu_ns.store(managed_backend::cpu_time(slot).count_nanoseconds(), std::memory_order_relaxed);
    }
    const ManagedThreadState looked = static_cast<ManagedThreadState>(slot.state.load(std::memory_order_acquire));
    if (looked == ManagedThreadState::preempting || looked == ManagedThreadState::unkillable_abandoned) {
        busy = true;
        if (slot.root_entered.load(std::memory_order_seq_cst) == 0) {
            const i64 since = now - slot.condemned_ns.load(std::memory_order_relaxed);
            if (looked == ManagedThreadState::preempting && since > known.kill_limit.count_nanoseconds()) {
                u8 expected = static_cast<u8>(ManagedThreadState::preempting);
                static_cast<void>(slot.state.compare_exchange_strong(
                    expected, static_cast<u8>(ManagedThreadState::unkillable_abandoned), std::memory_order_acq_rel));
            }
            // An unkillable run is retried at a slower pace: its call may
            // return at any time, and the next preempt then takes it.
            if (looked == ManagedThreadState::preempting || now >= slot.next_retry_ns) {
                send_preempt(slot);
                slot.next_retry_ns = now + unkillable_look.count_nanoseconds();
            }
        }
    }
    // A draining arena (a run that returned with blocks out): the
    // supervisor is its only taker now (the run's own releases after its
    // root go to the remote stack too); reclaimed once nothing is out.
    if (slot.reclaimed_done.load(std::memory_order_acquire) != 0 &&
        (slot.holders.load(std::memory_order_acquire) & arena_holds) != 0) {
        drain_remote(slot.arena);
        if (slot.arena.in_use.load(std::memory_order_acquire) == 0) {
            reclaim_arena(slot.arena);
            drop_holder(slot, arena_holds);
            return;
        }
    }
    // A reclaimed run whose thread is gone gives up the run's hold.
    if (slot.reclaimed_done.load(std::memory_order_acquire) != 0 &&
        (slot.holders.load(std::memory_order_acquire) & run_holds) != 0 && managed_backend::reap(slot)) {
        drop_holder(slot, run_holds);
    }
}

void supervise(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Registry& known = *static_cast<Registry*>(context);
    known.supervisor_running.store(1, std::memory_order_release);
    for (;;) {
        const i64 now = now_ns();
        bool busy = false;
        for (u32 index = 0; index < known.slot_count; ++index) look_at(known, slot_at(known, index), now, busy);
        known.supervisor_looks.fetch_add(1, std::memory_order_relaxed);
        managed_backend::sleep_for(busy ? busy_look : idle_look);
    }
}

OperationStatus refuse(const ErrorKind kind, const Operation operation, const ManagedThreadFailure code,
                       const TextView message) noexcept {
    const ErrorRecord record =
        ErrorRecord::make(kind, operation, ErrorDetail{.code = static_cast<u32>(code), .message = message});
    return OperationStatus::failure(record);
}

bool shape_admitted(const ManagedThreadConfiguration& configuration) noexcept {
    if (configuration.slot_count == 0 || configuration.slot_count > maximum_managed_thread_slots) return false;
    if (configuration.slot_bytes < minimum_managed_thread_slot_bytes) return false;
    if (configuration.slot_bytes > maximum_managed_thread_slot_bytes) return false;
    if (configuration.slot_bytes % (static_cast<u64>(1) << 20) != 0) return false;
    if (configuration.kill_limit <= Duration::nanoseconds(0)) return false;
    return true;
}

OperationStatus instantiate(const ManagedThreadConfiguration& configuration) noexcept {
    if (!shape_admitted(configuration)) {
        return refuse(ErrorKind::invalid_argument, instantiate_operation,
                      ManagedThreadFailure::configuration_out_of_range,
                      "a ManagedThread range needs 1 to 256 slots of 4 MiB to 64 GiB, whole MiB, and a kill limit");
    }
    state::ProcessState& process = state::current_process();
    u32 free_value = 0;
    if (!process.managed_instantiating.compare_exchange_strong(free_value, 1, std::memory_order_acq_rel)) {
        return refuse(ErrorKind::invalid_argument, instantiate_operation, ManagedThreadFailure::already_instantiated,
                      "the ManagedThread range is being or has been reserved");
    }
    const u64 total = registry_bytes + static_cast<u64>(configuration.slot_count) * configuration.slot_bytes;
    ForeignCode failure{};
    void* const reserved = managed_backend::reserve(total, static_cast<u64>(1) << 20, failure);
    if (reserved == nullptr) {
        process.managed_instantiating.store(0, std::memory_order_release);
        const ErrorRecord record = ErrorRecord::make(
            ErrorKind::limit_exceeded, instantiate_operation,
            ErrorDetail{.foreign = failure, .message = "the host refused the ManagedThread range"});
        return OperationStatus::failure(record);
    }
    if (!managed_backend::commit(reserved, registry_bytes) || !managed_backend::install_handlers(failure)) {
        managed_backend::decommit(reserved, registry_bytes);
        process.managed_instantiating.store(0, std::memory_order_release);
        const ErrorRecord record = ErrorRecord::make(
            ErrorKind::limit_exceeded, instantiate_operation,
            ErrorDetail{.foreign = failure, .message = "the host refused the ManagedThread registry or handlers"});
        return OperationStatus::failure(record);
    }
    Registry* const made = ::new (reserved) Registry();
    (*made).slot_count = configuration.slot_count;
    (*made).slot_bytes = configuration.slot_bytes;
    (*made).slots_base = reinterpret_cast<uptr>(reserved) + static_cast<uptr>(registry_bytes);
    (*made).kill_limit = configuration.kill_limit;
    // Every slot's control pages, for the process's life: the supervisor's
    // memory, so that a look never touches a page it could find gone.
    for (u32 index = 0; index < configuration.slot_count; ++index) {
        void* const control = reinterpret_cast<void*>(slot_base(*made, index));
        if (!managed_backend::commit(control, control_bytes)) {
            (*made).slot_count = index;
            break;
        }
        Slot* const slot = ::new (control) Slot();
        (*slot).index = index;
    }
    if ((*made).slot_count == 0) {
        process.managed_instantiating.store(0, std::memory_order_release);
        const ErrorRecord record = ErrorRecord::make(ErrorKind::out_of_memory, instantiate_operation,
                                                     ErrorDetail{.message = "no ManagedThread slot could be committed"});
        return OperationStatus::failure(record);
    }
    process.managed_registry.store(made, std::memory_order_release);
    remember_range(*made);
#if defined(STXLIB_OWN_MSVC_RUNTIME)
    stxlib_libc_set_arena_calls(&libc_arena_calls);
#endif
    OperationResult<Thread> supervisor = Thread::start(&supervise, made, static_cast<usize>(256) << 10);
    if (supervisor.failed()) {
        // The range stays (runs start, nothing preempts them); the refusal
        // says so, and every later start fails the same way.
        return supervisor.status();
    }
    // The supervisor runs for the process's life; the process's exit ends
    // it.
    static_cast<void>((*supervisor.value()).abandon());
    return OperationStatus::success();
}

// A free slot, taken (phase free -> starting) and its control and stack
// pages committed; null when every slot is taken.
// Every field a run writes, back to its start value. The slot is free
// (phase free), so the supervisor does not look past its phase.
void reset_slot(Slot& slot) noexcept {
    slot.holders.store(0, std::memory_order_relaxed);
    slot.state.store(static_cast<u8>(ManagedThreadState::idle), std::memory_order_relaxed);
    slot.reason.store(static_cast<u8>(ManagedThreadReason::none), std::memory_order_relaxed);
    slot.root_kind.store(static_cast<u8>(ManagedThreadState::killed), std::memory_order_relaxed);
    std::atomic<u32>* const flags[] = {&slot.condemned,      &slot.root_entered,    &slot.signalling,
                                       &slot.terminating,    &slot.reclaimed_done,  &slot.thread_gone,
                                       &slot.redirected,     &slot.worker_terminate_sent,
                                       &slot.runtime_depth,  &slot.plain_count,     &slot.pending,
                                       &slot.preempt_attempts, &slot.sample_count,  &slot.overrun_count,
                                       &slot.ledger_count,   &slot.ledger_untracked, &slot.ledger_closed_at_kill,
                                       &slot.robust_count,   &slot.locks_broken};
    for (std::atomic<u32>* const flag : flags) (*flag).store(0, std::memory_order_relaxed);
    slot.heap_scope_depth = 0;
    slot.call_depth = 0;
    slot.wake.store(-1, std::memory_order_relaxed);
    ::new (&slot.stop) StopSignal();
    slot.entry = nullptr;
    slot.context = nullptr;
    slot.reclaimed = nullptr;
    slot.budget = ManagedThreadBudget{};
    std::atomic<i64>* const times[] = {&slot.started_ns, &slot.heartbeat_ns, &slot.condemned_ns, &slot.finished_ns,
                                       &slot.cpu_ns, &slot.crash_code};
    for (std::atomic<i64>* const time : times) (*time).store(0, std::memory_order_relaxed);
    slot.next_retry_ns = 0;
    slot.preempt_pc.store(0, std::memory_order_relaxed);
    slot.preempt_sp.store(0, std::memory_order_relaxed);
    slot.crash_address.store(0, std::memory_order_relaxed);
    slot.crash_pc.store(0, std::memory_order_relaxed);
    for (std::atomic<uptr>& entry : slot.sample) entry.store(0, std::memory_order_relaxed);
    for (ManagedCallOverrun& overrun : slot.overruns) overrun = ManagedCallOverrun{};
    for (LedgerEntry& entry : slot.ledger) {
        entry.kind.store(0, std::memory_order_relaxed);
        entry.value.store(0, std::memory_order_relaxed);
        entry.extent.store(0, std::memory_order_relaxed);
    }
    for (void*& entry : slot.plain_held) entry = nullptr;
    for (RobustMutex*& entry : slot.robust_held) entry = nullptr;
    slot.stack_low = 0;
    slot.stack_high = 0;
    for (unsigned char& byte : slot.backend) byte = 0;
    Arena& arena = slot.arena;
    arena.committed.store(0, std::memory_order_relaxed);
    arena.bump = 0;
    arena.in_use.store(0, std::memory_order_relaxed);
    arena.peak.store(0, std::memory_order_relaxed);
    for (void*& list : arena.free_lists) list = nullptr;
    arena.runs = nullptr;
    arena.remote.store(nullptr, std::memory_order_relaxed);
    arena.late_dropped.store(0, std::memory_order_relaxed);
}

// A free slot, taken (its registry generation odd) with its stack pages
// committed; null when every slot is taken or the commit is refused.
Slot* take_slot(Registry& known) noexcept {
    for (u32 index = 0; index < known.slot_count; ++index) {
        std::atomic<u32>& generation = known.generations[index];
        u32 seen = generation.load(std::memory_order_acquire);
        if ((seen & 1U) != 0) continue;
        if (!generation.compare_exchange_strong(seen, seen + 1, std::memory_order_acq_rel)) continue;
        const uptr base = slot_base(known, index);
        if (!managed_backend::commit(reinterpret_cast<void*>(base + control_bytes), stack_bytes)) {
            generation.store(seen + 2, std::memory_order_release);
            return nullptr;
        }
        Slot& slot = slot_at(known, index);
        reset_slot(slot);
        slot.generation.store(seen + 1, std::memory_order_relaxed);
        slot.phase.store(static_cast<u32>(Phase::starting), std::memory_order_relaxed);
        slot.arena.base = base + static_cast<uptr>(arena_offset);
        slot.arena.bytes = known.slot_bytes - arena_offset;
        return &slot;
    }
    return nullptr;
}

} // namespace

} // namespace managed

// ---- the public interface ---------------------------------------------------

TextView managed_thread_state_name(const ManagedThreadState state) noexcept {
    switch (state) {
    case ManagedThreadState::idle:
        return "idle";
    case ManagedThreadState::running:
        return "running";
    case ManagedThreadState::preempting:
        return "preempting";
    case ManagedThreadState::killed:
        return "killed";
    case ManagedThreadState::crashed:
        return "crashed";
    case ManagedThreadState::unkillable_abandoned:
        return "unkillable_abandoned";
    case ManagedThreadState::ended:
        return "ended";
    }
    return "unknown";
}

TextView managed_thread_reason_name(const ManagedThreadReason reason) noexcept {
    switch (reason) {
    case ManagedThreadReason::none:
        return "none";
    case ManagedThreadReason::returned:
        return "returned";
    case ManagedThreadReason::condemned:
        return "condemned";
    case ManagedThreadReason::deadline:
        return "deadline";
    case ManagedThreadReason::heartbeat_missed:
        return "heartbeat_missed";
    case ManagedThreadReason::crash:
        return "crash";
    }
    return "unknown";
}

ManagedThreadConfiguration default_managed_thread_configuration() noexcept {
    ManagedThreadConfiguration result{};
    result.slot_count = STXLIB_MANAGED_THREAD_SLOTS;
    result.slot_bytes = static_cast<u64>(STXLIB_MANAGED_THREAD_SLOT_MIB) << 20;
    return result;
}

OperationStatus instantiate_managed_threads(const ManagedThreadConfiguration& configuration) noexcept {
    const OperationStatus result = managed::instantiate(configuration);
    return result;
}

ManagedThread::~ManagedThread() {
    if (slot_ == no_slot) return;
    condemn();
    managed::Registry* const known = managed::registry();
    managed::Slot& slot = managed::slot_at(*known, slot_);
    // Let go first (AGENTS.md, rule 1).
    slot_ = no_slot;
    managed::drop_holder(slot, managed::owner_holds);
}

ManagedThread& ManagedThread::operator=(ManagedThread&& other) noexcept {
    if (this == &other) return *this;
    // The run held before is condemned and let go when `released` ends.
    ManagedThread released(static_cast<ManagedThread&&>(*this));
    slot_ = other.slot_;
    generation_ = other.generation_;
    reclaimed_ = other.reclaimed_;
    other.slot_ = no_slot;
    return *this;
}

OperationStatus ManagedThread::start(const Entry entry, void* const context,
                                     const ManagedThreadBudget& budget) noexcept {
    if (entry == nullptr) {
        return managed::refuse(ErrorKind::invalid_argument, managed::start_operation, ManagedThreadFailure::no_entry,
                               "a ManagedThread needs an entry");
    }
    if (slot_ != no_slot) {
        return managed::refuse(ErrorKind::invalid_argument, managed::start_operation,
                               ManagedThreadFailure::already_started, "a ManagedThread runs once");
    }
    if (managed::registry() == nullptr) {
        const OperationStatus made = managed::instantiate(default_managed_thread_configuration());
        if (made.failed() && managed::registry() == nullptr) return made;
    }
    managed::Registry& known = *managed::registry();
    managed::Slot* const taken = managed::take_slot(known);
    if (taken == nullptr) {
        return managed::refuse(ErrorKind::limit_exceeded, managed::start_operation, ManagedThreadFailure::no_free_slot,
                               "every ManagedThread slot is in use");
    }
    managed::Slot& slot = *taken;
    slot.entry = entry;
    slot.context = context;
    slot.reclaimed = reclaimed_;
    slot.budget = budget;
    slot.holders.store(managed::owner_holds | managed::run_holds, std::memory_order_relaxed);
    slot.started_ns.store(managed::now_ns(), std::memory_order_relaxed);
    slot.heartbeat_ns.store(managed::now_ns(), std::memory_order_relaxed);
    slot.state.store(static_cast<u8>(ManagedThreadState::running), std::memory_order_relaxed);
    ForeignCode failure{};
    const bool wake = managed_backend::make_condemn_wake(slot);
    if (!wake || !managed_backend::start(slot, managed::run_stack_bytes, failure)) {
        if (wake) managed_backend::release_condemn_wake(slot);
        slot.holders.store(managed::owner_holds, std::memory_order_relaxed);
        managed::drop_holder(slot, managed::owner_holds);
        const ErrorRecord record =
            ErrorRecord::make(ErrorKind::limit_exceeded, managed::start_operation,
                              ErrorDetail{.foreign = failure, .message = "the host refused the ManagedThread's thread"});
        return OperationStatus::failure(record);
    }
    slot_ = slot.index;
    generation_ = slot.generation.load(std::memory_order_relaxed);
    // Live last: the supervisor looks at a slot only once it is whole.
    slot.phase.store(static_cast<u32>(managed::Phase::live), std::memory_order_release);
    return OperationStatus::success();
}

void ManagedThread::condemn() noexcept {
    if (slot_ == no_slot) return;
    managed::Slot& slot = managed::slot_at(*managed::registry(), slot_);
    managed::condemn_slot(slot, ManagedThreadReason::condemned);
}

void ManagedThread::request_stop() noexcept {
    if (slot_ == no_slot) return;
    managed::slot_at(*managed::registry(), slot_).stop.request();
}

ManagedThreadState ManagedThread::state() const noexcept {
    if (slot_ == no_slot) return ManagedThreadState::idle;
    const managed::Slot& slot = managed::slot_at(*managed::registry(), slot_);
    // A final state counts once the reclaim is whole.
    const ManagedThreadState seen = static_cast<ManagedThreadState>(slot.state.load(std::memory_order_acquire));
    if ((seen == ManagedThreadState::killed || seen == ManagedThreadState::crashed ||
         seen == ManagedThreadState::ended) &&
        slot.reclaimed_done.load(std::memory_order_acquire) == 0) {
        return ManagedThreadState::preempting;
    }
    return seen;
}

bool ManagedThread::reclaimed() const noexcept {
    const ManagedThreadState seen = state();
    const bool result = seen == ManagedThreadState::killed || seen == ManagedThreadState::crashed ||
                        seen == ManagedThreadState::ended;
    return result;
}

ManagedThreadDiagnostics ManagedThread::diagnostics() const noexcept {
    ManagedThreadDiagnostics result{};
    if (slot_ == no_slot) return result;
    const managed::Slot& slot = managed::slot_at(*managed::registry(), slot_);
    result.state = state();
    result.reason = static_cast<ManagedThreadReason>(slot.reason.load(std::memory_order_relaxed));
    result.started = IntervalTime::from_nanoseconds(slot.started_ns.load(std::memory_order_relaxed));
    result.last_heartbeat = IntervalTime::from_nanoseconds(slot.heartbeat_ns.load(std::memory_order_relaxed));
    result.condemned = IntervalTime::from_nanoseconds(slot.condemned_ns.load(std::memory_order_relaxed));
    result.finished = IntervalTime::from_nanoseconds(slot.finished_ns.load(std::memory_order_relaxed));
    result.cpu_time = Duration::nanoseconds(slot.cpu_ns.load(std::memory_order_relaxed));
    result.preempt_pc = slot.preempt_pc.load(std::memory_order_relaxed);
    result.preempt_sp = slot.preempt_sp.load(std::memory_order_relaxed);
    const u32 samples = slot.sample_count.load(std::memory_order_relaxed);
    result.stack_sample_count = samples < managed_stack_sample_capacity ? samples
                                                                        : static_cast<u32>(managed_stack_sample_capacity);
    for (u32 index = 0; index < result.stack_sample_count; ++index) {
        result.stack_sample[index] = slot.sample[index].load(std::memory_order_relaxed);
    }
    result.preempt_attempts = slot.preempt_attempts.load(std::memory_order_relaxed);
    result.arena_bytes_in_use = slot.arena.in_use.load(std::memory_order_relaxed);
    result.arena_bytes_peak = slot.arena.peak.load(std::memory_order_relaxed);
    result.arena_bytes_committed = slot.arena.committed.load(std::memory_order_relaxed);
    result.late_releases_dropped = slot.arena.late_dropped.load(std::memory_order_relaxed);
    result.handles_held = slot.ledger_count.load(std::memory_order_relaxed);
    result.handles_untracked = slot.ledger_untracked.load(std::memory_order_relaxed);
    result.handles_closed_at_kill = slot.ledger_closed_at_kill.load(std::memory_order_relaxed);
    result.locks_held = slot.robust_count.load(std::memory_order_relaxed);
    result.locks_broken = slot.locks_broken.load(std::memory_order_relaxed);
    result.crash_code = slot.crash_code.load(std::memory_order_relaxed);
    result.crash_address = slot.crash_address.load(std::memory_order_relaxed);
    result.crash_pc = slot.crash_pc.load(std::memory_order_relaxed);
    const u32 overruns = slot.overrun_count.load(std::memory_order_acquire);
    result.overrun_count = overruns;
    const u32 kept = overruns < managed_overrun_capacity ? overruns : static_cast<u32>(managed_overrun_capacity);
    for (u32 index = 0; index < kept; ++index) result.overruns[index] = slot.overruns[index];
    return result;
}

void ManagedThread::heartbeat() noexcept {
    managed::Slot* const slot = managed::current_slot();
    if (slot == nullptr) return;
    (*slot).heartbeat_ns.store(managed::now_ns(), std::memory_order_relaxed);
}

bool ManagedThread::on_managed_thread() noexcept { return managed::current_slot() != nullptr; }

ProcessHeapScope::ProcessHeapScope() noexcept {
    managed::Slot* const slot = managed::current_slot();
    if (slot == nullptr) return;
    (*slot).heap_scope_depth = (*slot).heap_scope_depth + 1;
    counted_ = true;
}

ProcessHeapScope::~ProcessHeapScope() {
    if (!counted_) return;
    managed::Slot* const slot = managed::current_slot();
    if (slot == nullptr) return;
    (*slot).heap_scope_depth = (*slot).heap_scope_depth - 1;
}

ManagedCallBudget::ManagedCallBudget(const Duration budget, const TextView label) noexcept
    : budget_(budget), label_(label) {
    managed::Slot* const slot = managed::current_slot();
    if (slot == nullptr) return;
    started_ = IntervalTime::now();
    if (budget_ <= Duration::nanoseconds(0)) budget_ = (*slot).budget.call;
    counted_ = budget_ > Duration::nanoseconds(0);
}

// Recorded on return: "given `budget`, took `took`". Only the run's thread
// writes its overruns; the count is published after the entry.
ManagedCallBudget::~ManagedCallBudget() {
    if (!counted_) return;
    managed::Slot* const slot = managed::current_slot();
    if (slot == nullptr) return;
    const Duration took = IntervalTime::now().since(started_);
    if (!(budget_ < took)) return;
    const u32 index = (*slot).overrun_count.load(std::memory_order_relaxed);
    if (index < managed_overrun_capacity) {
        (*slot).overruns[index] = ManagedCallOverrun{.budget = budget_, .took = took, .label = label_};
    }
    (*slot).overrun_count.store(index + 1, std::memory_order_release);
}

// ---- RobustMutex ---------------------------------------------------------------

// Drepper's three-state lock ("Futexes Are Tricky", mutex 2) over the
// atomic wait (hosted/atomic_wait_backend.hpp), so any thread, the root's
// included, may let it go.
RobustLock RobustMutex::lock() noexcept {
    u32 expected = 0;
    if (!__atomic_compare_exchange_n(&word_, &expected, 1U, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        if (expected != 2) expected = __atomic_exchange_n(&word_, 2U, __ATOMIC_ACQUIRE);
        while (expected != 0) {
            static_cast<void>(atomic_wait_backend::wait(&word_, 2U, false, Duration()));
            managed::yield_if_condemned();
            expected = __atomic_exchange_n(&word_, 2U, __ATOMIC_ACQUIRE);
        }
    }
    managed::Slot* const slot = managed::current_slot();
    if (slot != nullptr) {
        managed::note_robust_taken(*slot, *this);
        __atomic_store_n(&holder_slot_, (*slot).index + 1, __ATOMIC_RELAXED);
    }
    const LockIntegrity integrity =
        __atomic_load_n(&broken_, __ATOMIC_ACQUIRE) != 0 ? LockIntegrity::torn : LockIntegrity::whole;
    return RobustLock(*this, integrity);
}

bool RobustMutex::broken() const noexcept { return __atomic_load_n(&broken_, __ATOMIC_ACQUIRE) != 0; }

void RobustMutex::unlock() noexcept {
    managed::Slot* const slot = managed::current_slot();
    if (slot != nullptr) managed::note_robust_released(*slot, *this);
    __atomic_store_n(&holder_slot_, 0U, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&word_, 0U, __ATOMIC_RELEASE) == 2) atomic_wait_backend::wake_one(&word_);
}

RobustLock::~RobustLock() {
    if (mutex_ == nullptr) return;
    RobustMutex& held = *mutex_;
    mutex_ = nullptr;
    // A torn state stays broken for the next holder unless this one said it
    // is consistent again.
    if (consistent_) __atomic_store_n(&held.broken_, 0U, __ATOMIC_RELEASE);
    held.unlock();
}

} // namespace stxlib
