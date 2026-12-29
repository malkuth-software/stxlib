#pragma once

// ManagedThread: a thread whose content STXlib can always take back
// (Capability::threads; the owner's description, 2026-12-20, projects
// work/managed-thread/OWNER.md). It is neither a thread nor a process: an
// instantiable object that runs one entry on an operating-system thread
// STXlib starts for it, inside a fixed address range reserved when the
// program is instantiated, under a process-wide supervisor that content
// cannot lock. A condemned run (condemn(), a passed deadline, a missed
// heartbeat) is taken back at its next safe point: its frames are skipped
// (never unwound), and the root at the base of the thread releases what it
// held, then lets the operating-system thread end normally. Until it
// reaches one it is abandoned: its owner lets it go at once, and nothing of
// it is reclaimed under a lock it may hold.
//
// The range (instantiate_managed_threads): `slot_count` ranges of
// `slot_bytes` each, reserved once (address space only; pages are committed
// on demand) by the program's instantiation, or by the first start with the
// build's sizes (STXLIB_MANAGED_THREAD_SLOTS, STXLIB_MANAGED_THREAD_SLOT_MIB,
// CMakeLists.txt; 64 slots on native targets, 2 on the web). Each range
// holds the run's control block, its ledger, the root's stacks and its
// arena. Instantiation commits only the registry's pages (about 8 KiB);
// a slot's control pages (as far as its control block fills them, about
// 104 KiB) are committed at its first start, and stay for the process's life (the supervisor reads them), so a
// program pays per slot it has used, never per slot it could use. A kill
// decommits the arena; the stacks go when the slot is freed (its owner and
// its thread have both let go).
//
// Capacity: up to slot_count runs exist at once. A run counts from its
// start until its owner has let it go, its thread has ended and its arena's
// blocks are all back; a crashed run counts for the process's life. A run
// whose end its owner awaited (await_end) has its thread's end and its
// arena's return behind it, so it counts no longer than its owner holds
// it, unless blocks it handed out are still out. A start while slot_count runs count is refused at
// once (limit_exceeded, no_free_slot); it never waits for one to end.
//
// Memory: while code runs on a ManagedThread, STXlib's allocator
// (memory.hpp) and STXlib's own C library's malloc (Windows) serve it from
// the thread's arena; a kill or a crash releases the arena whole. A block
// that leaves the thread (handed to another thread, posted, published)
// belongs in the process heap: open a ProcessHeapScope for it. A run that
// returns keeps such blocks alive: its slot stays taken, the supervisor
// taking their releases, until the last one comes back; then the arena is
// released and the slot freed. After a kill they are gone: their releases
// are dropped (late_releases_dropped) and a read of them faults. The
// slot's next runs cut their blocks past the killed run's, rotating across
// the slot's whole reserved arena, so such a release never frees a newer
// run's block at the same address until the arena wraps (back to its start
// only when the room left is less than the most any run of the slot cut;
// arena_wraps counts it). The window: after a wrap, a release of an
// escaped block whose address a newer run cut again, at a block's very
// start and with that block's epoch in its header, frees the newer block.
// It needs an escape (client misuse, of the class of a write outside the
// arena, which the ManagedThread does not guard against), and free(p)
// carries only the address, so it cannot be closed; a release dropped in a
// wrapped span is counted in late_releases_in_wrap.
// Allocations through the host's C library (malloc, the program's operator
// new) are not reclaimed by a kill.
//
// The ledger: every file, pipe end, socket and page mapping opened through
// STXlib on the thread is recorded, and closed at a kill. A handle the run
// hands to another thread to keep is opened under a ProcessHeapScope, as a
// block is. Not recorded: the Windows I/O layer's handles (io_windows.cpp)
// and anything opened through the host directly.
//
// Locks: a run holding a Mutex or RecursiveMutex is at no safe point, so it
// is never taken with one held. A crash while holding one marks it broken
// and lets it go;
// the next lock succeeds, and its ScopedLock reports torn (integrity()),
// as does every later one until a holder marks the state consistent. Only
// a caller that declares it cannot recover (ScopedLock(mutex,
// fail_if_torn)) fails fast. State shared with managed content goes under
// a RobustMutex, whose held span may include a safe point (a wait while
// holding it): a lock left held by a killed or crashed run is broken the
// same way. The locks are let go before the reclaimed hook runs, so the
// hook may take them. A library's own lock (Skia's SkMutex) is declared
// with a ForeignLockScope: no safe point while it is open.
//
// Preemption: safe points only (owner ruling, 2026-12-21). A run is taken
// to its root only where it is provably outside any lock: parked in an
// STXlib wait (a ConditionVariable wait, a sleep, a RobustMutex wait),
// inside a system call issued through STXlib (the blocking I/O edge; the
// late return lands in the root), at stop_point(), at heartbeat(), or at a
// poll the ManagedThread profile's pass put in content
// (src/core/managed_poll.hpp), and then only with no Mutex, no
// ForeignLockScope, no host lock the pass counted, no call into foreign
// code (code the profile did not instrument; content's own calls into
// STXlib are not foreign) and no STXlib critical section open. Nowhere else, on any host: the preempt (POSIX: a dedicated
// signal; Windows: a suspension) records the program counter and a stack
// sample for the diagnostics, and takes the run only inside a system call
// STXlib issued (POSIX: the handler jumps to the root; Windows: the call is
// cancelled, and its return takes the root). The web has no signals: its
// runs reach their roots at their safe points alone.
//
// The bounded abandon: a condemned run found outside every safe region is
// abandoned_unsafe at once (with its sample): let_go() is true, so its
// owner lets it go and nothing waits on it; when it next reaches a safe
// point, or returns, its own root reclaims its range as for a kill, and its
// state becomes killed. A run inside a region that has not come back after
// kill_limit is reported unkillable_abandoned, the same way.
//
// Crashes (SIGSEGV, SIGBUS, SIGILL and SIGFPE on POSIX; access violations,
// illegal instructions, integer division, stack overflow on Windows) are no
// safe point either: the faulting code may hold a host lock, and whether
// the fault lies in the content's own code with no foreign frame on the
// stack cannot be established reliably. A crashed run is abandoned: its
// STXlib locks are broken and let go, its state becomes crashed_abandoned,
// and its thread parks for the process's life; nothing of its range is
// reclaimed and its slot stays taken. A crash inside STXlib's own runtime
// (the allocator, the loader, the heap) ends the process: the runtime's
// shared state may be torn.
//
// Out of scope (owner ruling, 2026-12-20): content that writes outside its
// arena is none of STXlib's business; kernel locks are reported, never
// broken.
//
// Failure (STXC-EXC): start, instantiate and the diagnostics read are
// results; condemn and the destructor never fail and never wait.

