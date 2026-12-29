// ESBMC harnesses: stx_minmallocpp's growth in place and capacity out
// (allocator.hpp, resize_in_place and allocate_at_least).
//
// The runs' invariants are proved for any number of operations, by
// induction (below), beside the proof by hand,
// proofs/stx_minmallocpp_growth_proof.md (the owner, 2026-12-15: a
// guarantee inside limits does not count).
//
// harness_runs: a page of one block grows by taking the free slices
// directly after it and shrinks by giving its tail back (region.cpp,
// extend_run and shorten_run, called by heap.cpp's resize_singleton). This
// harness keeps, beside the region's boundary tags (region.hpp: a free
// run's length at its first and last slice, 0 at the first and last slice
// of a taken run), the set they stand for: which slices each taken run
// owns, and the free runs as a set of intervals in place of the TLSF lists
// (a list's order is not part of any invariant; take_run may take any free
// run long enough, so the harness lets it take any). It drives a
// nondeterministic sequence of take, give, extend (with a host commit that
// may refuse) and shorten, each the code's own steps copied from the
// function named beside it, and after every step asserts:
//   I1 every slice is in exactly one run: one taken run, or one free run of
//      the set;
//   I2 every free run is tagged with its length at both ends and is
//      maximal (no free run touches another);
//   I3 every taken run's two end tags are 0;
//   I4 each unit's used count is the number of taken slices in it;
// and for extend and shorten: the run keeps its start, a grown run takes
// only slices no run owned (no overlap with any live block), and a refused
// extend changes nothing (the owners, the free runs, the tags at every
// run's ends and the used counts are as they were).
// The fourth operation is trim's retirement and the re-add that follows it
// (region.cpp retire_idle_regions, retire_region, add_region): when slice
// 0's tag is the region's length (the one test the code makes), the
// region is retired, which asserts that the test means no slice is taken
// and no unit used, then that the index names no run of it and its two
// end tags are 0 (the book a re-add in the slot starts from); while
// retired nothing is taken; the next fourth operation adds a region in the
// slot again, from that book, and the invariants hold from there. The
// retired state is part of the invariants (R: no run in the index, end
// tags 0, nothing taken), so the inductive step starts retired or not.
// -DBROKEN_RETIRE_LISTED leaves the run in the index and fails "a retired
// region's run is out of the index".
// remove_run's own entry check (the run is in its list with that length)
// is asserted as membership of the set.
//
// The domain: a region of `slices` data slices (8) in units of 2 (the code:
// 16,384 slices in units of 16, every one data; no step depends on the numbers except
// through the tags, so 8 slices, 2-slice units and 3 taken runs show every
// arrangement of neighbours: free or taken before, after, both, neither,
// at either end of the region), up to `bound_steps` operations (6).
//
// harness_capacity: allocate_at_least's bytes. For every class and every
// block of its page, the block's usable bytes (its class size) lie inside
// the page and inside no other block of it; for every request up to the
// largest class, at every alignment the class rule meets, the bytes are at
// least the request and at most 25% above it past 128 bytes; for a page of
// one block, whole slices, at least the request and less than a slice
// more; for a mapping, whole host pages within its reservation. Over
// layout.hpp's own functions.
//
// Run (ESBMC 8.6, from the repository root; Clang's resource include gives
// ESBMC the stdarg.h it lacks on macOS):
//   esbmc proofs/esbmc/stx_minmallocpp_growth.cpp --std c++20 -I proofs/esbmc/model \
//     -I include -I src -I $(clang -print-resource-dir)/include \
//     -DSTXLIB_PROOF_ESBMC --function harness_runs_step --unwind 57
//   (and --function harness_runs --unwind 57 -DGROWTH_STEPS=0, the new
//   region, and --function harness_capacity --unwind 57)
//   Every loop has a constant bound, the largest the class table's 56
//   turns, so --unwind 57 unrolls each completely, and ESBMC's unwinding
//   assertions (on by default) prove it; --unwind 56 fails one. Never pass
//   --no-unwinding-assertions. proofs/esbmc/model/bit is the loop-free <bit>
//   (proofs/esbmc/stx_minmallocpp.cpp says why).
//
// The runs' guarantee is by induction: harness_runs with GROWTH_STEPS=0
// checks a new region, and harness_runs_step one operation from any region
// the invariants allow, so they hold after any number of operations.
// harness_runs with steps is the bounded sequence from a new region,
// kept for its broken variants' traces; it is not needed for the result.
// The broken variants, each failing on its own invariant's message:
//   -DBROKEN_EXTEND_TAG (the grown run's new last tag not cleared) fails
//     harness_runs_step on "I3: a taken run's end tags are 0";
//   -DBROKEN_SHORTEN_TAG (the kept run's last tag left at a stale length)
//     fails harness_runs_step on "I3: a taken run's end tags are 0";
//   -DBROKEN_RETIRE_LISTED (the retired run left in the index) fails
//     harness_runs_step on "a retired region's run is out of the index";
//   -DBROKEN_NEW_REGION (a new region's run one slice short) fails
//     harness_runs -DGROWTH_STEPS=0 on "I2: no free run starts where this
//     one ends" (slice 7 is in no run; "I1: one run per slice" is the next
//     claim it breaks).

