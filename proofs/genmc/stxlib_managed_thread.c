// Weak-memory model check of ManagedThread's fifteen handshakes between the
// supervisor, the owner and the run (src/core/managed_thread.cpp; the
// fields are src/core/managed_slot.hpp's). Each scenario's `// copies:`
// lines name the definitions its steps copy (path#name); the record hashes
// those alone (tools/ic_declarations.py check_sources), so keep them in
// step.
//
// SCENARIO 1, the preempt against the thread's end (managed_thread.cpp
//   send_preempt, raise_poll_condemn and leave; managed_slot.hpp,
//   signalling and root_entered): the supervisor (or a condemner writing
//   the run's poll words) raises the signalling count (seq_cst), reads
//   root_entered (seq_cst), and only when it is 0 sends the preempt
//   (pthread_kill names the thread) or writes the thread's record; then
//   lowers the count. The run,
//   in finish, exchanges root_entered to 1 (seq_cst), and in leave waits
//   for signalling == 0 before it lets the thread end (thread_gone, from
//   its exit key's last destructor pass or leave itself, then the host
//   frees the thread). Property: a preempt is never sent to a
//   thread that has ended. -DBROKEN_RELAXED_HANDSHAKE makes the four
//   accesses relaxed (store buffering lets both sides miss the other).
// copies: src/core/managed_thread.cpp#send_preempt, src/core/managed_thread.cpp#raise_poll_condemn
// copies: src/core/managed_thread.cpp#await_signals, src/core/managed_thread.cpp#finish
// copies: src/core/managed_thread.cpp#leave
//
// SCENARIO 2, the slot's holders (drop_holder): the owner (the
//   ManagedThread's destructor) and the supervisor (the reap of a reclaimed
//   run) each clear their bit with one fetch_and; the one that clears the
//   last frees the slot and raises its generation. Property: the slot is
//   freed exactly once. -DBROKEN_LOAD_THEN_STORE clears the bit with a load
//   and a store (both see the other's bit, nobody frees).
// copies: src/core/managed_thread.cpp#drop_holder, src/core/managed_thread.cpp#ManagedThread::~ManagedThread
// copies: src/core/managed_thread.cpp#free_finished, src/core/managed_slot.hpp#owner_holds
// copies: src/core/managed_slot.hpp#run_holds
//
// SCENARIO 3, the condemn against the entry's return (condemn_slot and
//   settle): the condemner compare-exchanges state running -> preempting;
//   the run, after its entry returned, compare-exchanges running -> ended,
//   and otherwise ends as killed. Property: the run ends as ended exactly
//   when the condemn lost. -DBROKEN_PLAIN_STATE replaces both
//   compare-exchanges with a load and a store (both win).
// copies: src/core/managed_thread.cpp#condemn_slot, src/core/managed_thread.cpp#settle
//
// SCENARIO 4, a safe region against the bounded abandon (SafeRegion's
//   constructor, may_take, look_at; managed_slot.hpp, safe_depth): the
//   condemner exchanges condemned to 1 (condemn_slot) and the supervisor
//   then reads safe_depth, abandoning the run when it is 0; the run raises
//   safe_depth, then reads condemned and takes its root when it is set.
//   All four accesses seq_cst. Property: a run that parks inside a region
//   untaken is never also abandoned as outside every region (it is taken
//   there instead). -DBROKEN_RELAXED_REGION makes them relaxed.
// copies: src/core/managed_thread.cpp#SafeRegion::SafeRegion, src/core/managed_thread.cpp#may_take
// copies: src/core/managed_thread.cpp#take_at_safe_point, src/core/managed_thread.cpp#look_at
// copies: src/core/managed_thread.cpp#condemn_slot
//
// SCENARIO 5, the abandon against the take (look_at and settle): the
//   supervisor compare-exchanges state preempting -> abandoned_unsafe; the
//   run, at a safe point, reaches its root and stores killed. Property: a
//   run that reached its root ends killed, never abandoned.
//   -DBROKEN_PLAIN_ABANDON replaces the compare-exchange with a load and a
//   store.
// copies: src/core/managed_thread.cpp#look_at, src/core/managed_thread.cpp#settle
//
// SCENARIO 6, a late release against the arena's reclaim (arena_release
//   and reclaim_arena; managed_slot.hpp, releasers and closing): the
//   releaser counts itself in, reads closing and reads the block's header
//   only when it is 0; the reclaimer stores closing, reads releasers and
//   decommits (the header's page goes) only when it is 0. All four
//   accesses seq_cst. Property: no page goes while a release reads it.
//   -DBROKEN_RELAXED_ARENA makes the four relaxed.
// copies: src/core/managed_arena.cpp#arena_release, src/core/managed_arena.cpp#reclaim_arena
//
// SCENARIO 7, a RobustMutex broken by a root against its next taker
//   (break_locks, RobustMutexAccess::break_held, RobustMutex::lock): the
//   root stores broken (release) and exchanges the word to 0 (release);
//   the waiter exchanges the word to 2 (acquire) until it reads 0, then
//   reads broken (acquire). Property: the next holder of a lock a killed
//   run held finds it torn. -DBROKEN_RELAXED_BREAK makes them relaxed.
// copies: src/core/managed_thread.cpp#break_locks, src/core/managed_thread.cpp#break_held
// copies: src/core/managed_thread.cpp#RobustMutex::lock, include/stxlib/managed_thread.hpp#RobustMutex
//
// SCENARIO 8, a ledger entry closed by a root against its closer on
//   another thread (close_ledger, remove_entry, closed_by_reclaim): each
//   compare-exchanges the entry's kind from open (the root to
//   closed_by_root, the closer to deleted) and closes the handle only when
//   it won. Property: the handle is closed exactly once.
//   -DBROKEN_LEDGER_LOAD_THEN_STORE replaces both with a load and a store.
// copies: src/core/managed_thread.cpp#close_ledger, src/core/managed_thread.cpp#remove_entry
// copies: src/core/managed_thread.cpp#closed_by_reclaim
//
// SCENARIO 9, the owner's reclaimed hook against the slot's reuse (finish
//   and look_at's reap; the hook runs on the run's own root, never on the
//   supervisor): the root runs the hook (plain writes to what it was given)
//   and then stores reclaimed_done (seq_cst); the supervisor reaps (and the
//   slot is reused) only after it reads reclaimed_done (acquire). Property:
//   the reuse sees everything the hook did.
//   -DBROKEN_RELAXED_RECLAIMED makes both relaxed.
// copies: src/core/managed_thread.cpp#finish, src/core/managed_thread.cpp#look_at
// copies: src/core/managed_thread.cpp#free_finished
//
// SCENARIO 10, the poll words' registration against a condemn (run_slot
//   and raise_poll_condemn): the run stores poll_words, then reads
//   condemned and raises its own word when set; the condemner exchanges
//   condemned to 1, then reads poll_words and raises the word through it.
//   All four accesses seq_cst. Property: the run's poll word ends raised.
//   -DBROKEN_RELAXED_REGISTER makes them relaxed.
// copies: src/core/managed_thread.cpp#managed_backend::run_slot, src/core/managed_thread.cpp#raise_poll_condemn
// copies: src/core/managed_thread.cpp#condemn_slot
//
// SCENARIO 11, the preempt against the owner's hook (managed_thread.cpp
//   send_preempt and finish): as scenario 1, with the root's first wait for
//   signalling == 0, before its cleanup. Property: no preempt is sent once
//   the hook may run (on Windows it would cancel the hook's system call).
//   -DBROKEN_NO_WAIT leaves that wait out.
// copies: src/core/managed_thread.cpp#send_preempt, src/core/managed_thread.cpp#finish
// copies: src/core/managed_thread.cpp#await_signals
//
// SCENARIO 12, starts against a slot's release and reuse
//   (managed_thread.cpp ManagedThread::start, take_slot, take_free,
//   reset_slot, free_finished, drop_holder, look_at and
//   ManagedThread::~ManagedThread; managed_slot.hpp, the holders bits):
//   the slot's run returned with a block out and was reclaimed
//   (reclaimed_done), its thread is gone and the block is back; its owner,
//   the supervisor and two starts race. The owner drops its hold; the
//   supervisor looks twice (free_finished when it reads reclaimed_done);
//   each start takes the slot if it is free, or frees it itself when only
//   the run's and the arena's holds are left and nobody else is freeing
//   it, and else is refused at once. A start that takes the slot resets
//   it (phase starting, reclaimed_done and thread_gone 0), publishes its
//   holders (release) and goes live (release). Properties: at most one
//   start takes the slot; the old run's last steps (the arena's reclaim,
//   the thread's reap, the slot's free) run once each, and a look at the
//   reused slot never takes them again for the new run (its holds stay);
//   once everyone is done the slot is free, or held by the new run alone.
//   -DBROKEN_NO_CLAIM takes the steps without freeing_holds (both
//   reclaim); -DBROKEN_RELAXED_START publishes the new run's holders
//   relaxed (a later look reads them with the old run's phase,
//   reclaimed_done and thread_gone, and reaps the new run).
// copies: src/core/managed_thread.cpp#ManagedThread::start, src/core/managed_thread.cpp#take_slot
// copies: src/core/managed_thread.cpp#take_free, src/core/managed_thread.cpp#reset_slot
// copies: src/core/managed_thread.cpp#free_finished, src/core/managed_thread.cpp#drop_holder
// copies: src/core/managed_thread.cpp#look_at, src/core/managed_thread.cpp#ManagedThread::~ManagedThread
// copies: src/core/managed_arena.cpp#drain_remote, src/core/managed_arena.cpp#reclaim_arena
// copies: src/core/managed_slot.hpp#owner_holds, src/core/managed_slot.hpp#run_holds
// copies: src/core/managed_slot.hpp#arena_holds, src/core/managed_slot.hpp#freeing_holds
//
// SCENARIO 13, a slot's first take against the supervisor's look
//   (managed_thread.cpp take_free, supervise and look_at; managed_arena.cpp
//   slot_built): the slot was never used, so its control pages are not
//   committed. The start takes it (its generation 0 -> 1), commits and
//   makes the Slot (its writes, modelled relaxed), and stores the slot's
//   built flag (release); the supervisor reads the flag (acquire) and reads
//   the Slot only when it is set. A first take whose control-page commit
//   is refused (faults::commit_pages, the host's or the fault plan's
//   refusal) gives the slot back unbuilt (its generation 1 -> 2, release)
//   before it makes anything; a second start then takes it (2 -> 3) and
//   builds it. Properties: the supervisor never reads a Slot that was not
//   made; no two takers hold the slot at once; the Slot is made at most
//   once. -DBROKEN_RELAXED_BUILT stores the flag relaxed.
// copies: src/core/managed_thread.cpp#take_free, src/core/managed_thread.cpp#supervise
// copies: src/core/managed_arena.cpp#slot_built
//
// SCENARIO 14, an owner's wait for its run's thread against the
//   supervisor's looks (managed_thread.cpp ManagedThread::await_end,
//   await_run_gone, gone_step, take_last_steps, free_finished, drop_holder,
//   look_at, sample_cpu_time (another holder of the claim, as a look),
//   mark_gone and ManagedThread::~ManagedThread; the backends' exit_pass,
//   await_gone and reap): the run's root is done
//   (reclaimed_done) with a block out (arena_holds). Its thread is then
//   marked gone (thread_gone, from its exit key's last destructor pass),
//   and only after that gives the block back (a destructor of that last
//   pass that runs after the mark, which no host orders against), then ends
//   (the host's report: the join returns, the handle is signalled). The
//   owner awaits, then lets go; the supervisor looks twice. A taker of the
//   last steps claims freeing_holds, reaps the thread once it is marked
//   gone (the owner waits for the mark first; the reap joins, so it waits
//   for the end), then drains and reclaims the arena when nothing is out.
//   The owner loops as await_run_gone does: while the run's hold or
//   another taker's claim is set, a step, or, when its claim fails, a wait
//   until the claim is dropped. Properties: the thread is reaped (joined,
//   the handle closed) exactly once, never while the owner waits on it;
//   the arena is reclaimed exactly once; when the owner's wait returns the
//   run holds nothing (neither the run's nor the arena's hold), whatever
//   the order of the block's release against the mark; the slot is freed
//   exactly once, by the owner's let-go at the latest.
//   -DBROKEN_WAIT_UNCLAIMED waits and reaps without the claim (the
//   supervisor reaps under the owner's wait, or both reap and reclaim).
// copies: src/core/managed_thread.cpp#ManagedThread::await_end, src/core/managed_thread.cpp#await_run_gone
// copies: src/core/managed_thread.cpp#gone_step, src/core/managed_thread.cpp#take_last_steps
// copies: src/core/managed_thread.cpp#free_finished, src/core/managed_thread.cpp#drop_holder
// copies: src/core/managed_thread.cpp#look_at, src/core/managed_thread.cpp#leave
// copies: src/core/managed_thread.cpp#mark_gone, src/hosted/posix/managed_thread_posix.cpp#exit_pass
// copies: src/core/managed_thread.cpp#ManagedThread::~ManagedThread
// copies: src/hosted/windows/managed_thread_windows.cpp#await_gone, src/hosted/windows/managed_thread_windows.cpp#reap
// copies: src/hosted/posix/managed_thread_posix.cpp#await_gone, src/hosted/posix/managed_thread_posix.cpp#reap
// copies: src/hosted/emscripten/managed_thread_emscripten.cpp#exit_pass, src/hosted/emscripten/managed_thread_emscripten.cpp#await_gone
// copies: src/hosted/emscripten/managed_thread_emscripten.cpp#reap, src/core/managed_thread.cpp#sample_cpu_time
//
// SCENARIO 15, the owner's abandon notice against the root's reclaim
//   (managed_thread.cpp tell_abandoned, look_at, finish, reset_slot and
//   ManagedThread::start; managed_slot.hpp, abandoned_word): the
//   supervisor gives the run up (its look_at) while the run reaches its
//   root (finish), the race the word exists for. The supervisor claims the
//   word 0 -> 1 (acq_rel), tells the owner (the abandoned hook), stores 2
//   (release) and wakes the word (atomic_wait_backend::wake_all). The
//   root claims the word 0 -> 2 (acq_rel); when that fails, while it reads
//   1 (acquire) it sleeps on the word (atomic_wait_backend::wait: compare
//   and sleep as one step, against the wake), then runs the owner's
//   reclaimed hook. The host's wait is modelled as the kernel's: the
//   comparison and the sleep, and the wake's look for sleepers, each under
//   one bucket lock. A root that sleeps stops its thread there; main
//   checks that it was woken and, joined, runs the rest of its finish.
//   Properties: the notice is told at most once, and exactly when the
//   supervisor's claim came first; the two hooks never overlap and the
//   abandoned one ends before the reclaimed one begins; a root that sleeps
//   is woken. -DBROKEN_NO_WAKE leaves the wake out (the root sleeps for
//   good); -DBROKEN_RELAXED_TOLD stores the 2 relaxed (the reclaimed hook
//   may begin before the abandoned one is seen to end).
// copies: src/core/managed_thread.cpp#tell_abandoned, src/core/managed_thread.cpp#look_at
// copies: src/core/managed_thread.cpp#finish, src/core/managed_thread.cpp#reset_slot
// copies: src/core/managed_thread.cpp#ManagedThread::start
//
// Run (GenMC 0.20; the compiler's arguments follow "--"):
//   genmc -- -DSCENARIO=1 proofs/genmc/stxlib_managed_thread.c
// and SCENARIO=2 to 15, and each broken variant with its scenario. The
// runs are recorded by tools/ic_record_run.py (tools/ic/model_checks.toml).

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

