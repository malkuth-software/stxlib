// Weak-memory model check of the I/O layer's close requests against the
// waiter's harvest (docs/dev/io_layer.md, sections 3.2 and 5.4; obligation
// stxlib.io.detail.streamlife.cancel_race_weak_memory,
// src/core/io/stream_life.ic.toml).
//
// The protocol, from src/core/io.cpp (keep the two in step):
//   request (Loop::close, post_fact): sequentially consistent fetch_or of
//     the stream's bit into the closing mask; then, if exchange(posted, 1)
//     returned 0, the backend's wake (eventfd write, EVFILT_USER,
//     PostQueuedCompletionStatus).
//   harvest (serve_pass): exchange of the closing mask with 0; act on it;
//     act on the kernel's events.
//   sleep (sleep_or_poll): store posted = 0 (sequentially consistent), then
//     re-load every atomic mask; if one is non-zero, store posted = 1 and
//     do not sleep; otherwise sleep in the kernel until a wake or an event,
//     then store posted = 1.
//   Windows close of a stream whose probe is lent (begin_close,
//     take_returned): the receive direction moves to cancelling and
//     CancelIoEx is issued; the slot stays in debt_owed until the probe's
//     one packet arrives (IOCP queues exactly one for an operation that
//     started); only then is the generation advanced.
//
// The kernel is modelled as a counter of wakes delivered (each eventfd
// write, trigger or posted packet adds one) and the waiter's count of the
// ones it has taken: the waiter sleeps for good only when the two are
// equal.
//
// Scenarios (-DSCENARIO=n):
//   1  a close request (sent twice: it is sticky) races a readable edge and
//      the waiter's passes and sleeps. No wake is lost: the waiter never
//      sleeps with a request pending and no wake owed; a readable edge
//      after the close does not reopen the receive direction; the close
//      happens exactly once.
//   2  (Windows) a close request races the packet of the stream's lent
//      probe. Exactly one outcome: the slot is freed once, with the
//      generation advanced once, and never before the probe's packet came
//      back; the packet is applied once, as a completion or as the debt's
//      payment.
// The checker is shown to see:
//   -DBROKEN_POST_AFTER_RECHECK  scenario 1: the waiter clears posted after
//                                its re-check: "lost_wake == 0";
//   -DBROKEN_RELAXED_SLEEP       scenario 1: posted's store and the re-check
//                                are relaxed (the store-buffering case):
//                                "lost_wake == 0";
//   -DBROKEN_RELEASE_ON_CANCEL   scenario 2: the record is taken as returned
//                                when the cancel is issued: "packet_taken".
//
// Run (GenMC 0.20):
//   genmc -- -DSCENARIO=1 proofs/genmc/stxlib_io_cancel.c
// A passing run reports "No errors were detected"; a broken one exits with
// status 42 and "Assertion violation: <the assertion>".

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

// io.hpp's LifeState and ReceiveState, the values the model uses.
#define LIFE_FREE 0
#define LIFE_OPEN 1
#define LIFE_CLOSING 2
#define LIFE_DEBT_OWED 3
#define RECEIVE_CLOSED 0
#define RECEIVE_ARMED 1
#define RECEIVE_READY 2
#define RECEIVE_PROBE_LENT 4
#define RECEIVE_CANCELLING 6

static _Atomic uint64_t closing_mask; // Loop::close's fact
static _Atomic int posted;            // the awake flag (spec section 3.2)
static _Atomic int kernel_wakes;      // wakes and events the kernel holds for the waiter

// Waiter-private (read by main only after the joins).
static int life = LIFE_OPEN;
static int receive;
static int closes_done;
static int taken_wakes;
static int asleep;

static void request_close(void) {
    atomic_fetch_or(&closing_mask, 1);
    if (atomic_exchange(&posted, 1) == 0) atomic_fetch_add(&kernel_wakes, 1);
}

// StreamLife::request_close and the receive direction's close
// (io_machines.hpp): a second request is ignored.
static void act_on_close(void) {
    if (life != LIFE_OPEN) return;
    life = LIFE_CLOSING;
    if (receive == RECEIVE_ARMED || receive == RECEIVE_READY) receive = RECEIVE_CLOSED;
    life = LIFE_DEBT_OWED;
    closes_done = closes_done + 1;
}

// sleep_or_poll: returns 1 when the waiter would sleep for good (no wake
// owed), 0 when it goes round again.
static int sleep_or_poll(int (*pending)(void)) {
#ifdef BROKEN_POST_AFTER_RECHECK
    int work = pending();
    atomic_store(&posted, 0);
#elif defined(BROKEN_RELAXED_SLEEP)
    atomic_store_explicit(&posted, 0, memory_order_relaxed);
    int work = pending();
#else
    atomic_store(&posted, 0);
    int work = pending();
#endif
    if (work) {
        atomic_store(&posted, 1);
        return 0;
    }
    int wakes = atomic_load(&kernel_wakes);
    if (wakes == taken_wakes) return 1;
    taken_wakes = wakes;
    atomic_store(&posted, 1);
    return 0;
}

#if SCENARIO == 1

static _Atomic int edge_ready; // the kernel's readable edge

