// Weak-memory model check of the MPSC batch queue (include/stxlib/detail/
// batch_queue.hpp; obligation stxlib.batch_queue.handoff_weak_memory,
// include/stxlib/batch_queue.ic.toml).
//
// The protocol, from batch_queue.hpp (keep the two in step):
//   push: claim the node's link with a compare-exchange from null (UNSET
//     here) to the bottom marker, relaxed, and refuse the node when its
//     link is not null (queued already, or held in a taken batch); load the
//     head (relaxed); write the node's link to it, or the bottom marker for
//     an empty head; compare-exchange the head from that value to the node,
//     release on success and relaxed on failure; on failure retry with the
//     head the failure read. A push that finds the seal puts the link back
//     to null and refuses. (The code's compare-exchange is the weak form; a spurious
//     failure only adds a retry, so the model's strong form explores every
//     outcome the weak one can reach but those retries.)
//   take: if the head is the seal, nothing (the consumer alone seals);
//     else exchange the head with null, acquire; reverse the detached list,
//     which still ends at the bottom marker.
//   close: exchange the head with the seal, acquire; reverse what it
//     detached.
//   Batch::next: hands a node back and puts its link to null, so only then
//     can the node be pushed again.
//
// Why each node is handed over once, intact and in order:
//   - every push and every take is a read-modify-write of the head, so the
//     head's modification order holds them all, and each reads the value
//     the one before it wrote: no push is lost and no node is detached
//     twice (a take by plain load and store breaks this:
//     BROKEN_LOAD_STORE_TAKE);
//   - each push's release heads a release sequence that every later
//     read-modify-write of the head continues, so the take's acquire
//     synchronises with every push it detaches, however many pushes came
//     after it: the payload and the link each producer wrote before its
//     push are the ones the consumer reads (a relaxed push or a relaxed
//     take breaks this: BROKEN_RELAXED_PUSH, BROKEN_RELAXED_TAKE);
//   - no ABA: a push never reads through the head it replaces, so a node
//     detached, recycled and pushed again (scenario 3) is a correct top for
//     the pushes after it;
//   - no push stranded by the close: the close is a read-modify-write of
//     the head too, so each push is before it (and handed over by it or an
//     earlier take) or after it (and finds the seal); a take after the
//     close that unsealed the head and sealed it again in two steps would
//     lose a push between them (BROKEN_UNSEALED_TAKE);
//   - no node placed twice: a queued node's link is never null (the oldest
//     links to the bottom marker), and the claim is a read-modify-write of
//     the link, so of two pushes of one node only the one whose claim reads
//     null places it; the other is refused and changes nothing. A check of
//     the link by load, then a store, lets both place it: a self-loop or a
//     lost tail (BROKEN_UNCLAIMED_PUSH).
//
// A node's link starts UNSET (null) and its payload 0, and the consumer puts both
// back when it hands a node over, so a read of either before the producer's
// writes reached the consumer is a value no push wrote. The payload and
// the links are relaxed atomics here, not plain fields, so
// that a missing synchronisation shows as a stale value the assertions
// name rather than as a data race report; with plain fields the correct
// protocol is race-free by the same happens-before edges.
//
// Scenarios (-DSCENARIO=n):
//   1  two producers push two nodes each, racing a consumer that takes
//      twice; main takes the rest after the joins. Every node is taken
//      once, with its payload, and each producer's nodes come out in the
//      order it pushed them, across batches.
//   2  a take on an empty queue racing one push; main takes the rest. The
//      racing take sees nothing or the node, never a partial node, and the
//      node is taken once.
//   3  recycling (the ABA shape): the consumer takes, and pushes a node it
//      took again with a new payload, while a producer pushes; main takes
//      the rest. Every push is taken once, with the payload of that push.
//   4  a close racing pushes: two producers push one node each while the
//      consumer takes, closes and takes again; main takes after the joins.
//      Every push refused or taken once, never both, with its payload.
//   5  the claim: two threads push the same node while a third pushes
//      another; main takes after the joins. One push of the node queues it
//      and the other is refused as queued already; each node is taken once,
//      with its payload, and every link is null again at the end.
// The checker is shown to see:
//   -DBROKEN_RELAXED_PUSH     scenario 1: the push's compare-exchange is
//                             relaxed on success: "payload_intact".
//   -DBROKEN_RELAXED_TAKE     scenario 1: the take's exchange is relaxed:
//                             "payload_intact".
//   -DBROKEN_LOAD_STORE_TAKE  scenario 1: the take loads the head and then
//                             stores null, two steps: a push between them
//                             is lost: "taken_once".
//   -DBROKEN_UNSEALED_TAKE    scenario 4: a take after the close exchanges
//                             the seal for null and stores the seal back:
//                             a push between them is lost: "taken_once".
//   -DBROKEN_UNCLAIMED_PUSH   scenario 5: the push checks the link by load
//                             and then stores it: both pushes place the
//                             node, so the batch holds it twice:
//                             "batch_linked".
//
// Run (GenMC 0.20), under RC11 (the default) and under IMM:
//   genmc -- -DSCENARIO=1 proofs/genmc/stxlib_batch_queue.c
//   genmc --imm -- -DSCENARIO=1 proofs/genmc/stxlib_batch_queue.c
// A passing run reports "No errors were detected"; a broken one exits with
// status 42 and "Assertion violation: <the assertion>".

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

