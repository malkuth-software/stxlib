// Weak-memory model check of stx_minmallocpp's cross-thread ownership
// protocol (STXC F2, first protocol; obligation
// stxlib.stx_minmallocpp.ownership_weak_memory in proofs/ic/GATE.md).
//
// tests/stx_minmallocpp_interleave.cpp runs the allocator's own code under
// every interleaving of its marked steps, one thread at a time: that is
// sequential consistency, so it cannot see a reordering the hardware makes.
// This file is the same protocol, step for step and with each atomic
// operation's own memory order, for GenMC, which explores every execution
// the C11 memory model (RC11) allows, including the weak ones arm64 makes,
// and reports a failed assertion or a data race on the plain fields.
//
// The protocol, from src/state/stx_minmallocpp (the line each step copies
// is named beside it; keep them in step when the code changes):
//   release_remote (heap.cpp): relaxed test of the free word; fetch_or of
//     the block's bit into the remote word (seq_cst); seq_cst load of the
//     state; when the owner has nothing pending (count == pending_base) or
//     the page is abandoned, fetch_sub of one count unit (seq_cst), which
//     announces; a release that takes an abandoned page's count to zero
//     frees the page (free_released: claim, collect, abandon).
//   collect (page.hpp): seq_cst store of "owned, nothing pending", then for
//     each word a seq_cst test of the remote word, an exchange with 0, and
//     the merge into the free word and the live count.
//   abandon (heap.cpp): relaxed test of the state, collect when something
//     is pending; free the page when nothing is live; otherwise a seq_cst
//     compare-exchange from "owned, nothing pending" to "abandoned, live
//     blocks"; repeat on failure.
//   claim (heap.cpp): compare-exchange from abandoned to owned.
//
// One page of one bitmap word. Scenarios (-DSCENARIO=n):
//   1  the owner abandons its page while two threads release its two live
//      blocks: the page must be freed exactly once, after both releases,
//      and end as "no page". Its count may end off by the releases that
//      announced late: a releaser that read "owned, nothing pending" may
//      subtract its unit after the owner merged its bit and freed the page
//      (page.hpp: "a release announces to a page that was freed"). The
//      count is a hint nothing trusts; what must hold is that such a late
//      announcement leaves the owner field at "no page", so no thread
//      claims or frees the page again, and that each releaser announces at
//      most once (GenMC 0.20.0 found the late announcement, 2026-11-29,
//      when this scenario still asserted the whole state was 0);
//   2  the owner collects while two threads release, then (after they
//      finish) looks at the state as the fast path does: every release
//      must be merged (the store-buffering case the seq_cst test exists
//      for; page.hpp's comment on collect);
//   3  scenario 1 with a third block the owner keeps live: the page must
//      end abandoned with a count of exactly one, never freed.
// The checker is shown to see: -DBROKEN_RELAXED_TEST makes collect's test
// of the remote word relaxed, and -DBROKEN_NO_ANNOUNCE drops the
// announcement; each must fail scenario 2 or 1 respectively.
//
// Run (GenMC 0.20; the compiler's arguments follow "--"), as
// tools/ic/model_checks.toml does through tools/ic_record_run.py:
//   genmc -- -DSCENARIO=1 proofs/genmc/stx_minmallocpp_ownership.c
// and likewise for scenarios 2 and 3 and the two broken variants. Each
// passing run reports "No errors were detected" and the number of complete
// executions explored; the broken ones exit with status 42 and report
// the assertion they trip ("Assertion violation: live == 0" for
// BROKEN_RELAXED_TEST, "Assertion violation: atomic_load(&freed) == 1"
// for BROKEN_NO_ANNOUNCE).

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

// page.hpp's state encoding.
#define OWNER_BITS 48
#define OWNER_MASK ((UINT64_C(1) << OWNER_BITS) - 1)
#define COUNT_UNIT (UINT64_C(1) << OWNER_BITS)
#define OWNER_NONE UINT64_C(0)
#define OWNER_ABANDONED UINT64_C(1)
#define OWNER_FREEING UINT64_C(3)
#define FIRST_OWNER UINT64_C(4)
#define PENDING_BASE UINT64_C(8191)

static uint64_t owned_state(uint64_t owner) { return owner | (PENDING_BASE << OWNER_BITS); }
static uint64_t abandoned_state(uint64_t live) { return OWNER_ABANDONED | (live << OWNER_BITS); }
static uint64_t owner_of(uint64_t state) { return state & OWNER_MASK; }
static uint64_t count_of(uint64_t state) { return state >> OWNER_BITS; }

// The page.
static _Atomic uint64_t state;
static _Atomic uint64_t free_word;   // atomic in the allocator; the owner's, read relaxed by releasers
static _Atomic uint64_t remote_word;
static uint32_t live;                // plain: the owner's alone (ownership passes through state)
static _Atomic int freed;            // how many times the page was freed

