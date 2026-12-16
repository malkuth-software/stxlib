// Weak-memory model check of stx_minmallocpp's growth in place of a page
// of one block (allocator.hpp, resize_in_place; heap.cpp resize_singleton,
// region.cpp extend_run and shorten_run) against what other threads do to
// the same region at the same time.
//
// What runs concurrently with a resize, from src/state/stx_minmallocpp
// (each step names the function it copies; keep them in step):
//   resize (heap.cpp resize_singleton): under the structure lock, extend
//     the run by the free slices directly after it (region.cpp
//     extend_run: the tag at the run's end, remove_run, the new last tag,
//     the rest of the free run back, commit_run's count) and publish the
//     new slices' heads with release stores, then the page's slices and
//     its block_bytes (a relaxed atomic store); or shrink: unpublish the
//     tail's heads, then shorten_run (the kept run's new last tag,
//     give_run);
//   a neighbour's release (heap.cpp free_page, after the remote release
//     that brought its count to zero): under the lock, unpublish its heads,
//     give_run (the used counts, coalesce_and_insert);
//   an allocation (heap.cpp take_run_locked then make_page): take_run under
//     the lock (first fit here; the index's choice is not part of any
//     property), then outside it the page's plain fields and the heads'
//     release stores;
//   trim (heap.cpp trim_heap, region.cpp decommit_idle_units): under the
//     lock, every unit with no used slice is decommitted;
//   usable_size and a refused release (allocator.cpp locate_live): no
//     lock; an acquire load of a slice's head, then the named page's
//     divide_magic (plain, fixed while the page exists) and block_bytes (a
//     relaxed atomic load).
// The structure lock is modelled as a pthread mutex, which GenMC treats as
// an acquire on lock and a release on unlock: the code's spin lock
// (page.hpp, LockScope) is an exchange with acquire and a store with
// release.
//
// The region: 4 data slices in 2 units of 2. At the start A owns slice 0,
// B slice 1, and slices 2 and 3 are one free run; every unit is
// committed. Threads:
//   grower   resizes A to 2 slices (it can only once B is gone), then back
//            to 1 (SCENARIO 1), or to 3 slices and stays (SCENARIO 2);
//   neighbour releases B, then allocates C of one slice;
//   trimmer  trims;
//   reader   usable_size(A) (allowed while A's owner resizes it; the
//            contract says the answer may be either size).
// A stale release or usable_size of an address in B, racing the making of
// C there, is not modelled: it is a client error (a use of a block after
// its release), outside the refusal argument (proofs/REPORT.md, release),
// and GenMC reports it as a race on the remade page's divide_magic, as the
// code has it.
// After the joins: every slice is in exactly one run (a taken one, named
// by its heads, or a free one, tagged at both ends); A and C do not
// overlap; a taken slice's unit is committed (trim never decommits what a
// grown run uses); the reader saw A's size as one of the sizes A had; and
// GenMC reports any data race on the plain fields.
//
// The checker is shown to see: -DBROKEN_UNLOCKED_GROW extends the run
// without the lock (a race on the plain tags); -DBROKEN_UNCOUNTED_GROW
// leaves the used counts alone (trim decommits a unit the grown run uses);
// -DBROKEN_PLAIN_BYTES writes block_bytes as a plain field (a race with
// usable_size).
//
// Run (GenMC 0.20; the compiler's arguments follow "--"):
//   genmc -- -DSCENARIO=1 proofs/genmc/stx_minmallocpp_growth.c
// and SCENARIO=2, and each broken variant with SCENARIO=1. The passing
// runs and BROKEN_UNCOUNTED_GROW (status 42, "Assertion violation:
// used[unit] == taken_in_unit[unit]") are recorded by tools/ic_record_run.py
// (tools/ic/model_checks.toml); BROKEN_UNLOCKED_GROW and BROKEN_PLAIN_BYTES
// end with status 42 and "Error: Non-atomic race!", which the record's rule
// (a broken run names the assertion it trips) does not take, so they are
// run by hand (proofs/REPORT.md gives the runs).

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

#define SLICES 4
#define UNIT 2
#define UNITS (SLICES / UNIT)
#define SLICE_BYTES 65536u

static pthread_mutex_t structure_lock;

// Under the lock: the boundary tags, the free runs (the TLSF lists as a
// set: the length of the free run starting at each slice), the units.
static unsigned lengths[SLICES];
static unsigned listed[SLICES];
static unsigned used[UNITS];
static unsigned committed[UNITS];

// Read without the lock.
static _Atomic unsigned heads[SLICES]; // 0, or 1 + the page's first slice