#if defined(BROKEN_RELAXED_HANDSHAKE) || defined(BROKEN_RELAXED_REGION) || defined(BROKEN_RELAXED_ARENA) || \
    defined(BROKEN_RELAXED_REGISTER)
#define HANDSHAKE memory_order_relaxed
#else
#define HANDSHAKE memory_order_seq_cst
#endif

#if defined(BROKEN_RELAXED_BREAK)
#define RELEASING memory_order_relaxed
#define ACQUIRING memory_order_relaxed
#elif defined(BROKEN_RELAXED_RECLAIMED)
#define RELEASING memory_order_relaxed
#define ACQUIRING memory_order_relaxed
#else
#define RELEASING memory_order_release
#define ACQUIRING memory_order_acquire
#endif

#if SCENARIO == 1

static atomic_int signalling;
static atomic_int root_entered;
static atomic_int thread_freed;
static atomic_int sent;

static void* supervisor(void* argument) {
    (void)argument;
    atomic_fetch_add_explicit(&signalling, 1, HANDSHAKE);
    if (atomic_load_explicit(&root_entered, HANDSHAKE) == 0) {
        // pthread_kill(words.thread), or the poll words' condemn: the
        // thread must still exist.
        assert(atomic_load_explicit(&thread_freed, memory_order_relaxed) == 0);
        atomic_store_explicit(&sent, 1, memory_order_relaxed);
    }
    atomic_fetch_sub_explicit(&signalling, 1, HANDSHAKE);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // finish: root_entered.exchange(1).
    atomic_exchange_explicit(&root_entered, 1, HANDSHAKE);
    // leave: wait until no preempt is being sent.
    while (atomic_load_explicit(&signalling, HANDSHAKE) != 0) {
    }
    // thread_gone, then the host ends the thread and frees it.
    atomic_store_explicit(&thread_freed, 1, memory_order_relaxed);
    return 0;
}