static int pending_masks(void) {
#ifdef BROKEN_RELAXED_SLEEP
    int result = atomic_load_explicit(&closing_mask, memory_order_relaxed) != 0;
#else
    int result = atomic_load(&closing_mask) != 0;
#endif
    return result;
}

static void* canceller(void* argument) {
    (void)argument;
    request_close();
    request_close();
    return 0;
}

static void* kernel(void* argument) {
    (void)argument;
    atomic_store(&edge_ready, 1);
    atomic_fetch_add(&kernel_wakes, 1);
    return 0;
}

static void* waiter(void* argument) {
    (void)argument;
    for (int pass = 0; pass < 3; ++pass) {
        if (atomic_exchange(&closing_mask, 0) != 0) act_on_close();
        if (atomic_exchange(&edge_ready, 0) != 0) {
            // ReceiveDirection::edge: armed or ready -> ready; ignored when closed.
            if (receive == RECEIVE_ARMED || receive == RECEIVE_READY) receive = RECEIVE_READY;
        }
        if (receive == RECEIVE_READY) receive = RECEIVE_ARMED; // the read found nothing more
        if (sleep_or_poll(pending_masks)) {
            asleep = 1;
            return 0;
        }
    }
    return 0;
}

int main(void) {
    atomic_init(&posted, 1);
    receive = RECEIVE_ARMED;
    pthread_t threads[3];
    pthread_create(&threads[0], 0, canceller, 0);
    pthread_create(&threads[1], 0, kernel, 0);
    pthread_create(&threads[2], 0, waiter, 0);
    for (int index = 0; index < 3; ++index) pthread_join(threads[index], 0);
    // Every request and wake has been delivered. A waiter asleep with a
    // request pending and no wake owed would never act on it.
    int lost_wake = asleep && atomic_load(&closing_mask) != 0 && atomic_load(&kernel_wakes) == taken_wakes;
    assert(lost_wake == 0);
    assert(closes_done <= 1);
    if (closes_done == 1) assert(receive == RECEIVE_CLOSED);
    return 0;
}

#elif SCENARIO == 2

static _Atomic int packet; // the probe's one completion packet
static int record_lent = 1;
static int packet_taken;
static int generation = 1;
static int frees;

static int pending_both(void) {
    int result = atomic_load(&closing_mask) != 0 || atomic_load(&packet) != 0;
    return result;
}

// begin_close for a stream whose probe is lent: the receive direction owes
// its record (Step::owed), so cancel_lent and CancelIoEx.
static void act_on_close_lent(void) {
    if (life != LIFE_OPEN) return;
    life = LIFE_CLOSING;
    if (receive == RECEIVE_PROBE_LENT) {
        receive = RECEIVE_CANCELLING;
#ifdef BROKEN_RELEASE_ON_CANCEL
        record_lent = 0;
#endif
    } else if (receive == RECEIVE_ARMED || receive == RECEIVE_READY) {
        receive = RECEIVE_CLOSED;
    }
    life = LIFE_DEBT_OWED;
    closes_done = closes_done + 1;
}

// take_returned: the packet carries the record's generation; a stale one
// would be refused and counted.
static void act_on_packet(void) {
    packet_taken = packet_taken + 1;
    if (receive == RECEIVE_CANCELLING) {
        receive = RECEIVE_CLOSED; // lent_returned
    } else if (receive == RECEIVE_PROBE_LENT) {
        receive = RECEIVE_READY;  // lent_completed
        receive = RECEIVE_ARMED;  // the read found nothing; no new probe in the model
    }
    record_lent = 0;
}

// The debt is the lent record: the slot is freed once it is back.
static void check_debt(void) {
    if (life == LIFE_DEBT_OWED && record_lent == 0) {
        assert(packet_taken);
        life = LIFE_FREE;
        generation = generation + 1;
        frees = frees + 1;
    }
}

static void pass(void) {
    if (atomic_exchange(&closing_mask, 0) != 0) act_on_close_lent();
    if (atomic_exchange(&packet, 0) != 0) act_on_packet();
    check_debt();
}

static void* canceller(void* argument) {
    (void)argument;
    request_close();
    return 0;
}

static void* kernel(void* argument) {
    (void)argument;
    atomic_store(&packet, 1);
    atomic_fetch_add(&kernel_wakes, 1);
    return 0;
}

static void* waiter(void* argument) {
    (void)argument;
    for (int round = 0; round < 3; ++round) {
        pass();
        if (sleep_or_poll(pending_both)) return 0;
    }
    return 0;
}

int main(void) {
    atomic_init(&posted, 1);
    receive = RECEIVE_PROBE_LENT;
    pthread_t threads[3];
    pthread_create(&threads[0], 0, canceller, 0);
    pthread_create(&threads[1], 0, kernel, 0);
    pthread_create(&threads[2], 0, waiter, 0);
    for (int index = 0; index < 3; ++index) pthread_join(threads[index], 0);
    // Every request and packet has been delivered: the waiter's next passes
    // (here, after the joins) finish what is left.
    pass();
    pass();
    assert(closes_done == 1);
    assert(packet_taken == 1);
    assert(frees == 1);
    assert(generation == 2);
    assert(life == LIFE_FREE);
    return 0;
}

#endif
