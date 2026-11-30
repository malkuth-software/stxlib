// Weak-memory model check of the I/O layer's send lanes: claim, publish,
// gather and retire (docs/dev/io_layer.md, section 5.3; obligation
// stxlib.io.detail.lane.protocol_weak_memory, src/core/io/lane.ic.toml).
//
// The protocol, from src/core/io.cpp (keep the two in step):
//   claim (Loop::claim, claim_lanes): acquire load of the stream's gate
//     word; refuse without the accepting bit or on another generation; pick
//     the lowest free bit; acq_rel compare-exchange of the gate from the
//     value loaded to it without the bit (on failure, decide again from the
//     value returned); then a relaxed fetch_add on the ticket counter.
//   publish (LaneClaim::publish): write the payload and the lane's state
//     (plain in the code, relaxed atomics here so that a stale read shows
//     up as a failed assertion rather than only as a race report); write the
//     ticket's length slot; release store of the ring entry
//     (ticket << 16 | lane mask).
//   gather and retire (gather_send, retire_written): acquire load of the
//     ring entry for the next ticket; when its ticket matches, read the
//     lane's payload; mark the lane free; release fetch_or of the lane's bit
//     into the gate.
//   close (Loop::close): compare-exchange of the gate that clears only the
//     accepting bit.
//
// Scenarios (-DSCENARIO=n):
//   1  two producers send two messages each over two lanes while the waiter
//      gathers them: lanes are reused under contention. Every message is
//      gathered once, in ticket order, with the bytes its producer wrote;
//      each producer's messages keep their order; no lane is claimed while
//      it is not free; at the end every lane is free again.
//   2  two producers each try one message while a closer closes the
//      stream; the waiter (main, after the joins) gathers what was
//      published. A claim succeeds only on an accepting gate, no lane is
//      returned twice, and every lane is free at the end.
// A gathered message is intact when its lane is published, its payload
// carries its own ticket (the payload is ticket << 8 | producer and
// sequence) and its ring slot's length matches: one assertion,
// message_intact, so a stale read of any of the three trips that one and
// no other.
// The checker is shown to see:
//   -DBROKEN_RELAXED_PUBLISH  the ring entry is stored relaxed: the waiter
//                             can see the ticket before the payload
//                             (scenario 1: "message_intact");
//   -DBROKEN_FREE_EARLY       the waiter returns the lane after reading its
//                             state but before reading the payload, so a
//                             producer reuses it under the read
//                             (scenario 1: "message_intact");
//   -DBROKEN_PLAIN_CLOSE      the close is a load and a store, not a
//                             compare-exchange, and can resurrect a claimed
//                             lane (scenario 2: "(old & bit) == 0").
//
// Run (GenMC 0.20; the compiler's arguments follow "--"), as
// tools/ic/model_checks.toml does through tools/ic_record_run.py:
//   genmc -- -DSCENARIO=1 proofs/genmc/stxlib_io_lanes.c
// A passing run reports "No errors were detected"; a broken one exits with
// status 42 and "Assertion violation: <the assertion>".

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

// GenMC's runtime header: __VERIFIER_assume, whose failing executions are
// not explored (a producer that never finds a free lane, a waiter waiting
// for a ticket that is never published). It is a macro over GenMC's
// internal call, so it must come from the header, not a declaration.
#include <genmc.h>

// The gate word's layout (src/core/io/io_state.hpp).
#define ACCEPTING (UINT64_C(1) << 63)
#define GENERATION_SHIFT 16
#define GENERATION_MASK UINT64_C(0xffffffff)
#define FREE_MASK UINT64_C(0xffff)

#define LANES 2
#define RING 2 // a power of two, at least LANES
#define ALL_FREE ((UINT64_C(1) << LANES) - 1)
#define GENERATION UINT64_C(1)

// io_machines.hpp's LaneState.
#define LANE_FREE 0
#define LANE_CLAIMED 1
#define LANE_PUBLISHED 2

