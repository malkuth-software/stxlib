// Weak-memory model check of a context's wake protocol (include/stxlib/
// channels.hpp, "Waiting for a context"; src/core/channels.cpp, Context::
// cancel and ContextWaiter; obligation stxlib.context.wake_never_lost,
// include/stxlib/context.ic.toml).
//
// The protocol, from src/core/channels.cpp (keep the two in step):
//   cancel: a compare-exchange of the context's end from live (acq_rel; the
//     first end is kept); only the first end then takes the context's waiter
//     lock and calls every registered wake under it.
//   waiter: registers its wake under the waiter lock of the context and of
//     each ancestor (ContextWaiter's constructor); then reads what it waits
//     on (select: the notifier's signal count); then checks done() (an
//     acquire load of each end on the chain); then blocks until what it
//     waits on changes (ChannelNotifier::wait: a predicate on the count,
//     under the notifier's mutex). Only a waiter whose block has ended
//     looks again and leaves; it unregisters under the same locks
//     (ContextWaiter's destructor). A waiter still blocked never reaches
//     its destructor, so it stays registered.
//   the wake (select's): the notifier's signal, a count the waiter compares
//     with the one it read before its check.
//
// Why no wake is lost (the orderings, file and line):
//   - cancel stores the end (channels.cpp:71-72, compare-exchange, acq_rel)
//     before it takes waiters_mutex_ (channels.cpp:74); here :123 then :131.
//   - the waiter links itself under waiters_mutex_ (channels.cpp:118-123)
//     before select_receivable reads the count and checks done()
//     (channels.cpp:377, then :381 and :385; Context::end's acquire load,
//     channels.cpp:87); here :108-110, then :159 and :160.
//   - the mutex orders the two critical sections. If cancel's comes first,
//     its unlock synchronises with the waiter's lock, so the end is visible
//     to the check (here: reason reads CANCELLED). If the waiter's comes
//     first, cancel's lock synchronises with its unlock, so cancel's walk
//     (channels.cpp:75-78) finds the link (here :132 reads 1) and
//     signals (:135). The store-buffer shape (each side's write unseen by the
//     other's read) needs a side that skips the lock:
//     BROKEN_UNLOCKED_REGISTERED_CHECK shows it.
//   - the woken waiter's next look sees the end: the signal is written
//     under the notifier's mutex after the end (channels.cpp:162-165, run
//     from cancel's walk at :77), and the waiter reads the count under the
//     same mutex (channels.cpp:169-173, 175-185); here the seq_cst
//     fetch_add :135 and loads :159, :173.
// A wake that notifies a condition variable takes the variable's mutex and
// rechecks done() in its predicate; the select's notifier is the general
// case, where the waiter's look at its target comes before its check and
// nothing else rechecks, so the order of registration and check alone
// decides.
//
// Scenarios (-DSCENARIO=n):
//   1  one context; a canceller cancels it twice, racing a waiter that
//      registers, looks, checks, blocks and later unregisters. No wake is
//      lost (the waiter never blocks for good with the context ended and no
//      signal since its look); the wakes run once (the first end only);
//      no wake runs after the waiter has unregistered.
//   2  a parent and a child; the waiter waits on the child (registered on
//      both), the canceller cancels the parent. No wake is lost.
// The checker is shown to see:
//   -DBROKEN_CHECK_BEFORE_REGISTER     scenario 1: the waiter looks and
//                                      checks before it registers:
//                                      "lost_wake == 0".
//   -DBROKEN_UNLOCKED_REGISTERED_CHECK scenario 1: cancel peeks at the
//                                      registration without the waiter
//                                      lock (a "no waiters" fast path) and
//                                      skips the walk when it reads none:
//                                      the store-buffer shape, where the
//                                      end and the registration each miss
//                                      the other: "lost_wake == 0".
//
// Run (GenMC 0.20):
//   genmc --disable-estimation -- -DSCENARIO=1 proofs/genmc/stxlib_context_wake.c
// A passing run reports "No errors were detected"; a broken one exits with
// status 42 and "Assertion violation: <the assertion>".

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

#define LIVE 0
#define CANCELLED 1

// The notifier's signal count (ChannelNotifier::signals_, modelled as an
// atomic: the real count is read and written under the notifier's mutex,
// which is stronger).
static _Atomic int signals;
// Waiter-private results, read by main after the joins.
static int saw_end;
static int blocked;
static int final_seen;
static int woken_live; // a woken waiter's next check read live

#if SCENARIO == 1

static _Atomic int reason;        // Context::reason_
static pthread_mutex_t waiters_lock; // Context::waiters_mutex_
// The waiter's link is in Context::waiters_. The real field is a plain
// pointer written and read under waiters_mutex_; relaxed atomic accesses
// under the lock are the same, and let the broken variant read it outside
// the lock without a data race hiding the lost wake.
static _Atomic int registered;
static int wakes_run;             // under waiters_lock
static int unregistered;          // under waiters_lock: the destructor has run
static int wake_after_unregister; // under waiters_lock

static void register_waiter(void) {
    pthread_mutex_lock(&waiters_lock);
    atomic_store_explicit(&registered, 1, memory_order_relaxed);
    pthread_mutex_unlock(&waiters_lock);
}