#include "stxlib/clocks.hpp"
#include "stxlib/result.hpp"
#include "stxlib/thread_safety.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/types.hpp"

// A declared cancellation boundary in content compiled with the ManagedThread
// profile (stxlib_managed_profile; src/core/managed_poll.hpp): the function
// runs as foreign code. Its callers raise the foreign depth around the call,
// so no poll inside it (or in what it calls) acts, it is never inlined, and
// the profile's STXC pass does not ask that what it reaches be covered. A
// run condemned inside it is taken at the first poll after it returns; one
// that never returns gets the bounded abandon. It is an attribute, so it is
// a macro: a function declaration names it before its return type.
#if defined(__clang__)
#define STXLIB_MANAGED_BOUNDARY [[clang::annotate("stxlib.managed.boundary")]]
#else
#define STXLIB_MANAGED_BOUNDARY
#endif

namespace stxlib {

// Where a run is (closed: nothing else is representable).
enum class ManagedThreadState : u8 {
    // Made, not started.
    idle = 0,
    // The entry runs.
    running = 1,
    // Condemned: to be taken at its safe point.
    preempting = 2,
    // Taken back and reclaimed.
    killed = 3,
    // No longer reached: a crashed run is crashed_abandoned (8).
    crashed = 4,
    // Condemned inside a safe region, still there after kill_limit:
    // reported and let go, left to clean itself up through the same root
    // when its call returns.
    unkillable_abandoned = 5,
    // The entry returned; reclaimed.
    ended = 6,
    // Condemned outside every safe point: let go at once, reclaimed by its
    // own root (then killed) when it reaches a safe point or returns.
    abandoned_unsafe = 7,
    // Crashed: its STXlib locks broken, its thread parked; never reclaimed.
    crashed_abandoned = 8,
};

// Why a run left running (closed).
enum class ManagedThreadReason : u8 {
    none = 0,
    // The entry returned.
    returned = 1,
    // condemn() (also the owner's destruction while running).
    condemned = 2,
    // The run's deadline passed.
    deadline = 3,
    // The heartbeat budget passed without a heartbeat.
    heartbeat_missed = 4,
    // The thread crashed.
    crash = 5,
};

struct managed_thread_state_name_t final {
    [[nodiscard]] TextView operator()(ManagedThreadState state) const noexcept;
};
inline constexpr managed_thread_state_name_t managed_thread_state_name{};
struct managed_thread_reason_name_t final {
    [[nodiscard]] TextView operator()(ManagedThreadReason reason) const noexcept;
};
inline constexpr managed_thread_reason_name_t managed_thread_reason_name{};

// What a start may be refused for (the ErrorDetail code of an
// invalid_argument or limit_exceeded record).
enum class ManagedThreadFailure : u32 {
    no_entry = 1,
    // start on a ManagedThread that was started before.
    already_started = 2,
    // Every slot of the range is in use.
    no_free_slot = 3,
    // instantiate_managed_threads after the range was reserved.
    already_instantiated = 4,
    // A count or size outside the bounds below.
    configuration_out_of_range = 5,
    // A build whose state is private to its module (STXLIB_STATE_PRIVATE:
    // a guest inside another program): no ManagedThread runs there, and
    // none of its process-wide signal or exception handlers is installed
    // (owner ruling B, 2026-12-21: "no managedthread- we are ourselves the
    // interface for the shim").
    refused_in_guest = 6,
    // Instantiation: the host refused the exit mark's key (POSIX and the
    // web: pthread_key_create, its key table full; await_end), with the
    // host's code. Nothing was installed or reserved.
    exit_mark_refused = 7,
};

// The range's shape, fixed at instantiation.
struct ManagedThreadConfiguration final {
    u32 slot_count{0};
    // Bytes of address space per slot, a multiple of 1 MiB.
    u64 slot_bytes{0};
    // How long a condemned run may stay inside a safe region (a system call
    // that has not returned, a wait it cannot leave) before it is reported
    // unkillable_abandoned and let go.
    Duration kill_limit{Duration::milliseconds(2000)};
};

inline constexpr u32 maximum_managed_thread_slots = 256;
inline constexpr u64 minimum_managed_thread_slot_bytes = static_cast<u64>(4) << 20;
inline constexpr u64 maximum_managed_thread_slot_bytes = static_cast<u64>(64) << 30;

// The build's shape (CMakeLists.txt), used when nothing instantiated the
// range before the first start.
struct default_managed_thread_configuration_t final {
    [[nodiscard]] ManagedThreadConfiguration operator()() const noexcept;
};
inline constexpr default_managed_thread_configuration_t default_managed_thread_configuration{};

// Reserves the range and starts the supervisor: part of the program's
// instantiation (call it at start, before any ManagedThread). Refused once
// the range exists (already_instantiated), for a shape outside the bounds
// (configuration_out_of_range), or when the host refuses the reservation
// or the supervisor's thread (limit_exceeded with the host's code).
struct instantiate_managed_threads_t final {
    [[nodiscard]] OperationStatus operator()(const ManagedThreadConfiguration& configuration) const noexcept;
};
inline constexpr instantiate_managed_threads_t instantiate_managed_threads{};

// The budgets of one run. Zero means none.
struct ManagedThreadBudget final {
    // The run is condemned once this much time passed since its start.
    Duration deadline{};
    // The run is condemned once this much time passed since its last
    // heartbeat (ManagedThread::heartbeat) or its start on its own thread
    // (the time the host takes to begin that thread is not counted; the
    // deadline counts it).
    Duration heartbeat{};
    // The budget a ManagedCallBudget scope without its own takes.
    Duration call{};
};

// One blocking call that took longer than its budget ("given 100 ms, took
// 3600 s"), recorded when the call returns.
struct ManagedCallOverrun final {
    Duration budget{};
    Duration took{};
    // The scope's label (a static text), or empty.
    TextView label{};
};

inline constexpr usize managed_stack_sample_capacity = 16;
inline constexpr usize managed_overrun_capacity = 8;

// What the supervisor and the root recorded about a run (read with
// ManagedThread::diagnostics). Plain data; times are IntervalTime.
struct ManagedThreadDiagnostics final {
    ManagedThreadState state{ManagedThreadState::idle};
    ManagedThreadReason reason{ManagedThreadReason::none};
    IntervalTime started{};
    IntervalTime last_heartbeat{};
    IntervalTime condemned{};
    IntervalTime finished{};
    // CPU time the thread used, as the host last reported it.
    Duration cpu_time{};
    // At the preempt (or the crash): the program counter, the stack
    // pointer, and up to managed_stack_sample_capacity return addresses.
    uptr preempt_pc{0};
    uptr preempt_sp{0};
    u32 stack_sample_count{0};
    uptr stack_sample[managed_stack_sample_capacity]{};
    u32 preempt_attempts{0};
    // Windows: resumes the host refused (each retried at the next attempt).
    u32 resume_failures{0};
    // The arena: bytes handed out now, the most ever, and pages committed.
    u64 arena_bytes_in_use{0};
    u64 arena_bytes_peak{0};
    u64 arena_bytes_committed{0};
    // Releases of arena blocks that arrived after the arena was reclaimed
    // (an escape: the block should have come from a ProcessHeapScope).
    u64 late_releases_dropped{0};
    // Of those, the ones in a span the slot's arena wrapped over (addresses
    // an earlier run cut, cut again), and how often the slot wrapped.
    u64 late_releases_in_wrap{0};
    u32 arena_wraps{0};
    // The ledger: handles open now, opens refused because the ledger was
    // full (the open failed with limit_exceeded), and closed by the kill.
    u32 handles_held{0};
    u32 handles_refused{0};
    u32 handles_closed_at_kill{0};
    // Locks: RobustMutexes held now, and locks the kill or crash broke.
    u32 locks_held{0};
    u32 locks_broken{0};
    // The crash: the host's code (a signal number, or an NTSTATUS), the
    // faulting address and the program counter.
    i64 crash_code{0};
    uptr crash_address{0};
    uptr crash_pc{0};
    // The thread's end (await_end): 1 once the run's thread was marked gone
    // (POSIX and the web: its exit mark's last destructor pass; Windows: its
    // root's last act, the handle saying the rest), and the exit mark's
    // destructor passes so far. A thread whose passes stopped short is held
    // by its content's own key destructors (one that blocks or never ends);
    // its slot stays held, and neither the supervisor nor a start joins it.
    u32 thread_gone{0};
    u32 exit_passes{0};
    // Blocking calls over budget: the count, and the first
    // managed_overrun_capacity of them.
    u32 overrun_count{0};
    ManagedCallOverrun overruns[managed_overrun_capacity]{};
};

// One managed run, owned. Made, started, condemned and destroyed by one
// owning thread; diagnostics() and state() may be read from any thread
// while the owner keeps it.
// ic: stxlib::ManagedThread: generated from include/stxlib/managed_thread.ic.toml by tools/ic_declarations.py; edit the
// ic: declaration, not these lines. States: unstarted (initial), reclaimed. Observed by reclaimed(): unstarted false,
// ic: reclaimed true. Thread: any, unless a call says otherwise.
class ManagedThread final {
public:
    using Entry = void (*)(const StopSignal& stop, void* context) noexcept;

