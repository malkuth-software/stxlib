// ESBMC harness: stx_minmallocpp's page bitmap against a set model (STXC
// F3; the third open property of proofs/REPORT.md's stx_minmallocpp table).
//
// A page's blocks are bits of its free words (page.hpp): bit b of word w
// set means block 64w + b is free; the remote words carry other threads'
// releases until collect merges them; `live` counts the blocks the owner
// has seen taken and not merged back; `summary` bit w clear promises that
// free word w is zero. This harness keeps, beside those words, the sets
// they stand for (the free blocks and the remotely released ones, each a
// bit per block that the model sets and clears one block at a time, and
// the counts of taken and remotely released blocks) and drives a nondeterministic sequence of the page's operations, each
// the code's own bit arithmetic copied from the line named beside it:
//   make     heap.cpp make_page: every block free, summary over the words;
//   take     heap.hpp take_from: the lowest set bit of the entry's word
//            cleared, live + 1;
//   point    heap.cpp point_at_free_word: the lowest summary word whose
//            free word is non-zero, clearing summary bits of zero words;
//   release  allocator.cpp (the owner's release): the bit set, the summary
//            bit set, live - 1; refused when the bit is already set;
//   remote   heap.cpp release_remote: fetch_or into the remote word,
//            refused when the free bit or the remote bit is already set;
//   collect  page.hpp collect: each non-zero remote word exchanged with 0,
//            refused (integrity stop) when it meets a free bit, merged,
//            summary set, live - popcount.
// After every step it asserts the abstraction: the free words are exactly
// the free set, the remote words exactly the remotely released set, no bit
// lies beyond the capacity, live is the taken blocks plus the released
// ones not yet merged, the invariant page_whole states (popcount of the
// free words + live = capacity) and the summary's promise. The operations
// are single-threaded here (the owner's view); their interleaving with
// other threads is the GenMC model's (proofs/genmc/stx_minmallocpp_
// ownership.c) and the interleaving checker's.
//
// The domain: up to `bound_words` words (any capacity from 1 to 64 *
// bound_words blocks) and `bound_steps` operations, each with a
// nondeterministic block. Bit positions are uniform (no operation's
// arithmetic depends on a word's index except through `word`), so two
// words show every carry between words; the default bounds are 2 and 8.
// Two harnesses: harness_page_bitmap, bound_steps operations from make,
// and harness_page_bitmap_step, the inductive step, one operation from any
// state the invariant allows. Make's state satisfying the invariant and
// every operation keeping it prove it for any number of operations on a
// page of up to bound_words words; the run from make shows the operations
// from a real start, though eight steps from make never empty the first
// word and so never take from the second.
//
// Every loop has a constant bound of at most bound_steps: the words, the
// steps, and point's rounds (one per word, its bound asserted). popcount
// and the lowest set bit are restated without loops (std::popcount and
// std::countr_zero in the code), and the sets are compared a word at a
// time, so nothing is left to a cut.
//
// Run (ESBMC 8.6, from the repository root; Clang's resource include gives
// ESBMC the stdarg.h it lacks on macOS):
//   esbmc proofs/esbmc/stx_minmallocpp_bitmap.cpp --std c++20 -I include -I src \
//     -I $(clang -print-resource-dir)/include -DSTXLIB_PROOF_ESBMC \
//     --function harness_page_bitmap --unwind 9
//   and the same with --function harness_page_bitmap_step.
//   --unwind 9 unrolls every loop completely, and ESBMC's unwinding
//   assertions (on by default) prove it: a loop cut short fails the run
//   instead of assuming its remaining paths away. Never pass
//   --no-unwinding-assertions here: an earlier form of this harness, run
//   with --unwind 70 and that flag, cut a 128-block loop and passed with 0
//   VCCs left, vacuously, broken variants included.
//   The checker is shown to see: -DBROKEN_COLLECT_SUMMARY leaves the
//   summary bit clear after a merge (fails "a clear summary bit promises a
//   zero word"; both harnesses), and -DBROKEN_TAKE_HIGH_WORD takes without
//   clearing the bit in the second word only (blocks 64 to 127; "free bits
//   are the free blocks" in harness_page_bitmap_step, which reaches it).