#elif SCENARIO == 11

static atomic_int signalling;
static atomic_int root_entered;
static atomic_int in_hook;

static void* supervisor(void* argument) {
    (void)argument;
    atomic_fetch_add_explicit(&signalling, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&root_entered, memory_order_seq_cst) == 0) {
        // CancelSynchronousIo: the thread's call must still be the run's.
        assert(atomic_load_explicit(&in_hook, memory_order_relaxed) == 0);
    }
    atomic_fetch_sub_explicit(&signalling, 1, memory_order_seq_cst);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // finish: root_entered.exchange(1), then await_signals.
    atomic_exchange_explicit(&root_entered, 1, memory_order_seq_cst);
#if !defined(BROKEN_NO_WAIT)
    while (atomic_load_explicit(&signalling, memory_order_seq_cst) != 0) {
    }
#endif
    // The owner's reclaimed hook.
    atomic_store_explicit(&in_hook, 1, memory_order_relaxed);
    return 0;
}

#elif SCENARIO == 2

#define OWNER_HOLDS 1u
#define RUN_HOLDS 2u

static atomic_uint holders = OWNER_HOLDS | RUN_HOLDS;
static atomic_int frees;
static atomic_uint generation;

static void drop_holder(const unsigned bit) {
#if defined(BROKEN_LOAD_THEN_STORE)
    const unsigned previous = atomic_load_explicit(&holders, memory_order_acquire);
    atomic_store_explicit(&holders, previous & ~bit, memory_order_release);
#else
    const unsigned previous = atomic_fetch_and_explicit(&holders, ~bit, memory_order_acq_rel);
#endif
    if ((previous & ~bit) != 0) return;
    atomic_fetch_add_explicit(&frees, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&generation, 1, memory_order_acq_rel);
}

