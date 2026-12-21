#pragma once

// One ManagedThread slot and the range's registry (include/stxlib/
// managed_thread.hpp; src/core/managed_thread.cpp), shared by core and the
// family modules (hosted/managed_thread_backend.hpp).
//
// The range: [registry: registry_bytes][slot 0][slot 1]..., each slot
// `slot_bytes` long:
//   [0, control_bytes)                    this Slot (committed at start)
//   [control_bytes, + stack_bytes)        the signal stack (POSIX) or the
//                                         root's fresh stack (Windows)
//   [.., + guard_bytes)                   never committed
//   [arena_offset, slot_bytes)            the arena, committed on demand
// A kill decommits all of it once the operating-system thread is gone.
//
// Who writes what (the protocol proofs/genmc/stxlib_managed_thread.c
// checks):
//   - state, reason: compare-exchanged, so condemn and the run's own end
//     decide once (running -> preempting by the supervisor or condemn;
//     running or preempting -> the root's final state by the root);
//   - condemned: stored once by condemn or the supervisor (seq_cst), read
//     by the run's handler and its critical_leave;
//   - root_entered: stored once by the root (seq_cst) before its cleanup;
//     signalling: stored by the supervisor around each preempt (seq_cst);
//     the root's last act waits for signalling to read 0, so a preempt
//     never reaches a thread that has ended (the Dekker pair);
//   - terminating (web): the supervisor's announcement before it
//     terminates a Worker; critical_enter parks when it reads it;
//   - holders: one bit for the owner, one for the run; the last to clear
//     its bit frees the slot;
//   - the arena, the ledger and the lock lists: the run's thread only, but
//     for arena_release's remote stack (any thread pushes) and the root.

#include "stxlib/managed_thread.hpp"
#include "stxlib/types.hpp"

#include <atomic>

namespace stxlib::managed {

inline constexpr u64 registry_bytes = static_cast<u64>(1) << 20;
inline constexpr u64 control_bytes = static_cast<u64>(256) << 10;
inline constexpr u64 stack_bytes = static_cast<u64>(128) << 10;
inline constexpr u64 guard_bytes = static_cast<u64>(64) << 10;
inline constexpr u64 arena_offset = control_bytes + stack_bytes + guard_bytes;
// The run's own stack (the operating system's, freed when the thread ends).
inline constexpr usize run_stack_bytes = static_cast<usize>(4) << 20;

inline constexpr usize ledger_capacity = 4096;
inline constexpr usize lock_capacity = 64;
inline constexpr usize arena_class_count = 13; // 32 B to 128 KiB chunks
inline constexpr u64 arena_large_granule = static_cast<u64>(64) << 10;
inline constexpr u64 arena_commit_step = static_cast<u64>(1) << 20;

// Holder bits (Slot::holders).
inline constexpr u32 owner_holds = 1;
inline constexpr u32 run_holds = 2;
// A run that returned with arena blocks still out (handed to another
// thread): the slot stays until they come back (managed_thread.hpp,
// "Memory").
inline constexpr u32 arena_holds = 4;

// Slot phases (Slot::phase): whether the slot is taken at all.
enum class Phase : u32 {
    free = 0,
    starting = 1,
    live = 2,
};

// Written by the run's thread (value and extent, then kind, released);
// taken by the closer or the root with one exchange of kind, so a handle is
// closed once.
struct LedgerEntry final {
    std::atomic<u64> value{0};
    std::atomic<u64> extent{0};
    std::atomic<u8> kind{0}; // LedgerKind; 0 never used; 0xff removed
};

// A large run on the arena's free list, stored in the run itself.
struct FreeRun final {
    FreeRun* next;
    u64 bytes;
};

struct Arena final {
    uptr base{0};
    u64 bytes{0};
    // Committed from base, and handed out from base (the bump).
    std::atomic<u64> committed{0};
    u64 bump{0};
    std::atomic<u64> in_use{0};
    std::atomic<u64> peak{0};
    // Raised at each reclaim: a block's header carries the epoch it was cut
    // in, so a late release into a reused arena is recognised and dropped.
    std::atomic<u32> epoch{1};
    void* free_lists[arena_class_count]{};
    FreeRun* runs{nullptr};
    // Releases from other threads, pushed lock-free and taken by the run.
    std::atomic<void*> remote{nullptr};
    std::atomic<u64> late_dropped{0};
};

struct Slot final {
    u32 index{0};
    std::atomic<u32> generation{0};
    std::atomic<u32> phase{static_cast<u32>(Phase::free)};
    std::atomic<u32> holders{0};
    std::atomic<u8> state{static_cast<u8>(ManagedThreadState::idle)};
    std::atomic<u8> reason{static_cast<u8>(ManagedThreadReason::none)};
    // The root's cause when it was jumped to: killed or crashed.
    std::atomic<u8> root_kind{static_cast<u8>(ManagedThreadState::killed)};

    std::atomic<u32> condemned{0};
    std::atomic<u32> root_entered{0};
    std::atomic<u32> signalling{0};
    std::atomic<u32> terminating{0};
    std::atomic<u32> reclaimed_done{0};
    std::atomic<u32> thread_gone{0};
    std::atomic<u32> redirected{0};
    std::atomic<u32> worker_terminate_sent{0};

