// Weak-memory model check of stx_minmallocpp's region retirement
// (region.hpp, "Retiring a region"; region.cpp retire_region, add_region)
// against a release of an address in the region at the same time.
//
// What runs, from src/state/stx_minmallocpp (each step names the function
// it copies; keep them in step):
//   a stale release (allocator.cpp release_general, locate_live): no lock;
//     an acquire load of the address's directory cell; not a region cell:
//     refused; else an acquire load of the slice's head from the cell's
//     book (page.hpp slice_heads), and head_code_names against the
//     address's cell: no match, refused; a match would go on to the page
//     (place_of reads the book's header, a plain field);
//   trim's retirement (heap.cpp trim_heap, region.cpp retire_idle_regions
//     and retire_region): under the lock, the region wholly idle; its run
//     out of the index; its cell stored cell_none (release); the header's
//     base cleared (plain); the slot freed; the range released to the host
//     (os::release, here a flag the range's readers assert is clear);
//   a re-add (region.cpp add_region) in the freed slot, which keeps its
//     book: under the lock, the header's base set (plain) and the new cell
//     published (release); then, outside the lock, a page made at the same
//     slice (heap.cpp make_page: its head stored with release, stamped
//     with the new cell, page.hpp head_code).
// The structure lock is a pthread mutex, as in stx_minmallocpp_growth.c.
//
// The region: one slice of interest, slice 0, whose page was released
// before the threads start (its head 0); the region is wholly idle. The
// stale release is a second release of that page's address: a client's
// error, which the contract refuses (allocator.hpp, release).
// Scenarios (-DSCENARIO=n):
//   1  the slot's next region is at another cell (the usual case where the
//      host places reservations anew): the stale release is refused in
//      every execution and never reads a range given back;
//   2  the next region is at the same cell (the host gave the same range
//      back): the stale release may act on the new page. This is the
//      hazard the stamp leaves open (region.hpp, "What the stamp leaves
//      open"), shown here to be real: the run must fail with
//      "Assertion violation: accepted == 0".
// The checker is shown to see: -DBROKEN_NO_STAMP takes any nonzero head as
// a page's (the test before the stamp), and fails scenario 1 with the same
// assertion; -DBROKEN_TABLES_IN_REGION reads the head from the region's
// own range (the layout before books), and fails scenario 1 with
// "Assertion violation: !atomic_load_explicit(&given_back[cell], memory_order_acquire)".
//
// Run (GenMC 0.20; the compiler's arguments follow "--"):
//   genmc -- -DSCENARIO=1 proofs/genmc/stx_minmallocpp_retire.c
// and SCENARIO=2, and each broken variant with SCENARIO=1.

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

#ifndef SCENARIO
#define SCENARIO 1
#endif

#define CELLS 3      // cell 0 is never a region's (add_region refuses base 0)
#define HEAD_BITS 4  // the code: 14 where addresses are wide, 8 on wasm32
#define BOOK_CELL 1u // the cell value naming the slot's book: book | 1

static pthread_mutex_t structure_lock;

static _Atomic uintptr_t directory[CELLS];
static _Atomic unsigned book_heads[1];       // the book's slice heads (slice 0)
static uintptr_t header_base;                 // RegionHeader::base, plain
static _Atomic int given_back[CELLS];         // the host has the cell's range back
static _Atomic unsigned region_heads[CELLS];  // BROKEN_TABLES_IN_REGION: heads in the range
static int idle = 1;                          // run_length[0] == region_slices
static int slot_free = 0;
static _Atomic int accepted;

static unsigned head_code(const unsigned cell, const unsigned head) { return (cell << HEAD_BITS) | head; }

static int head_code_names(const unsigned code, const unsigned cell) {
#if defined(BROKEN_NO_STAMP)
    (void)cell;
    return code != 0;
#else
    return (code >> HEAD_BITS) == cell;
#endif
}

// allocator.cpp release_general and locate_live, up to the page.
static void stale_release(const unsigned cell) {
    const uintptr_t value = atomic_load_explicit(&directory[cell], memory_order_acquire);
    if ((value & 1u) == 0) return; // not a region cell: refused
#if defined(BROKEN_TABLES_IN_REGION)
    assert(!atomic_load_explicit(&given_back[cell], memory_order_acquire));
    const unsigned code = atomic_load_explicit(&region_heads[cell], memory_order_acquire);
#else
    const unsigned code = atomic_load_explicit(&book_heads[0], memory_order_acquire);
#endif
    if (!head_code_names(code, cell)) return; // refused
    // Would go on to the page: place_of reads the header.
    const uintptr_t base = header_base;
    (void)base;
    atomic_store_explicit(&accepted, 1, memory_order_relaxed);
}

// region.cpp retire_idle_regions and retire_region, from trim_heap.
static void retire(const unsigned cell) {
    pthread_mutex_lock(&structure_lock);
    if (idle && !slot_free) {
        atomic_store_explicit(&directory[cell], 0, memory_order_release);
        header_base = 0;
        slot_free = 1;
        atomic_store_explicit(&given_back[cell], 1, memory_order_release);
    }
    pthread_mutex_unlock(&structure_lock);
}

// region.cpp add_region in the freed slot, then heap.cpp make_page at
// slice 0.
static void add_and_make(const unsigned cell) {
    int added = 0;
    pthread_mutex_lock(&structure_lock);
    if (slot_free) {
        slot_free = 0;
        idle = 0; // the page about to be made takes slice 0's run
        atomic_store_explicit(&given_back[cell], 0, memory_order_release);
        header_base = (uintptr_t)cell << 24;
        atomic_store_explicit(&directory[cell], BOOK_CELL, memory_order_release);
        added = 1;
    }
    pthread_mutex_unlock(&structure_lock);
    if (!added) return;
    atomic_store_explicit(&book_heads[0], head_code(cell, 0), memory_order_release);
    atomic_store_explicit(&region_heads[cell], head_code(cell, 0), memory_order_release);
}

static void* releaser(void* argument) {
    (void)argument;
    stale_release(1);
    return 0;
}

static void* retirer(void* argument) {
    (void)argument;
    retire(1);
    return 0;
}

static void* adder(void* argument) {
    (void)argument;
#if SCENARIO == 2
    add_and_make(1);
#else
    add_and_make(2);
#endif
    return 0;
}

int main(void) {
    pthread_mutex_init(&structure_lock, 0);
    atomic_init(&directory[0], 0);
    atomic_init(&directory[1], BOOK_CELL);
    atomic_init(&directory[2], 0);
    atomic_init(&book_heads[0], 0);
    for (unsigned cell = 0; cell < CELLS; ++cell) {
        atomic_init(&given_back[cell], cell == 1 ? 0 : 1);
        atomic_init(&region_heads[cell], 0);
    }
    header_base = (uintptr_t)1 << 24;
    atomic_init(&accepted, 0);
    pthread_t threads[3];
    pthread_create(&threads[0], 0, releaser, 0);
    pthread_create(&threads[1], 0, retirer, 0);
    pthread_create(&threads[2], 0, adder, 0);
    for (unsigned index = 0; index < 3; ++index) pthread_join(threads[index], 0);
    assert(accepted == 0);
    return 0;
}