#include "esbmc_atomic_ref.hpp"
#include "state/stx_minmallocpp/region.hpp"

#include <stdint.h>

extern "C" unsigned int __VERIFIER_nondet_uint(void);
extern "C" unsigned long long __VERIFIER_nondet_ulonglong(void);
extern "C" bool __VERIFIER_nondet_bool(void);
extern "C" void __ESBMC_assume(bool);
extern "C" void __ESBMC_assert(bool, const char*);

namespace {

constexpr unsigned slices = 8;
constexpr unsigned unit = 2;
constexpr unsigned units = slices / unit;
constexpr unsigned run_limit = 3;
#if !defined(GROWTH_STEPS)
#define GROWTH_STEPS 6
#endif
constexpr unsigned bound_steps = GROWTH_STEPS;

struct Region final {
    // Retired by trim (retire_region), until a re-add in its slot.
    bool retired;
    uint16_t lengths[slices];
    // The set of free runs: the length of the free run starting at each
    // slice, 0 where none starts (the TLSF lists, unordered).
    unsigned listed[slices];
    // Which taken run owns each slice, 0 for none.
    unsigned owner[slices];
    unsigned used[units];
    // The taken runs (pages of one block): start and length, 0 when unused.
    unsigned start[run_limit + 1];
    unsigned count[run_limit + 1];
};

Region region;

// The invariants are asserted after every step and, for the inductive
// step (harness_runs_step), assumed of its nondeterministic start: one
// statement of them, either way. A macro, so that each site's message is
// the literal ESBMC's __ESBMC_assert reports: a failed claim names its
// own invariant (a function taking the message as an argument made ESBMC
// report every claim as `condition::0`).
bool assuming = false;

#define CLAIM(condition, message)               \
    do {                                        \
        if (assuming) {                         \
            __ESBMC_assume(condition);          \
        } else {                                \
            __ESBMC_assert(condition, message); \
        }                                       \
    } while (false)

// ---- region.cpp's steps, restated over the model ------------------------------------

// insert_run
void insert_run(const unsigned slice, const unsigned length) {
    __ESBMC_assert(length >= 1 && slice + length <= slices, "insert_run's entry check");
    region.lengths[slice] = static_cast<uint16_t>(length);
    region.lengths[slice + length - 1] = static_cast<uint16_t>(length);
    region.listed[slice] = length;
}

// remove_run: its entry check, then out of its list.
void remove_run(const unsigned slice, const unsigned length) {
    __ESBMC_assert(region.lengths[slice] == length && region.lengths[slice + length - 1] == length,
                   "remove_run's entry check");
    __ESBMC_assert(region.listed[slice] == length, "the run is in its list");
    region.listed[slice] = 0;
}

// coalesce_and_insert
void coalesce_and_insert(const unsigned slice, const unsigned count) {
    unsigned first = slice;
    unsigned length = count;
    if (first > 0 && region.lengths[first - 1] != 0) {
        const unsigned before = region.lengths[first - 1];
        remove_run(first - before, before);
        first = first - before;
        length = length + before;
    }
    const unsigned end = slice + count;
    if (end < slices && region.lengths[end] != 0) {
        const unsigned after = region.lengths[end];
        remove_run(end, after);
        length = length + after;
    }
    insert_run(first, length);
}

// commit_run's count (the host commit is decided by the caller).
void count_used(const unsigned first, const unsigned count) {
    for (unsigned slice = first; slice < first + count && slice < slices; ++slice) {
        region.used[slice / unit] = region.used[slice / unit] + 1;
    }
}

// take_run, with the run the index finds left open: any free run that
// holds `count` slices. No alignment (a page of one block's alignment only
// moves where in the run it starts, which insert_run's split covers).
bool take_run(const unsigned run, const unsigned count) {
    const unsigned found = __VERIFIER_nondet_uint();
    __ESBMC_assume(found < slices && region.listed[found] >= count);
    const unsigned length = region.listed[found];
    remove_run(found, length);
    const unsigned taken_end = found + count;
    region.lengths[found] = 0;
    region.lengths[taken_end - 1] = 0;
    if (length > count) insert_run(taken_end, length - count);
    count_used(found, count);
    for (unsigned slice = found; slice < taken_end; ++slice) region.owner[slice] = run;
    region.start[run] = found;
    region.count[run] = count;
    return true;
}

// give_run (the units' decommits change no table the harness checks).
void give_run(const unsigned slice, const unsigned count) {
    for (unsigned at = slice; at < slice + count; ++at) {
        __ESBMC_assert(region.used[at / unit] >= 1, "give_run's entry check");
        region.used[at / unit] = region.used[at / unit] - 1;
    }
    coalesce_and_insert(slice, count);
}

// extend_run, with the host's commit nondeterministic.
bool extend_run(const unsigned slice, const unsigned count, const unsigned extra) {
    const unsigned end = slice + count;
    if (end >= slices || extra > slices - end) return false;
    const unsigned length = region.lengths[end];
    if (length < extra) return false;
    remove_run(end, length);
    const unsigned taken_end = end + extra;
#if !defined(BROKEN_EXTEND_TAG)
    region.lengths[taken_end - 1] = 0;
#endif
    if (length > extra) insert_run(taken_end, length - extra);
    if (!__VERIFIER_nondet_bool()) {
        // commit_run refused: nothing counted.
        coalesce_and_insert(end, extra);
        return false;
    }
    count_used(end, extra);
    return true;
}

// shorten_run
void shorten_run(const unsigned slice, const unsigned count, const unsigned keep) {
    region.lengths[slice + keep - 1] = 0;
    give_run(slice + keep, count - keep);
#if defined(BROKEN_SHORTEN_TAG)
    // The kept run's last tag left at a stale length once the tail is
    // given back: in bounds (1 fits at any slice), so no index check
    // stops it, and only I3 ("a taken run's end tags are 0") sees it. Left
    // uncleared before the give instead, the stale tag makes the tail's
    // coalesce read past the region first (an array bound, not an
    // invariant).
    region.lengths[slice + keep - 1] = 1;
#endif
}

// retire_region: the run out of the index, the end tags cleared.
void retire_region() {
    __ESBMC_assert(region.lengths[0] == slices, "retire_region's entry check");
#if !defined(BROKEN_RETIRE_LISTED)
    remove_run(0, slices);
#endif
    region.lengths[0] = 0;
    region.lengths[slices - 1] = 0;
    region.retired = true;
}

// What a retirement leaves: no taken slice, no used unit, no run of the
// region in the index, and end tags a re-add can start from.
void check_retired() {
    for (unsigned slice = 0; slice < slices; ++slice) {
        __ESBMC_assert(region.owner[slice] == 0, "a wholly idle region has no taken slice");
        __ESBMC_assert(region.listed[slice] == 0, "a retired region's run is out of the index");
    }
    for (unsigned at = 0; at < units; ++at) __ESBMC_assert(region.used[at] == 0, "and no used unit");
    __ESBMC_assert(region.lengths[0] == 0 && region.lengths[slices - 1] == 0, "its end tags are 0");
}

// ---- the invariants -------------------------------------------------------------

void check_invariants() {
    // Every slice's owner is a run in use, and every run in use lies in
    // the region.
    for (unsigned slice = 0; slice < slices; ++slice) {
        CLAIM(region.owner[slice] <= run_limit, "an owner is a run");
        CLAIM(region.owner[slice] == 0 || region.count[region.owner[slice]] != 0, "an owner is a run in use");
    }
    for (unsigned run = 1; run <= run_limit; ++run) {
        CLAIM(region.count[run] == 0 || (region.start[run] < slices && region.count[run] <= slices - region.start[run]),
              "a run in use lies in the region");
    }
    for (unsigned slice = 0; slice < slices; ++slice) CLAIM(region.listed[slice] <= slices, "a listed length fits");
    // R: a retired region has no run in the index, end tags 0 (the book a
    // re-add starts from), and nothing taken or used; I1 to I4 are of a
    // live region.
    if (region.retired) {
        for (unsigned slice = 0; slice < slices; ++slice) {
            CLAIM(region.listed[slice] == 0, "R: a retired region's run is out of the index");
            CLAIM(region.owner[slice] == 0, "R: nothing is taken while retired");
        }
        for (unsigned run = 1; run <= run_limit; ++run) CLAIM(region.count[run] == 0, "R: no run in use while retired");
        for (unsigned at = 0; at < units; ++at) CLAIM(region.used[at] == 0, "R: no used unit while retired");
        CLAIM(region.lengths[0] == 0 && region.lengths[slices - 1] == 0, "R: a retired region's end tags are 0");
        return;
    }
    unsigned free_marks[slices];
    for (unsigned slice = 0; slice < slices; ++slice) free_marks[slice] = 0;
    for (unsigned slice = 0; slice < slices; ++slice) {
        const unsigned length = region.listed[slice];
        if (length == 0) continue;
        CLAIM(slice + length <= slices, "a free run lies in the region");
        CLAIM(region.lengths[slice] == length && region.lengths[slice + length - 1] == length,
                       "I2: a free run is tagged at both ends");
        CLAIM(slice == 0 || region.owner[slice - 1] != 0, "I2: no free run ends where this one starts");
        CLAIM(slice + length == slices || region.owner[slice + length] != 0,
                       "I2: no free run starts where this one ends");
        for (unsigned at = slice; at < slice + length; ++at) free_marks[at] = free_marks[at] + 1;
    }
    for (unsigned slice = 0; slice < slices; ++slice) {
        const bool taken = region.owner[slice] != 0;
        CLAIM(taken ? free_marks[slice] == 0 : free_marks[slice] == 1, "I1: one run per slice");
    }
    for (unsigned run = 1; run <= run_limit; ++run) {
        if (region.count[run] == 0) continue;
        const unsigned first = region.start[run];
        const unsigned last = first + region.count[run] - 1;
        CLAIM(region.lengths[first] == 0 && region.lengths[last] == 0, "I3: a taken run's end tags are 0");
        for (unsigned slice = 0; slice < slices; ++slice) {
            const bool inside = slice >= first && slice <= last;
            CLAIM(inside == (region.owner[slice] == run), "a taken run owns exactly its slices");
        }
    }
    for (unsigned at = 0; at < units; ++at) {
        unsigned taken = 0;
        for (unsigned slice = at * unit; slice < at * unit + unit; ++slice) taken += region.owner[slice] != 0 ? 1U : 0U;
        CLAIM(region.used[at] == taken, "I4: a unit's used count");
    }
}

// What a refused extend must leave as it was.
struct Seen final {
    unsigned listed[slices];
    unsigned owner[slices];
    unsigned used[units];
    uint16_t end_tags[slices];
};

void see(Seen& seen) {
    // The tags at every run's two ends; interior tags mean nothing.
    bool ends[slices];
    for (unsigned slice = 0; slice < slices; ++slice) ends[slice] = false;
    for (unsigned slice = 0; slice < slices; ++slice) {
        if (region.listed[slice] == 0) continue;
        ends[slice] = true;
        ends[slice + region.listed[slice] - 1] = true;
    }
    for (unsigned run = 1; run <= run_limit; ++run) {
        if (region.count[run] == 0) continue;
        ends[region.start[run]] = true;
        ends[region.start[run] + region.count[run] - 1] = true;
    }
    for (unsigned slice = 0; slice < slices; ++slice) {
        seen.listed[slice] = region.listed[slice];
        seen.owner[slice] = region.owner[slice];
        seen.end_tags[slice] = ends[slice] ? region.lengths[slice] : 0xffff;
    }
    for (unsigned at = 0; at < units; ++at) seen.used[at] = region.used[at];
}

bool same(const Seen& before, const Seen& after) {
    bool result = true;
    for (unsigned slice = 0; slice < slices; ++slice) {
        result = result && before.listed[slice] == after.listed[slice] && before.owner[slice] == after.owner[slice] &&
                 before.end_tags[slice] == after.end_tags[slice];
    }
    for (unsigned at = 0; at < units; ++at) result = result && before.used[at] == after.used[at];
    return result;
}

// One operation on a nondeterministic run: take, free, extend or
// shorten, or (operation 3) retire the region or add it again.
void step() {
    const unsigned run = 1 + __VERIFIER_nondet_uint() % run_limit;
    const unsigned operation = __VERIFIER_nondet_uint() % 4;
    if (operation == 3) {
        if (region.retired) {
            // add_region in the slot, from the book retirement left.
            region.retired = false;
            insert_run(0, slices);
        } else if (region.lengths[0] == slices) {
            retire_region();
            check_retired();
        }
    } else if (region.retired) {
        // Nothing is taken from a retired region.
        return;
    } else if (region.count[run] == 0) {
        if (operation != 0) return;
        const unsigned count = 1 + __VERIFIER_nondet_uint() % slices;
        unsigned largest = 0;
        for (unsigned slice = 0; slice < slices; ++slice) largest = region.listed[slice] > largest ? region.listed[slice] : largest;
        if (largest < count) return;
        static_cast<void>(take_run(run, count));
    } else if (operation == 0) {
        // free_page: the slice heads go, then give_run.
        const unsigned first = region.start[run];
        const unsigned count = region.count[run];
        for (unsigned slice = first; slice < first + count; ++slice) region.owner[slice] = 0;
        region.count[run] = 0;
        give_run(first, count);
    } else if (operation == 1) {
        const unsigned first = region.start[run];
        const unsigned count = region.count[run];
        const unsigned extra = 1 + __VERIFIER_nondet_uint() % slices;
        Seen before{};
        see(before);
        const bool grown = extend_run(first, count, extra);
        if (grown) {
            for (unsigned slice = first + count; slice < first + count + extra; ++slice) {
                __ESBMC_assert(region.owner[slice] == 0, "a grown run takes only slices no run owned");
                region.owner[slice] = run;
            }
            region.count[run] = count + extra;
        } else {
            Seen after{};
            see(after);
            __ESBMC_assert(same(before, after), "a refused extend changes nothing");
        }
        __ESBMC_assert(region.start[run] == first, "the run keeps its start");
    } else if (operation == 2) {
        const unsigned first = region.start[run];
        const unsigned count = region.count[run];
        if (count < 2) return;
        const unsigned keep = 1 + __VERIFIER_nondet_uint() % (count - 1);
        for (unsigned slice = first + keep; slice < first + count; ++slice) region.owner[slice] = 0;
        region.count[run] = keep;
        shorten_run(first, count, keep);
        __ESBMC_assert(region.start[run] == first, "the run keeps its start");
    }
}

} // namespace

