#pragma once

// One ManagedThread slot and the range's registry (include/stxlib/
// managed_thread.hpp; src/core/managed_thread.cpp), shared by core and the
// family modules (hosted/managed_thread_backend.hpp).
//
// The range: [registry: registry_bytes][slot 0][slot 1]..., each slot
// `slot_bytes` long:
//   [0, control_bytes)                    this Slot, committed and made at
//                                         the slot's first take, then kept
//   [control_bytes, + stack_bytes)        the signal stack (POSIX) or the
//                                         root's fresh stack (Windows)
//   [.., + guard_bytes)                   never committed
//   [arena_offset, slot_bytes)            the arena, committed on demand
// A kill decommits all of it once the operating-system thread is gone.
//
// Safe points only (owner ruling, 2026-12-21; managed_thread.hpp,
// "Preemption"): a run reaches its root only at a safe point, where it is
// provably outside any lock it could leave held: inside a SafeRegion
// (managed_runtime.hpp; an STXlib wait, or a system call issued through
// STXlib), at a cooperative stop check, at ManagedThread::heartbeat, or at
// a poll of content compiled with the ManagedThread profile
// (stxlib_managed_poll_slow, core/managed_poll.hpp), and then only with
// critical depth, plain locks, and the poll words' foreign depth and
// foreign locks all zero. The supervisor raises the poll words' condemn
// inside the signalling pair (send_preempt), so never after the thread
// ended. Anywhere else a condemned run is abandoned (abandoned_unsafe): the
// owner lets it go at once, and the run's own root reclaims the range when
// it next reaches a safe point or returns.
//
// Who writes what (the protocol proofs/genmc/stxlib_managed_thread.c
// checks):
//   - state, reason: compare-exchanged, so condemn and the run's own end
//     decide once (running -> preempting by the supervisor or condemn;
//     running or preempting -> the root's final state by the root);
//   - condemned: stored once by condemn or the supervisor (seq_cst), read
//     by the run at its safe points and by its handler;
//   - safe_depth, interruptible_depth: the run's open SafeRegions (all of
//     them, and those of a system call, where the POSIX handler may jump);
//     raised before the condemned read at a region's entry (seq_cst), so
//     the supervisor, which stores condemned and then reads safe_depth,
//     either finds the region open or the run finds the condemn;
//   - root_entered: stored once by the root (seq_cst) before its cleanup;
//     signalling: a count, raised and lowered (seq_cst) around each
//     preempt by the supervisor and around each write to the run's poll
//     words by a condemner; the root waits for it to read 0 before its
//     cleanup and again as its last act, so no preempt reaches the owner's
//     hook, and neither a preempt nor a write to the thread's record
//     reaches a thread that has ended (the Dekker pair);
//   - holders: one bit for the owner, one for the run, one for an arena
//     still draining, and freeing_holds, the claim: held by a taker of the
//     last steps (take_last_steps: the supervisor, a start that finds no
//     slot free, or an owner in await_end waiting for its run's thread),
//     and by the supervisor's read of a running run's CPU time
//     (sample_cpu_time); the last to clear its bit frees the slot;
//   - the arena, the ledger and the lock lists: the run's thread only, but
//     for arena_release's remote stack (any thread pushes) and the root;
//   - the arena's releasers and closing: a release counts itself in, then
//     reads closing; the reclaim stores closing, then waits for no
//     releasers before it decommits (seq_cst, the Dekker pair), so a
//     release never reads or writes a page the reclaim returned.

#include "core/managed_poll.hpp"
#include "stxlib/managed_thread.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/types.hpp"

#include <atomic>

