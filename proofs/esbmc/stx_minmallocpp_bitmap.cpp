// ESBMC harness: stx_minmallocpp's page bitmap against a set model (STXC
// F3; the third open property of proofs/REPORT.md's stx_minmallocpp table).
//
// A page's blocks are bits of its free words (page.hpp): bit b of word w
// set means block 64w + b is free; the remote words carry other threads'
// releases until collect merges them; `live` counts the blocks the owner
// has seen taken and not merged back; `summary` bit w clear promises that
// free word w is zero. This harness keeps, beside those words, the set
// they stand for (one flag per block: free, live, or released-remotely)
// and drives a nondeterministic sequence of the page's operations, each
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
// After every step it asserts the abstraction: the free bits are exactly
// the free blocks, the remote bits exactly the remotely released ones,
// live is the number of taken blocks, the invariant page_whole states
// (popcount of the free words + live = capacity, once remote bits are
// counted as live until merged) and the summary's promise. The operations
// are single-threaded here (the owner's view); their interleaving with
// other threads is the GenMC model's (proofs/genmc/stx_minmallocpp_
// ownership.c) and the interleaving checker's.
//
// The domain: up to `bound_words` words (any capacity from 1 to 64 *
// bound_words blocks) and `bound_steps` operations, each with a
// nondeterministic block. Bit positions are uniform (no operation's
// arithmetic depends on a word's index except through `word`), so two
// words show every carry between words; the default bounds are 2 and 8.
//
// Run (ESBMC 8.6, from the repository root; Clang's resource include gives
// ESBMC the stdarg.h it lacks on macOS):
//   esbmc proofs/esbmc/stx_minmallocpp_bitmap.cpp --std c++20 -I include -I src \
//     -I $(clang -print-resource-dir)/include -DSTXLIB_PROOF_ESBMC \
//     --function harness_page_bitmap --unwind 70 --no-unwinding-assertions
//   (--unwind covers the 64-bit popcount and lowest-bit loops below and
//   bound_steps; no unwinding assertion fails because every loop's bound is
//   a constant at or below 70.)

#include <stdint.h>

extern "C" unsigned long long __VERIFIER_nondet_ulonglong(void);
extern "C" unsigned int __VERIFIER_nondet_uint(void);
extern "C" void __ESBMC_assume(bool);
extern "C" void __ESBMC_assert(bool, const char*);

namespace {

constexpr unsigned bound_words = 2;
constexpr unsigned bound_steps = 8;
constexpr unsigned word_bits = 64;
constexpr unsigned bound_blocks = bound_words * word_bits;

enum class Block : unsigned char { free_block = 0, live_block = 1, remote_block = 2 };

struct Page final {
    uint64_t free_words[bound_words];
    uint64_t remote_words[bound_words];
    uint64_t summary;
    uint32_t live;
    uint32_t capacity;
    unsigned words;
};

unsigned popcount(uint64_t bits) {
    unsigned count = 0;
    for (unsigned bit = 0; bit < word_bits; ++bit) count += static_cast<unsigned>((bits >> bit) & 1U);
    return count;
}

unsigned lowest(uint64_t bits) {
    for (unsigned bit = 0; bit < word_bits; ++bit) {
        if (((bits >> bit) & 1U) != 0) return bit;
    }
    return word_bits;
}

void check(const Page& page, const Block* model) {
    unsigned free_count = 0;
    unsigned live_count = 0;
    for (unsigned block = 0; block < bound_blocks; ++block) {
        const unsigned word = block / word_bits;
        const uint64_t bit = static_cast<uint64_t>(1) << (block % word_bits);
        const bool in_page = block < page.capacity;
        const bool free_bit = (page.free_words[word] & bit) != 0;
        const bool remote_bit = (page.remote_words[word] & bit) != 0;
        __ESBMC_assert(!in_page || free_bit == (model[block] == Block::free_block), "free bits are the free blocks");
        __ESBMC_assert(!in_page || remote_bit == (model[block] == Block::remote_block),
                       "remote bits are the remotely released blocks");
        __ESBMC_assert(in_page || (!free_bit && !remote_bit), "no bit beyond the capacity");
        if (in_page && model[block] == Block::free_block) free_count = free_count + 1;
        if (in_page && model[block] != Block::free_block) live_count = live_count + 1;
    }
    // live counts the blocks the owner has not seen come back: taken ones
    // and remote releases not yet merged.
    __ESBMC_assert(page.live == live_count, "live is the taken blocks not yet merged");
    unsigned free_bits = 0;
    for (unsigned word = 0; word < page.words; ++word) {
        free_bits = free_bits + popcount(page.free_words[word]);
        __ESBMC_assert(page.free_words[word] == 0 || ((page.summary >> word) & 1U) != 0,
                       "a clear summary bit promises a zero word");
    }
    __ESBMC_assert(free_bits == free_count && free_bits + page.live == page.capacity, "page_whole");
}

} // namespace