    ManagedThread() noexcept = default;
    // condemn(), then lets go: never waits. The run is reclaimed by the
    // supervisor and the root on their own.
    ~ManagedThread();
    ManagedThread(const ManagedThread&) = delete;
    ManagedThread& operator=(const ManagedThread&) = delete;
    ManagedThread(ManagedThread&& other) noexcept
        : slot_(other.slot_), generation_(other.generation_), reclaimed_(other.reclaimed_), abandoned_(other.abandoned_) {
        other.slot_ = no_slot;
    }
    ManagedThread& operator=(ManagedThread&& other) noexcept;

    // Starts `entry(stop, context)` on a fresh slot. The context is borrowed
    // until the run is reclaimed; at a kill the entry's frames are skipped,
    // so nothing they own is destroyed: the owner releases what it lent in
    // `reclaimed` (set_reclaimed), which runs once, on the run's own thread
    // (never the supervisor's), after the entry ends or is taken back. A
    // crashed_abandoned run never runs it: what it lent stays lent. Never
    // refused for want of a slot while fewer than slot_count runs count; a
    // slot whose run is done but not yet freed is freed by the start
    // itself. Never waits.
    // Refused: no entry (invalid_argument, no_entry), a second start
    // (invalid_argument, already_started), slot_count runs counting
    // (limit_exceeded, no_free_slot), the host refusing a slot's pages
    // (out_of_memory), the host refusing the thread (limit_exceeded with the
    // host's code).
    [[nodiscard]] OperationStatus start(Entry entry, void* context, const ManagedThreadBudget& budget) noexcept;