static void collect(uint64_t owner) {
    assert(owner_of(atomic_load(&state)) == owner);
    atomic_store(&state, owned_state(owner));
#ifdef BROKEN_RELAXED_TEST
    if (atomic_load_explicit(&remote_word, memory_order_relaxed) == 0) return;
#else
    if (atomic_load(&remote_word) == 0) return;
#endif
    uint64_t released = atomic_exchange(&remote_word, 0);
    uint64_t known = atomic_load_explicit(&free_word, memory_order_relaxed);
    assert((known & released) == 0);  // integrity stop: released twice
    uint32_t count = (uint32_t)__builtin_popcountll(released);
    assert(count <= live);            // integrity stop: live count
    atomic_store_explicit(&free_word, known | released, memory_order_relaxed);
    live = live - count;
}

static void free_page(void) {
    atomic_fetch_add(&freed, 1);
    atomic_store(&state, OWNER_NONE);
}

static void abandon(uint64_t owner) {
    for (;;) {
        if (atomic_load_explicit(&state, memory_order_relaxed) != owned_state(owner)) collect(owner);
        if (live == 0) {
            free_page();
            return;
        }
        uint64_t expected = owned_state(owner);
        if (atomic_compare_exchange_strong(&state, &expected, abandoned_state(live))) return;
    }
}

static int claim(uint64_t owner) {
    uint64_t seen = atomic_load(&state);
    while (owner_of(seen) == OWNER_ABANDONED) {
        if (atomic_compare_exchange_strong(&state, &seen, owned_state(owner))) return 1;
    }
    return 0;
}

static void free_released(void) {
    if (!claim(OWNER_FREEING)) return;
    collect(OWNER_FREEING);
    abandon(OWNER_FREEING);
}

static void release_remote(uint64_t bit) {
    if ((atomic_load_explicit(&free_word, memory_order_relaxed) & bit) != 0) assert(0);  // refused: not ours here
    uint64_t before = atomic_fetch_or(&remote_word, bit);
    assert((before & bit) == 0);
    uint64_t seen = atomic_load(&state);
#ifdef BROKEN_NO_ANNOUNCE
    if (owner_of(seen) > OWNER_ABANDONED) return;
#else
    if (owner_of(seen) > OWNER_ABANDONED && count_of(seen) != PENDING_BASE) return;
#endif
    uint64_t prior = atomic_fetch_sub(&state, COUNT_UNIT);
    if (owner_of(prior) != OWNER_ABANDONED) return;
    if (count_of(prior) == 1) free_released();
    // remaining > 1: listed as adoptable (no state change).
}

static void* releaser(void* argument) {
    release_remote((uint64_t)(uintptr_t)argument);
    return 0;
}

static void* owner_thread(void* argument) {
    (void)argument;
#if SCENARIO == 2
    if (atomic_load_explicit(&state, memory_order_relaxed) != owned_state(FIRST_OWNER)) collect(FIRST_OWNER);
    else collect(FIRST_OWNER);  // a collect the owner makes anyway (trim_heap, make)
#else
    abandon(FIRST_OWNER);
#endif
    return 0;
}

int main(void) {
    uint32_t blocks = SCENARIO == 3 ? 3 : 2;
    atomic_init(&state, owned_state(FIRST_OWNER));
    atomic_init(&free_word, 0);
    atomic_init(&remote_word, 0);
    atomic_init(&freed, 0);
    live = blocks;
    pthread_t owner, first, second;
    pthread_create(&owner, 0, owner_thread, 0);
    pthread_create(&first, 0, releaser, (void*)(uintptr_t)1);
    pthread_create(&second, 0, releaser, (void*)(uintptr_t)2);
    pthread_join(owner, 0);
    pthread_join(first, 0);
    pthread_join(second, 0);
#if SCENARIO == 2
    // The owner's next look (its fast path tests the state relaxed): a
    // release still unmerged must show as pending.
    if (atomic_load_explicit(&state, memory_order_relaxed) != owned_state(FIRST_OWNER)) collect(FIRST_OWNER);
    assert(live == 0);
    assert(atomic_load(&freed) == 0);
#elif SCENARIO == 3
    assert(atomic_load(&freed) == 0);
    assert(owner_of(atomic_load(&state)) == OWNER_ABANDONED);
    assert(count_of(atomic_load(&state)) == 1);
#else
    assert(atomic_load(&freed) == 1);
    uint64_t final_state = atomic_load(&state);
    assert(owner_of(final_state) == OWNER_NONE);
    // Late announcements, each one count unit below 0 (mod 2^16): at most
    // one per releaser.
    uint64_t late = (UINT64_C(0x10000) - count_of(final_state)) & UINT64_C(0xffff);
    assert(late <= 2);
#endif
    return 0;
}