static void unregister_waiter(void) {
    pthread_mutex_lock(&waiters_lock);
    atomic_store_explicit(&registered, 0, memory_order_relaxed);
    unregistered = 1;
    pthread_mutex_unlock(&waiters_lock);
}

// Context::cancel.
static void cancel(void) {
    int expected = LIVE;
    if (!atomic_compare_exchange_strong_explicit(&reason, &expected, CANCELLED, memory_order_acq_rel,
                                                 memory_order_acquire)) {
        return;
    }
#ifdef BROKEN_UNLOCKED_REGISTERED_CHECK
    // Not the code: a look at the waiter list before the lock.
    if (atomic_load_explicit(&registered, memory_order_acquire) == 0) return;
#endif
    pthread_mutex_lock(&waiters_lock);
    if (atomic_load_explicit(&registered, memory_order_relaxed)) {
        if (unregistered) wake_after_unregister = 1;
        wakes_run = wakes_run + 1;
        atomic_fetch_add(&signals, 1); // ChannelNotifier::signal_wake
    }
    pthread_mutex_unlock(&waiters_lock);
}

static void* canceller(void* argument) {
    (void)argument;
    cancel();
    cancel();
    return 0;
}

// select_receivable with no channel ever ready.
static void* waiter(void* argument) {
    (void)argument;
#ifdef BROKEN_CHECK_BEFORE_REGISTER
    int seen = atomic_load(&signals);
    if (atomic_load_explicit(&reason, memory_order_acquire) != LIVE) {
        saw_end = 1;
        return 0;
    }
    register_waiter();
#else
    register_waiter();
    int seen = atomic_load(&signals);
    if (atomic_load_explicit(&reason, memory_order_acquire) != LIVE) {
        saw_end = 1;
        unregister_waiter();
        return 0;
    }
#endif
    // The block (ChannelNotifier::wait): it ends only when the count moves
    // past `seen`. One look stands for the wait's predicate; a waiter that
    // does not see the count move is still blocked and stays registered
    // (it never reaches ContextWaiter's destructor), and main judges from
    // the final count whether a wake was owed to it.
    blocked = 1;
    final_seen = seen;
    if (atomic_load(&signals) == seen) return 0;
    // Woken: select_receivable's next turn reads the count, looks and
    // checks again (channels.cpp:381-386); the only signal here is
    // cancel's, so the check sees the end, and the waiter leaves.
    blocked = 0;
    if (atomic_load_explicit(&reason, memory_order_acquire) == LIVE) woken_live = 1;
    unregister_waiter();
    return 0;
}

int main(void) {
    pthread_mutex_init(&waiters_lock, 0);
    pthread_t threads[2];
    pthread_create(&threads[0], 0, canceller, 0);
    pthread_create(&threads[1], 0, waiter, 0);
    pthread_join(threads[0], 0);
    pthread_join(threads[1], 0);
    // The context ended; a waiter still blocked with no signal since its
    // look would sleep for good.
    int lost_wake = blocked && atomic_load(&reason) != LIVE && atomic_load(&signals) == final_seen;
    assert(lost_wake == 0);
    assert(wakes_run <= 1);
    assert(wake_after_unregister == 0);
    assert(woken_live == 0);
    return 0;
}

#elif SCENARIO == 2

static _Atomic int parent_reason;
static _Atomic int child_reason;
static pthread_mutex_t parent_lock;
static pthread_mutex_t child_lock;
static int parent_registered; // under parent_lock
static int child_registered;  // under child_lock

static void cancel_parent(void) {
    int expected = LIVE;
    if (!atomic_compare_exchange_strong_explicit(&parent_reason, &expected, CANCELLED, memory_order_acq_rel,
                                                 memory_order_acquire)) {
        return;
    }
    pthread_mutex_lock(&parent_lock);
    if (parent_registered) atomic_fetch_add(&signals, 1);
    pthread_mutex_unlock(&parent_lock);
}

static void* canceller(void* argument) {
    (void)argument;
    cancel_parent();
    return 0;
}

// Context::end: the child's own end, then its parent's.
static int child_done(void) {
    int result = atomic_load_explicit(&child_reason, memory_order_acquire) != LIVE ||
                 atomic_load_explicit(&parent_reason, memory_order_acquire) != LIVE;
    return result;
}

static void* waiter(void* argument) {
    (void)argument;
    // ContextWaiter: the child first, then each ancestor.
    pthread_mutex_lock(&child_lock);
    child_registered = 1;
    pthread_mutex_unlock(&child_lock);
    pthread_mutex_lock(&parent_lock);
    parent_registered = 1;
    pthread_mutex_unlock(&parent_lock);
    int seen = atomic_load(&signals);
    if (child_done()) {
        saw_end = 1;
        return 0;
    }
    blocked = 1;
    final_seen = seen;
    return 0;
}

int main(void) {
    pthread_mutex_init(&parent_lock, 0);
    pthread_mutex_init(&child_lock, 0);
    pthread_t threads[2];
    pthread_create(&threads[0], 0, canceller, 0);
    pthread_create(&threads[1], 0, waiter, 0);
    pthread_join(threads[0], 0);
    pthread_join(threads[1], 0);
    (void)child_registered;
    int lost_wake = blocked && atomic_load(&parent_reason) != LIVE && atomic_load(&signals) == final_seen;
    assert(lost_wake == 0);
    return 0;
}

#endif