void harness_runs() {
    for (unsigned slice = 0; slice < slices; ++slice) {
        region.lengths[slice] = 0;
        region.listed[slice] = 0;
        region.owner[slice] = 0;
    }
    for (unsigned at = 0; at < units; ++at) region.used[at] = 0;
    for (unsigned run = 0; run <= run_limit; ++run) {
        region.start[run] = 0;
        region.count[run] = 0;
    }
    region.retired = false;
    // A new region: its data is one free run (add_region).
#if !defined(BROKEN_NEW_REGION)
    insert_run(0, slices);
#else
    insert_run(0, slices - 1);
#endif
    check_invariants();
    for (unsigned count = 0; count < bound_steps; ++count) {
        step();
        check_invariants();
    }
}

// The inductive step: any region the invariants allow (retired or not;
// any tags, lists, owners and used counts that meet I1 to I4, or R when
// retired; up to run_limit taken runs) and one operation from it. With harness_runs' check of a new region
// (-DGROWTH_STEPS=0 checks only that), the invariants hold after any
// number of operations, not only bound_steps of them.
void harness_runs_step() {
    region.retired = __VERIFIER_nondet_bool();
    for (unsigned slice = 0; slice < slices; ++slice) {
        region.lengths[slice] = static_cast<uint16_t>(__VERIFIER_nondet_uint());
        region.listed[slice] = __VERIFIER_nondet_uint();
        region.owner[slice] = __VERIFIER_nondet_uint();
    }
    for (unsigned at = 0; at < units; ++at) region.used[at] = __VERIFIER_nondet_uint();
    region.start[0] = 0;
    region.count[0] = 0;
    for (unsigned run = 1; run <= run_limit; ++run) {
        region.start[run] = __VERIFIER_nondet_uint();
        region.count[run] = __VERIFIER_nondet_uint();
    }
    assuming = true;
    check_invariants();
    assuming = false;
    step();
    check_invariants();
}