    // Runs once a run ends however it ends, before the arena goes, with the
    // context and the final state, after the run's locks were broken and let
    // go (a lock it takes may report torn). It must not block; everything it
    // allocates is the process heap's. Set before start.
    using Reclaimed = void (*)(void* context, ManagedThreadState state) noexcept;
    void set_reclaimed(Reclaimed reclaimed) noexcept { reclaimed_ = reclaimed; }

    // Runs once when the run is let go without reaching its root first:
    // crashed_abandoned, abandoned_unsafe or unkillable_abandoned, with the
    // context and that state. It is told by the supervisor (a thread of the
    // process, never the run's or a signal handler's), at the look that
    // decides the state or, for a crash, the look after it, so an owner
    // learns of every end whether or not the run reaches its root. A run
    // that reaches its root later still runs `reclaimed` after it (never
    // before, and never while it runs). It must not block; everything it
    // allocates is the process heap's. Set before start.
    using Abandoned = void (*)(void* context, ManagedThreadState state) noexcept;
    void set_abandoned(Abandoned abandoned) noexcept { abandoned_ = abandoned; }

    // Takes the run back: its stop signal is requested, the condemn is
    // raised in the run's poll words at once (so content built with the
    // ManagedThread profile meets it at its next poll), and the supervisor
    // preempts it at its next look. Never waits; idempotent; nothing for a
    // run that has ended.
    // ic: Admitted in unstarted, reclaimed.
    void condemn() noexcept;
    // Asks the entry to stop cooperatively (its StopSignal), no preempt.
    void request_stop() noexcept;

