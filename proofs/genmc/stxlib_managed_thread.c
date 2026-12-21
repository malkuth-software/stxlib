// Weak-memory model check of ManagedThread's four handshakes between the
// supervisor, the owner and the run (src/core/managed_thread.cpp; the
// fields are src/core/managed_slot.hpp's). Each step names the function it
// copies; keep them in step.
//
// SCENARIO 1, the preempt against the thread's end (managed_thread.cpp
//   send_preempt and leave; managed_slot.hpp, signalling and
//   root_entered): the supervisor stores signalling = 1 (seq_cst), reads
//   root_entered (seq_cst), and only when it is 0 sends the preempt
//   (pthread_kill names the thread); then stores signalling = 0. The run,
//   in finish, exchanges root_entered to 1 (seq_cst), and in leave waits
//   for signalling == 0 before it lets the thread end (thread_gone, then
//   the host frees the thread). Property: a preempt is never sent to a
//   thread that has ended. -DBROKEN_RELAXED_HANDSHAKE makes the four
//   accesses relaxed (store buffering lets both sides miss the other).
//
// SCENARIO 2, the slot's holders (drop_holder): the owner (the
//   ManagedThread's destructor) and the supervisor (the reap of a reclaimed
//   run) each clear their bit with one fetch_and; the one that clears the
//   last frees the slot and raises its generation. Property: the slot is
//   freed exactly once. -DBROKEN_LOAD_THEN_STORE clears the bit with a load
//   and a store (both see the other's bit, nobody frees).
//
// SCENARIO 3, the condemn against the entry's return (condemn_slot and
//   settle): the condemner compare-exchanges state running -> preempting;
//   the run, after its entry returned, compare-exchanges running -> ended,
//   and otherwise ends as killed. Property: the run ends as ended exactly
//   when the condemn lost. -DBROKEN_PLAIN_STATE replaces both
//   compare-exchanges with a load and a store (both win).
//
// SCENARIO 4, the web's Worker termination against a critical section
//   (send_preempt's terminates_workers branch and critical_enter): the
//   supervisor announces terminating = 1, then reads the critical depth,
//   and terminates the Worker only at depth 0 (else it takes the
//   announcement back); the run raises its depth, then reads the
//   announcement, and parks (after lowering the depth) when it is set.
//   All four accesses seq_cst. Property: a Worker is never terminated
//   while its run is inside a critical section.
//   -DBROKEN_RELAXED_TERMINATE makes them relaxed.
//
// Run (GenMC 0.20; the compiler's arguments follow "--"):
//   genmc -- -DSCENARIO=1 proofs/genmc/stxlib_managed_thread.c
// and SCENARIO=2, 3 and 4, and each broken variant with its scenario. The
// runs are recorded by tools/ic_record_run.py (tools/ic/model_checks.toml).

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

#if defined(BROKEN_RELAXED_HANDSHAKE) || defined(BROKEN_RELAXED_TERMINATE)
#define HANDSHAKE memory_order_relaxed
#else
#define HANDSHAKE memory_order_seq_cst
#endif

#if SCENARIO == 1

static atomic_int signalling;
static atomic_int root_entered;
static atomic_int thread_freed;
static atomic_int sent;

static void* supervisor(void* argument) {
    (void)argument;
    atomic_store_explicit(&signalling, 1, HANDSHAKE);
    if (atomic_load_explicit(&root_entered, HANDSHAKE) == 0) {
        // pthread_kill(words.thread): the thread must still exist.
        assert(atomic_load_explicit(&thread_freed, memory_order_relaxed) == 0);
        atomic_store_explicit(&sent, 1, memory_order_relaxed);
    }
    atomic_store_explicit(&signalling, 0, HANDSHAKE);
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

static atomic_int terminating;
static atomic_int depth;
static atomic_int terminated;
static atomic_int parked;

static void* supervisor(void* argument) {
    (void)argument;
    atomic_store_explicit(&terminating, 1, HANDSHAKE);
    if (atomic_load_explicit(&depth, HANDSHAKE) != 0) {
        atomic_store_explicit(&terminating, 0, HANDSHAKE);
        return 0;
    }
    // terminate_worker: from here the run executes nothing.
    atomic_store_explicit(&terminated, 1, memory_order_relaxed);
    return 0;
}

static void* run(void* argument) {
    (void)argument;
    // critical_enter.
    atomic_fetch_add_explicit(&depth, 1, HANDSHAKE);
    if (atomic_load_explicit(&terminating, HANDSHAKE) != 0) {
        atomic_fetch_sub_explicit(&depth, 1, HANDSHAKE);
        atomic_store_explicit(&parked, 1, memory_order_relaxed);
        return 0;
    }
    // Inside the critical section: a terminated Worker must not be here.
    assert(atomic_load_explicit(&terminated, memory_order_relaxed) == 0);
    // critical_leave.
    atomic_fetch_sub_explicit(&depth, 1, HANDSHAKE);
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
#endif
    return 0;
}
