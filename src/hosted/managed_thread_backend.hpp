#pragma once

// The primitives each family's ManagedThread module supplies
// (posix/managed_thread_posix.cpp, windows/managed_thread_windows.cpp,
// emscripten/managed_thread_emscripten.cpp); exactly one is linked.
// core/managed_thread.cpp builds include/stxlib/managed_thread.hpp on them.
//
// The supervisor calls only preempt, reap, cpu_time and sleep_for, none of
// which takes a lock the content can hold (the family modules say why).
// reap is the one that may block: on POSIX and the web it joins, but only
// a thread its exit mark already marked gone (the last destructor pass of
// the run's own key), so only for the rest of that thread's exit, never for
// content.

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

// Makes the process's exit-mark key (POSIX and the web: a pthread key
// whose destructor marks a run's thread gone, kept in stxlib_state's
// ProcessState), once for the process; Windows and a key made before: true
// at once. Called first at instantiation, before anything is installed.
// False with the host's code when refused.
[[nodiscard]] bool make_exit_mark(ForeignCode& failure) noexcept;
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

// What a preempt attempt found. A preempt never jumps from an arbitrary
// instruction (managed_slot.hpp, "Safe points only"): it samples the
// thread, and only inside a system call's SafeRegion does it take the run
// (POSIX: the handler jumps to the root; Windows: the call is cancelled,
// and its return takes the root).
enum class PreemptStep : u8 {
    // Signalled (POSIX: the handler samples and decides), or suspended,
    // sampled and resumed (Windows).
    sent = 0,
    // Nothing was sent (the web: no signals, no suspension).
    deferred = 1,
    // The thread is gone (reaped, or it reached the root first).
    gone = 2,
    // The host refused (the thread cannot be reached now), or, on
    // Windows, the thread could not be resumed: counted in the slot's
    // resume_failures and retried first at the next attempt.
    refused = 3,
};

// Called by the supervisor while the run is condemned and has not reached
// its root. Never blocks on the run.
[[nodiscard]] PreemptStep preempt(managed::Slot& slot) noexcept;
// The thread's CPU time so far; zero when the host cannot say.
[[nodiscard]] Duration cpu_time(managed::Slot& slot) noexcept;
// True once the run's operating-system thread has ended, so the slot's
// stacks may be decommitted: the host's own report (Windows: the handle is
// signalled, and it is closed here; POSIX and the web: pthread_join has
// returned, which reap calls once Slot::thread_gone is set, by the
// family's exit mark or by the root's last act when the thread has none). Windows never blocks; POSIX
// and the web block only in that join, for the rest of the thread's exit.
// Called only by the holder of the slot's freeing_holds (core:
// take_last_steps), and so is cpu_time (core: sample_cpu_time) while the
// run holds its slot: neither meets a reaped thread.
[[nodiscard]] bool reap(managed::Slot& slot) noexcept;
// Waits until reap would find the thread gone (Windows: ended; POSIX and
// the web: marked gone, so that reap's join is short): one host wait of at
// most about `interval` when `timed` (it may end sooner). Untimed, until the
// thread has ended (POSIX and the web: the join itself, mark or no mark).
// True when it is gone. Never closes
// anything; called only by the holder of the slot's freeing_holds (an
// owner in ManagedThread::await_end), so on Windows the handle it waits on
// stays open under the wait. Takes no lock.
[[nodiscard]] bool await_gone(managed::Slot& slot, bool timed, Duration interval) noexcept;

// On the run's own thread, from core at a safe point: jumps to the root
// (POSIX: siglongjmp to run_slot's frame; Windows and the web: the root
// runs above the content's frames, which are never returned to). Does not
// return.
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
// start, signalled at condemn, released at reclaim. The core orders the
// last two (Slot::wake_signallers): signal is called only while the wake is
// open, release only once no signal is in progress, so neither checks.
[[nodiscard]] bool make_condemn_wake(managed::Slot& slot) noexcept;
void signal_condemn_wake(managed::Slot& slot) noexcept;
void release_condemn_wake(managed::Slot& slot) noexcept;

// The supervisor's sleep between looks (no lock, no allocation).
void sleep_for(Duration interval) noexcept;

} // namespace stxlib::managed_backend
