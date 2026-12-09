// Weak-memory model check of AtomicPool's counted wake (src/core/
// thread_pool.cpp, publish_batch and run_worker; obligation
// stxlib.atomicpool.batch_wake_never_lost, include/stxlib/
// thread_pool.ic.toml).
//
// The protocol, from src/core/thread_pool.cpp (keep the two in step):
//   publish (run or begin, with sleep_lock held): stores the batch's
//     pending count and then its tickets (remaining, release), then calls
//     work_cv.notify_one once per task, at most once per worker; then
//     releases sleep_lock.
//   worker: under sleep_lock, waits on work_cv while work_or_terminate is
//     false (remaining holds no ticket); then, without the lock, claims a
//     ticket (fetch_sub on remaining, acquire) and further tickets until
//     none is left, runs each claimed task, and subtracts what it ran from
//     pending (release).
//
// The condition variable is modelled under sleep_lock by two counters:
// `sleeping`, the workers blocked on work_cv, and `wakes`, the wakes sent
// to them and not yet taken. notify_one moves one sleeper to woken (one
// wake) when any sleeps, and is lost otherwise, as a condition variable's
// is. A blocked worker takes the lock again once to look for its wake: one
// look stands for the block, so a worker that finds no wake is still
// blocked, and main judges from what is left whether a wake was owed to it
// (a wake sent after its look is still pending in `wakes` and would end its
// block).
//
// Why no wake is lost: the batch is published under sleep_lock, and a
// worker decides to sleep (reads no ticket, then counts itself sleeping)
// under the same lock. If the worker's critical section comes first, it is
// counted sleeping when publish sends its wakes, so one reaches it; if
// publish's comes first, the worker's read sees the tickets and it never
// sleeps. One awake worker claims every ticket left, so the wakes need not
// reach every worker.
//
// Scenarios (-DSCENARIO=n):
//   1  two workers, a batch of one task (one wake).
//   2  two workers, a batch of two tasks (two wakes).
//   3  three workers, a batch of one task (one wake for three sleepers).
// In each: every task runs exactly once, and the batch is never left
// unfinished with every worker still blocked and no wake left for them.
// The checker is shown to see:
//   -DBROKEN_UNLOCKED_PUBLISH  scenario 1: the batch is published and the
//                              wake sent without sleep_lock: the worker's
//                              read and its count as a sleeper race the
//                              publish (the store-buffer shape):
//                              "lost_wake == 0".
//   -DBROKEN_WAKE_BEFORE_PUBLISH scenario 3: the wakes are sent, and the
//                              lock dropped, before the tickets are stored:
//                              a woken worker reads no ticket and sleeps
//                              again: "lost_wake == 0".
//
// Run (GenMC 0.20):
//   genmc --disable-estimation -- -DSCENARIO=1 proofs/genmc/stxlib_pool_wake.c
// A passing run reports "No errors were detected"; a broken one exits with
// status 42 and "Assertion violation: <the assertion>".

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

#if SCENARIO == 1
#define WORKERS 2
#define TASKS 1
#elif SCENARIO == 2
#define WORKERS 2
#define TASKS 2
#else
#define WORKERS 3
#define TASKS 1
#endif

static pthread_mutex_t sleep_lock;
// AtomicPool::State::remaining: tickets left; zero or below means none.
static _Atomic long remaining;
static _Atomic long pending;
// Each task's runs.
static _Atomic int runs[TASKS];
// The condition variable. The real one is touched only under sleep_lock;
// relaxed atomic accesses under the lock are the same, and let the broken
// variant touch it without the lock and show the lost wake rather than a
// data race.
static _Atomic int sleeping;
static _Atomic int wakes;

static int load(_Atomic int* value) { return atomic_load_explicit(value, memory_order_relaxed); }
static void store(_Atomic int* value, int to) { atomic_store_explicit(value, to, memory_order_relaxed); }

static void notify_one(void) {
    if (load(&sleeping) > 0) {
        store(&sleeping, load(&sleeping) - 1);
        store(&wakes, load(&wakes) + 1);
    }
}

static void notify_count(void) {
    int count = TASKS < WORKERS ? TASKS : WORKERS;
    for (int wake = 0; wake < count; ++wake) notify_one();
}

static void* publisher(void* argument) {
    (void)argument;
#if defined(BROKEN_UNLOCKED_PUBLISH)
    atomic_store_explicit(&pending, TASKS, memory_order_relaxed);
    atomic_store_explicit(&remaining, TASKS, memory_order_release);
    // Not the code: the wake's look at the sleepers without the lock.
    notify_count();
#elif defined(BROKEN_WAKE_BEFORE_PUBLISH)
    pthread_mutex_lock(&sleep_lock);
    notify_count();
    pthread_mutex_unlock(&sleep_lock);
    pthread_mutex_lock(&sleep_lock);
    atomic_store_explicit(&pending, TASKS, memory_order_relaxed);
    atomic_store_explicit(&remaining, TASKS, memory_order_release);
    pthread_mutex_unlock(&sleep_lock);
#else
    pthread_mutex_lock(&sleep_lock);
    atomic_store_explicit(&pending, TASKS, memory_order_relaxed);
    atomic_store_explicit(&remaining, TASKS, memory_order_release);
    notify_count();
    pthread_mutex_unlock(&sleep_lock);
#endif
    return 0;
}

static void* worker(void* argument) {
    (void)argument;
    pthread_mutex_lock(&sleep_lock);
    // work_cv.wait(sleep, work_or_terminate), bounded at two blocks; a woken
    // worker looks again. A worker still blocked at its look returns: main
    // judges whether a wake was owed to it.
    int ready = 0;
    for (int round = 0; round < 2 && !ready; ++round) {
        if (atomic_load_explicit(&remaining, memory_order_relaxed) > 0) {
            ready = 1;
            break;
        }
        store(&sleeping, load(&sleeping) + 1);
        pthread_mutex_unlock(&sleep_lock);
        pthread_mutex_lock(&sleep_lock);
        if (load(&wakes) == 0) {
            pthread_mutex_unlock(&sleep_lock);
            return 0;
        }
        store(&wakes, load(&wakes) - 1);
    }
    if (!ready) ready = atomic_load_explicit(&remaining, memory_order_relaxed) > 0;
    pthread_mutex_unlock(&sleep_lock);
    if (!ready) return 0;
    // The claims (run_worker): tickets until none is left.
    long done = 0;
    for (;;) {
        long ticket = atomic_fetch_sub_explicit(&remaining, 1, memory_order_acquire);
        if (ticket <= 0) break;
        atomic_fetch_add_explicit(&runs[ticket - 1], 1, memory_order_relaxed);
        done = done + 1;
    }
    if (done > 0) atomic_fetch_sub_explicit(&pending, done, memory_order_release);
    return 0;
}

int main(void) {
    pthread_mutex_init(&sleep_lock, 0);
    pthread_t threads[WORKERS + 1];
    for (int index = 0; index < WORKERS; ++index) pthread_create(&threads[index], 0, worker, 0);
    pthread_create(&threads[WORKERS], 0, publisher, 0);
    for (int index = 0; index <= WORKERS; ++index) pthread_join(threads[index], 0);
    // A batch left unfinished with no wake left for the blocked workers
    // would never finish: run and wait would sleep for good.
    int unfinished = atomic_load_explicit(&pending, memory_order_acquire) != 0;
    int lost_wake = unfinished && load(&wakes) == 0;
    assert(lost_wake == 0);
    if (!unfinished) {
        for (int task = 0; task < TASKS; ++task) assert(atomic_load(&runs[task]) == 1);
    }
    return 0;
}