#define NODES 5
#define NONE (-1)
// The closed head: no node's index.
#define SEAL NODES
// The queue's bottom marker: the oldest queued node's link, never queued.
#define BOTTOM (NODES + 1)
// A null link: the node is not queued. A consumer that reads it for a
// detached node read the node before its producer's writes reached it.
#define UNSET (-2)
// What push returns for a node it refused because its link is not null.
#define QUEUED_ALREADY 2
// More attempts than there are other writes to the head in any scenario
// (at most four pushes and two takes besides the pushing one), so no
// execution leaves a push unplaced; asserted.
#define ATTEMPTS 8

static _Atomic int head = NONE;
static _Atomic int link_of[NODES];
static _Atomic int payload_of[NODES];
// What every take has handed over, in order: written by the consumer and
// by main, one after the other (ordered by the join).
static int taken_count[NODES];
static int taken_payload[NODES][2];
static int taken_order[2 * NODES];
static int taken_total;

// Returns 1 when the node was queued, 0 when the queue was closed, and
// QUEUED_ALREADY when the node's link was not null. The payload is the
// caller's write before the push; a refused push leaves the node as it was,
// so the model writes it after the claim.
static int push(int node, int payload) {
#ifdef BROKEN_UNCLAIMED_PUSH
    if (atomic_load_explicit(&link_of[node], memory_order_relaxed) != UNSET) return QUEUED_ALREADY;
    atomic_store_explicit(&link_of[node], BOTTOM, memory_order_relaxed);
#else
    int unlinked = UNSET;
    if (!atomic_compare_exchange_strong_explicit(&link_of[node], &unlinked, BOTTOM, memory_order_relaxed,
                                                 memory_order_relaxed)) {
        return QUEUED_ALREADY;
    }
#endif
    atomic_store_explicit(&payload_of[node], payload, memory_order_relaxed);
    int expected = atomic_load_explicit(&head, memory_order_relaxed);
    int placed = 0;
    for (int attempt = 0; attempt < ATTEMPTS && !placed; ++attempt) {
        if (expected == SEAL) {
            atomic_store_explicit(&link_of[node], UNSET, memory_order_relaxed);
            return 0;
        }
        atomic_store_explicit(&link_of[node], expected == NONE ? BOTTOM : expected, memory_order_relaxed);
#ifdef BROKEN_RELAXED_PUSH
        placed = atomic_compare_exchange_strong_explicit(&head, &expected, node, memory_order_relaxed,
                                                         memory_order_relaxed);
#else
        placed = atomic_compare_exchange_strong_explicit(&head, &expected, node, memory_order_release,
                                                         memory_order_relaxed);
#endif
    }
    assert(placed);
    return 1;
}

// take(), then the batch's walk: records each node's payload. Returns the
// count taken.
static int hand_over(int detached);

static int take(void) {
#if defined(BROKEN_UNSEALED_TAKE)
    int detached = atomic_exchange_explicit(&head, NONE, memory_order_acquire);
    if (detached == SEAL) {
        atomic_store_explicit(&head, SEAL, memory_order_relaxed);
        return 0;
    }
#elif defined(BROKEN_LOAD_STORE_TAKE)
    int detached = atomic_load_explicit(&head, memory_order_acquire);
    atomic_store_explicit(&head, NONE, memory_order_relaxed);
#elif defined(BROKEN_RELAXED_TAKE)
    int detached = atomic_exchange_explicit(&head, NONE, memory_order_relaxed);
#else
    if (atomic_load_explicit(&head, memory_order_relaxed) == SEAL) return 0;
    int detached = atomic_exchange_explicit(&head, NONE, memory_order_acquire);
#endif
    return hand_over(detached);
}