    [[nodiscard]] ManagedThreadState state() const noexcept;
    // True in killed and ended.
    // ic: Returns bool.
    [[nodiscard]] bool reclaimed() const noexcept;
    // True once the owner lets the run go: reclaimed, or abandoned
    // (abandoned_unsafe, unkillable_abandoned, crashed_abandoned). Nothing
    // waits on a run past this.
    [[nodiscard]] bool let_go() const noexcept;
    // Blocks until the run has ended for good and holds nothing of its
    // slot: its root ran (it returned, or was killed at a safe point, and was
    // reclaimed), its operating-system thread has ended, and its arena is
    // reclaimed, so letting go of this ManagedThread frees the slot at once.
    // "Ended" is the host's own report that the thread has finished: on
    // Windows its handle signalled, on POSIX and the web pthread_join
    // returned (run threads are joinable, and the join is the reap). By then
    // all of its thread-exit code has run, the C++ runtime's thread_local
    // destructors, every key destructor and DLL thread detach included, in
    // whatever order the host's C runtime keeps them, so what is said here
    // does not depend on that order.
    // The other reapers, the supervisor and a start, never wait on content:
    // on POSIX and the web they join a thread only once its exit mark says
    // it is gone. The mark is the last destructor pass of a key of the run's
    // own, which re-arms itself on every pass up to the host's last
    // (4 passes, POSIX's minimum PTHREAD_DESTRUCTOR_ITERATIONS, the value
    // glibc, musl, macOS and FreeBSD use; one fewer in a glibc
    // ThreadSanitizer build, whose own key ends the thread's sanitizer
    // state in the last pass); POSIX has no portable test for "no other key still holds a
    // value", so it does not stop sooner. Its mark comes after every other
    // key destructor that finishes in an earlier pass, and leaves only that
    // last pass's other destructors and the host's own teardown to the join.
    // A host that runs more passes leaves more of them after the mark,
    // the same gap wider. Content whose key destructor blocks (or whose
    // thread never ends) is never marked: its slot stays held, shown in diagnostics (thread_gone,
    // exit_passes), and only this owner's wait joins it. An owner on a plain
    // thread joins without the mark, since it waits on its own run anyway;
    // an owner on a ManagedThread waits for the mark in slices first, so it
    // stays condemnable, and a run never marked keeps it waiting. On Windows
    // every reaper waits on the handle, the supervisor and a start without
    // blocking.
    // A block still out once the thread has ended (handed to another
    // thread, or leaked by the content) is not waited for: await_end
    // returns, and the slot counts until the block comes back (Memory,
    // above), when the supervisor frees it. A run that crashed and was
    // abandoned: until it is abandoned; its thread parks, and its slot
    // counts for the process's life. A join, for an owner whose run said it
    // has nothing left but to return; a run that never returns is never
    // waited for here, but condemned (condemn, the destructor). A thread
    // that never ends after its root (on Windows, one that faults in a
    // thread_local destructor parks there for good) keeps this wait for
    // good too.
    // Never under the Windows loader lock: the run's thread ends only once
    // every DLL's thread detach has run under that lock, so await_end from
    // DllMain, from a static destructor run by FreeLibrary, from a thread
    // record's release callback (they run at DLL_THREAD_DETACH) or from a
    // thread_local destructor never returns. Nothing detects it.
    // On a ManagedThread itself the wait is a safe point, met at least
    // every 10 ms (each slice is one host wait), except while it joins: the
    // join comes after the exit mark, and lasts only for the rest of the
    // thread's exit. At once when nothing was started, and when the wait
    // was done before.
    void await_end() const noexcept;
    // A copy of what was recorded so far.
    [[nodiscard]] ManagedThreadDiagnostics diagnostics() const noexcept;