#define CLAIM_OK 0
#define CLAIM_WOULD_BLOCK 1
#define CLAIM_CLOSED 2
#define CLAIM_STALE 3

static _Atomic uint64_t gate;
static _Atomic uint64_t next_ticket;
static _Atomic uint64_t ring[RING];
static _Atomic uint32_t ring_length[RING];
static _Atomic uint32_t lane_payload[LANES];
static _Atomic uint32_t lane_state[LANES];

static int lane_of(uint64_t bit) { return bit == 1 ? 0 : 1; }

// claim_lanes, for one lane. Two compare-exchange attempts bound the
// model's loop; a contended claim that gives up is a would-block.
static int claim(uint64_t generation, uint64_t* claimed) {
    uint64_t old = atomic_load_explicit(&gate, memory_order_acquire);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if ((old & ACCEPTING) == 0) return CLAIM_CLOSED;
        if (((old >> GENERATION_SHIFT) & GENERATION_MASK) != generation) return CLAIM_STALE;
        uint64_t free_lanes = old & FREE_MASK;
        if (free_lanes == 0) return CLAIM_WOULD_BLOCK;
        uint64_t bit = free_lanes & (~free_lanes + 1);
        if (atomic_compare_exchange_strong_explicit(&gate, &old, old & ~bit, memory_order_acq_rel,
                                                    memory_order_acquire)) {
            *claimed = bit;
            return CLAIM_OK;
        }
    }
    return CLAIM_WOULD_BLOCK;
}

static void publish(uint64_t bit, uint64_t ticket, uint32_t payload) {
    int lane = lane_of(bit);
    atomic_store_explicit(&lane_payload[lane], payload, memory_order_relaxed);
    atomic_store_explicit(&lane_state[lane], LANE_PUBLISHED, memory_order_relaxed);
    atomic_store_explicit(&ring_length[ticket & (RING - 1)], payload, memory_order_relaxed);
#ifdef BROKEN_RELAXED_PUBLISH
    atomic_store_explicit(&ring[ticket & (RING - 1)], (ticket << 16) | bit, memory_order_relaxed);
#else
    atomic_store_explicit(&ring[ticket & (RING - 1)], (ticket << 16) | bit, memory_order_release);
#endif
}

// One message: claim (the lane must have been free), take a ticket,
// encode, publish. Returns the ticket, or 0 when the claim was refused.
static uint64_t send_one(uint32_t payload, int must_succeed) {
    uint64_t bit = 0;
    int claimed = claim(GENERATION, &bit);
    if (must_succeed) __VERIFIER_assume(claimed == CLAIM_OK);
    if (claimed != CLAIM_OK) return 0;
    int lane = lane_of(bit);
    assert(atomic_load_explicit(&lane_state[lane], memory_order_relaxed) == LANE_FREE);
    atomic_store_explicit(&lane_state[lane], LANE_CLAIMED, memory_order_relaxed);
    uint64_t ticket = atomic_fetch_add_explicit(&next_ticket, 1, memory_order_relaxed);
    publish(bit, ticket, (uint32_t)(ticket << 8) | payload);
    return ticket;
}

// gather_send and retire_written for the ticket `ticket`, which must be
// published (assumed: the waiter waits for its edge). Returns the
// producer-and-sequence byte of the payload.
static uint32_t gather_one(uint64_t ticket) {
    uint64_t entry = atomic_load_explicit(&ring[ticket & (RING - 1)], memory_order_acquire);
    __VERIFIER_assume((entry >> 16) == ticket);
    uint64_t bit = entry & FREE_MASK;
    int lane = lane_of(bit);
    uint32_t state = atomic_load_explicit(&lane_state[lane], memory_order_relaxed);
#ifdef BROKEN_FREE_EARLY
    atomic_store_explicit(&lane_state[lane], LANE_FREE, memory_order_relaxed);
    atomic_fetch_or_explicit(&gate, bit, memory_order_release);
#endif
    uint32_t length = atomic_load_explicit(&ring_length[ticket & (RING - 1)], memory_order_relaxed);
    uint32_t payload = atomic_load_explicit(&lane_payload[lane], memory_order_relaxed);
    int message_intact = state == LANE_PUBLISHED && payload == length && (payload >> 8) == ticket;
    assert(message_intact);
#ifndef BROKEN_FREE_EARLY
    atomic_store_explicit(&lane_state[lane], LANE_FREE, memory_order_relaxed);
    uint64_t old = atomic_fetch_or_explicit(&gate, bit, memory_order_release);
    assert((old & bit) == 0);
#endif
    return payload & 0xff;
}