// close(), then the batch's walk.
static int close_queue(void) {
    int detached = atomic_exchange_explicit(&head, SEAL, memory_order_acquire);
    if (detached == SEAL) return 0;
    return hand_over(detached);
}

// Reverses a detached list into push order and records each node.
static int hand_over(int detached) {
    if (detached == NONE) return 0;
    // Reverse into push order, still ending at the bottom marker.
    int ordered = BOTTOM;
    int steps = 0;
    while (detached != BOTTOM && steps < 2 * NODES) {
        int following = atomic_load_explicit(&link_of[detached], memory_order_relaxed);
        int payload = atomic_load_explicit(&payload_of[detached], memory_order_relaxed);
        // What the producer wrote before its push, both seen: the first
        // thing a missing synchronisation breaks, checked where it is read.
        int payload_intact = following != UNSET && payload != 0;
        assert(payload_intact);
        atomic_store_explicit(&link_of[detached], ordered, memory_order_relaxed);
        ordered = detached;
        detached = following;
        ++steps;
    }
    // The detached list reached the bottom marker: no cycle, no lost tail.
    int walk_ends = detached == BOTTOM;
    assert(walk_ends);
    int count = 0;
    while (ordered != BOTTOM && count < 2 * NODES) {
        int payload = atomic_load_explicit(&payload_of[ordered], memory_order_relaxed);
        int seen = taken_count[ordered];
        if (seen < 2) taken_payload[ordered][seen] = payload;
        taken_count[ordered] = seen + 1;
        if (taken_total < 2 * NODES) taken_order[taken_total] = ordered;
        ++taken_total;
        ++count;
        int following = atomic_load_explicit(&link_of[ordered], memory_order_relaxed);
        // A node of a taken batch keeps a link that is not null until it is
        // handed back: a null one here is a node the batch holds twice.
        int batch_linked = following != UNSET;
        assert(batch_linked);
        // Batch::next hands the node back with its link cleared.
        atomic_store_explicit(&link_of[ordered], UNSET, memory_order_relaxed);
        atomic_store_explicit(&payload_of[ordered], 0, memory_order_relaxed);
        ordered = following;
    }
    return count;
}

// Producer p's node k is node 2p + k, payload 10 * (node + 1).
#define PAYLOAD(node) (10 * ((node) + 1))

#if SCENARIO == 1

static void* producer(void* argument) {
    int p = (int)(long)argument;
    push(2 * p, PAYLOAD(2 * p));
    push(2 * p + 1, PAYLOAD(2 * p + 1));
    return 0;
}

static void* consumer(void* argument) {
    (void)argument;
    (void)take();
    (void)take();
    return 0;
}

int main(void) {
    for (int node = 0; node < NODES; ++node) atomic_init(&link_of[node], UNSET);
    pthread_t threads[3];
    pthread_create(&threads[0], 0, producer, (void*)0L);
    pthread_create(&threads[1], 0, producer, (void*)1L);
    pthread_create(&threads[2], 0, consumer, 0);
    for (int t = 0; t < 3; ++t) pthread_join(threads[t], 0);
    (void)take();
    for (int node = 0; node < 4; ++node) {
        int taken_once = taken_count[node] == 1;
        assert(taken_once);
        int payload_intact = taken_payload[node][0] == PAYLOAD(node);
        assert(payload_intact);
    }
    // Each producer's two nodes in the order it pushed them.
    int position[4];
    for (int at = 0; at < taken_total; ++at) position[taken_order[at]] = at;
    int in_push_order = position[0] < position[1] && position[2] < position[3];
    assert(in_push_order);
    return 0;
}

#elif SCENARIO == 2

static void* producer(void* argument) {
    (void)argument;
    push(0, PAYLOAD(0));
    return 0;
}

static void* consumer(void* argument) {
    (void)argument;
    int count = take();
    int whole_or_nothing = count == 0 || (count == 1 && taken_payload[0][0] == PAYLOAD(0));
    assert(whole_or_nothing);
    return 0;
}

int main(void) {
    for (int node = 0; node < NODES; ++node) atomic_init(&link_of[node], UNSET);
    pthread_t threads[2];
    pthread_create(&threads[0], 0, producer, 0);
    pthread_create(&threads[1], 0, consumer, 0);
    for (int t = 0; t < 2; ++t) pthread_join(threads[t], 0);
    (void)take();
    int taken_once = taken_count[0] == 1;
    assert(taken_once);
    int payload_intact = taken_payload[0][0] == PAYLOAD(0);
    assert(payload_intact);
    int empty_after = atomic_load_explicit(&head, memory_order_relaxed) == NONE;
    assert(empty_after);
    return 0;
}