static void* supervisor(void* argument) {
    (void)argument;
    drop_holder(RUN_HOLDS);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // The owner's destructor.
    drop_holder(OWNER_HOLDS);
    return 0;
}

#elif SCENARIO == 3

#define RUNNING 1
#define PREEMPTING 2
#define KILLED 3
#define ENDED 6

static atomic_int state = RUNNING;
static int condemn_won;
static int final_state;

static int claim(const int to) {
#if defined(BROKEN_PLAIN_STATE)
    if (atomic_load_explicit(&state, memory_order_acquire) != RUNNING) return 0;
    atomic_store_explicit(&state, to, memory_order_release);
    return 1;
#else
    int expected = RUNNING;
    return atomic_compare_exchange_strong_explicit(&state, &expected, to, memory_order_acq_rel, memory_order_acquire);
#endif
}

static void* supervisor(void* argument) {
    (void)argument;
    // condemn_slot.
    condemn_won = claim(PREEMPTING);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // settle(slot, ended).
    final_state = claim(ENDED) ? ENDED : KILLED;
    return 0;
}

#elif SCENARIO == 4

static atomic_int condemned;
static atomic_int safe_depth;
static int saw_region;
static int took;

static void* supervisor(void* argument) {
    (void)argument;
    // condemn_slot.
    atomic_exchange_explicit(&condemned, 1, HANDSHAKE);
    // look_at: outside every region, abandoned at once.
    saw_region = atomic_load_explicit(&safe_depth, HANDSHAKE) != 0;
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // SafeRegion's constructor: the depth, then the safe point.
    atomic_fetch_add_explicit(&safe_depth, 1, HANDSHAKE);
    took = atomic_load_explicit(&condemned, HANDSHAKE) != 0;
    // Untaken: the run parks inside the region.
    return 0;
}

#elif SCENARIO == 5

#define PREEMPTING 2
#define KILLED 3
#define ABANDONED_UNSAFE 7

static atomic_int state = PREEMPTING;

static void* supervisor(void* argument) {
    (void)argument;
    // look_at: the bounded abandon.
#if defined(BROKEN_PLAIN_ABANDON)
    if (atomic_load_explicit(&state, memory_order_acquire) == PREEMPTING) {
        atomic_store_explicit(&state, ABANDONED_UNSAFE, memory_order_release);
    }
#else
    int expected = PREEMPTING;
    atomic_compare_exchange_strong_explicit(&state, &expected, ABANDONED_UNSAFE, memory_order_acq_rel,
                                            memory_order_acquire);
#endif
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // take_at_safe_point, then finish's settle(slot, killed).
    atomic_store_explicit(&state, KILLED, memory_order_release);
    return 0;
}

#elif SCENARIO == 6

static atomic_int releasers;
static atomic_int closing;
// The block's header, in a page the reclaim decommits (0 once it went).
static atomic_int header = 1;

static void* supervisor(void* argument) {
    (void)argument;
    // reclaim_arena(wait = false): the claim, then no release in progress.
    atomic_store_explicit(&closing, 1, HANDSHAKE);
    if (atomic_load_explicit(&releasers, HANDSHAKE) != 0) return 0;
    // decommit.
    atomic_store_explicit(&header, 0, memory_order_relaxed);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // arena_release, from another thread, of a block of the run's.
    atomic_fetch_add_explicit(&releasers, 1, HANDSHAKE);
    if (atomic_load_explicit(&closing, HANDSHAKE) == 0) {
        // release_claimed reads the header.
        assert(atomic_load_explicit(&header, memory_order_relaxed) == 1);
    }
    atomic_fetch_sub_explicit(&releasers, 1, HANDSHAKE);
    return 0;
}

#elif SCENARIO == 7

// Held by the killed run.
static atomic_uint word = 1u;
static atomic_uint broken;