// The pages, by first slice: divide_magic and slices plain (fixed while the
// page exists, or the owner's), block_bytes as the code reaches it.
static unsigned divide_magic[SLICES];
static unsigned page_slices[SLICES];
#ifdef BROKEN_PLAIN_BYTES
static unsigned block_bytes[SLICES];
#define STORE_BYTES(at, value) (block_bytes[at] = (value))
#define LOAD_BYTES(at) (block_bytes[at])
#else
static _Atomic unsigned block_bytes[SLICES];
#define STORE_BYTES(at, value) atomic_store_explicit(&block_bytes[at], (value), memory_order_relaxed)
#define LOAD_BYTES(at) atomic_load_explicit(&block_bytes[at], memory_order_relaxed)
#endif

static unsigned c_slice = SLICES; // where C was made, for the final check
static unsigned seen_size;        // what the reader's usable_size(A) gave

// ---- region.cpp's steps ----------------------------------------------------------

static void insert_run(unsigned slice, unsigned length) {
    lengths[slice] = length;
    lengths[slice + length - 1] = length;
    listed[slice] = length;
}

static void remove_run(unsigned slice, unsigned length) {
    assert(lengths[slice] == length && lengths[slice + length - 1] == length);
    assert(listed[slice] == length);
    listed[slice] = 0;
}

static void coalesce_and_insert(unsigned slice, unsigned count) {
    unsigned first = slice, length = count;
    if (first > 0 && lengths[first - 1] != 0) {
        unsigned before = lengths[first - 1];
        remove_run(first - before, before);
        first -= before;
        length += before;
    }
    unsigned end = slice + count;
    if (end < SLICES && lengths[end] != 0) {
        unsigned after = lengths[end];
        remove_run(end, after);
        length += after;
    }
    insert_run(first, length);
}

static void count_used(unsigned first, unsigned count) {
#ifndef BROKEN_UNCOUNTED_GROW
    for (unsigned slice = first; slice < first + count; ++slice) used[slice / UNIT] += 1;
#endif
}

static void commit_run(unsigned first, unsigned count) {
    for (unsigned slice = first; slice < first + count; ++slice) committed[slice / UNIT] = 1;
    count_used(first, count);
}

static void give_run(unsigned slice, unsigned count) {
    for (unsigned at = slice; at < slice + count; ++at) {
        assert(used[at / UNIT] >= 1);
        used[at / UNIT] -= 1;
    }
    coalesce_and_insert(slice, count);
}

static int extend_run(unsigned slice, unsigned count, unsigned extra) {
    unsigned end = slice + count;
    if (end >= SLICES || extra > SLICES - end) return 0;
    unsigned length = lengths[end];
    if (length < extra) return 0;
    remove_run(end, length);
    unsigned taken_end = end + extra;
    lengths[taken_end - 1] = 0;
    if (length > extra) insert_run(taken_end, length - extra);
    commit_run(end, extra);
    return 1;
}

static void shorten_run(unsigned slice, unsigned count, unsigned keep) {
    lengths[slice + keep - 1] = 0;
    give_run(slice + keep, count - keep);
}

// take_run, first fit.
static unsigned take_run(unsigned count) {
    for (unsigned slice = 0; slice < SLICES; ++slice) {
        unsigned length = listed[slice];
        if (length < count) continue;
        remove_run(slice, length);
        lengths[slice] = 0;
        lengths[slice + count - 1] = 0;
        if (length > count) insert_run(slice + count, length - count);
        commit_run(slice, count);
        return slice;
    }
    return SLICES;
}

// ---- heap.cpp's steps -------------------------------------------------------------

// resize_singleton for the page at `head`.
static unsigned resize(unsigned head, unsigned slices) {
    unsigned have = page_slices[head];
    if (slices == have) return have * SLICE_BYTES;
#ifndef BROKEN_UNLOCKED_GROW
    pthread_mutex_lock(&structure_lock);
#endif
    if (slices > have) {
        if (!extend_run(head, have, slices - have)) {
#ifndef BROKEN_UNLOCKED_GROW
            pthread_mutex_unlock(&structure_lock);
#endif
            return 0;
        }
        for (unsigned slice = have; slice < slices; ++slice)
            atomic_store_explicit(&heads[head + slice], head + 1, memory_order_release);
    } else {
        for (unsigned slice = slices; slice < have; ++slice)
            atomic_store_explicit(&heads[head + slice], 0, memory_order_release);
        shorten_run(head, have, slices);
    }
    page_slices[head] = slices;
    STORE_BYTES(head, slices * SLICE_BYTES);
#ifndef BROKEN_UNLOCKED_GROW
    pthread_mutex_unlock(&structure_lock);
#endif
    return slices * SLICE_BYTES;
}

// free_page
static void free_page(unsigned head) {
    unsigned slices = page_slices[head];
    pthread_mutex_lock(&structure_lock);
    for (unsigned slice = 0; slice < slices; ++slice)
        atomic_store_explicit(&heads[head + slice], 0, memory_order_release);
    give_run(head, slices);
    pthread_mutex_unlock(&structure_lock);
}