namespace stxlib::managed {

inline constexpr u64 registry_bytes = static_cast<u64>(1) << 20;
inline constexpr u64 control_bytes = static_cast<u64>(256) << 10;
inline constexpr u64 stack_bytes = static_cast<u64>(128) << 10;
inline constexpr u64 guard_bytes = static_cast<u64>(64) << 10;
inline constexpr u64 arena_offset = control_bytes + stack_bytes + guard_bytes;
// The run's own stack (the operating system's, freed when the thread ends):
// default_thread_stack_bytes, 1 MiB on wasm32, where a stack is linear
// memory (threads.hpp gives the measurement), and 4 MiB elsewhere.
inline constexpr usize run_stack_bytes = ::stxlib::default_thread_stack_bytes;

inline constexpr usize ledger_capacity = 4096;
inline constexpr usize lock_capacity = 256;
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
// The claim (managed_thread.cpp): whoever takes a reclaimed run's last
// steps (take_last_steps), or reads a running run's CPU time
// (sample_cpu_time), sets it by one compare-exchange, so one holder at a
// time, and while it is set the slot is neither freed nor taken again and
// its thread is neither reaped nor read by anyone else.
inline constexpr u32 freeing_holds = 8;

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
    // Of those, the ones whose address lies where the arena wrapped: below
    // wrapped_end, addresses an earlier run cut are cut again (set by
    // place_arena from Registry::arena_wrap_mark; 0 when nothing wrapped).
    std::atomic<u64> late_in_wrap{0};
    uptr wrapped_end{0};
    // Releases in progress, and the reclaim's claim (managed_slot.hpp's
    // protocol): one owner decides when the pages go.
    std::atomic<u32> releasers{0};
    std::atomic<u32> closing{0};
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
    std::atomic<u32> reclaimed_done{0};
    // 1 once the run's thread is gone but for the last of its exit: stored
    // by mark_gone, from the family's exit mark (POSIX and the web: the last
    // destructor pass of the run's gone key, after every other key
    // destructor of the thread that finishes in an earlier pass) or, when
    // the thread has none, from the root's leave. POSIX's and the web's
    // reap joins the thread only once it is set, so a reaper other than the
    // owner never waits on content; their await_gone waits on it with the
    // host's atomic wait, so a plain word read with __atomic builtins, as
    // end_word.
    u32 thread_gone{0};
    // 1 when the family armed the thread's exit mark at its start (its
    // start routine), so leave leaves thread_gone to it. The run's thread
    // only.
    u32 gone_at_exit{0};
    // The exit mark's destructor passes so far (diagnostics: a thread whose
    // passes stopped short of the host's last never reached it, its content
    // blocking in an earlier key destructor).
    std::atomic<u32> exit_passes{0};
    // 1 once the run ended for good (its root's cleanup is done, or it
    // crashed and was abandoned): what ManagedThread::await_end waits on,
    // with the host's atomic wait (hosted/atomic_wait_backend.hpp), so a
    // plain word read with __atomic builtins, as RobustMutex's.
    u32 end_word{0};
    // Windows: a ResumeThread the supervisor could not complete; it retries
    // before anything else (the run is never left suspended silently).
    std::atomic<u32> suspended_stuck{0};
    std::atomic<u32> resume_failures{0};

    // Critical depth (the runtime's own: allocator, loader, heap), the
    // plain locks held and the open SafeRegions. The foreign depth and the
    // foreign locks (a library's own lock, such as Skia's SkMutex, through
    // ForeignLockScope, and the host locks the profile's pass counts) are
    // the thread's poll words (core/managed_poll.hpp), which the run
    // registers at its start (poll_words; null until then and after the
    // reset), so the supervisor can raise condemn in them.
    std::atomic<u32> runtime_depth{0};
    std::atomic<u32> plain_count{0};
    std::atomic<u32> safe_depth{0};
    std::atomic<u32> interruptible_depth{0};
    std::atomic<managed_poll::Words*> poll_words{nullptr};
    // Windows: the run's record itself (core/managed_poll.hpp), here in the
    // registry so it outlives the thread; poll_words names it there.
    managed_poll::Words words{};
    // ProcessHeapScope nesting (the run's thread only).
    u32 heap_scope_depth{0};
    // The condemn wake's host value (managed_runtime.hpp, condemn_wake), -1
    // while there is none.
    std::atomic<i64> wake{-1};
    // Signals of the wake in progress (a condemner counts itself in, then
    // reads wake; the release stores -1, then waits for zero before the
    // host value goes), so no signal reaches a closed or reused descriptor
    // or handle (a write to a reused pipe end whose reader closed raised
    // SIGPIPE). Never reset: a stale signaller's own decrement brings it
    // back to zero.
    std::atomic<u32> wake_signallers{0};