static void* supervisor(void* argument) {
    (void)argument;
    // The killed run's root: break_locks, break_held.
    atomic_store_explicit(&broken, 1u, RELEASING);
    atomic_exchange_explicit(&word, 0u, RELEASING);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // Another thread's RobustMutex::lock, waiting for the word.
    while (atomic_exchange_explicit(&word, 2u, ACQUIRING) != 0u) {
    }
    // The lock reports torn.
    assert(atomic_load_explicit(&broken, ACQUIRING) == 1u);
    return 0;
}

#elif SCENARIO == 8

#define ENTRY_OPEN 1
#define ENTRY_DELETED 0xff
#define ENTRY_CLOSED_BY_ROOT 0xfe

static atomic_int kind = ENTRY_OPEN;
static atomic_int closes;

static int claim_entry(const int to) {
#if defined(BROKEN_LEDGER_LOAD_THEN_STORE)
    if (atomic_load_explicit(&kind, memory_order_acquire) != ENTRY_OPEN) return 0;
    atomic_store_explicit(&kind, to, memory_order_release);
    return 1;
#else
    int expected = ENTRY_OPEN;
    return atomic_compare_exchange_strong_explicit(&kind, &expected, to, memory_order_acq_rel, memory_order_acquire);
#endif
}

static void* supervisor(void* argument) {
    (void)argument;
    // The root's close_ledger.
    if (claim_entry(ENTRY_CLOSED_BY_ROOT)) atomic_fetch_add_explicit(&closes, 1, memory_order_relaxed);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // ledger_closed on another thread: remove_entry, else closed_by_reclaim
    // (the entry is the root's: the caller does not close).
    if (claim_entry(ENTRY_DELETED)) atomic_fetch_add_explicit(&closes, 1, memory_order_relaxed);
    return 0;
}

#elif SCENARIO == 9

#if defined(BROKEN_RELAXED_RECLAIMED)
#define RECLAIMED_STORE memory_order_relaxed
#else
#define RECLAIMED_STORE memory_order_seq_cst
#endif

static atomic_int reclaimed_done;
// What the owner's hook was given (its context): 1 until the hook ran.
static atomic_int hook_context = 1;

static void* supervisor(void* argument) {
    (void)argument;
    // look_at's reap, then drop_holder and reset_slot: the slot is reused.
    if (atomic_load_explicit(&reclaimed_done, ACQUIRING) == 0) return 0;
    assert(atomic_load_explicit(&hook_context, memory_order_relaxed) == 2);
    atomic_store_explicit(&hook_context, 0, memory_order_relaxed);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // finish: the owner's hook, on the run's own root.
    atomic_store_explicit(&hook_context, 2, memory_order_relaxed);
    atomic_store_explicit(&reclaimed_done, 1, RECLAIMED_STORE);
    return 0;
}

#elif SCENARIO == 10

static atomic_int condemned;
// 0 until the run registers its record (poll_words).
static atomic_int registered;
static atomic_int word;

static void* supervisor(void* argument) {
    (void)argument;
    // condemn_slot, then raise_poll_condemn.
    atomic_exchange_explicit(&condemned, 1, HANDSHAKE);
    if (atomic_load_explicit(&registered, HANDSHAKE) != 0) atomic_store_explicit(&word, 1, memory_order_relaxed);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // run_slot: the registration, then the flag.
    atomic_store_explicit(&registered, 1, HANDSHAKE);
    if (atomic_load_explicit(&condemned, HANDSHAKE) != 0) atomic_store_explicit(&word, 1, memory_order_relaxed);
    return 0;
}

#elif SCENARIO == 12

#define OWNER_HOLDS 1u
#define RUN_HOLDS 2u
#define ARENA_HOLDS 4u
#define FREEING_HOLDS 8u
#define PHASE_FREE 0
#define PHASE_STARTING 1
#define PHASE_LIVE 2

#if defined(BROKEN_RELAXED_START)
#define PUBLISHING memory_order_relaxed
#else
#define PUBLISHING memory_order_release
#endif

// The old run: reclaimed, its thread gone (reap succeeds while thread_gone
// is 1), its block back (the drain finds in_use 0).
static atomic_uint holders = OWNER_HOLDS | RUN_HOLDS | ARENA_HOLDS;
static atomic_int phase = PHASE_LIVE;
static atomic_int reclaimed_done = 1;
static atomic_int thread_gone = 1;
// The registry's generation: odd while the slot is taken.
static atomic_uint generation = 1u;
static atomic_int reclaims;
static atomic_int reaps;
static atomic_int frees;
static int started_a;
static int started_b;

static int drop_holder(const unsigned bit) {
    const unsigned previous = atomic_fetch_and_explicit(&holders, ~bit, memory_order_acq_rel);
    if ((previous & bit) == 0) return 0;
    if ((previous & ~bit) != 0) return 0;
    atomic_store_explicit(&phase, PHASE_FREE, memory_order_release);
    atomic_fetch_add_explicit(&frees, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&generation, 1u, memory_order_acq_rel);
    return 1;
}

static int free_finished(void) {
    unsigned seen = atomic_load_explicit(&holders, memory_order_acquire);
#if defined(BROKEN_NO_CLAIM)
    if ((seen & (RUN_HOLDS | ARENA_HOLDS)) == 0) return 0;
#else
    do {
        if ((seen & FREEING_HOLDS) != 0 || (seen & (RUN_HOLDS | ARENA_HOLDS)) == 0) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&holders, &seen, seen | FREEING_HOLDS, memory_order_acq_rel,
                                                    memory_order_acquire));