// take_run_locked, then make_page for a page of one block of one slice.
static unsigned make_single(void) {
    pthread_mutex_lock(&structure_lock);
    unsigned slice = take_run(1);
    pthread_mutex_unlock(&structure_lock);
    if (slice == SLICES) return SLICES;
    divide_magic[slice] = 1;
    page_slices[slice] = 1;
    STORE_BYTES(slice, SLICE_BYTES);
    atomic_store_explicit(&heads[slice], slice + 1, memory_order_release);
    return slice;
}

// decommit_idle_units
static void trim(void) {
    pthread_mutex_lock(&structure_lock);
    for (unsigned unit = 0; unit < UNITS; ++unit) {
        if (used[unit] == 0 && committed[unit]) committed[unit] = 0;
    }
    pthread_mutex_unlock(&structure_lock);
}

// locate_live's reads, then the size (usable_size); 0 when no page is
// named or the address is not a block's start.
static unsigned usable_size_at(unsigned slice, unsigned offset) {
    unsigned code = atomic_load_explicit(&heads[slice], memory_order_acquire);
    if (code == 0) return 0;
    unsigned head = code - 1;
    unsigned magic = divide_magic[head];
    // A page of one block: magic 1, so only offset 0 from its start is a
    // block's first byte.
    unsigned from_start = (slice - head) * SLICE_BYTES + offset;
    if (magic != 1 || from_start != 0) return 0;
    return LOAD_BYTES(head);
}

// ---- the threads --------------------------------------------------------------------

static void* grower(void* argument) {
    (void)argument;
#if SCENARIO == 2
    unsigned grown = resize(0, 3);
    assert(grown == 0 || grown == 3 * SLICE_BYTES);
#else
    unsigned grown = resize(0, 2);
    assert(grown == 0 || grown == 2 * SLICE_BYTES);
    unsigned shrunk = resize(0, 1);
    assert(shrunk == SLICE_BYTES);
#endif
    return 0;
}

static void* neighbour(void* argument) {
    (void)argument;
    free_page(1);
    c_slice = make_single();
    return 0;
}

static void* trimmer(void* argument) {
    (void)argument;
    trim();
    return 0;
}

static void* reader(void* argument) {
    (void)argument;
    seen_size = usable_size_at(0, 0);
    return 0;
}

int main(void) {
    pthread_mutex_init(&structure_lock, 0);
    // A at slice 0, B at slice 1, slices 2 and 3 free; both units
    // committed.
    for (unsigned head = 0; head < 2; ++head) {
        divide_magic[head] = 1;
        page_slices[head] = 1;
        STORE_BYTES(head, SLICE_BYTES);
        atomic_init(&heads[head], head + 1);
        lengths[head] = 0;
    }
    atomic_init(&heads[2], 0);
    atomic_init(&heads[3], 0);
    insert_run(2, 2);
    used[0] = 2;
    used[1] = 0;
    committed[0] = 1;
    committed[1] = 1;

    pthread_t threads[4];
    pthread_create(&threads[0], 0, grower, 0);
    pthread_create(&threads[1], 0, neighbour, 0);
    pthread_create(&threads[2], 0, trimmer, 0);
    pthread_create(&threads[3], 0, reader, 0);
    for (int index = 0; index < 4; ++index) pthread_join(threads[index], 0);

    // Every slice in one run: taken (its head names a page whose run holds
    // it) or free (in exactly one listed run).
    unsigned free_marks[SLICES] = {0, 0, 0, 0};
    for (unsigned slice = 0; slice < SLICES; ++slice) {
        unsigned length = listed[slice];
        if (length == 0) continue;
        assert(lengths[slice] == length && lengths[slice + length - 1] == length);
        for (unsigned at = slice; at < slice + length; ++at) free_marks[at] += 1;
    }
    unsigned taken_in_unit[UNITS] = {0, 0};
    for (unsigned slice = 0; slice < SLICES; ++slice) {
        unsigned code = atomic_load_explicit(&heads[slice], memory_order_relaxed);
        if (code == 0) {
            assert(free_marks[slice] == 1);
            continue;
        }
        unsigned head = code - 1;
        assert(free_marks[slice] == 0);
        assert(slice >= head && slice < head + page_slices[head]);
        // A taken slice's unit is committed.
        assert(committed[slice / UNIT] == 1);
        taken_in_unit[slice / UNIT] += 1;
    }
    for (unsigned unit = 0; unit < UNITS; ++unit) assert(used[unit] == taken_in_unit[unit]);
    // A and C do not overlap.
    assert(c_slice != SLICES);
    assert(c_slice >= page_slices[0]);
    // The reader saw a size A had.
    assert(seen_size == SLICE_BYTES || seen_size == 2 * SLICE_BYTES || seen_size == 3 * SLICE_BYTES);
    return 0;
}
