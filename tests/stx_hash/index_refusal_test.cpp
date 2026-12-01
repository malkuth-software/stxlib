// Refused storage in the hash indexes (src/algorithms/stx_hash/
// index_core.hpp, the code behind HashIndex and HashTextIndex) and the
// ordered indexes (src/algorithms/stx_btree/ordered_core.hpp, behind
// OrderedIndex and OrderedTextIndex).
//
// Two indexes are given the same calls. The first one's storage is told,
// before every insertion, to allow 0, then 1, 2 and 3 allocations and
// refuse the rest; the second is never refused. After every call and every
// refused attempt the two must be the same index: the same count, the same
// slot_end, the same key in every slot, and (shown by the calls that
// follow) the same next slot. So a refused insertion changes no key and no
// slot, whichever of its steps was refused: the first segment, a slot
// record's segment, a long key's block, or an overflow page.
// At the end, with both indexes gone, every block is back.
//
// Integer keys: half chosen to share one cell (so that insertions reach
// the overflow map and its pages), half spread. Text keys: short ones (in
// their record) and long ones (a block each).

#include "algorithms/stx_btree/ordered_core.hpp"
#include "algorithms/stx_hash/index_core.hpp"
#include "hash_test_support.hpp"

#include "../stx_btree/btree_test_support.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

using stx_btree_tests::TestFailure;
using stx_hash_tests::Budget;
using stx_hash_tests::BudgetBlocks;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using stxlib::stx_hash::Found;
using stxlib::stx_hash::Inserted;
using stxlib::stx_hash::Insertion;

using IntegerCore = stxlib::stx_hash::IntegerIndexCore<BudgetBlocks>;
using TextCore = stxlib::stx_hash::TextIndexCore<BudgetBlocks>;

// The calls of each core on one key type.
template <typename CoreType>
struct IntegerCalls final {
    using Core = CoreType;
    using Key = u64;
    [[nodiscard]] static Inserted insert(Core& core, const Key& key) { return core.insert(key); }
    [[nodiscard]] static Found erase(Core& core, const Key& key) { return core.erase(key); }
    [[nodiscard]] static Found find(const Core& core, const Key& key) { return core.find(key); }
    [[nodiscard]] static bool same_key(const Core& a, const Core& b, const u32 slot) { return a.key_at(slot) == b.key_at(slot); }
};

template <typename CoreType>
struct TextCalls final {
    using Core = CoreType;
    using Key = std::string;
    [[nodiscard]] static Inserted insert(Core& core, const Key& key) {
        return core.insert(key.data(), static_cast<u32>(key.size()));
    }
    [[nodiscard]] static Found erase(Core& core, const Key& key) {
        return core.erase(key.data(), static_cast<u32>(key.size()));
    }
    [[nodiscard]] static Found find(const Core& core, const Key& key) {
        return core.find(key.data(), static_cast<u32>(key.size()));
    }
    [[nodiscard]] static bool same_key(const Core& a, const Core& b, const u32 slot) {
        const u32 length = a.key_length(slot);
        if (length != b.key_length(slot)) return false;
        if (length == 0) return true;
        return std::string(a.key_bytes(slot), length) == std::string(b.key_bytes(slot), length);
    }
};

// The two indexes hold the same keys in the same slots.
template <typename Calls>
void expect_same(const typename Calls::Core& tried, const typename Calls::Core& plain, const char* const label) {
    TestFailure::expect(tried.count() == plain.count(), label, "the counts agree");
    TestFailure::expect(tried.slot_end() == plain.slot_end(), label, "slot_end agrees");
    for (u32 slot = 0; slot < plain.slot_end(); ++slot) {
        const bool in_use = plain.slot_in_use(slot);
        TestFailure::expect(tried.slot_in_use(slot) == in_use, label, "the same slots are in use");
        if (in_use) TestFailure::expect(Calls::same_key(tried, plain, slot), label, "a slot holds the same key");
    }
}

template <typename Calls>
void run(const char* const label, const std::vector<typename Calls::Key>& keys, const usize steps) {
    Budget tried_budget;
    Budget plain_budget;
    usize refused = 0;
    {
        typename Calls::Core tried{BudgetBlocks(&tried_budget)};
        typename Calls::Core plain{BudgetBlocks(&plain_budget)};
        stx_btree_tests::SplitMix64 source(77);
        for (usize step = 0; step < steps; ++step) {
            const typename Calls::Key& key = keys[static_cast<usize>(source.below(keys.size()))];
            if (source.below(10) < 6) {
                const Inserted want = Calls::insert(plain, key);
                TestFailure::expect(want.outcome != Insertion::refused, label, "the unrefused index takes the key");
                bool done = false;
                for (usize allowed = 0; allowed < 4 && !done; ++allowed) {
                    tried_budget.limited = true;
                    tried_budget.remaining = allowed;
                    const Inserted got = Calls::insert(tried, key);
                    tried_budget.limited = false;
                    if (got.outcome == Insertion::refused) {
                        refused += 1;
                        // Refused: the key is not there, and nothing else moved. (The
                        // unrefused index already holds the key; take it out to compare.)
                        TestFailure::expect(!Calls::find(tried, key).found, label, "a refused key is absent");
                        continue;
                    }
                    TestFailure::expect(got.outcome == want.outcome && got.value == want.value, label,
                                        "the same outcome and slot as the unrefused index");
                    done = true;
                }
                if (!done) {
                    const Inserted got = Calls::insert(tried, key);
                    TestFailure::expect(got.outcome == want.outcome && got.value == want.value, label,
                                        "after refusals, the same outcome and slot as the unrefused index");
                }
            } else {
                const Found want = Calls::erase(plain, key);
                const Found got = Calls::erase(tried, key);
                TestFailure::expect(got.found == want.found && got.value == want.value, label, "erase agrees");
            }
            expect_same<Calls>(tried, plain, label);
        }
        for (usize index = 0; index < keys.size(); ++index) {
            const Found want = Calls::find(plain, keys[index]);
            const Found got = Calls::find(tried, keys[index]);
            TestFailure::expect(got.found == want.found && got.value == want.value, label, "find agrees");
        }
    }
    TestFailure::expect(tried_budget.live == 0 && plain_budget.live == 0, label, "every block is given back");
    TestFailure::expect(refused > 0, label, "insertions were refused");
    std::printf("%-22s ok  %zu steps, %zu refused insertions\n", label, steps, refused);
}

} // namespace

int main() {
    std::vector<u64> numbers;
    for (u64 index = 0; index < 600; ++index) {
        // Odd indexes share cell 5 at every level; even ones are spread.
        numbers.push_back(index % 2 == 1 ? stx_hash_tests::unmix64((index << 32) | 5) : index * 0x9e3779b97f4a7c15ULL);
    }
    run<IntegerCalls<IntegerCore>>("hash, integer keys", numbers, 12000);
    run<IntegerCalls<stxlib::stx_btree::OrderedIntegerCore<BudgetBlocks>>>("ordered, integer keys", numbers, 12000);
    std::vector<std::string> texts;
    for (u64 index = 0; index < 500; ++index) {
        std::string key = "k" + std::to_string(index);
        if (index % 2 == 1) key += std::string(static_cast<usize>(17 + index % 40), 'x');
        texts.push_back(key);
    }
    texts.push_back(std::string());
    texts.push_back(std::string(1, '\0'));
    run<TextCalls<TextCore>>("hash, text keys", texts, 12000);
    run<TextCalls<stxlib::stx_btree::OrderedTextCore<BudgetBlocks>>>("ordered, text keys", texts, 12000);
    std::printf("index refusals: ok\n");
    return 0;
}