#endif
    const int finished = atomic_load_explicit(&phase, memory_order_acquire) == PHASE_LIVE &&
                         atomic_load_explicit(&reclaimed_done, memory_order_acquire) != 0;
    int freed = 0;
    if (finished && (seen & ARENA_HOLDS) != 0) {
        // drain_remote, in_use 0, reclaim_arena.
        atomic_fetch_add_explicit(&reclaims, 1, memory_order_relaxed);
        freed = drop_holder(ARENA_HOLDS) || freed;
    }
    if (finished && (seen & RUN_HOLDS) != 0 && atomic_load_explicit(&thread_gone, memory_order_acquire) != 0) {
        // reap (Windows: the handle is closed here).
        atomic_fetch_add_explicit(&reaps, 1, memory_order_relaxed);
        freed = drop_holder(RUN_HOLDS) || freed;
    }
#if !defined(BROKEN_NO_CLAIM)
    freed = drop_holder(FREEING_HOLDS);
#endif
    return freed;
}

static int take_free(void) {
    unsigned seen = atomic_load_explicit(&generation, memory_order_acquire);
    if ((seen & 1u) != 0) return 0;
    if (!atomic_compare_exchange_strong_explicit(&generation, &seen, seen + 1u, memory_order_acq_rel,
                                                 memory_order_acquire)) {
        return 0;
    }
    // reset_slot, then start's own stores; live last.
    atomic_store_explicit(&holders, 0u, memory_order_relaxed);
    atomic_store_explicit(&reclaimed_done, 0, memory_order_relaxed);
    atomic_store_explicit(&thread_gone, 0, memory_order_relaxed);
    atomic_store_explicit(&phase, PHASE_STARTING, memory_order_relaxed);
    atomic_store_explicit(&holders, OWNER_HOLDS | RUN_HOLDS, PUBLISHING);
    atomic_store_explicit(&phase, PHASE_LIVE, memory_order_release);
    return 1;
}

// ManagedThread::start's take (take_slot): no wait anywhere.
static int start(void) {
    if (take_free()) return 1;
    const unsigned seen = atomic_load_explicit(&holders, memory_order_acquire);
    if (seen == 0 || (seen & (OWNER_HOLDS | FREEING_HOLDS)) != 0) return 0;
    if (free_finished()) return take_free();
    return 0;
}

static void look(void) {
    if (atomic_load_explicit(&reclaimed_done, memory_order_acquire) != 0) free_finished();
}

static void* supervisor(void* argument) {
    (void)argument;
    look();
    look();
    return 0;
}

static void* owner(void* argument) {
    (void)argument;
    // ~ManagedThread.
    drop_holder(OWNER_HOLDS);
    return 0;
}

static void* start_a(void* argument) {
    (void)argument;
    started_a = start();
    return 0;
}

static void* start_b(void* argument) {
    (void)argument;
    started_b = start();
    return 0;
}

#elif SCENARIO == 13

#if defined(BROKEN_RELAXED_BUILT)
#define BUILT memory_order_relaxed
#else
#define BUILT memory_order_release
#endif

// The Slot's first field the supervisor reads (its phase); -1 stands for
// pages not committed, a value no made Slot holds. Relaxed atomic, so the
// broken variant shows as the assertion rather than as a data race.
static atomic_int slot_phase = -1;
static atomic_uint generation = 0u;
static atomic_uint built = 0u;
static int read_unmade;
// Takers holding the slot now, the most seen at once, and Slots made.
static atomic_int holding;
static atomic_int most_holding;
static atomic_int made;

// take_free's claim of an even generation (the slot is free).
static int claim(unsigned* const taken) {
    unsigned seen = atomic_load_explicit(&generation, memory_order_acquire);
    if ((seen & 1u) != 0) return 0;
    if (!atomic_compare_exchange_strong_explicit(&generation, &seen, seen + 1u, memory_order_acq_rel,
                                                 memory_order_acquire)) {
        return 0;
    }
    const int now = atomic_fetch_add_explicit(&holding, 1, memory_order_relaxed) + 1;
    if (now > atomic_load_explicit(&most_holding, memory_order_relaxed)) {
        atomic_store_explicit(&most_holding, now, memory_order_relaxed);
    }
    *taken = seen + 1u;
    return 1;
}

static void* supervisor(void* argument) {
    (void)argument;
    // supervise: slot_built, then look_at.
    if (atomic_load_explicit(&built, memory_order_acquire) != 0u) {
        if (atomic_load_explicit(&slot_phase, memory_order_relaxed) == -1) read_unmade = 1;
    }
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // take_free: a take that finds the slot unbuilt builds it.
    unsigned taken = 0u;
    if (!claim(&taken)) return 0;
    if (atomic_load_explicit(&built, memory_order_acquire) == 0u) {
        atomic_fetch_add_explicit(&made, 1, memory_order_relaxed);
        atomic_store_explicit(&slot_phase, 0, memory_order_relaxed);
        atomic_store_explicit(&built, 1u, BUILT);
    }
    atomic_fetch_sub_explicit(&holding, 1, memory_order_relaxed);
    return 0;
}

static void* refused(void* argument) {
    (void)argument;
    // take_free with the control pages' commit refused: nothing made, the
    // slot given back unbuilt (generation seen + 2, release).
    unsigned taken = 0u;
    if (!claim(&taken)) return 0;
    if (atomic_load_explicit(&built, memory_order_acquire) != 0u) {
        atomic_fetch_sub_explicit(&holding, 1, memory_order_relaxed);
        return 0;
    }
    atomic_fetch_sub_explicit(&holding, 1, memory_order_relaxed);
    atomic_store_explicit(&generation, taken + 1u, memory_order_release);
    return 0;
}

#elif SCENARIO == 15

#if defined(BROKEN_RELAXED_TOLD)
#define TOLD memory_order_relaxed
#else
#define TOLD memory_order_release
#endif