void harness_page_bitmap() {
    Page page{};
    Block model[bound_blocks];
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
    }
    page.summary = page.words >= word_bits ? ~static_cast<uint64_t>(0) : (static_cast<uint64_t>(1) << page.words) - 1;
    page.live = 0;
    for (unsigned block = 0; block < bound_blocks; ++block) model[block] = Block::free_block;
    check(page, model);
    unsigned pointed = 0;
    bool pointing = false;
    for (unsigned step = 0; step < bound_steps; ++step) {
        const unsigned operation = __VERIFIER_nondet_uint() % 5;
        const unsigned block = __VERIFIER_nondet_uint();
        __ESBMC_assume(block < page.capacity);
        const unsigned word = block / word_bits;
        const uint64_t bit = static_cast<uint64_t>(1) << (block % word_bits);
        if (operation == 0) {
            // point (point_at_free_word).
            pointing = false;
            while (page.summary != 0) {
                const unsigned candidate = lowest(page.summary);
                if (page.free_words[candidate] != 0) {
                    pointed = candidate;
                    pointing = true;
                    break;
                }
                page.summary = page.summary & (page.summary - 1);
            }
            if (!pointing) {
                for (unsigned each = 0; each < bound_blocks; ++each) {
                    __ESBMC_assert(each >= page.capacity || model[each] != Block::free_block,
                                   "no word pointed only when no block is free");
                }
            }
        } else if (operation == 1) {
            // take (take_block, take_from) from the pointed word.
            if (!pointing) continue;
            const uint64_t bits = page.free_words[pointed];
            if (bits == 0) continue;
            const unsigned taken = pointed * word_bits + lowest(bits);
            page.free_words[pointed] = bits & (bits - 1);
            page.live = page.live + 1;
            __ESBMC_assert(taken < page.capacity && model[taken] == Block::free_block, "take hands out a free block");
            model[taken] = Block::live_block;
        } else if (operation == 2) {
            // The owner's release (allocator.cpp).
            const uint64_t known = page.free_words[word];
            if ((known & bit) != 0) {
                __ESBMC_assert(model[block] == Block::free_block, "a refusal only for a free block");
                continue;
            }
            if ((page.remote_words[word] & bit) != 0) continue;  // released remotely: the owner's collect comes first
            page.free_words[word] = known | bit;
            page.summary = page.summary | (static_cast<uint64_t>(1) << word);
            page.live = page.live - 1;
            __ESBMC_assert(model[block] == Block::live_block, "the owner releases a live block");
            model[block] = Block::free_block;
        } else if (operation == 3) {
            // A release from another thread (release_remote).
            if ((page.free_words[word] & bit) != 0) continue;
            const uint64_t before = page.remote_words[word];
            page.remote_words[word] = before | bit;
            if ((before & bit) != 0) continue;
            __ESBMC_assert(model[block] == Block::live_block, "a remote release of a live block");
            model[block] = Block::remote_block;
        } else {
            // collect (page.hpp).
            for (unsigned each = 0; each < page.words; ++each) {
                if (page.remote_words[each] == 0) continue;
                const uint64_t released = page.remote_words[each];
                page.remote_words[each] = 0;
                const uint64_t known = page.free_words[each];
                __ESBMC_assert((known & released) == 0, "no integrity stop: never free and released at once");
                const unsigned count = popcount(released);
                __ESBMC_assert(count <= page.live, "no integrity stop: the live count covers the merge");
                page.free_words[each] = known | released;
                page.summary = page.summary | (static_cast<uint64_t>(1) << each);
                page.live = page.live - count;
                for (unsigned position = 0; position < word_bits; ++position) {
                    const unsigned merged = each * word_bits + position;
                    if (((released >> position) & 1U) != 0) model[merged] = Block::free_block;
                }
            }
        }
        check(page, model);
    }
}