#elif SCENARIO == 3

// Node 0 is pushed by main before the threads start; the consumer takes
// and, when it got node 0, pushes it again with payload 99 (recycled
// through the caller's pool). The producer pushes nodes 1 and 2.
static int recycled;

static void* producer(void* argument) {
    (void)argument;
    push(1, PAYLOAD(1));
    push(2, PAYLOAD(2));
    return 0;
}

static void* consumer(void* argument) {
    (void)argument;
    (void)take();
    if (taken_count[0] == 1) {
        push(0, 99);
        recycled = 1;
    }
    return 0;
}

int main(void) {
    for (int node = 0; node < NODES; ++node) atomic_init(&link_of[node], UNSET);
    push(0, PAYLOAD(0));
    pthread_t threads[2];
    pthread_create(&threads[0], 0, producer, 0);
    pthread_create(&threads[1], 0, consumer, 0);
    for (int t = 0; t < 2; ++t) pthread_join(threads[t], 0);
    (void)take();
    int taken_once = taken_count[1] == 1 && taken_count[2] == 1 && taken_count[0] == 1 + recycled;
    assert(taken_once);
    int payload_intact = taken_payload[1][0] == PAYLOAD(1) && taken_payload[2][0] == PAYLOAD(2) &&
                         taken_payload[0][0] == PAYLOAD(0) && (!recycled || taken_payload[0][1] == 99);
    assert(payload_intact);
    return 0;
}

#elif SCENARIO == 4

static int queued[2];

static void* producer(void* argument) {
    int p = (int)(long)argument;
    queued[p] = push(p, PAYLOAD(p));
    return 0;
}

static void* consumer(void* argument) {
    (void)argument;
    (void)take();
    (void)close_queue();
    (void)take();
    return 0;
}

int main(void) {
    for (int node = 0; node < NODES; ++node) atomic_init(&link_of[node], UNSET);
    pthread_t threads[3];
    pthread_create(&threads[0], 0, producer, (void*)0L);
    pthread_create(&threads[1], 0, producer, (void*)1L);
    pthread_create(&threads[2], 0, consumer, 0);
    for (int t = 0; t < 3; ++t) pthread_join(threads[t], 0);
    (void)take();
    for (int node = 0; node < 2; ++node) {
        int taken_once = taken_count[node] == queued[node];
        assert(taken_once);
        int payload_intact = !queued[node] || taken_payload[node][0] == PAYLOAD(node);
        assert(payload_intact);
    }
    int still_closed = atomic_load_explicit(&head, memory_order_relaxed) == SEAL;
    assert(still_closed);
    return 0;
}

#elif SCENARIO == 5

// Two threads push node 0 at once while a third pushes node 1, so the head
// is contended; main takes after the joins. (A push racing the consumer's
// hand-back of the same node on another thread is the caller's handoff of
// the node, outside the queue: not modelled.)
static int pushed[2];
static int pushed_other;

static void* producer(void* argument) {
    int p = (int)(long)argument;
    pushed[p] = push(0, PAYLOAD(0));
    return 0;
}

static void* other(void* argument) {
    (void)argument;
    pushed_other = push(1, PAYLOAD(1));
    return 0;
}

int main(void) {
    for (int node = 0; node < NODES; ++node) atomic_init(&link_of[node], UNSET);
    pthread_t threads[3];
    pthread_create(&threads[0], 0, producer, (void*)0L);
    pthread_create(&threads[1], 0, producer, (void*)1L);
    pthread_create(&threads[2], 0, other, 0);
    for (int t = 0; t < 3; ++t) pthread_join(threads[t], 0);
    (void)take();
    int claimed_once = (pushed[0] == 1 && pushed[1] == QUEUED_ALREADY) ||
                       (pushed[0] == QUEUED_ALREADY && pushed[1] == 1);
    assert(claimed_once);
    int taken_once = pushed_other == 1 && taken_count[0] == 1 && taken_count[1] == 1;
    assert(taken_once);
    int payload_intact = taken_payload[0][0] == PAYLOAD(0) && taken_payload[1][0] == PAYLOAD(1);
    assert(payload_intact);
    int unlinked_after = atomic_load_explicit(&link_of[0], memory_order_relaxed) == UNSET &&
                         atomic_load_explicit(&link_of[1], memory_order_relaxed) == UNSET &&
                         atomic_load_explicit(&head, memory_order_relaxed) == NONE;
    assert(unlinked_after);
    return 0;
}

#else
#error "SCENARIO must be 1, 2, 3, 4 or 5"
#endif