// abandoned_word: 0 untold, 1 being told, 2 closed.
static atomic_uint word;
// The host's wait: its bucket lock, a sleeper on the word, and its wake.
static pthread_mutex_t bucket = PTHREAD_MUTEX_INITIALIZER;
static atomic_int asleep;
static atomic_int woken;
// The hooks: inside the abandoned one, times told, the reclaimed one run.
static atomic_int in_abandoned;
static atomic_int told;
static atomic_int reclaimed_ran;
static atomic_int closed_first;

// atomic_wait_backend::wait(word, expected): compares and sleeps as one
// step against the wake. Returns 1 when the caller sleeps.
static int host_wait(const unsigned expected) {
    pthread_mutex_lock(&bucket);
    int sleeps = 0;
    if (atomic_load_explicit(&word, memory_order_relaxed) == expected) {
        atomic_store_explicit(&asleep, 1, memory_order_relaxed);
        sleeps = 1;
    }
    pthread_mutex_unlock(&bucket);
    return sleeps;
}

// atomic_wait_backend::wake_all(word).
static void host_wake(void) {
    pthread_mutex_lock(&bucket);
    if (atomic_load_explicit(&asleep, memory_order_relaxed) != 0) {
        atomic_store_explicit(&woken, 1, memory_order_relaxed);
    }
    pthread_mutex_unlock(&bucket);
}

// finish, from the word's 2 on: the owner's reclaimed hook.
static void reclaimed_hook(void) {
    assert(atomic_load_explicit(&in_abandoned, memory_order_relaxed) == 0);
    atomic_store_explicit(&reclaimed_ran, 1, memory_order_relaxed);
}

static void* supervisor(void* argument) {
    (void)argument;
    // look_at, then tell_abandoned.
    unsigned untold = 0u;
    if (!atomic_compare_exchange_strong_explicit(&word, &untold, 1u, memory_order_acq_rel,
                                                 memory_order_acquire)) {
        return 0;
    }
    atomic_store_explicit(&in_abandoned, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&told, 1, memory_order_relaxed);
    assert(atomic_load_explicit(&reclaimed_ran, memory_order_relaxed) == 0);
    atomic_store_explicit(&in_abandoned, 0, memory_order_relaxed);
    atomic_store_explicit(&word, 2u, TOLD);
#if !defined(BROKEN_NO_WAKE)
    host_wake();
#endif
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // finish: close the word, or wait out a notice being told.
    unsigned untold = 0u;
    if (atomic_compare_exchange_strong_explicit(&word, &untold, 2u, memory_order_acq_rel,
                                                memory_order_acquire)) {
        atomic_store_explicit(&closed_first, 1, memory_order_relaxed);
    } else {
        // The loop's one turn: a read of 1 sleeps, unless the comparison
        // under the bucket lock already sees 2. GenMC bounds no loop here.
        if (atomic_load_explicit(&word, memory_order_acquire) == 1u) {
            if (host_wait(1u)) return 0;
            // The comparison saw the 2: the loop's next read takes it.
            assert(atomic_load_explicit(&word, memory_order_acquire) == 2u);
        }
    }
    reclaimed_hook();
    return 0;
}

#elif SCENARIO == 14

#define OWNER_HOLDS 1u
#define RUN_HOLDS 2u
#define ARENA_HOLDS 4u
#define FREEING_HOLDS 8u

// The run's root is done, a block still out; its thread has not ended.
static atomic_uint holders = OWNER_HOLDS | RUN_HOLDS | ARENA_HOLDS;
static atomic_int reclaimed_done = 1;
// The arena's in_use: the thread_local destructor's release brings it to 0.
static atomic_int in_use = 1;
// thread_gone (the exit mark), and the host's report of the end.
static atomic_int thread_gone;
static atomic_int thread_ended;
// The owner is inside the backend's wait on the thread (await_gone).
static atomic_int waiting;
static atomic_int reaps;
static atomic_int closed_under_wait;
static atomic_int reclaims;
static atomic_int frees;
static unsigned held_after_wait;

static int drop_holder(const unsigned bit) {
    const unsigned previous = atomic_fetch_and_explicit(&holders, ~bit, memory_order_acq_rel);
    if ((previous & bit) == 0) return 0;
    if ((previous & ~bit) != 0) return 0;
    atomic_fetch_add_explicit(&frees, 1, memory_order_relaxed);
    return 1;
}