    // Critical depth (the runtime's own: allocator, loader, heap), the
    // plain locks held, and a preempt waiting for both to reach zero.
    std::atomic<u32> runtime_depth{0};
    std::atomic<u32> plain_count{0};
    std::atomic<u32> pending{0};
    // ProcessHeapScope nesting (the run's thread only).
    u32 heap_scope_depth{0};
    // The condemn wake's host value (managed_runtime.hpp, condemn_wake), -1
    // while there is none.
    std::atomic<i64> wake{-1};

    StopSignal stop{};
    ManagedThread::Entry entry{nullptr};
    void* context{nullptr};
    ManagedThread::Reclaimed reclaimed{nullptr};
    ManagedThreadBudget budget{};

    std::atomic<i64> started_ns{0};
    std::atomic<i64> heartbeat_ns{0};
    std::atomic<i64> condemned_ns{0};
    std::atomic<i64> finished_ns{0};
    std::atomic<i64> cpu_ns{0};
    std::atomic<u32> preempt_attempts{0};
    // When the supervisor next retries an unkillable run (its own field).
    i64 next_retry_ns{0};

    // Written by the handler or the supervisor at a preempt, or the crash
    // handler, before the root runs; read by diagnostics() field by field.
    std::atomic<uptr> preempt_pc{0};
    std::atomic<uptr> preempt_sp{0};
    std::atomic<u32> sample_count{0};
    std::atomic<uptr> sample[managed_stack_sample_capacity]{};
    std::atomic<i64> crash_code{0};
    std::atomic<uptr> crash_address{0};
    std::atomic<uptr> crash_pc{0};

    std::atomic<u32> overrun_count{0};
    ManagedCallOverrun overruns[managed_overrun_capacity]{};
    // Open ManagedCallBudget scopes (the run's thread only).
    u32 call_depth{0};

    Arena arena{};

    // The ledger: an open-addressed table keyed by (kind, value).
    LedgerEntry ledger[ledger_capacity]{};
    std::atomic<u32> ledger_count{0};
    std::atomic<u32> ledger_untracked{0};
    std::atomic<u32> ledger_closed_at_kill{0};

    void* plain_held[lock_capacity]{};
    RobustMutex* robust_held[lock_capacity]{};
    std::atomic<u32> robust_count{0};
    std::atomic<u32> locks_broken{0};

    // The run's operating-system thread stack, [stack_low, stack_high),
    // recorded at start for the stack sample.
    uptr stack_low{0};
    uptr stack_high{0};

    // The family's words: the host thread, the root's jump buffer, the
    // condemn wake (managed_thread_backend.hpp).
    alignas(16) unsigned char backend[2048]{};
};

static_assert(sizeof(Slot) <= control_bytes, "a Slot fits its control pages");

struct Registry final {
    u32 slot_count{0};
    u64 slot_bytes{0};
    uptr slots_base{0};
    Duration kill_limit{};
    std::atomic<u32> supervisor_running{0};
    // Each slot's generation, kept across its reuse (a Slot is made afresh
    // at each start).
    std::atomic<u32> generations[maximum_managed_thread_slots]{};
    // The supervisor's own count of looks, for the diagnostics of a test
    // that every content thread being stuck does not stop it.
    std::atomic<u64> supervisor_looks{0};
};

static_assert(sizeof(Registry) <= registry_bytes, "the registry fits its pages");

// The published registry, or null before instantiation.
[[nodiscard]] Registry* registry() noexcept;
[[nodiscard]] Slot& slot_at(const Registry& registry, u32 index) noexcept;

// The range's map (src/core/managed_arena.cpp, the ManagedThread's cast
// zone). remember_range memoises the range's bounds for in_range;
// slot_address is the address `offset` bytes into slot `index`, for the
// host's commit and decommit and the Slot's placement; read_stack_word
// reads one saved word of a run's stack, which the caller checked lies
// inside it, aligned.
void remember_range(const Registry& registry) noexcept;
// Slot `index`'s first address, as an integer (for the arena's bounds).
[[nodiscard]] uptr slot_base(const Registry& registry, u32 index) noexcept;
[[nodiscard]] void* slot_address(const Registry& registry, u32 index, u64 offset) noexcept;
[[nodiscard]] uptr read_stack_word(uptr address) noexcept;
// The arena's own work for the root and the supervisor: drain_remote
// takes back the blocks other threads released; reclaim_arena returns
// every page and raises the epoch; arena_usable_size is a live block's
// usable bytes (the address is in the range).
void drain_remote(Arena& arena) noexcept;
void reclaim_arena(Arena& arena) noexcept;
[[nodiscard]] usize arena_usable_size(const void* address) noexcept;

// The root's work, shared by the family modules: the cleanup after a jump
// (killed or crashed), or after the entry returned.
void root(Slot& slot) noexcept;
// The web's: the same cleanup, run by the supervisor once the Worker is
// terminated.
void reclaim_from_supervisor(Slot& slot) noexcept;

// A slot whose root has run and nothing else holds it: every run is
// tombstoned to this anchor value after its reclaim, so a crash in the
// operating system's thread teardown (a foreign thread_local destructor)
// is recognised and parks the thread.
[[nodiscard]] void* tombstone() noexcept;

// The run's crash, recorded by the family's handler; true when the root may
// take it (runtime depth zero, root not entered).
[[nodiscard]] bool take_crash(Slot& slot, i64 code, uptr address, uptr pc, uptr sp) noexcept;
// The run's preempt, at the handler (POSIX) or the suspension (Windows):
// records the sample; true when the root may take it now.
[[nodiscard]] bool take_preempt(Slot& slot, uptr pc, uptr sp, uptr frame) noexcept;

} // namespace stxlib::managed
