// Weak-memory model check of ManagedThread's twelve handshakes between the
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
//   for signalling == 0 before it lets the thread end (thread_gone, then
//   the host frees the thread). Property: a preempt is never sent to a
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
// SCENARIO 12, a start against the supervisor's look at a finished slot
//   (managed_thread.cpp take_slot, take_free, free_finished and
//   drop_holder; managed_slot.hpp, freeing_holds): the slot's run returned
//   with a block out and was reclaimed, its owner let go, its thread is
//   gone and the block is back, so only the run's and the arena's holds
//   are left. The supervisor takes the last steps (free_finished); the
//   start, finding no slot free, takes them too, or waits while another
//   taker holds freeing_holds, or while the slot is cleared but its
//   generation has not moved on, and then takes the slot. Properties: the
//   start is never refused a slot that was free to take, and each last
//   step (the arena's reclaim, the thread's reap, the slot's free) runs
//   once. -DBROKEN_NO_CLAIM takes the steps without freeing_holds (both
//   reclaim); -DBROKEN_NO_AWAIT leaves the start's waits out (it is
//   refused while the supervisor frees the slot).
// copies: src/core/managed_thread.cpp#take_slot, src/core/managed_thread.cpp#take_free
// copies: src/core/managed_thread.cpp#free_finished, src/core/managed_thread.cpp#drop_holder
// copies: src/core/managed_arena.cpp#drain_remote, src/core/managed_arena.cpp#reclaim_arena
// copies: src/core/managed_slot.hpp#run_holds, src/core/managed_slot.hpp#arena_holds
// copies: src/core/managed_slot.hpp#freeing_holds
//
// Run (GenMC 0.20; the compiler's arguments follow "--"):
//   genmc -- -DSCENARIO=1 proofs/genmc/stxlib_managed_thread.c
// and SCENARIO=2 to 12, and each broken variant with its scenario. The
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
#define PHASE_LIVE 2

// reclaimed_done is 1 and reap and the arena's drain succeed: the thread
// is gone and the block is back.
static atomic_uint holders = RUN_HOLDS | ARENA_HOLDS;
static atomic_int phase = PHASE_LIVE;
// The registry's generation: odd while the slot is taken.
static atomic_uint generation = 1u;
static atomic_int reclaims;
static atomic_int reaps;
static atomic_int frees;
static int started;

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
    const int finished = atomic_load_explicit(&phase, memory_order_acquire) == PHASE_LIVE;
    int freed = 0;
    if (finished && (seen & ARENA_HOLDS) != 0) {
        // drain_remote and reclaim_arena.
        atomic_fetch_add_explicit(&reclaims, 1, memory_order_relaxed);
        freed = drop_holder(ARENA_HOLDS) || freed;
    }
    if (finished && (seen & RUN_HOLDS) != 0) {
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
    return atomic_compare_exchange_strong_explicit(&generation, &seen, seen + 1u, memory_order_acq_rel,
                                                   memory_order_acquire);
}

static void* supervisor(void* argument) {
    (void)argument;
    // look_at.
    free_finished();
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // take_slot: none free, so the slot's own steps.
    started = take_free();
    if (started) return 0;
#if defined(BROKEN_NO_AWAIT)
    free_finished();
    started = take_free();
#else
    for (;;) {
        unsigned seen = atomic_load_explicit(&holders, memory_order_acquire);
        while ((seen & FREEING_HOLDS) != 0 ||
               (seen == 0 && (atomic_load_explicit(&generation, memory_order_acquire) & 1u) != 0)) {
            seen = atomic_load_explicit(&holders, memory_order_acquire);
        }
        if ((seen & OWNER_HOLDS) != 0) break;
        if (seen == 0) {
            started = take_free();
            break;
        }
        if (free_finished()) continue;
        const unsigned left = atomic_load_explicit(&holders, memory_order_acquire);
        if (left != 0 && (left & FREEING_HOLDS) == 0) break;
    }
#endif
    return 0;
}

#endif

int main(void) {
    pthread_t threads[2];
    pthread_create(&threads[0], 0, supervisor, 0);
    pthread_create(&threads[1], 0, run, 0);
    pthread_join(threads[0], 0);
    pthread_join(threads[1], 0);
#if SCENARIO == 2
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
    assert(atomic_load(&reclaims) == 1);
    assert(atomic_load(&reaps) == 1);
    assert(atomic_load(&frees) == 1);
    assert(started == 1);
#endif
    return 0;
}