// reap: once marked gone, the join (or the handle's wait) until the end,
// then the handle closed.
static void reap_if_gone(const unsigned seen) {
    if ((seen & RUN_HOLDS) == 0) return;
    if (atomic_load_explicit(&thread_gone, memory_order_acquire) == 0) return;
    while (atomic_load_explicit(&thread_ended, memory_order_acquire) == 0) {
    }
    if (atomic_load_explicit(&waiting, memory_order_seq_cst) != 0) {
        atomic_fetch_add_explicit(&closed_under_wait, 1, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&reaps, 1, memory_order_relaxed);
    drop_holder(RUN_HOLDS);
}

// drain_remote, then reclaim_arena once nothing is out.
static void arena_step(const unsigned seen) {
    if ((seen & ARENA_HOLDS) == 0) return;
    if (atomic_load_explicit(&in_use, memory_order_acquire) != 0) return;
    atomic_fetch_add_explicit(&reclaims, 1, memory_order_relaxed);
    drop_holder(ARENA_HOLDS);
}

// await_gone as an owner on a ManagedThread waits (for the mark, then the
// reap's join; a sliced wait only repeats it); an owner on a plain thread
// joins at once, the same wait for the end.
static void owner_waits_for_thread(void) {
    atomic_store_explicit(&waiting, 1, memory_order_seq_cst);
    while (atomic_load_explicit(&thread_gone, memory_order_acquire) == 0) {
    }
    atomic_store_explicit(&waiting, 0, memory_order_seq_cst);
}

// take_last_steps: the thread's step, then the arena's; whether the claim
// was taken.
static int take_last_steps(const int owner_waits) {
    unsigned seen = atomic_load_explicit(&holders, memory_order_acquire);
#if defined(BROKEN_WAIT_UNCLAIMED)
    if (owner_waits) {
        if ((seen & RUN_HOLDS) == 0) return 0;
        owner_waits_for_thread();
        reap_if_gone(seen);
        arena_step(seen);
        return 1;
    }
#endif
    do {
        if ((seen & FREEING_HOLDS) != 0 || (seen & (RUN_HOLDS | ARENA_HOLDS)) == 0) return 0;
    } while (!atomic_compare_exchange_weak_explicit(&holders, &seen, seen | FREEING_HOLDS, memory_order_acq_rel,
                                                    memory_order_acquire));
    if (atomic_load_explicit(&reclaimed_done, memory_order_acquire) != 0) {
        if (owner_waits && (seen & RUN_HOLDS) != 0) owner_waits_for_thread();
        reap_if_gone(seen);
        arena_step(seen);
    }
    drop_holder(FREEING_HOLDS);
    return 1;
}

static void* supervisor(void* argument) {
    (void)argument;
    for (int look = 0; look < 2; ++look) {
        if (atomic_load_explicit(&reclaimed_done, memory_order_acquire) != 0) take_last_steps(0);
    }
    return 0;
}

static void* owner(void* argument) {
    (void)argument;
    // await_run_gone: while the run's hold or another taker's claim is set,
    // a step (gone_step), or, when its claim fails, a wait until that claim
    // is dropped (the code sleeps 50 us and steps again).
    for (;;) {
        if ((atomic_load_explicit(&holders, memory_order_acquire) & (RUN_HOLDS | FREEING_HOLDS)) == 0) break;
        if (!take_last_steps(1)) {
            while ((atomic_load_explicit(&holders, memory_order_acquire) & FREEING_HOLDS) != 0) {
            }
        }
    }
    held_after_wait = atomic_load_explicit(&holders, memory_order_acquire) & (RUN_HOLDS | ARENA_HOLDS);
    // ~ManagedThread.
    drop_holder(OWNER_HOLDS);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // The exit mark's mark_gone, then a destructor's release that the host
    // runs after it (arena_release, then the drain's count),
    // then the host's end of the thread (the join returns, the handle is
    // signalled).
    atomic_store_explicit(&thread_gone, 1, memory_order_seq_cst);
    atomic_store_explicit(&in_use, 0, memory_order_release);
    atomic_store_explicit(&thread_ended, 1, memory_order_seq_cst);
    return 0;
}

#endif

int main(void) {
#if SCENARIO == 14
    pthread_t threads[3];
    pthread_create(&threads[0], 0, supervisor, 0);
    pthread_create(&threads[1], 0, owner, 0);
    pthread_create(&threads[2], 0, run, 0);
    for (int index = 0; index < 3; ++index) pthread_join(threads[index], 0);
#elif SCENARIO == 13
    pthread_t threads[3];
    pthread_create(&threads[0], 0, supervisor, 0);
    pthread_create(&threads[1], 0, refused, 0);
    pthread_create(&threads[2], 0, run, 0);
    for (int index = 0; index < 3; ++index) pthread_join(threads[index], 0);
#elif SCENARIO == 12
    pthread_t threads[4];
    pthread_create(&threads[0], 0, supervisor, 0);
    pthread_create(&threads[1], 0, owner, 0);
    pthread_create(&threads[2], 0, start_a, 0);
    pthread_create(&threads[3], 0, start_b, 0);
    for (int index = 0; index < 4; ++index) pthread_join(threads[index], 0);
#else
    pthread_t threads[2];
    pthread_create(&threads[0], 0, supervisor, 0);
    pthread_create(&threads[1], 0, run, 0);
    pthread_join(threads[0], 0);
    pthread_join(threads[1], 0);
#endif
#if SCENARIO == 14
    assert(atomic_load(&closed_under_wait) == 0);
    assert(atomic_load(&reaps) == 1);
    assert(atomic_load(&reclaims) == 1);
    assert(held_after_wait == 0u);
    assert(atomic_load(&frees) == 1);
    assert(atomic_load(&holders) == 0u);
#elif SCENARIO == 13
    assert(read_unmade == 0);
    assert(atomic_load(&most_holding) <= 1);
    assert(atomic_load(&made) <= 1);
#elif SCENARIO == 15
    // A root that slept is woken; woken, its finish goes on from the 2.
    assert(atomic_load(&asleep) == 0 || atomic_load(&woken) == 1);
    if (atomic_load(&asleep) != 0) {
        assert(atomic_load(&word) == 2u);
        reclaimed_hook();
    }
    assert(atomic_load(&told) == 1 - atomic_load(&closed_first));
    assert(atomic_load(&reclaimed_ran) == 1);
#elif SCENARIO == 2
    assert(atomic_load(&frees) == 1);
    assert(atomic_load(&generation) == 1);
#elif SCENARIO == 3
    assert((final_state == ENDED) == (condemn_won == 0));
#elif SCENARIO == 4
    assert(saw_region || took);
#elif SCENARIO == 5
    assert(atomic_load(&state) == KILLED);
#elif SCENARIO == 8
    assert(atomic_load(&closes) == 1);
#elif SCENARIO == 10
    assert(atomic_load(&word) == 1);
#elif SCENARIO == 12
    assert(started_a + started_b <= 1);
    assert(atomic_load(&reclaims) == 1);
    assert(atomic_load(&reaps) == 1);
    assert(atomic_load(&frees) == 1);
    if (started_a + started_b == 1) {
        assert(atomic_load(&holders) == (OWNER_HOLDS | RUN_HOLDS));
        assert(atomic_load(&generation) == 3u);
    } else {
        assert(atomic_load(&holders) == 0u);
        assert(atomic_load(&generation) == 2u);
    }
#endif
    return 0;
}