#define PAYLOAD(producer, sequence) ((uint32_t)(((producer) + 1) * 16 + (sequence) + 1))

#if SCENARIO == 1

static void* producer(void* argument) {
    uint32_t id = (uint32_t)(uintptr_t)argument;
    for (uint32_t sequence = 0; sequence < 2; ++sequence) send_one(PAYLOAD(id, sequence), 1);
    return 0;
}

static void* waiter(void* argument) {
    (void)argument;
    uint32_t last[2] = {0, 0};
    for (uint64_t ticket = 1; ticket <= 4; ++ticket) {
        uint32_t payload = gather_one(ticket);
        uint32_t id = payload / 16 - 1;
        assert(id < 2);
        assert(payload > last[id]); // each producer's messages keep their order
        last[id] = payload;
    }
    return 0;
}

int main(void) {
    atomic_init(&gate, ACCEPTING | (GENERATION << GENERATION_SHIFT) | ALL_FREE);
    atomic_init(&next_ticket, 1);
    pthread_t threads[3];
    pthread_create(&threads[0], 0, producer, (void*)(uintptr_t)0);
    pthread_create(&threads[1], 0, producer, (void*)(uintptr_t)1);
    pthread_create(&threads[2], 0, waiter, 0);
    for (int index = 0; index < 3; ++index) pthread_join(threads[index], 0);
    assert((atomic_load(&gate) & FREE_MASK) == ALL_FREE);
    assert(atomic_load(&next_ticket) == 5);
    return 0;
}

#elif SCENARIO == 2

static _Atomic uint64_t tickets_taken[2];

static void* producer(void* argument) {
    uint32_t id = (uint32_t)(uintptr_t)argument;
    uint64_t ticket = send_one(PAYLOAD(id, 0), 0);
    atomic_store_explicit(&tickets_taken[id], ticket, memory_order_relaxed);
    return 0;
}

static void* closer(void* argument) {
    (void)argument;
#ifdef BROKEN_PLAIN_CLOSE
    uint64_t old = atomic_load_explicit(&gate, memory_order_acquire);
    atomic_store_explicit(&gate, old & ~ACCEPTING, memory_order_release);
#else
    uint64_t old = atomic_load_explicit(&gate, memory_order_acquire);
    while (!atomic_compare_exchange_strong_explicit(&gate, &old, old & ~ACCEPTING, memory_order_acq_rel,
                                                    memory_order_acquire)) {
    }
#endif
    return 0;
}

int main(void) {
    atomic_init(&gate, ACCEPTING | (GENERATION << GENERATION_SHIFT) | ALL_FREE);
    atomic_init(&next_ticket, 1);
    pthread_t threads[3];
    pthread_create(&threads[0], 0, producer, (void*)(uintptr_t)0);
    pthread_create(&threads[1], 0, producer, (void*)(uintptr_t)1);
    pthread_create(&threads[2], 0, closer, 0);
    for (int index = 0; index < 3; ++index) pthread_join(threads[index], 0);
    // The waiter, after the joins: discard what was published.
    uint64_t published = atomic_load(&next_ticket) - 1;
    for (uint64_t ticket = 1; ticket <= published; ++ticket) gather_one(ticket);
    uint64_t final_gate = atomic_load(&gate);
    assert((final_gate & ACCEPTING) == 0);
    assert((final_gate & FREE_MASK) == ALL_FREE);
    return 0;
}

#endif
