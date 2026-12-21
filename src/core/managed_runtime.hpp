#pragma once

// The ManagedThread runtime's hooks inside STXlib (include/stxlib/
// managed_thread.hpp; src/core/managed_thread.cpp): what the allocator, the
// locks, the hosted modules' handle calls and the blocking edge call so a
// run can be taken back. Every hook is a branch on the calling thread's
// anchor (state::ThreadFlags::managed) and does nothing on a thread that is
// no ManagedThread's run.
//
// Safe points only (owner ruling, 2026-12-21; managed_slot.hpp): a run is
// taken to its root only at a safe point, with critical depth, plain locks
// and foreign locks all zero. The safe points are a SafeRegion (below: an
// STXlib wait, a system call issued through STXlib), a blocking call's
// return (yield_if_condemned), ManagedThread::heartbeat and
// ManagedThread::stop_point. Elsewhere a condemned run is abandoned and goes
// on until it reaches one.
//
// Critical depth: STXlib's own code that a preempt must not cut (the
// allocator, a held Mutex, the loader and the heap) runs between
// critical_enter and critical_leave. Inside a SafeRegion, critical_leave
// at depth zero is a safe point too (the region's code holds nothing).

#include "stxlib/managed_thread.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/types.hpp"

namespace stxlib::managed {

struct Slot;

// The calling thread's slot, or null.
[[nodiscard]] Slot* current_slot() noexcept;

// ---- critical sections ----------------------------------------------------

void critical_enter(Slot& slot) noexcept;
void critical_leave(Slot& slot) noexcept;

// A scope of critical depth on the calling thread, nothing off a run.
class CriticalScope final {
public:
    CriticalScope() noexcept : slot_(current_slot()) {
        if (slot_ != nullptr) critical_enter(*slot_);
    }
    ~CriticalScope() {
        if (slot_ != nullptr) critical_leave(*slot_);
    }
    CriticalScope(const CriticalScope&) = delete;
    CriticalScope& operator=(const CriticalScope&) = delete;

private:
    Slot* slot_;
};

// ---- safe points --------------------------------------------------------------

// Takes a condemned run to its root when nothing is held (does not return
// then); otherwise returns. The slow path of every safe point, the
// compiler-inserted polls' included.
void take_at_safe_point(Slot& slot) noexcept;

// The one marker of a safe region, grown as STXlib's own code replaces the
// host's: every STXlib wait (Kind::wait) and every system call issued
// through STXlib that may block (Kind::system_call) runs inside one. Its
// entry and its exit are safe points (a condemn found there takes the
// root: the late return lands in the root). Inside a system_call region the
// interrupted instruction is a safe point as well, so the POSIX preempt
// handler may jump to the root from it; a wait region is left only at its
// own slices (a host condition or lock wait must not be jumped out of).
// The supervisor never abandons a run inside a region: it is taken there,
// or reported unkillable_abandoned past kill_limit. Nothing off a run.
class SafeRegion final {
public:
    enum class Kind : u8 {
        wait = 0,
        system_call = 1,
    };
    explicit SafeRegion(Kind kind) noexcept;
    ~SafeRegion();
    SafeRegion(const SafeRegion&) = delete;
    SafeRegion& operator=(const SafeRegion&) = delete;

private:
    Slot* slot_;
    Kind kind_;
};

// A foreign library's own lock is held (ForeignLockScope,
// include/stxlib/managed_thread.hpp): no safe point until it is let go.
void foreign_lock_entered() noexcept;
void foreign_lock_left() noexcept;

// ---- the arena (memory.cpp) -----------------------------------------------

// The arena the calling thread's allocations come from now: its slot's,
// unless a ProcessHeapScope is open; null off a run.
[[nodiscard]] Slot* allocating_slot() noexcept;
[[nodiscard]] void* arena_allocate(Slot& slot, usize size, usize alignment) noexcept;
[[nodiscard]] memory::SizedBlock arena_allocate_at_least(Slot& slot, usize size, usize alignment) noexcept;
// Whether `address` lies in the reserved range (any slot).
[[nodiscard]] bool in_range(const void* address) noexcept;
// Releases an arena block from any thread (a remote release is queued for
// its owner). A release that arrives after the arena was reclaimed is
// counted and dropped.
void arena_release(void* address) noexcept;

// The C library's heap seam (Windows' own C library, heap/minmallocpp.cpp):
// the same three calls, by pointer, so that the C library's image need not
// link STXlib's core.
struct LibcArenaCalls final {
    void* (*allocate)(usize size, usize alignment) noexcept;
    bool (*release)(void* address) noexcept;
    usize (*usable_size)(const void* address) noexcept;
};

// ---- locks (threads.cpp, managed_thread.cpp) ------------------------------

// A Mutex or RecursiveMutex was taken or let go by the calling thread: its
// held span is critical. The address is kept so a crash can break it.
// plain_lock_entering comes before a lock: a run that already holds
// lock_capacity locks ends the process (fail_fast, limit_exceeded), since
// a lock it could not record could not be broken. plain_lock_try_entering
// comes before a try: false refuses the try when the record is full. The
// count follows the acquisition (plain_lock_taken), so a failed try
// counts nothing.
void plain_lock_entering() noexcept;
[[nodiscard]] bool plain_lock_try_entering() noexcept;
void plain_lock_taken(void* mutex) noexcept;
void plain_lock_released(void* mutex) noexcept;
// Whether a Mutex's owner word carries the broken mark (set by a crash's
// root).
inline constexpr u64 broken_mutex_mark = static_cast<u64>(1) << 63;

// ---- the ledger (hosted modules) ------------------------------------------

enum class LedgerKind : u8 {
    descriptor = 1, // a file or pipe end (POSIX descriptor, Windows HANDLE)
    socket = 2,     // a socket (POSIX descriptor, Windows SOCKET)
    mapping = 3,    // a page mapping: value = base, extent = bytes
    child = 4,      // a child process (POSIX pid, Windows process HANDLE)
};

// A handle a run opened (outside a ProcessHeapScope: a handle opened under
// one is the process's, for another thread to keep) is recorded in the
// run's ledger, and closed at the run's kill if it is still open. Called by
// the hosted module after the host's open succeeded, with the open and
// this call in one CriticalScope, so a preempt never lands between them
// and strands the handle. False when the run's ledger is full: nothing was
// recorded, and the caller closes the handle and fails the open with
// limit_exceeded (HostCode::table_full), so a run never holds a handle its
// kill would not close. True otherwise (recorded, or nothing to record).
[[nodiscard]] bool ledger_opened(LedgerKind kind, u64 value, u64 extent = 0) noexcept;
// Called by the hosted module before the host's close, on any thread. True
// when the caller is to close the handle; false when a killed run's root
// has closed it already (the caller then must not: the value may name
// another handle by now).
[[nodiscard]] bool ledger_closed(LedgerKind kind, u64 value) noexcept;

// ---- the blocking edge (io_blocking_*.cpp) --------------------------------

// The calling run's condemn wake, for a blocking call to wait on beside its
// own event: a POSIX descriptor readable once the run is condemned, or a
// Windows event HANDLE signalled then; -1 off a run.
[[nodiscard]] i64 condemn_wake() noexcept;
// Takes a pending condemn at a point where the caller's invariants are
// whole (a blocking call's return): does not return when condemned.
void yield_if_condemned() noexcept;
// Whether the run is condemned.
[[nodiscard]] bool condemned_now(const Slot& slot) noexcept;
// Whether a condemned run holding exactly one plain lock (a condition
// wait's) would be taken once it lets that lock go.
[[nodiscard]] bool takeable_holding_one(const Slot& slot) noexcept;

} // namespace stxlib::managed