    // On the run's own thread: a heartbeat (resets the heartbeat budget),
    // and a safe point: a condemned run holding no lock is taken here (it
    // does not return). Nothing on any other thread.
    static void heartbeat() noexcept;
    // On the run's own thread: the cooperative stop check, a safe point as
    // heartbeat is; true when a stop was requested (request_stop). False
    // on any other thread.
    [[nodiscard]] static bool stop_point() noexcept;
    // Whether the calling thread is a ManagedThread's run.
    [[nodiscard]] static bool on_managed_thread() noexcept;

private:
    static constexpr u32 no_slot = 0xffffffffU;
    u32 slot_{no_slot};
    u32 generation_{0};
    Reclaimed reclaimed_{nullptr};
    Abandoned abandoned_{nullptr};
};

// Allocations made on a ManagedThread while one is open come from the
// process heap, not the arena: for anything handed to another thread. Opens
// and closes on one thread; nests. Nothing on other threads.
class ProcessHeapScope final {
public:
    ProcessHeapScope() noexcept;
    ~ProcessHeapScope();
    ProcessHeapScope(const ProcessHeapScope&) = delete;
    ProcessHeapScope& operator=(const ProcessHeapScope&) = delete;

private:
    bool counted_{false};
};

// A foreign library's own lock is held (Skia's SkMutex, through stx_skia's
// process-scope hooks): while one is open the run is at no safe point, so it
// is never taken with the lock held. Counted in the thread's foreign locks
// (src/core/managed_poll.hpp), with the host locks the profile's pass
// counts. Opens and closes on one thread; nests. Nothing on other threads.
class ForeignLockScope final {
public:
    ForeignLockScope() noexcept;
    ~ForeignLockScope();
    ForeignLockScope(const ForeignLockScope&) = delete;
    ForeignLockScope& operator=(const ForeignLockScope&) = delete;

private:
    bool counted_{false};
};

// A blocking call's budget on a ManagedThread (per-call budgets are
// diagnostics: they never condemn). On another thread it records nothing.
// A zero budget takes the run's ManagedThreadBudget::call.
class ManagedCallBudget final {
public:
    explicit ManagedCallBudget(Duration budget = Duration{}, TextView label = TextView{}) noexcept;
    ~ManagedCallBudget();
    ManagedCallBudget(const ManagedCallBudget&) = delete;
    ManagedCallBudget& operator=(const ManagedCallBudget&) = delete;

private:
    IntervalTime started_{};
    Duration budget_{};
    TextView label_{};
    bool counted_{false};
};

// ---- RobustMutex ----------------------------------------------------------

// A robust mutual-exclusion lock for state shared with managed content: its
// held span is preemptible, and a lock its holder left (killed or crashed)
// is broken. The next lock succeeds and says torn; it stays broken until a
// holder marks the state consistent (RobustLock::mark_consistent), so no
// acquirer can miss it. Not recursive; any thread may lock it.
// LockIntegrity is threads.hpp's.

class RobustLock;

class STXLIB_CAPABILITY("robust mutex") RobustMutex final {
public:
    RobustMutex() noexcept = default;
    ~RobustMutex() = default;
    RobustMutex(const RobustMutex&) = delete;
    RobustMutex& operator=(const RobustMutex&) = delete;

