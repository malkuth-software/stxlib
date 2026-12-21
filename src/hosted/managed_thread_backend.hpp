#pragma once

// The primitives each family's ManagedThread module supplies
// (posix/managed_thread_posix.cpp, windows/managed_thread_windows.cpp,
// emscripten/managed_thread_emscripten.cpp); exactly one is linked.
// core/managed_thread.cpp builds include/stxlib/managed_thread.hpp on them.
//
// The supervisor calls only preempt, reap, cpu_time and sleep_for, none of
// which takes a lock the content can hold (the family modules say why).

#include "stxlib/clocks.hpp"
#include "stxlib/error.hpp"
#include "stxlib/types.hpp"

namespace stxlib::managed {
struct Slot;
}

namespace stxlib::managed_backend {

// ---- address space ----------------------------------------------------------

// Reserves `bytes` of address space, no access, aligned to `alignment` (a
// power of two, at least the page size); null when the host refuses.
[[nodiscard]] void* reserve(u64 bytes, u64 alignment, ForeignCode& failure) noexcept;
// Makes [address, address + bytes) readable and writable, reading zero the
// first time. False when the host refuses (its commit limit).
[[nodiscard]] bool commit(void* address, u64 bytes) noexcept;
// Returns the pages to the host; the range stays reserved, without access.
void decommit(void* address, u64 bytes) noexcept;
[[nodiscard]] u64 page_bytes() noexcept;

// ---- the process ------------------------------------------------------------

// Installs the preempt signal and the crash handlers (POSIX), or the
// vectored handler (Windows); once, at instantiation, before the supervisor
// starts. False with the host's code when refused.
[[nodiscard]] bool install_handlers(ForeignCode& failure) noexcept;

// ---- a run ------------------------------------------------------------------

// Starts the run's operating-system thread, running core's run_slot(slot).
// The family keeps what it needs to preempt the thread in the slot's
// backend words. False with the host's code when refused.
[[nodiscard]] bool start(managed::Slot& slot, usize stack_bytes, ForeignCode& failure) noexcept;
// The thread's body, defined by core/managed_thread.cpp: records the root
// and calls the entry (POSIX: under sigsetjmp, so the root is this frame).
void run_slot(managed::Slot& slot) noexcept;

// What a preempt attempt found.
enum class PreemptStep : u8 {
    // The thread was redirected to the root (Windows), or signalled
    // (POSIX: its handler decides; the supervisor looks again later).
    sent = 0,
    // In a critical section: left pending.
    deferred = 1,
    // The thread is gone (reaped, or it reached the root first).
    gone = 2,
    // The host refused (the thread cannot be reached now).
    refused = 3,
};

// Called by the supervisor while the run is condemned and has not reached
// its root. Never blocks on the run.
[[nodiscard]] PreemptStep preempt(managed::Slot& slot) noexcept;
// The thread's CPU time so far; zero when the host cannot say.
[[nodiscard]] Duration cpu_time(managed::Slot& slot) noexcept;
// True once the run's operating-system thread has ended, so the slot's
// stacks may be decommitted (Windows: the handle is signalled; POSIX: the
// root's last act on the slot is behind it). Never blocks.
[[nodiscard]] bool reap(managed::Slot& slot) noexcept;

// On the run's own thread, from core: jumps to the root (POSIX:
// siglongjmp to run_slot's frame; Windows: the root on its fresh stack).
// Does not return. Called at critical depth zero.
[[noreturn]] void enter_root(managed::Slot& slot) noexcept;
// On the run's thread after the root's cleanup: the operating-system
// thread ends normally (POSIX: run_slot returns; Windows: ExitThread).
// POSIX's root returns into the thread's start routine instead, so only
// Windows calls it.
[[noreturn]] void end_thread() noexcept;
// On the run's thread, the root's last step before it lets go of the slot
// (POSIX: the signal stack in the slot is disabled).
void leaving(managed::Slot& slot) noexcept;

// Closes a ledger entry the kill found open (the host's close for the kind:
// close, munmap, CloseHandle, VirtualFree, a child's kill).
void close_ledger_entry(u8 kind, u64 value, u64 extent) noexcept;

// The run's condemn wake (managed_runtime.hpp, condemn_wake): made at
// start, signalled at condemn, released at reclaim.
[[nodiscard]] bool make_condemn_wake(managed::Slot& slot) noexcept;
void signal_condemn_wake(managed::Slot& slot) noexcept;
void release_condemn_wake(managed::Slot& slot) noexcept;

// The supervisor's sleep between looks (no lock, no allocation).
void sleep_for(Duration interval) noexcept;

// Web: the run's Worker is terminated; the supervisor then runs the root's
// cleanup itself (core: reclaim_from_supervisor). True when the host
// confirmed the termination (asynchronously: core polls terminated()).
[[nodiscard]] bool terminate_worker(managed::Slot& slot) noexcept;
[[nodiscard]] bool terminated(managed::Slot& slot) noexcept;
// Whether this family preempts by terminating the Worker (the web) rather
// than taking the thread to its root.
[[nodiscard]] bool terminates_workers() noexcept;

} // namespace stxlib::managed_backend
