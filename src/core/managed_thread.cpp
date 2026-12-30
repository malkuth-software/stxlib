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

#include "core/fault_plan.hpp"
#include "core/managed_runtime.hpp"
#include "core/managed_slot.hpp"
#include "hosted/managed_thread_backend.hpp"
#include "hosted/atomic_wait_backend.hpp"
#include "state/state.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/fail_fast.hpp"
#include "stxlib/memory.hpp"

#include <atomic>
#include <new>
#include <type_traits>

// The build's range shape (CMakeLists.txt writes it from
// STXLIB_MANAGED_THREAD_SLOTS and STXLIB_MANAGED_THREAD_SLOT_MIB).
#include "managed_thread_shape.hpp"

#if defined(STXLIB_OWN_MSVC_RUNTIME)
// STXlib's own C library (src/hosted/windows/libc/heap/minmallocpp.cpp).
extern "C" void stxlib_libc_set_arena_calls(const void* calls) noexcept;
#endif

namespace stxlib {

namespace managed {

namespace {

constexpr Operation start_operation = "stxlib.managed_thread.start";
constexpr Operation instantiate_operation = "stxlib.managed_thread.instantiate";
constexpr Operation lock_operation = "stxlib.managed_thread.lock";

i64 now_ns() noexcept {
    const i64 result = IntervalTime::now().count_nanoseconds();
    return result;
}



} // namespace

Registry* registry() noexcept {
    void* const published = state::current_process().managed_registry.load(std::memory_order_acquire);
    Registry* const result = static_cast<Registry*>(published);
    return result;
}

// The tombstone a reclaimed run's anchor points at: the process's one
// (ProcessState::managed_tombstone), outside the range.
void* tombstone() noexcept {
    void* const result = static_cast<void*>(&state::current_process().managed_tombstone);
    return result;
}

// A slot is in the range and the tombstone is not, so telling them apart
// needs no call into stxlib_state on the allocation path.
Slot* current_slot() noexcept {
    void* const held = state::current_flags().managed;
    if (held == nullptr || !in_range(held)) return nullptr;
    Slot* const result = static_cast<Slot*>(held);
    return result;
}

// ---- critical sections ----------------------------------------------------

namespace {

// Whether no foreign frame or lock is open on the run's thread: its poll
// words' foreign depth (calls into code the profile did not instrument)
// and foreign locks (ForeignLockScope, and the host locks the pass counts)
// are both zero. A SafeRegion reached with a foreign depth was entered by
// foreign code calling STXlib, so it is no safe point; STXlib's own calls
// from instrumented content are never bracketed (the pass knows STXlib),
// so a wait or system call content makes through STXlib is ours, at depth
// zero. Read on the run's thread, or on Windows while it is suspended.
bool foreign_clear(const Slot& slot) noexcept {
    const managed_poll::Words* const words = slot.poll_words.load(std::memory_order_acquire);
    if (words == nullptr) return true;
    const bool result = (*words).foreign_depth.load(std::memory_order_relaxed) == 0 &&
                        (*words).foreign_locks.load(std::memory_order_relaxed) == 0;
    return result;
}

// Whether the run may be taken to its root here (managed_slot.hpp, "Safe
// points only"): condemned, its root not entered, and no critical depth,
// plain lock, foreign frame or foreign lock open.
bool may_take(const Slot& slot) noexcept {
    if (slot.condemned.load(std::memory_order_seq_cst) == 0) return false;
    if (slot.root_entered.load(std::memory_order_seq_cst) != 0) return false;
    if (slot.runtime_depth.load(std::memory_order_relaxed) != 0) return false;
    if (slot.plain_count.load(std::memory_order_relaxed) != 0) return false;
    if (!foreign_clear(slot)) return false;
    return true;
}

} // namespace

void take_at_safe_point(Slot& slot) noexcept {
    if (!may_take(slot)) return;
    slot.root_kind.store(static_cast<u8>(ManagedThreadState::killed), std::memory_order_relaxed);
    managed_backend::enter_root(slot);
}

namespace {

// A depth (critical, plain, foreign) fell to zero: inside a SafeRegion that
// is a safe point (the region's own code holds nothing then); elsewhere it
// is not, and the run goes on.
void take_pending(Slot& slot) noexcept {
    if (slot.safe_depth.load(std::memory_order_relaxed) == 0) return;
    take_at_safe_point(slot);
}

} // namespace

void critical_enter(Slot& slot) noexcept { slot.runtime_depth.fetch_add(1, std::memory_order_seq_cst); }

void critical_leave(Slot& slot) noexcept {
    const u32 previous = slot.runtime_depth.fetch_sub(1, std::memory_order_seq_cst);
    if (previous == 1) take_pending(slot);
}

// The count follows the acquisition (a run waiting for a Mutex is at no
// safe point, so nothing takes it there).
namespace {

// A lock past the slot's record could not be broken at the run's kill, so
// it is never taken unrecorded: the process ends with the reason.
[[noreturn]] void lock_record_full() noexcept {
    const ErrorRecord record =
        ErrorRecord::make(ErrorKind::limit_exceeded, lock_operation,
                          ErrorDetail{.message = "a ManagedThread run holds more locks at once than its slot records"});
    fail_fast(record);
}

} // namespace

void plain_lock_entering() noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr) return;
    if ((*slot).plain_count.load(std::memory_order_relaxed) >= lock_capacity) lock_record_full();
}

bool plain_lock_try_entering() noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr) return true;
    const bool result = (*slot).plain_count.load(std::memory_order_relaxed) < lock_capacity;
    return result;
}

void plain_lock_taken(void* const mutex) noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr) return;
    const u32 held = (*slot).plain_count.fetch_add(1, std::memory_order_seq_cst);
    if (held >= lock_capacity) lock_record_full();
    (*slot).plain_held[held] = mutex;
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

#if defined(STXLIB_OWN_MSVC_RUNTIME)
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
    const usize result = arena_usable_size(address);
    return result;
}

} // namespace

const LibcArenaCalls libc_arena_calls{
    .allocate = &libc_allocate,
    .release = &libc_release,
    .usable_size = &libc_usable_size,
};
#endif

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

bool ledger_opened(const LedgerKind kind, const u64 value, const u64 extent) noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr || (*slot).heap_scope_depth != 0) return true;
    if ((*slot).root_entered.load(std::memory_order_relaxed) != 0) return true;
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
        return true;
    }
    // Refused (the caller closes the handle); counted for the diagnostics.
    (*slot).ledger_refused.fetch_add(1, std::memory_order_relaxed);
    return false;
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
        if (!slot_built(*known, index)) continue;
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

bool takeable_holding_one(const Slot& slot) noexcept {
    const bool result = slot.condemned.load(std::memory_order_seq_cst) != 0 &&
                        slot.root_entered.load(std::memory_order_seq_cst) == 0 &&
                        slot.runtime_depth.load(std::memory_order_relaxed) == 0 &&
                        foreign_clear(slot) && slot.plain_count.load(std::memory_order_relaxed) == 1;
    return result;
}