#include <stdint.h>

extern "C" unsigned long long __VERIFIER_nondet_ulonglong(void);
extern "C" unsigned int __VERIFIER_nondet_uint(void);
extern "C" bool __VERIFIER_nondet_bool(void);
extern "C" void __ESBMC_assume(bool);
extern "C" void __ESBMC_assert(bool, const char*);

namespace {

constexpr unsigned bound_words = 2;
constexpr unsigned bound_steps = 8;
constexpr unsigned word_bits = 64;
constexpr unsigned bound_blocks = bound_words * word_bits;

struct Page final {
    uint64_t free_words[bound_words];
    uint64_t remote_words[bound_words];
    uint64_t summary;
    uint32_t live;
    uint32_t capacity;
    unsigned words;
};

// The sets the page's words stand for, kept by the model's own one-block
// updates.
struct Model final {
    uint64_t free_set[bound_words];
    uint64_t remote_set[bound_words];
    unsigned taken;
    unsigned released;
};

// std::popcount, by the parallel sums.
unsigned popcount(uint64_t bits) {
    bits = bits - ((bits >> 1) & 0x5555555555555555ULL);
    bits = (bits & 0x3333333333333333ULL) + ((bits >> 2) & 0x3333333333333333ULL);
    bits = (bits + (bits >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    const unsigned result = static_cast<unsigned>((bits * 0x0101010101010101ULL) >> 56);
    return result;
}

// std::countr_zero, by halving; word_bits for 0.
unsigned lowest(uint64_t bits) {
    if (bits == 0) return word_bits;
    unsigned result = 0;
    if ((bits & 0xFFFFFFFFULL) == 0) { result = result + 32; bits = bits >> 32; }
    if ((bits & 0xFFFFULL) == 0) { result = result + 16; bits = bits >> 16; }
    if ((bits & 0xFFULL) == 0) { result = result + 8; bits = bits >> 8; }
    if ((bits & 0xFULL) == 0) { result = result + 4; bits = bits >> 4; }
    if ((bits & 0x3ULL) == 0) { result = result + 2; bits = bits >> 2; }
    if ((bits & 0x1ULL) == 0) result = result + 1;
    return result;
}

// The bits of word `word` that name blocks below `capacity`.
uint64_t capacity_mask(const unsigned capacity, const unsigned word) {
    if (capacity <= word * word_bits) return 0;
    const unsigned remaining = capacity - word * word_bits;
    const uint64_t result = remaining >= word_bits ? ~static_cast<uint64_t>(0) : (static_cast<uint64_t>(1) << remaining) - 1;
    return result;
}

bool model_has(const uint64_t* set, const unsigned block) {
    const bool result = ((set[block / word_bits] >> (block % word_bits)) & 1U) != 0;
    return result;
}

void model_add(uint64_t* set, const unsigned block) {
    set[block / word_bits] = set[block / word_bits] | (static_cast<uint64_t>(1) << (block % word_bits));
}

void model_remove(uint64_t* set, const unsigned block) {
    set[block / word_bits] = set[block / word_bits] & ~(static_cast<uint64_t>(1) << (block % word_bits));
}

// Taken: below the capacity, neither free nor released remotely.
bool model_taken(const Model& model, const unsigned block) {
    const bool result = !model_has(model.free_set, block) && !model_has(model.remote_set, block);
    return result;
}

void check(const Page& page, const Model& model) {
    unsigned free_bits = 0;
    for (unsigned word = 0; word < bound_words; ++word) {
        const uint64_t inside = capacity_mask(page.capacity, word);
        __ESBMC_assert(page.free_words[word] == model.free_set[word], "free bits are the free blocks");
        __ESBMC_assert(page.remote_words[word] == model.remote_set[word], "remote bits are the remotely released blocks");
        __ESBMC_assert(((page.free_words[word] | page.remote_words[word]) & ~inside) == 0, "no bit beyond the capacity");
        if (word >= page.words) continue;
        free_bits = free_bits + popcount(page.free_words[word]);
        __ESBMC_assert(page.free_words[word] == 0 || ((page.summary >> word) & 1U) != 0,
                       "a clear summary bit promises a zero word");
    }
    // live counts the blocks the owner has not seen come back: taken ones
    // and remote releases not yet merged.
    __ESBMC_assert(page.live == model.taken + model.released, "live is the taken blocks not yet merged");
    __ESBMC_assert(free_bits + model.taken + model.released == page.capacity, "the free bits are the free blocks' count");
    __ESBMC_assert(free_bits + page.live == page.capacity, "page_whole");
}

// One operation, nondeterministic, with a nondeterministic block, on the
// page and the model.
void step(Page& page, Model& model, unsigned& pointed, bool& pointing) {
    const unsigned operation = __VERIFIER_nondet_uint() % 5;
    const unsigned block = __VERIFIER_nondet_uint();
    __ESBMC_assume(block < page.capacity);
    const unsigned word = block / word_bits;
    const uint64_t bit = static_cast<uint64_t>(1) << (block % word_bits);
    if (operation == 0) {
        // point (point_at_free_word).
        pointing = false;
        // At most one round per word: the summary has a bit only for
        // words of the page (asserted in the loop, so the bound is
        // part of the proof).
        for (unsigned round = 0; round <= bound_words; ++round) {
            if (page.summary == 0) break;
            __ESBMC_assert(round < bound_words, "the summary has bits only for the page's words");
            const unsigned candidate = lowest(page.summary);
            if (page.free_words[candidate] != 0) {
                pointed = candidate;
                pointing = true;
                break;
            }
            page.summary = page.summary & (page.summary - 1);
        }
        if (!pointing) {
            for (unsigned each = 0; each < bound_words; ++each) {
                __ESBMC_assert(model.free_set[each] == 0, "no word pointed only when no block is free");
            }
        }
    } else if (operation == 1) {
        // take (take_block, take_from) from the pointed word.
        if (!pointing) return;
        const uint64_t bits = page.free_words[pointed];
        if (bits == 0) return;
        const unsigned taken = pointed * word_bits + lowest(bits);
#if !defined(BROKEN_TAKE_HIGH_WORD)
        page.free_words[pointed] = bits & (bits - 1);
#else
        // Wrong only in the second word: blocks 64 to 127.
        page.free_words[pointed] = pointed == 0 ? bits & (bits - 1) : bits;
#endif
        page.live = page.live + 1;
        __ESBMC_assert(taken < page.capacity && model_has(model.free_set, taken), "take hands out a free block");
        model_remove(model.free_set, taken);
        model.taken = model.taken + 1;
    } else if (operation == 2) {
        // The owner's release (allocator.cpp).
        const uint64_t known = page.free_words[word];
        if ((known & bit) != 0) {
            __ESBMC_assert(model_has(model.free_set, block), "a refusal only for a free block");
            return;
        }
        if ((page.remote_words[word] & bit) != 0) return;  // released remotely: the owner's collect comes first
        page.free_words[word] = known | bit;
        page.summary = page.summary | (static_cast<uint64_t>(1) << word);
        page.live = page.live - 1;
        __ESBMC_assert(model_taken(model, block), "the owner releases a live block");
        model_add(model.free_set, block);
        model.taken = model.taken - 1;
    } else if (operation == 3) {
        // A release from another thread (release_remote).
        if ((page.free_words[word] & bit) != 0) return;
        const uint64_t before = page.remote_words[word];
        page.remote_words[word] = before | bit;
        if ((before & bit) != 0) return;
        __ESBMC_assert(model_taken(model, block), "a remote release of a live block");
        model_add(model.remote_set, block);
        model.taken = model.taken - 1;
        model.released = model.released + 1;
    } else {
        // collect (page.hpp).
        for (unsigned each = 0; each < bound_words; ++each) {
            if (each >= page.words) break;
            if (page.remote_words[each] == 0) continue;
            const uint64_t released = page.remote_words[each];
            page.remote_words[each] = 0;
            const uint64_t known = page.free_words[each];
            __ESBMC_assert((known & released) == 0, "no integrity stop: never free and released at once");
            const unsigned count = popcount(released);
            __ESBMC_assert(count <= page.live, "no integrity stop: the live count covers the merge");
            page.free_words[each] = known | released;
#if !defined(BROKEN_COLLECT_SUMMARY)
            page.summary = page.summary | (static_cast<uint64_t>(1) << each);
#endif
            page.live = page.live - count;
        }
        // The model: every remotely released block is free again.
        for (unsigned each = 0; each < bound_words; ++each) {
            model.free_set[each] = model.free_set[each] | model.remote_set[each];
            model.remote_set[each] = 0;
        }
        model.released = 0;
    }
}

} // namespace

// bound_steps operations from make.
void harness_page_bitmap() {
    Page page{};
    Model model{};
    // make (heap.cpp make_page, blocks_free).
    page.capacity = __VERIFIER_nondet_uint();
    __ESBMC_assume(page.capacity >= 1 && page.capacity <= bound_blocks);
    page.words = (page.capacity + word_bits - 1) / word_bits;
    for (unsigned word = 0; word < bound_words; ++word) {
        uint64_t bits = 0;
        if (word < page.words) {
            const unsigned remaining = page.capacity - word * word_bits;
            bits = remaining >= word_bits ? ~static_cast<uint64_t>(0) : (static_cast<uint64_t>(1) << remaining) - 1;
        }
        page.free_words[word] = bits;
        page.remote_words[word] = 0;
        // The model: every block below the capacity free, by the mask's
        // own arithmetic (capacity_mask), not make's.
        model.free_set[word] = capacity_mask(page.capacity, word);
        model.remote_set[word] = 0;
    }
    page.summary = page.words >= word_bits ? ~static_cast<uint64_t>(0) : (static_cast<uint64_t>(1) << page.words) - 1;
    page.live = 0;
    check(page, model);
    unsigned pointed = 0;
    bool pointing = false;
    for (unsigned count = 0; count < bound_steps; ++count) {
        step(page, model, pointed, pointing);
        check(page, model);
    }
}

// The inductive step: any state the invariant allows and one operation
// from it. Any split of the blocks below the capacity into free, taken and
// remotely released, a summary bit for every non-zero free word and any
// others among the page's words, and any pointed word. With
// harness_page_bitmap's check of make's state, the invariant holds after
// any number of operations, not only bound_steps of them (eight steps
// from make never empty a word of 64 blocks, so make alone never takes
// from the second word).
void harness_page_bitmap_step() {
    Page page{};
    Model model{};
    page.capacity = __VERIFIER_nondet_uint();
    __ESBMC_assume(page.capacity >= 1 && page.capacity <= bound_blocks);
    page.words = (page.capacity + word_bits - 1) / word_bits;
    unsigned free_count = 0;
    unsigned released_count = 0;
    for (unsigned word = 0; word < bound_words; ++word) {
        const uint64_t inside = capacity_mask(page.capacity, word);
        const uint64_t free_bits = __VERIFIER_nondet_ulonglong() & inside;
        const uint64_t remote_bits = __VERIFIER_nondet_ulonglong() & inside & ~free_bits;
        page.free_words[word] = free_bits;
        page.remote_words[word] = remote_bits;
        model.free_set[word] = free_bits;
        model.remote_set[word] = remote_bits;
        free_count = free_count + popcount(free_bits);
        released_count = released_count + popcount(remote_bits);
    }
    const uint64_t page_words = (static_cast<uint64_t>(1) << page.words) - 1;
    page.summary = __VERIFIER_nondet_ulonglong() & page_words;
    for (unsigned word = 0; word < bound_words; ++word) {
        if (page.free_words[word] != 0) page.summary = page.summary | (static_cast<uint64_t>(1) << word);
    }
    model.released = released_count;
    model.taken = page.capacity - free_count - released_count;
    page.live = model.taken + model.released;
    bool pointing = __VERIFIER_nondet_bool();
    unsigned pointed = __VERIFIER_nondet_uint();
    __ESBMC_assume(pointed < bound_words);
    check(page, model);
    step(page, model, pointed, pointing);
    check(page, model);
}