    // Blocks until held. The returned lock says whether the state is whole.
    [[nodiscard]] RobustLock lock() noexcept;
    // Whether a holder was taken back and nobody marked the state consistent.
    [[nodiscard]] bool broken() const noexcept;

private:
    friend class RobustLock;
    friend struct RobustMutexAccess;
    void unlock() noexcept;
    // 0 free, 1 held, 2 held with waiters (AtomicWord's word).
    u32 word_{0};
    // 1 once a holder was taken back, until marked consistent.
    u32 broken_{0};
    // The managed slot holding it plus one, 0 for none or an unmanaged holder.
    u32 holder_slot_{0};
};

// Holds a RobustMutex until destroyed or moved from.
class STXLIB_SCOPED_CAPABILITY RobustLock final {
public:
    RobustLock(RobustLock&& other) noexcept
        : mutex_(other.mutex_), integrity_(other.integrity_), consistent_(other.consistent_) {
        other.mutex_ = nullptr;
    }
    RobustLock& operator=(RobustLock&&) = delete;
    RobustLock(const RobustLock&) = delete;
    RobustLock& operator=(const RobustLock&) = delete;
    ~RobustLock() STXLIB_RELEASE();

    [[nodiscard]] LockIntegrity integrity() const noexcept { return integrity_; }
    [[nodiscard]] bool torn() const noexcept { return integrity_ == LockIntegrity::torn; }
    // The holder repaired (or discarded) the torn state: the mutex is whole
    // again from this release on.
    void mark_consistent() noexcept { consistent_ = true; }

private:
    friend class RobustMutex;
    RobustLock(RobustMutex& mutex, const LockIntegrity integrity) noexcept
        : mutex_(&mutex), integrity_(integrity), consistent_(integrity == LockIntegrity::whole) {}
    RobustMutex* mutex_{nullptr};
    LockIntegrity integrity_{LockIntegrity::whole};
    bool consistent_{true};
};

} // namespace stxlib