// A blocking call's return through STXlib: a safe point by the ruling.
void yield_if_condemned() noexcept {
    Slot* const slot = current_slot();
    if (slot == nullptr) return;
    take_at_safe_point(*slot);
}

// ---- safe regions --------------------------------------------------------------

// The depth is raised before the condemn is read (managed_slot.hpp): the
// supervisor, which stores condemned and then reads safe_depth, either
// finds the region open (and does not abandon the run) or the run finds
// the condemn here and takes its root.
SafeRegion::SafeRegion(const Kind kind) noexcept : slot_(current_slot()), kind_(kind) {
    if (slot_ == nullptr) return;
    (*slot_).safe_depth.fetch_add(1, std::memory_order_seq_cst);
    if (kind_ == Kind::system_call) (*slot_).interruptible_depth.fetch_add(1, std::memory_order_seq_cst);
    take_at_safe_point(*slot_);
}

// The late return lands in the root: a run condemned while inside takes it
// here, before the region closes.
SafeRegion::~SafeRegion() {
    if (slot_ == nullptr) return;
    take_at_safe_point(*slot_);
    if (kind_ == Kind::system_call) (*slot_).interruptible_depth.fetch_sub(1, std::memory_order_seq_cst);
    (*slot_).safe_depth.fetch_sub(1, std::memory_order_seq_cst);
}

namespace {

// The calling thread's poll words (core/managed_poll.hpp): the shared
// thread_local on ELF and Mach-O; on Windows the record this module's
// pointer names, resolved once per thread.
managed_poll::Words& thread_poll_words() noexcept {
#if defined(_WIN32)
    managed_poll::Words* at = stxlib_managed_poll_words_at;
    if (at == nullptr) at = stxlib_managed_poll_resolve();
    return *at;
#else
    return stxlib_managed_poll_words;
#endif
}

// The record a run's polls use, set up on the run's thread at its start:
// on Windows the slot's own (this module's pointer names it at once).
managed_poll::Words& run_poll_words(Slot& slot) noexcept {
#if defined(_WIN32)
    stxlib_managed_poll_words_at = &slot.words;
    return slot.words;
#else
    static_cast<void>(slot);
    return stxlib_managed_poll_words;
#endif
}

} // namespace

// Counted in the thread's poll words (foreign_locks), with the host locks
// the profile's pass counts there; only the thread writes them.
void foreign_lock_entered() noexcept {
    static_cast<void>(thread_poll_words().foreign_locks.fetch_add(1, std::memory_order_relaxed));
}