void harness_capacity() {
    using namespace stxlib::stx_minmallocpp;
    using stxlib::u64;
    using stxlib::usize;
    // A class block: its usable bytes are its class size, inside its page
    // and inside no other block of the page.
    const usize index = static_cast<usize>(__VERIFIER_nondet_ulonglong());
    __ESBMC_assume(index < class_count);
    const ClassShape shape = shape_of_class(index);
    const u64 block = __VERIFIER_nondet_ulonglong();
    const u64 other = __VERIFIER_nondet_ulonglong();
    __ESBMC_assume(block < shape.capacity && other < shape.capacity && other != block);
    const u64 start = block * shape.block_bytes;
    const u64 end = start + shape.block_bytes;
    __ESBMC_assert(end <= static_cast<u64>(shape.page_slices) * slice_bytes, "a class block's bytes lie in its page");
    const u64 other_start = other * shape.block_bytes;
    __ESBMC_assert(end <= other_start || other_start + shape.block_bytes <= start, "and in no other block");

    // The bytes reported for a request: at least it, and at most 25% above
    // it past 128 bytes (16 bytes at most below).
    const usize bytes = static_cast<usize>(__VERIFIER_nondet_ulonglong());
    __ESBMC_assume(bytes >= 1 && bytes <= largest_class_bytes);
    const usize given = class_bytes(class_of(bytes));
    __ESBMC_assert(given >= bytes, "at least the request");
    __ESBMC_assert(bytes <= 128 ? given - bytes < block_alignment : 4 * given <= 5 * (bytes - 1),
                   "at most 25% above it past 128 bytes");

    // A page of one block: whole slices, less than a slice above the
    // request; a mapping: whole host pages within its reservation.
    const usize large = static_cast<usize>(__VERIFIER_nondet_ulonglong());
    __ESBMC_assume(large > largest_class_bytes && large <= largest_request);
    const usize single = round_up(large, slice_bytes);
    __ESBMC_assert(single >= large && single - large < slice_bytes && single % slice_bytes == 0, "whole slices");
    const usize page = static_cast<usize>(1) << (12 + __VERIFIER_nondet_uint() % 5);
    const usize mapped = round_up(large, page);
    const usize reserved = round_up(mapped, region_bytes);
    __ESBMC_assert(mapped >= large && mapped - large < page && mapped <= reserved, "whole pages within the reservation");
}