    StopSignal stop{};
    ManagedThread::Entry entry{nullptr};
    void* context{nullptr};
    ManagedThread::Reclaimed reclaimed{nullptr};
    // The owner's abandon notice (set_abandoned) and its word: 0 untold, 1 being
    // told (the supervisor), 2 closed (told, or the root's reclaim began).
    // A plain word with __atomic access, as end_word: the root's finish
    // sleeps on it (atomic_wait_backend) while a notice is being told, and
    // the supervisor's store of 2 wakes it.
    ManagedThread::Abandoned abandoned{nullptr};
    u32 abandoned_word{0};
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
    std::atomic<u32> ledger_refused{0};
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
    // Where each slot's next arena starts, as an offset into its arena
    // pages, kept across reuse (managed_arena.cpp, reclaim_arena): a run's
    // block addresses are not handed out again by the next runs until the
    // arena wraps, so a stale release cannot free a newer run's block.
    std::atomic<u64> arena_floor[maximum_managed_thread_slots]{};
    // The wrap (reclaim_arena): the floor goes back to 0 only when the next
    // run would get less room than the most any run of the slot cut
    // (arena_need), so the slot rotates across its whole reserved arena
    // before it cuts an address again. arena_wrap_mark is where the last
    // wrap left off (below it addresses are cut a second time; 0 once the
    // floor passed it), arena_wraps how often the slot wrapped.
    std::atomic<u64> arena_need[maximum_managed_thread_slots]{};
    std::atomic<u64> arena_wrap_mark[maximum_managed_thread_slots]{};
    std::atomic<u32> arena_wraps[maximum_managed_thread_slots]{};
    // Whether each slot was ever built (slot_built): 0 until its first take
    // commits its control pages and makes its Slot, then 1 (release) for
    // the process's life.
    std::atomic<u8> built[maximum_managed_thread_slots]{};
    // The supervisor's own count of looks, for the diagnostics of a test
    // that every content thread being stuck does not stop it.
    std::atomic<u64> supervisor_looks{0};
};

static_assert(sizeof(Registry) <= registry_bytes, "the registry fits its pages");

// Says the run's thread no longer needs the slot but for the last of its
// exit (Slot::thread_gone), and wakes an owner waiting for that; from the
// family's exit mark or from the root's leave (managed_thread.cpp).
void mark_gone(Slot& slot) noexcept;

// The published registry, or null before instantiation.
[[nodiscard]] Registry* registry() noexcept;
[[nodiscard]] Slot& slot_at(const Registry& registry, u32 index) noexcept;
// Whether slot `index` was ever built (Registry::built, acquire). Read
// first by everything that reads a slot it does not hold; a slot never
// built has no pages.
[[nodiscard]] bool slot_built(const Registry& registry, u32 index) noexcept;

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
// takes back the blocks other threads released; place_arena lays a taken
// slot's arena from its floor (Registry::arena_floor) with the slot's
// generation as its epoch; reclaim_arena claims the arena (closing), and
// once no release is in progress returns every page and moves the floor
// past the run's blocks: true when done, false (the supervisor's call,
// wait false) when a release is still in progress and the caller is to
// look again; arena_usable_size is a live block's usable bytes (the
// address is in the range).
void drain_remote(Arena& arena) noexcept;
void place_arena(Registry& registry, Slot& slot, u32 generation) noexcept;
[[nodiscard]] bool reclaim_arena(Registry& registry, Slot& slot, bool wait) noexcept;
[[nodiscard]] usize arena_usable_size(const void* address) noexcept;

// The root's work, shared by the family modules: the cleanup after a jump
// (killed or crashed), or after the entry returned.
void root(Slot& slot) noexcept;

// A slot whose root has run and nothing else holds it: every run is
// tombstoned to this anchor value after its reclaim, so a crash in the
// operating system's thread teardown (a foreign thread_local destructor)
// is recognised and parks the thread.
[[nodiscard]] void* tombstone() noexcept;

// The run's crash, recorded by the family's handler on the run's thread. A
// fault is no safe point (the faulting code may hold a host lock), so the
// run is abandoned: its STXlib locks are broken and let go on this thread,
// the state becomes crashed_abandoned, and the family then parks the thread
// for the process's life; nothing of its range is reclaimed. False (and
// nothing done) when the crash is inside STXlib's own runtime (critical
// depth) or the root: the process ends then.
[[nodiscard]] bool abandon_crash(Slot& slot, i64 code, uptr address, uptr pc, uptr sp) noexcept;
// The run's preempt, at the handler (POSIX) or the suspension (Windows):
// records the sample; true when the run may be taken to its root now (it is
// inside a system call's SafeRegion at a safe point; POSIX only jumps).
[[nodiscard]] bool take_preempt(Slot& slot, uptr pc, uptr sp, uptr frame) noexcept;

} // namespace stxlib::managed