void foreign_lock_left() noexcept {
    const u32 previous = thread_poll_words().foreign_locks.fetch_sub(1, std::memory_order_relaxed);
    if (previous != 1) return;
    Slot* const slot = current_slot();
    if (slot != nullptr) take_pending(*slot);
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
    if (held >= lock_capacity) lock_record_full();
    slot.robust_held[held] = &mutex;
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

// The root's part (managed_thread.hpp, "Locks"), and an abandoned crash's,
// always on the run's own thread: every RobustMutex the run held is broken
// and let go; every Mutex it held (only a crash leaves one: a run is never
// taken with one held) is marked broken and let go.
void break_locks(Slot& slot) noexcept {
    const bool on_run_thread = true;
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
// holders): its pages go back and its generation moves on. True when this
// call freed the slot.
bool drop_holder(Slot& slot, const u32 bit) noexcept {
    const u32 previous = slot.holders.fetch_and(~bit, std::memory_order_acq_rel);
    // Only the holder that cleared the bit goes on: a second drop of the
    // same bit never clears a slot twice.
    if ((previous & bit) == 0) return false;
    if ((previous & ~bit) != 0) return false;
    Registry* const known = registry();
    const u32 index = slot.index;
    // The control pages stay committed for the process's life (the
    // supervisor reads every slot's atomics at every look); the stacks go,
    // and the arena went at the reclaim.
    slot.phase.store(static_cast<u32>(Phase::free), std::memory_order_release);
    managed_backend::decommit(slot_address(*known, index, control_bytes), stack_bytes);
    (*known).generations[index].fetch_add(1, std::memory_order_acq_rel);
    return true;
}

// Our own steps on a slot: the start's take and placing, the owner's
// release, and the owner's take of the last steps in await_end. On a
// ManagedThread they are critical (its runtime_depth), so a crash inside
// them ends the process (abandon_crash refuses it) instead of parking the
// run with a slot half taken or half freed, and no condemn takes the run
// there.
class OwnSteps final {
public:
    OwnSteps() noexcept : run_(current_slot()) {
        if (run_ != nullptr) critical_enter(*run_);
    }
    ~OwnSteps() {
        if (run_ != nullptr) critical_leave(*run_);
    }
    OwnSteps(const OwnSteps&) = delete;
    OwnSteps& operator=(const OwnSteps&) = delete;
    OwnSteps(OwnSteps&&) = delete;
    OwnSteps& operator=(OwnSteps&&) = delete;

private:
    Slot* run_;
};

// How a taker of a slot's last steps meets the run's thread
// (take_last_steps).
enum class GoneWait : u8 {
    // Never waits: the supervisor's look and a start (take_slot).
    none = 0,
    // At most one slice: an owner on a ManagedThread (await_run_gone).
    slice = 1,
    // Until the thread is gone: an owner on any other thread.
    whole = 2,
};

struct LastSteps final {
    // This call held freeing_holds (else another taker did, or nothing was
    // left to take).
    bool claimed;
    // This call freed the slot.
    bool freed;
};

// The last steps of a slot whose run is reclaimed: its thread's end, then
// the arena's last blocks once they are back. Whoever takes them holds
// freeing_holds while it works (managed_slot.hpp), so the slot is neither
// freed nor taken again under it and no step runs twice at once: the
// supervisor at each look, a start that finds no slot free (take_slot),
// and an owner awaiting its run's thread (await_run_gone). A taker that
// finds the bit held leaves the slot to its holder. Only the holder reaps,
// so the Windows handle an owner waits on under the hold is never closed
// under its wait, and a POSIX thread is joined once.
LastSteps take_last_steps(Registry& known, Slot& slot, const GoneWait wait, const Duration slice) noexcept {
    LastSteps result{false, false};
    u32 holders = slot.holders.load(std::memory_order_acquire);
    do {
        if ((holders & freeing_holds) != 0 || (holders & (run_holds | arena_holds)) == 0) return result;
    } while (!slot.holders.compare_exchange_weak(holders, holders | freeing_holds, std::memory_order_acq_rel,
                                                 std::memory_order_acquire));
    result.claimed = true;
    // Held, the slot's run is fixed: it is this run's only if it is live
    // and its root is done (a start still placing a run is not).
    const bool finished = slot.phase.load(std::memory_order_acquire) == static_cast<u32>(Phase::live) &&
                          slot.reclaimed_done.load(std::memory_order_acquire) != 0;
    // A reclaimed run whose thread is gone gives up the run's hold; an
    // owner waits for the thread first (at most a slice when sliced).
    if (finished && (holders & run_holds) != 0) {
        if (wait != GoneWait::none) {
            static_cast<void>(managed_backend::await_gone(slot, wait == GoneWait::slice, slice));
        }
        if (managed_backend::reap(slot)) static_cast<void>(drop_holder(slot, run_holds));
    }
    // Then the arena, so the releases the thread made as it ended (its
    // thread_local destructors') are in. A run that returned with blocks
    // out: the run's own releases after its root go to the remote stack
    // too, so the holder is the only taker; reclaimed once nothing is out.
    // The supervisor and a start leave a release still in progress to the
    // next taker; an owner waits for it (it is short: a release counts
    // itself in only for its own steps).
    if (finished && (holders & arena_holds) != 0) {
        drain_remote(slot.arena);
        if (slot.arena.in_use.load(std::memory_order_acquire) == 0 &&
            reclaim_arena(known, slot, wait != GoneWait::none)) {
            static_cast<void>(drop_holder(slot, arena_holds));
        }
    }
    result.freed = drop_holder(slot, freeing_holds);
    return result;
}

// The supervisor's and a start's take of the last steps; never waits.
// True when this call freed the slot.
bool free_finished(Registry& known, Slot& slot) noexcept {
    const LastSteps steps = take_last_steps(known, slot, GoneWait::none, Duration());
    return steps.freed;
}

// One step of an owner's wait for its run's thread: the last steps under
// the hold, as our own steps (OwnSteps: on a ManagedThread a crash there
// ends the process rather than parking it with the hold set, and the
// condemn it may meet at their end comes after the hold is dropped), or,
// when another taker holds it (the supervisor's look or a start's, each
// short), a short sleep before the next.
void gone_step(Registry& known, Slot& slot, const GoneWait wait, const Duration slice) noexcept {
    bool claimed = false;
    {
        const OwnSteps steps{};
        claimed = take_last_steps(known, slot, wait, slice).claimed;
    }
    if (!claimed) managed_backend::sleep_for(Duration::microseconds(50));
}

// The run's CPU time, read under the slot's freeing hold while the run's
// hold is set, so no taker reaps the thread (closing the Windows handle,
// joining the POSIX thread) under the read; none when another taker holds
// it, or the run's thread no longer holds the slot (the last read stays).
void sample_cpu_time(Slot& slot) noexcept {
    u32 holders = slot.holders.load(std::memory_order_acquire);
    do {
        if ((holders & freeing_holds) != 0 || (holders & run_holds) == 0) return;
    } while (!slot.holders.compare_exchange_weak(holders, holders | freeing_holds, std::memory_order_acq_rel,
                                                 std::memory_order_acquire));
    slot.cpu_ns.store(managed_backend::cpu_time(slot).count_nanoseconds(), std::memory_order_relaxed);
    // The run's hold is still set (only a claim's holder drops it), so this
    // never frees the slot.
    static_cast<void>(drop_holder(slot, freeing_holds));
}

// ManagedThread::await_end's second half, once the run's root is done:
// returns when the run's thread no longer holds the slot (run_holds is
// clear, dropped by this wait or by any other taker of the last steps) and
// no other taker is still in its steps, so the thread's step and the
// arena's after it are done: the owner's let-go frees the slot itself. A
// block still out once the thread is gone (handed to another thread, or
// leaked) keeps arena_holds: the wait does not wait for it, and the slot
// counts until it comes back (the supervisor takes it then). On a
// ManagedThread (sliced) each slice is a SafeRegion that takes the hold and
// drops it inside, so the region's entry and exit, the safe points a
// condemn of the waiter is taken at, never find it held.
void await_run_gone(Registry& known, Slot& slot, const bool sliced, const Duration slice) noexcept {
    for (;;) {
        const u32 holders = slot.holders.load(std::memory_order_acquire);
        if ((holders & (run_holds | freeing_holds)) == 0) return;
        if (sliced) {
            const SafeRegion region(SafeRegion::Kind::wait);
            gone_step(known, slot, GoneWait::slice, slice);
        } else {
            gone_step(known, slot, GoneWait::whole, slice);
        }
    }
}

// The run has ended for good: an owner in ManagedThread::await_end is
// woken. The slot is not reused under it (its owner holds it), and the
// control pages stay committed for the process's life.
void tell_end(Slot& slot) noexcept {
    __atomic_store_n(&slot.end_word, 1U, __ATOMIC_RELEASE);
    atomic_wait_backend::wake_all(&slot.end_word);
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

// Closes the condemn wake once no signal of it is in progress (signal_wake:
// the release stores -1 first, so a later signaller skips it).
void release_wake(Slot& slot) noexcept {
    if (slot.wake.exchange(-1, std::memory_order_seq_cst) < 0) return;
    while (slot.wake_signallers.load(std::memory_order_seq_cst) != 0) {
        managed_backend::sleep_for(Duration::microseconds(50));
    }
    managed_backend::release_condemn_wake(slot);
}

// Waits until no preempt is being sent and no poll word written. Once
// root_entered is stored none starts again (send_preempt reads it inside
// the signalling count: the Dekker pair).
void await_signals(Slot& slot) noexcept {
    while (slot.signalling.load(std::memory_order_seq_cst) != 0) {
        managed_backend::sleep_for(Duration::microseconds(50));
    }
}

// The cleanup, after the jump or the entry's return, always on the run's
// own thread: the owner's hook runs here, never on the supervisor.
void finish(Slot& slot, const ManagedThreadState cause) noexcept {
    if (slot.root_entered.exchange(1, std::memory_order_seq_cst) != 0) {
        // A second entry (a crash inside the cleanup): the slot is being
        // reclaimed already; this thread stops here.
        for (;;) managed_backend::sleep_for(Duration::milliseconds(1000));
    }
    // A preempt under way ends first: on Windows it may cancel the thread's
    // system call, which from here on would be the owner's hook's.
    await_signals(slot);
    // From here every allocation is the process heap's.
    slot.heap_scope_depth = 1;
    // The final state is decided first (a condemn racing the entry's return
    // decides it once, settle's compare-exchange), for the owner's hook; the
    // owner sees it only once everything is released (state(), reclaimed()).
    const ManagedThreadState final_state = settle(slot, cause);
    // The locks go first, so the owner's hook can take what the run held
    // (it finds it torn) instead of waiting on itself.
    break_locks(slot);
    // The abandon notice is closed before the owner's hook: one the
    // supervisor is telling now ends first, and none starts after. While it
    // is being told the root sleeps on the word until the supervisor's store
    // of 2 wakes it (tell_abandoned); the loop only takes a spurious wake.
    // No safe region: the root is past every jump (root_entered).
    u32 untold = 0U;
    if (!__atomic_compare_exchange_n(&slot.abandoned_word, &untold, 2U, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&slot.abandoned_word, __ATOMIC_ACQUIRE) == 1U) {
            static_cast<void>(atomic_wait_backend::wait(&slot.abandoned_word, 1U, false, Duration()));
        }
    }
    if (slot.reclaimed != nullptr) slot.reclaimed(slot.context, final_state);
    close_ledger(slot);
    // A run that returned keeps the blocks it handed out alive: its arena
    // drains (free_finished takes their releases) and is
    // reclaimed when the last comes back. A kill or a crash reclaims it now.
    if (final_state == ManagedThreadState::ended && slot.arena.in_use.load(std::memory_order_acquire) != 0) {
        slot.holders.fetch_or(arena_holds, std::memory_order_acq_rel);
    } else {
        static_cast<void>(reclaim_arena(*registry(), slot, true));
    }
    slot.finished_ns.store(now_ns(), std::memory_order_relaxed);
    release_wake(slot);
    slot.reclaimed_done.store(1, std::memory_order_seq_cst);
    tell_end(slot);
    state::current_flags().managed = tombstone();
}

// The run's last act on its slot: wait until no preempt is being sent (the
// Dekker pair with the supervisor's signalling). The thread is marked gone
// later, by the family's exit mark (POSIX and the web: its gone key's last
// destructor pass); a thread without one is marked here. Either way the
// reap that follows waits for the host's own report of the thread's end
// (the handle, the join), so the thread's thread_local destructors are
// behind it whatever their order.
void leave(Slot& slot) noexcept {
    await_signals(slot);
    managed_backend::leaving(slot);
    if (slot.gone_at_exit == 0) mark_gone(slot);
}

} // namespace

// The wake names only the word: the control pages stay committed for the
// process's life, so a wake that comes after the slot was freed and taken
// again is a spurious one. Calls nothing that blocks or allocates (the
// exit mark runs it from a key destructor).
void mark_gone(Slot& slot) noexcept {
    __atomic_store_n(&slot.thread_gone, 1U, __ATOMIC_SEQ_CST);
    atomic_wait_backend::wake_all(&slot.thread_gone);
}

void root(Slot& slot) noexcept {
    const ManagedThreadState cause = static_cast<ManagedThreadState>(slot.root_kind.load(std::memory_order_relaxed));
    finish(slot, cause);
    leave(slot);
}

bool take_preempt(Slot& slot, const uptr pc, const uptr sp, const uptr frame) noexcept {
    if (slot.root_entered.load(std::memory_order_seq_cst) != 0) return false;
    slot.preempt_pc.store(pc, std::memory_order_relaxed);
    slot.preempt_sp.store(sp, std::memory_order_relaxed);
    u32 count = 0;
    uptr walk = frame;
    while (count < managed_stack_sample_capacity && walk >= slot.stack_low && walk + 16 <= slot.stack_high &&
           (walk & 7U) == 0) {
        const uptr next = read_stack_word(walk);
        const uptr returned = read_stack_word(walk + 8);
        slot.sample[count].store(returned, std::memory_order_relaxed);
        count = count + 1;
        if (next <= walk) break;
        walk = next;
    }
    slot.sample_count.store(count, std::memory_order_relaxed);
    // Only inside a system call's region is the interrupted instruction a
    // safe point; anywhere else the sample is all a preempt does.
    if (slot.interruptible_depth.load(std::memory_order_seq_cst) == 0) return false;
    if (!may_take(slot)) return false;
    slot.root_kind.store(static_cast<u8>(ManagedThreadState::killed), std::memory_order_relaxed);
    return true;
}

// Whether the fault lies in the content's own code with no foreign frame
// on the stack cannot be established reliably, so every crash is
// abandoned (owner ruling, 2026-12-21).
bool abandon_crash(Slot& slot, const i64 code, const uptr address, const uptr pc, const uptr sp) noexcept {
    if (slot.root_entered.load(std::memory_order_seq_cst) != 0) return false;
    if (slot.runtime_depth.load(std::memory_order_relaxed) != 0) return false;
    slot.crash_code.store(code, std::memory_order_relaxed);
    slot.crash_address.store(address, std::memory_order_relaxed);
    slot.crash_pc.store(pc, std::memory_order_relaxed);
    slot.preempt_pc.store(pc, std::memory_order_relaxed);
    slot.preempt_sp.store(sp, std::memory_order_relaxed);
    // No root follows: nothing else may enter it.
    slot.root_entered.store(1, std::memory_order_seq_cst);
    break_locks(slot);
    slot.reason.store(static_cast<u8>(ManagedThreadReason::crash), std::memory_order_relaxed);
    slot.finished_ns.store(now_ns(), std::memory_order_relaxed);
    slot.state.store(static_cast<u8>(ManagedThreadState::crashed_abandoned), std::memory_order_release);
    tell_end(slot);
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
    // The thread's poll words, registered for a condemner
    // (raise_poll_condemn); a new run starts uncondemned unless the condemn
    // came before the registration (the Dekker pair: registered, then the
    // flag read, against the flag raised, then the registration read).
    managed_poll::Words& words = managed::run_poll_words(slot);
    words.condemn.store(0, std::memory_order_relaxed);
    slot.poll_words.store(&words, std::memory_order_seq_cst);
    if (slot.condemned.load(std::memory_order_seq_cst) != 0) words.condemn.store(1, std::memory_order_relaxed);
    slot.entry(slot.stop, slot.context);
    managed::finish(slot, ManagedThreadState::ended);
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
// The condemn wake's signal and release, ordered (Slot::wake_signallers,
// the Dekker pair): a signal that read the wake open finishes before the
// release closes it.
void signal_wake(Slot& slot) noexcept {
    slot.wake_signallers.fetch_add(1, std::memory_order_seq_cst);
    if (slot.wake.load(std::memory_order_seq_cst) >= 0) managed_backend::signal_condemn_wake(slot);
    slot.wake_signallers.fetch_sub(1, std::memory_order_seq_cst);
}

// The run's poll words see the condemn at once (core/managed_poll.hpp):
// written inside the signalling count, so never after the thread ended
// (leave waits for the count to fall to zero), and only while the slot is
// the caller's run (its owner holds it, so it is not reused under
// condemn(); the supervisor looks only at live slots). A run that
// registers its words after this read the condemned flag itself
// (run_slot).
void raise_poll_condemn(Slot& slot) noexcept {
    slot.signalling.fetch_add(1, std::memory_order_seq_cst);
    if (slot.root_entered.load(std::memory_order_seq_cst) == 0) {
        managed_poll::Words* const words = slot.poll_words.load(std::memory_order_seq_cst);
        if (words != nullptr) (*words).condemn.store(1, std::memory_order_relaxed);
    }
    slot.signalling.fetch_sub(1, std::memory_order_seq_cst);
}

void condemn_slot(Slot& slot, const ManagedThreadReason reason) noexcept {
    u8 expected = static_cast<u8>(ManagedThreadState::running);
    if (slot.state.compare_exchange_strong(expected, static_cast<u8>(ManagedThreadState::preempting),
                                           std::memory_order_acq_rel)) {
        slot.reason.store(static_cast<u8>(reason), std::memory_order_relaxed);
        slot.condemned_ns.store(now_ns(), std::memory_order_relaxed);
    }
    slot.stop.request();
    if (slot.condemned.exchange(1, std::memory_order_seq_cst) == 0) signal_wake(slot);
    raise_poll_condemn(slot);
}

void check_budgets(Slot& slot, const i64 now) noexcept {
    const ManagedThreadBudget& budget = slot.budget;
    const i64 deadline = budget.deadline.count_nanoseconds();
    if (deadline > 0 && now - slot.started_ns.load(std::memory_order_relaxed) > deadline) {
        condemn_slot(slot, ManagedThreadReason::deadline);
        return;
    }
    // The heartbeat budget runs from the run's start on its own thread
    // (run_slot stamps heartbeat_ns, then registers poll_words), never from
    // start()'s call: a host thread slow to begin (a Web Worker under load,
    // over 200 ms) has not missed a beat. poll_words is read first (seq_cst,
    // as stored), so the stamp read after it is run_slot's or later.
    const i64 heartbeat = budget.heartbeat.count_nanoseconds();
    if (heartbeat <= 0 || slot.poll_words.load(std::memory_order_seq_cst) == nullptr) return;
    if (now - slot.heartbeat_ns.load(std::memory_order_relaxed) > heartbeat) {
        condemn_slot(slot, ManagedThreadReason::heartbeat_missed);
    }
}

// One preempt attempt, inside the signalling count (the Dekker pair with
// leave()): a sample, and inside a system call's region the jump (POSIX)
// or the call's cancel (Windows). The web has neither: its runs reach
// their roots at their safe points alone.
void send_preempt(Slot& slot) noexcept {
    slot.signalling.fetch_add(1, std::memory_order_seq_cst);
    if (slot.root_entered.load(std::memory_order_seq_cst) == 0) {
        static_cast<void>(managed_backend::preempt(slot));
        slot.preempt_attempts.fetch_add(1, std::memory_order_relaxed);
    }
    slot.signalling.fetch_sub(1, std::memory_order_seq_cst);
}

// The owner's abandon notice (ManagedThread::set_abandoned), once, from the
// supervisor, for a run let go before its root: unless the root's reclaim
// closed it first (finish).
void tell_abandoned(Slot& slot, const ManagedThreadState state) noexcept {
    if (slot.abandoned == nullptr) return;
    u32 untold = 0U;
    if (!__atomic_compare_exchange_n(&slot.abandoned_word, &untold, 1U, false, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        return;
    }
    slot.abandoned(slot.context, state);
    // The close, then the wake of a root asleep in finish. The control
    // pages stay committed for the process's life, so a wake after the
    // slot moved on is a spurious one, never a touch of freed memory.
    __atomic_store_n(&slot.abandoned_word, 2U, __ATOMIC_RELEASE);
    atomic_wait_backend::wake_all(&slot.abandoned_word);
}

void look_at(Registry& known, Slot& slot, const i64 now, bool& busy) noexcept {
    if (slot.phase.load(std::memory_order_acquire) != static_cast<u32>(Phase::live)) return;
    const ManagedThreadState state = static_cast<ManagedThreadState>(slot.state.load(std::memory_order_acquire));
    if (state == ManagedThreadState::running) {
        check_budgets(slot, now);
        sample_cpu_time(slot);
    }
    const ManagedThreadState looked = static_cast<ManagedThreadState>(slot.state.load(std::memory_order_acquire));
    // The bounded abandon (managed_slot.hpp, "Safe points only"): a
    // condemned run outside every SafeRegion is abandoned at once, so its
    // owner lets it go; one inside a region (an STXlib wait or system call)
    // is taken there, or reported unkillable_abandoned past kill_limit. An
    // abandoned run's root reclaims it when it reaches a safe point or
    // returns; the supervisor only samples it now and then.
    if (looked == ManagedThreadState::preempting && slot.root_entered.load(std::memory_order_seq_cst) == 0) {
        busy = true;
        send_preempt(slot);
        const bool in_region = slot.safe_depth.load(std::memory_order_seq_cst) != 0;
        const i64 since = now - slot.condemned_ns.load(std::memory_order_relaxed);
        ManagedThreadState next = ManagedThreadState::preempting;
        if (!in_region) next = ManagedThreadState::abandoned_unsafe;
        if (in_region && since > known.kill_limit.count_nanoseconds()) next = ManagedThreadState::unkillable_abandoned;
        if (next != ManagedThreadState::preempting) {
            u8 expected = static_cast<u8>(ManagedThreadState::preempting);
            static_cast<void>(slot.state.compare_exchange_strong(expected, static_cast<u8>(next),
                                                                 std::memory_order_acq_rel));
            slot.next_retry_ns = now + unkillable_look.count_nanoseconds();
        }
    } else if ((looked == ManagedThreadState::abandoned_unsafe || looked == ManagedThreadState::unkillable_abandoned) &&
               slot.root_entered.load(std::memory_order_seq_cst) == 0 && now >= slot.next_retry_ns) {
        // At a slower pace: a fresh sample, and a call it is in now is
        // interrupted (its return then takes the root).
        send_preempt(slot);
        slot.next_retry_ns = now + unkillable_look.count_nanoseconds();
    }
    // The ends decided without the root (a crash on the run's own thread, or
    // the bounded abandon above) are told to the owner here.
    const ManagedThreadState settled = static_cast<ManagedThreadState>(slot.state.load(std::memory_order_acquire));
    if (settled == ManagedThreadState::crashed_abandoned || settled == ManagedThreadState::abandoned_unsafe ||
        settled == ManagedThreadState::unkillable_abandoned) {
        tell_abandoned(slot, settled);
    }
    // A reclaimed run's last steps; the supervisor never waits, so a slot
    // another taker holds is looked at again at the next look.
    if (slot.reclaimed_done.load(std::memory_order_acquire) != 0) static_cast<void>(free_finished(known, slot));
}

void supervise(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Registry& known = *static_cast<Registry*>(context);
    known.supervisor_running.store(1, std::memory_order_release);
    for (;;) {
        const i64 now = now_ns();
        bool busy = false;
        for (u32 index = 0; index < known.slot_count; ++index) {
            // A slot never used has no block to look at.
            if (slot_built(known, index)) look_at(known, slot_at(known, index), now, busy);
        }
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

// `bytes` rounded up to whole host pages: what is committed of the
// registry and of each slot's control pages, only what their structures
// fill.
u64 page_rounded(const u64 bytes) noexcept {
    const u64 page = managed_backend::page_bytes();
    const u64 result = (bytes + page - 1) / page * page;
    return result;
}

OperationStatus instantiate(const ManagedThreadConfiguration& configuration) noexcept {
#if defined(STXLIB_STATE_PRIVATE)
    // A guest module (managed_thread.hpp, refused_in_guest): the range, the
    // supervisor and the handlers are never made, so nothing process-wide is
    // installed in the host program, and every start reports this refusal.
    static_cast<void>(configuration);
    return refuse(ErrorKind::unsupported, instantiate_operation, ManagedThreadFailure::refused_in_guest,
                  "ManagedThread is not available in a module whose STXlib state is private (a guest)");
#else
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
    ForeignCode failure{};
    // The exit mark's key first, so a refusal leaves nothing installed.
    if (!managed_backend::make_exit_mark(failure)) {
        process.managed_instantiating.store(0, std::memory_order_release);
        const ErrorRecord record = ErrorRecord::make(
            ErrorKind::limit_exceeded, instantiate_operation,
            ErrorDetail{.code = static_cast<u32>(ManagedThreadFailure::exit_mark_refused), .foreign = failure,
                        .message = "the host refused the ManagedThread exit mark's key"});
        return OperationStatus::failure(record);
    }
    const u64 total = registry_bytes + static_cast<u64>(configuration.slot_count) * configuration.slot_bytes;
    void* const reserved = managed_backend::reserve(total, static_cast<u64>(1) << 20, failure);
    if (reserved == nullptr) {
        process.managed_instantiating.store(0, std::memory_order_release);
        const ErrorRecord record = ErrorRecord::make(
            ErrorKind::limit_exceeded, instantiate_operation,
            ErrorDetail{.foreign = failure, .message = "the host refused the ManagedThread range"});
        return OperationStatus::failure(record);
    }
    if (!managed_backend::commit(reserved, page_rounded(sizeof(Registry))) ||
        !managed_backend::install_handlers(failure)) {
        managed_backend::decommit(reserved, page_rounded(sizeof(Registry)));
        process.managed_instantiating.store(0, std::memory_order_release);
        const ErrorRecord record = ErrorRecord::make(
            ErrorKind::limit_exceeded, instantiate_operation,
            ErrorDetail{.foreign = failure, .message = "the host refused the ManagedThread registry or handlers"});
        return OperationStatus::failure(record);
    }
    Registry* const made = ::new (reserved) Registry();
    (*made).slot_count = configuration.slot_count;
    (*made).slot_bytes = configuration.slot_bytes;
    (*made).slots_base = address_value(reserved) + static_cast<uptr>(registry_bytes);
    (*made).kill_limit = configuration.kill_limit;
    // No slot's pages yet: each is built at its first take (take_free).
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
#endif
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
    std::atomic<u32>* const flags[] = {&slot.condemned,       &slot.root_entered,     &slot.signalling,
                                       &slot.reclaimed_done,  &slot.suspended_stuck,
                                       &slot.resume_failures, &slot.runtime_depth,    &slot.plain_count,
                                       &slot.safe_depth,       &slot.interruptible_depth,
                                       &slot.preempt_attempts, &slot.sample_count,    &slot.overrun_count,
                                       &slot.ledger_count,    &slot.ledger_refused,   &slot.ledger_closed_at_kill,
                                       &slot.robust_count,    &slot.locks_broken};
    for (std::atomic<u32>* const flag : flags) (*flag).store(0, std::memory_order_relaxed);
    slot.poll_words.store(nullptr, std::memory_order_relaxed);
    slot.words.condemn.store(0, std::memory_order_relaxed);
    slot.words.foreign_depth.store(0, std::memory_order_relaxed);
    slot.words.foreign_locks.store(0, std::memory_order_relaxed);
    slot.heap_scope_depth = 0;
    slot.end_word = 0;
    slot.thread_gone = 0;
    slot.gone_at_exit = 0;
    slot.exit_passes.store(0, std::memory_order_relaxed);
    slot.call_depth = 0;
    slot.wake.store(-1, std::memory_order_relaxed);
    ::new (&slot.stop) StopSignal();
    slot.entry = nullptr;
    slot.context = nullptr;
    slot.reclaimed = nullptr;
    slot.abandoned = nullptr;
    __atomic_store_n(&slot.abandoned_word, 0U, __ATOMIC_RELAXED);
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
    arena.late_in_wrap.store(0, std::memory_order_relaxed);
    // releasers is never reset: a stale release may still be counted in,
    // and its own decrement brings it back to zero.
    arena.closing.store(0, std::memory_order_relaxed);
}

// A free slot, taken (its registry generation odd) with its stack pages
// committed; null when none is free or a commit is refused (then
// `pages_refused` is set). A slot's
// first take builds it: its control pages are committed, only as far as
// its Slot fills them, its Slot made, and its built flag stored (release),
// so a reader that sees it built (slot_built) sees the Slot. A refused
// commit there leaves the slot unbuilt and free again.
Slot* take_free(Registry& known, bool& pages_refused) noexcept {
    for (u32 index = 0; index < known.slot_count; ++index) {
        std::atomic<u32>& generation = known.generations[index];
        u32 seen = generation.load(std::memory_order_acquire);
        if ((seen & 1U) != 0) continue;
        if (!generation.compare_exchange_strong(seen, seen + 1, std::memory_order_acq_rel)) continue;
        const u32 taken = seen + 1;
        // Only the slot's taker builds it, so the flag cannot change under
        // this read.
        if (!slot_built(known, index)) {
            void* const control = slot_address(known, index, 0);
            if (!faults::commit_pages(control, page_rounded(sizeof(Slot)))) {
                generation.store(seen + 2, std::memory_order_release);
                pages_refused = true;
                return nullptr;
            }
            Slot* const made = ::new (control) Slot();
            (*made).index = index;
            known.built[index].store(1, std::memory_order_release);
        }
        if (!faults::commit_pages(slot_address(known, index, control_bytes), stack_bytes)) {
            generation.store(taken + 1, std::memory_order_release);
            pages_refused = true;
            return nullptr;
        }
        Slot& slot = slot_at(known, index);
        reset_slot(slot);
        slot.generation.store(taken, std::memory_order_relaxed);
        slot.phase.store(static_cast<u32>(Phase::starting), std::memory_order_relaxed);
        place_arena(known, slot, taken);
        return &slot;
    }
    return nullptr;
}

// A free slot, or else one this start frees itself: a slot whose run is
// reclaimed and whose owner let go is freed here as the supervisor's look
// would free it (free_finished), once its thread is gone and its arena's
// blocks are back. Nothing is waited for: a slot another taker is freeing,
// or one a start is placing a run in, counts as in use. Null when every
// slot is in use (managed_thread.hpp, start); the start is refused then, at
// once. proofs/genmc/stxlib_managed_thread.c, scenario 12, checks this
// against the supervisor's look, the owner's release and a second start.
Slot* take_slot(Registry& known, bool& pages_refused) noexcept {
    Slot* result = take_free(known, pages_refused);
    for (u32 index = 0; result == nullptr && index < known.slot_count; ++index) {
        if (!slot_built(known, index)) continue;
        Slot& slot = slot_at(known, index);
        const u32 holders = slot.holders.load(std::memory_order_acquire);
        if (holders == 0 || (holders & (owner_holds | freeing_holds)) != 0) continue;
        if (free_finished(known, slot)) result = take_free(known, pages_refused);
    }
    return result;
}

} // namespace

} // namespace managed

namespace {

// A run's wait for a RobustMutex or for another run's end is cut into
// slices of this (a wait region: the host's wait is never jumped out of),
// so a condemn is met within one.
constexpr Duration robust_wait_slice = Duration::milliseconds(10);

} // namespace

// ---- the public interface ---------------------------------------------------

TextView managed_thread_state_name_t::operator()(const ManagedThreadState state) const noexcept {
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
    case ManagedThreadState::abandoned_unsafe:
        return "abandoned_unsafe";
    case ManagedThreadState::crashed_abandoned:
        return "crashed_abandoned";
    }
    return "unknown";
}

TextView managed_thread_reason_name_t::operator()(const ManagedThreadReason reason) const noexcept {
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

ManagedThreadConfiguration default_managed_thread_configuration_t::operator()() const noexcept {
    ManagedThreadConfiguration result{};
    result.slot_count = managed::build_slot_count;
    result.slot_bytes = managed::build_slot_mib << 20;
    return result;
}

OperationStatus instantiate_managed_threads_t::operator()(const ManagedThreadConfiguration& configuration) const noexcept {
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
    const managed::OwnSteps steps{};
    static_cast<void>(managed::drop_holder(slot, managed::owner_holds));
}

ManagedThread& ManagedThread::operator=(ManagedThread&& other) noexcept {
    if (this == &other) return *this;
    // The run held before is condemned and let go when `released` ends.
    ManagedThread released(static_cast<ManagedThread&&>(*this));
    slot_ = other.slot_;
    generation_ = other.generation_;
    reclaimed_ = other.reclaimed_;
    abandoned_ = other.abandoned_;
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
    const managed::OwnSteps steps{};
    bool pages_refused = false;
    managed::Slot* const taken = managed::take_slot(known, pages_refused);
    if (taken == nullptr && pages_refused) {
        // A slot was free, but the host would not commit its pages.
        const ErrorRecord record =
            ErrorRecord::make(ErrorKind::out_of_memory, managed::start_operation,
                              ErrorDetail{.message = "the host refused a ManagedThread slot's pages"});
        return OperationStatus::failure(record);
    }
    if (taken == nullptr) {
        return managed::refuse(ErrorKind::limit_exceeded, managed::start_operation, ManagedThreadFailure::no_free_slot,
                               "every ManagedThread slot is in use");
    }
    managed::Slot& slot = *taken;
    slot.entry = entry;
    slot.context = context;
    slot.reclaimed = reclaimed_;
    slot.abandoned = abandoned_;
    slot.budget = budget;
    // Release: a taker whose claim reads these holders (free_finished)
    // reads this run's reset fields, never the last run's.
    slot.holders.store(managed::owner_holds | managed::run_holds, std::memory_order_release);
    slot.started_ns.store(managed::now_ns(), std::memory_order_relaxed);
    slot.heartbeat_ns.store(managed::now_ns(), std::memory_order_relaxed);
    slot.state.store(static_cast<u8>(ManagedThreadState::running), std::memory_order_relaxed);
    ForeignCode failure{};
    const bool wake = managed_backend::make_condemn_wake(slot);
    if (!wake || !managed_backend::start(slot, managed::run_stack_bytes, failure)) {
        if (wake) managed::release_wake(slot);
        // A taker's freeing hold, if one came in, is kept.
        static_cast<void>(slot.holders.fetch_and(~managed::run_holds, std::memory_order_acq_rel));
        static_cast<void>(managed::drop_holder(slot, managed::owner_holds));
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

// The owner holds its slot until its destructor, so the slot is still this
// run's; the generation check says so before anything is written.
void ManagedThread::condemn() noexcept {
    if (slot_ == no_slot) return;
    managed::Slot& slot = managed::slot_at(*managed::registry(), slot_);
    if (slot.generation.load(std::memory_order_acquire) != generation_) return;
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
    if ((seen == ManagedThreadState::killed || seen == ManagedThreadState::ended) &&
        slot.reclaimed_done.load(std::memory_order_acquire) == 0) {
        return ManagedThreadState::preempting;
    }
    return seen;
}

bool ManagedThread::reclaimed() const noexcept {
    const ManagedThreadState seen = state();
    const bool result = seen == ManagedThreadState::killed || seen == ManagedThreadState::ended;
    return result;
}

bool ManagedThread::let_go() const noexcept {
    const ManagedThreadState seen = state();
    const bool result = seen == ManagedThreadState::killed || seen == ManagedThreadState::ended ||
                        seen == ManagedThreadState::abandoned_unsafe ||
                        seen == ManagedThreadState::unkillable_abandoned ||
                        seen == ManagedThreadState::crashed_abandoned;
    return result;
}

void ManagedThread::await_end() const noexcept {
    if (slot_ == no_slot) return;
    managed::Slot& slot = managed::slot_at(*managed::registry(), slot_);
    if (slot.generation.load(std::memory_order_acquire) != generation_) return;
    // As RobustMutex::lock: a ManagedThread waits in slices, inside a
    // SafeRegion, so a condemn takes it here.
    managed::Slot* const own = managed::current_slot();
    while (__atomic_load_n(&slot.end_word, __ATOMIC_ACQUIRE) == 0) {
        if (own != nullptr) {
            const managed::SafeRegion region(managed::SafeRegion::Kind::wait);
            static_cast<void>(atomic_wait_backend::wait(&slot.end_word, 0U, true, robust_wait_slice));
        } else {
            static_cast<void>(atomic_wait_backend::wait(&slot.end_word, 0U, false, Duration()));
        }
    }
    // A crashed and abandoned run's thread parks for the process's life,
    // and its slot with it: nothing more to wait for. Otherwise the root is
    // done (finish stores reclaimed_done before it tells the end), and the
    // wait goes on until the run's thread has left the slot.
    if (slot.reclaimed_done.load(std::memory_order_acquire) == 0) return;
    managed::await_run_gone(*managed::registry(), slot, own != nullptr, robust_wait_slice);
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
    result.resume_failures = slot.resume_failures.load(std::memory_order_relaxed);
    result.arena_bytes_in_use = slot.arena.in_use.load(std::memory_order_relaxed);
    result.arena_bytes_peak = slot.arena.peak.load(std::memory_order_relaxed);
    result.arena_bytes_committed = slot.arena.committed.load(std::memory_order_relaxed);
    result.late_releases_dropped = slot.arena.late_dropped.load(std::memory_order_relaxed);
    result.late_releases_in_wrap = slot.arena.late_in_wrap.load(std::memory_order_relaxed);
    const managed::Registry* const known = managed::registry();
    if (known != nullptr) result.arena_wraps = (*known).arena_wraps[slot.index].load(std::memory_order_relaxed);
    result.handles_held = slot.ledger_count.load(std::memory_order_relaxed);
    result.handles_refused = slot.ledger_refused.load(std::memory_order_relaxed);
    result.handles_closed_at_kill = slot.ledger_closed_at_kill.load(std::memory_order_relaxed);
    result.locks_held = slot.robust_count.load(std::memory_order_relaxed);
    result.locks_broken = slot.locks_broken.load(std::memory_order_relaxed);
    result.crash_code = slot.crash_code.load(std::memory_order_relaxed);
    result.crash_address = slot.crash_address.load(std::memory_order_relaxed);
    result.crash_pc = slot.crash_pc.load(std::memory_order_relaxed);
    result.thread_gone = __atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE);
    result.exit_passes = slot.exit_passes.load(std::memory_order_relaxed);
    const u32 overruns = slot.overrun_count.load(std::memory_order_acquire);
    result.overrun_count = overruns;
    const u32 kept = overruns < managed_overrun_capacity ? overruns : static_cast<u32>(managed_overrun_capacity);
    for (u32 index = 0; index < kept; ++index) result.overruns[index] = slot.overruns[index];
    return result;
}

// A safe point: a condemned run is taken here (when it holds no lock).
void ManagedThread::heartbeat() noexcept {
    managed::Slot* const slot = managed::current_slot();
    if (slot == nullptr) return;
    (*slot).heartbeat_ns.store(managed::now_ns(), std::memory_order_relaxed);
    managed::take_at_safe_point(*slot);
}

bool ManagedThread::stop_point() noexcept {
    managed::Slot* const slot = managed::current_slot();
    if (slot == nullptr) return false;
    managed::take_at_safe_point(*slot);
    const bool result = (*slot).stop.requested();
    return result;
}

ForeignLockScope::ForeignLockScope() noexcept {
    if (managed::current_slot() == nullptr) return;
    managed::foreign_lock_entered();
    counted_ = true;
}

ForeignLockScope::~ForeignLockScope() {
    if (!counted_) return;
    managed::foreign_lock_left();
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
// On a run, taking the word and registering the holder are one critical
// step, so nothing takes the run between them (a lock taken unregistered
// would never be broken); the wait between tries is a wait region, so a
// condemned run waiting here is taken.
RobustLock RobustMutex::lock() noexcept {
    managed::Slot* const slot = managed::current_slot();
    if (slot != nullptr) managed::critical_enter(*slot);
    u32 expected = 0;
    if (!__atomic_compare_exchange_n(&word_, &expected, 1U, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        if (expected != 2) expected = __atomic_exchange_n(&word_, 2U, __ATOMIC_ACQUIRE);
        while (expected != 0) {
            if (slot != nullptr) {
                managed::critical_leave(*slot);
                const managed::SafeRegion region(managed::SafeRegion::Kind::wait);
                static_cast<void>(atomic_wait_backend::wait(&word_, 2U, true, robust_wait_slice));
            } else {
                static_cast<void>(atomic_wait_backend::wait(&word_, 2U, false, Duration()));
            }
            if (slot != nullptr) managed::critical_enter(*slot);
            expected = __atomic_exchange_n(&word_, 2U, __ATOMIC_ACQUIRE);
        }
    }
    if (slot != nullptr) {
        managed::note_robust_taken(*slot, *this);
        __atomic_store_n(&holder_slot_, (*slot).index + 1, __ATOMIC_RELAXED);
    }
    const LockIntegrity integrity =
        __atomic_load_n(&broken_, __ATOMIC_ACQUIRE) != 0 ? LockIntegrity::torn : LockIntegrity::whole;
    if (slot != nullptr) managed::critical_leave(*slot);
    return RobustLock(*this, integrity);
}

bool RobustMutex::broken() const noexcept { return __atomic_load_n(&broken_, __ATOMIC_ACQUIRE) != 0; }

// Unregistering and letting the word go are one critical step on a run, as
// in lock.
void RobustMutex::unlock() noexcept {
    managed::Slot* const slot = managed::current_slot();
    if (slot != nullptr) {
        managed::critical_enter(*slot);
        managed::note_robust_released(*slot, *this);
    }
    __atomic_store_n(&holder_slot_, 0U, __ATOMIC_RELAXED);
    if (__atomic_exchange_n(&word_, 0U, __ATOMIC_RELEASE) == 2) atomic_wait_backend::wake_one(&word_);
    if (slot != nullptr) managed::critical_leave(*slot);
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

#if defined(_WIN32)
// COFF's per-module pointer to the thread's record and its resolution
// (core/managed_poll.hpp): this module's, null until the first poll or
// STXlib use on the thread. A run's record is its slot's; any other thread
// gets a record of this module's own (a sentinel: nothing condemns it, and
// its foreign counts are the thread's alone).
static_assert(std::is_trivially_destructible_v<stxlib::managed_poll::Words>,
              "every thread_local is trivially destructible (state.cpp, rule 2)");

namespace {
constinit thread_local stxlib::managed_poll::Words own_sentinel_words{};
} // namespace

extern "C" {
constinit thread_local stxlib::managed_poll::Words* stxlib_managed_poll_words_at{nullptr};
}

extern "C" stxlib::managed_poll::Words* stxlib_managed_poll_resolve() noexcept {
    stxlib::managed::Slot* const slot = stxlib::managed::current_slot();
    stxlib::managed_poll::Words* const result = slot != nullptr ? &(*slot).words : &own_sentinel_words;
    stxlib_managed_poll_words_at = result;
    return result;
}
#endif

// The profile's poll slow path (core/managed_poll.hpp): a safe point when
// the run is condemned with no critical depth, plain lock, foreign frame or
// foreign lock open (take_at_safe_point does not return then); otherwise it
// returns and the next poll asks again. Never a heartbeat. On a thread that
// is no run it only returns.
extern "C" void stxlib_managed_poll_slow() noexcept {
    stxlib::managed::Slot* const slot = stxlib::managed::current_slot();
    if (slot == nullptr) return;
    stxlib::managed::take_at_safe_point(*slot);
}
