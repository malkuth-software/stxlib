// Tests of stx_hash::LinearTable (src/algorithms/stx_hash/linear_table.hpp),
// the two-level hash table.
//
// After every operation of every run, against a std::map:
// - each cell's entries hash to that cell, no key is held twice, and every
//   key of the model is found with its value;
// - an entry in the overflow map belongs to a full cell;
// - a cell is flagged exactly when the overflow map holds an entry of it.
//
// The runs (each an item; --shard K/N runs the items K owns):
// - a table of two-entry cells that starts as one cell and splits past one
//   entry a cell: every sequence of five operations (insert or erase of
//   eight keys whose hashes were chosen to collide, to split apart at
//   different levels, and to differ only above bit 32), one item per first
//   operation;
// - the same table from a crowded start (24 keys in three clusters): every
//   sequence of three operations;
// - the production shape: 3000 keys sent to one cell and drained, and a
//   random run of 200,000 operations.
// - text keys on the same tiny table, with hashes the test assigns: three
//   keys with one whole hash, two with another, a key with a zero byte and
//   the empty key; every sequence of five operations, one item per first
//   operation. A key that shares a present key's hash must not be found;
// - refused storage: every insertion from a crowded table with 0, 1, 2 ...
//   allocations allowed. A refused insertion changes nothing and succeeds
//   once storage is allowed; a refused segment only postpones growth; every
//   block is given back when the table ends.
// Keys with chosen hashes are made by inverting the mix (checked here).
//
// A run fails if it does not reach the events it names (a split, a new
// level, an entry sent to the overflow map, entries brought back by a split
// and by a removal).
//
// The same enumeration was first run on a Python model of the table
// (projects ~/Developer/work/maps/linear_table_model.py), which passed.
//

#include "algorithms/stx_hash/linear_table.hpp"
#include "algorithms/stx_hash/text_order.hpp"

#include "../shard.hpp"
#include "../stx_btree/btree_test_support.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

using stx_btree_tests::TestFailure;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using stxlib::stx_hash::Found;
using stxlib::stx_hash::Inserted;
using stxlib::stx_hash::Insertion;

// The inverse of stx_hash::mix64.
[[nodiscard]] STXLIB_MODULAR u64 unmix64(const u64 hash) noexcept {
    u64 word = hash;
    word = (word ^ (word >> 31) ^ (word >> 62)) * 0x319642b2d24d8ec3ULL;
    word = (word ^ (word >> 27) ^ (word >> 54)) * 0x96de1b173f119089ULL;
    word = word ^ (word >> 30) ^ (word >> 60);
    return word;
}

struct Events final {
    usize split = 0;
    usize level = 0;
    usize overflowed = 0;
    usize brought_back_by_split = 0;
    usize brought_back_by_removal = 0;
};

struct Step final {
    bool insert = true;
    u64 key = 0;
};

// One table beside its model.
template <u32 Capacity, u32 SplitLoad, u32 FirstLevel, typename Blocks = stxlib::stx_hash::MemoryBlocks>
class Session final {
public:
    using Table = stxlib::stx_hash::IntegerTable<Capacity, SplitLoad, FirstLevel, Blocks>;
    using Core = typename Table::Table;
    using Overflow = typename Core::Overflow;
    using Model = std::map<u64, u32>;

    explicit Session(const char* const label_text) : label(label_text) {}
    Session(const char* const label_text, const Blocks& blocks) : label(label_text), table(blocks) {}
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    [[nodiscard]] const Core& core() const noexcept { return table.table(); }

    [[nodiscard]] static u32 value_of(const u64 key) noexcept {
        return static_cast<u32>((key ^ (key >> 32)) & 0xffffffffULL);
    }

    void apply(const Step& step, Events& events) {
        const u32 cells_before = core().cell_count();
        const u32 level_before = core().level();
        const usize overflow_before = core().overflow().size();
        if (step.insert) {
            const Inserted result = table.insert(step.key, value_of(step.key));
            TestFailure::expect(result.outcome != Insertion::refused, label, "memory sufficed");
            const Model::const_iterator found = model.find(step.key);
            const bool was_present = found != model.end();
            TestFailure::expect((result.outcome == Insertion::present) == was_present, label,
                                "insert agrees with the model");
            TestFailure::expect(result.value == value_of(step.key), label, "insert's value");
            model.emplace(step.key, value_of(step.key));
            if (cells_before != 0 && core().cell_count() > cells_before) events.split += 1;
            if (core().level() > level_before) events.level += 1;
            if (core().overflow().size() > overflow_before) events.overflowed += 1;
            if (core().overflow().size() < overflow_before) events.brought_back_by_split += 1;
        } else {
            const std::uint64_t overflow_key =
                static_cast<std::uint64_t>(stxlib::stx_hash::reversed64(stxlib::stx_hash::mix64(step.key)));
            const bool was_in_overflow = core().overflow().find(overflow_key) != nullptr;
            const Found result = table.erase(step.key);
            const Model::iterator found = model.find(step.key);
            TestFailure::expect(result.found == (found != model.end()), label, "erase agrees with the model");
            if (result.found) {
                TestFailure::expect(result.value == (*found).second, label, "erase's value");
                model.erase(found);
            }
            if (!was_in_overflow && core().overflow().size() < overflow_before) events.brought_back_by_removal += 1;
        }
        verify();
    }

    void verify() const {
        TestFailure::expect(table.size() == model.size(), label, "sizes agree");
        const u32 cells = core().cell_count();
        if (cells == 0) {
            TestFailure::expect(model.empty(), label, "a table with no cell holds nothing");
            return;
        }
        std::set<u64> seen;
        usize counted = 0;
        for (u32 number = 0; number < cells; ++number) {
            const typename Core::CellType& cell = core().cell(number);
            TestFailure::expect(cell.count <= Capacity, label, "a cell within its capacity");
            for (u32 place = 0; place < cell.count; ++place) {
                const u64 hash = (static_cast<u64>(cell.high[place]) << 32) | static_cast<u64>(cell.low[place]);
                TestFailure::expect(core().address_of(cell.low[place]) == number, label, "an entry is in its hash's cell");
                TestFailure::expect(seen.insert(hash).second, label, "no hash is held twice");
                const Model::const_iterator expected = model.find(unmix64(hash));
                TestFailure::expect(expected != model.end(), label, "a cell's entry is in the model");
                TestFailure::expect((*expected).second == cell.value[place], label, "a cell's value");
                counted += 1;
            }
        }
        std::vector<u32> in_overflow(cells, 0);
        typename Overflow::Iterator at = core().overflow().begin();
        while (at != core().overflow().end()) {
            const typename Overflow::EntryView entry = *at;
            const u64 hash = stxlib::stx_hash::reversed64(static_cast<u64>(entry.key));
            const u32 number = core().address_of(static_cast<u32>(hash & 0xffffffffULL));
            TestFailure::expect(core().cell(number).count == Capacity, label, "an overflow entry's cell is full");
            TestFailure::expect(seen.insert(hash).second, label, "no hash is in a cell and in the overflow map");
            const Model::const_iterator expected = model.find(unmix64(hash));
            TestFailure::expect(expected != model.end(), label, "an overflow entry is in the model");
            TestFailure::expect((*expected).second == static_cast<u32>(entry.value), label, "an overflow value");
            in_overflow[number] += 1;
            counted += 1;
            ++at;
        }
        for (u32 number = 0; number < cells; ++number) {
            const bool flagged = core().cell(number).overflowed != 0;
            TestFailure::expect(flagged == (in_overflow[number] != 0), label,
                                "a cell is flagged exactly when the overflow map holds an entry of it");
        }
        TestFailure::expect(counted == model.size(), label, "every entry is somewhere once");
        Model::const_iterator expected = model.begin();
        while (expected != model.end()) {
            const Found found = table.find((*expected).first);
            TestFailure::expect(found.found && found.value == (*expected).second, label, "find agrees with the model");
            ++expected;
        }
    }

    const char* label;
    Table table;
    Model model;
};

// Two-entry cells, one cell to start, a split past one entry a cell.
using TinySession = Session<2, 1, 0>;
using ProductionSession = Session<10, 4, 2>;

// Hashes that collide at every level (the first four share their low bit,
// then split apart one bit at a time), two that leave early, and two that
// equal others in their low 32 bits.
[[nodiscard]] std::vector<u64> chosen_keys() {
    const u64 hashes[8] = {0x0ULL, 0x4ULL, 0x2ULL,                0x6ULL,
                           0x1ULL, 0x5ULL, (u64{1} << 32) | 0x0ULL, (u64{2} << 32) | 0x4ULL};
    std::vector<u64> keys;
    for (usize index = 0; index < 8; ++index) {
        keys.push_back(unmix64(hashes[index]));
    }
    return keys;
}

[[nodiscard]] std::vector<Step> steps_over(const std::vector<u64>& keys) {
    std::vector<Step> steps;
    for (usize index = 0; index < keys.size(); ++index) {
        steps.push_back(Step{.insert = true, .key = keys[index]});
    }
    for (usize index = 0; index < keys.size(); ++index) {
        steps.push_back(Step{.insert = false, .key = keys[index]});
    }
    return steps;
}

// Every sequence of `depth` steps after `prefix`; when `first` is not
// negative, only those that begin with step `first`.
template <typename SessionType>
usize run_sequences(const char* const label, const std::vector<Step>& prefix, const std::vector<Step>& steps,
                    const usize depth, const long first, Events& events) {
    std::vector<usize> digits(depth, 0);
    if (first >= 0) digits[0] = static_cast<usize>(first);
    usize sequences = 0;
    while (true) {
        SessionType session(label);
        Events ignored;
        for (usize index = 0; index < prefix.size(); ++index) {
            session.apply(prefix[index], ignored);
        }
        for (usize index = 0; index < depth; ++index) {
            session.apply(steps[digits[index]], events);
        }
        sequences += 1;
        // The next sequence: the last digit first; the first digit stays
        // when it is fixed.
        usize position = depth;
        bool carried = true;
        while (carried && position > 0) {
            position -= 1;
            const bool fixed = first >= 0 && position == 0;
            if (fixed) break;
            digits[position] += 1;
            carried = digits[position] == steps.size();
            if (carried) digits[position] = 0;
        }
        const bool done = carried;
        if (done) break;
    }
    return sequences;
}

void run_tiny_from_empty(const usize first) {
    const std::vector<Step> steps = steps_over(chosen_keys());
    Events events;
    const std::vector<Step> none;
    const usize sequences = run_sequences<TinySession>("tiny table", none, steps, 5, static_cast<long>(first), events);
    std::printf("tiny table, first step %2zu      ok  %zu sequences; splits %zu, levels %zu, overflowed %zu, "
                "brought back %zu+%zu\n",
                first, sequences, events.split, events.level, events.overflowed, events.brought_back_by_split,
                events.brought_back_by_removal);
}

void run_tiny_from_crowd() {
    std::vector<Step> prefix;
    std::vector<u64> crowd;
    for (u64 index = 0; index < 24; ++index) {
        const u64 key = unmix64((index << 32) | ((index % 3) * 4));
        crowd.push_back(key);
        prefix.push_back(Step{.insert = true, .key = key});
    }
    std::vector<Step> steps = steps_over(chosen_keys());
    for (usize index = 0; index < 6; ++index) {
        steps.push_back(Step{.insert = false, .key = crowd[index]});
    }
    Events events;
    // The crowd alone must reach each event the later steps are judged by.
    TinySession crowded("crowded start");
    for (usize index = 0; index < prefix.size(); ++index) {
        crowded.apply(prefix[index], events);
    }
    TestFailure::expect(events.split > 0 && events.level > 0, "crowded start", "the crowd split cells and added levels");
    TestFailure::expect(events.overflowed > 0, "crowded start", "the crowd sent entries to the overflow map");
    const usize sequences = run_sequences<TinySession>("crowded start", prefix, steps, 3, -1, events);
    TestFailure::expect(events.brought_back_by_split > 0, "crowded start", "a split brought entries back");
    TestFailure::expect(events.brought_back_by_removal > 0, "crowded start", "a removal brought an entry back");
    std::printf("crowded start                  ok  %zu sequences; overflowed %zu, brought back %zu+%zu\n", sequences,
                events.overflowed, events.brought_back_by_split, events.brought_back_by_removal);
}

void run_production() {
    Events events;
    {
        // Every key to cell 5 at every level: all but a cell's worth live in
        // the overflow map, and each is still found.
        ProductionSession flood("flood");
        constexpr u64 count = 3000;
        for (u64 index = 0; index < count; ++index) {
            flood.apply(Step{.insert = true, .key = unmix64((index << 32) | 5)}, events);
        }
        TestFailure::expect(flood.core().overflow().size() == count - 10, "flood", "all but one cell's worth overflowed");
        for (u64 index = 0; index < count; ++index) {
            flood.apply(Step{.insert = false, .key = unmix64((index << 32) | 5)}, events);
        }
        TestFailure::expect(flood.core().overflow().size() == 0, "flood", "the overflow map drained");
        TestFailure::expect(events.brought_back_by_removal > 0, "flood", "removals brought entries back");
    }
    {
        ProductionSession random("random");
        stx_btree_tests::SplitMix64 source(4);
        usize most_overflow = 0;
        // apply() verifies the whole table, so the checked steps are spaced.
        for (usize step = 0; step < 200000; ++step) {
            const u64 key = source.below(20000);
            const bool insert = source.below(10) < 6;
            if (step % 2000 == 0) {
                random.apply(Step{.insert = insert, .key = key}, events);
            } else if (insert) {
                const Inserted result = random.table.insert(key, ProductionSession::value_of(key));
                TestFailure::expect(result.outcome != Insertion::refused, "random", "memory sufficed");
                const bool was_present = random.model.find(key) != random.model.end();
                TestFailure::expect((result.outcome == Insertion::present) == was_present, "random", "insert agrees");
                random.model.emplace(key, ProductionSession::value_of(key));
            } else {
                const Found result = random.table.erase(key);
                const ProductionSession::Model::iterator found = random.model.find(key);
                TestFailure::expect(result.found == (found != random.model.end()), "random", "erase agrees");
                if (result.found) random.model.erase(found);
            }
            if (random.core().overflow().size() > most_overflow) most_overflow = random.core().overflow().size();
        }
        random.verify();
        TestFailure::expect(events.split > 0 && events.level > 0, "random", "the table grew");
        std::printf("production shape               ok  %zu entries in %u cells, %zu in the overflow map (%zu at most)\n",
                    random.table.size(), random.core().cell_count(), random.core().overflow().size(), most_overflow);
    }
}


// ---------------------------------------------------------------------------
// Text keys: the table holds slot numbers, the test holds the bytes and
// assigns the hashes.
// ---------------------------------------------------------------------------

struct NamedKey final {
    const char* bytes;
    usize length;
    u64 hash;
};

// Slots 0, 1 and 6 share a whole hash, as do 2 and 3; slot 5 equals slot 0
// in its low 32 bits only. Slot 3's text holds a zero byte; slot 2's is
// empty.
constexpr NamedKey named_keys[8] = {
    {"a", 1, 0x0ULL}, {"b", 1, 0x0ULL},  {"", 0, 0x4ULL},   {"a\0", 2, 0x4ULL},
    {"ab", 2, 0x2ULL}, {"c", 1, (u64{1} << 32) | 0x0ULL}, {"aa", 2, 0x0ULL}, {"d", 1, 0x6ULL},
};

struct NamedProbe final {
    u32 slot = 0;
    [[nodiscard]] bool same(const u32 value) const noexcept {
        const NamedKey& mine = named_keys[slot];
        const NamedKey& stored = named_keys[value];
        return mine.length == stored.length && std::string(mine.bytes, mine.length) == std::string(stored.bytes, stored.length);
    }
    [[nodiscard]] stxlib::stx_hash::TextOverflowKey overflow_query() const noexcept {
        const NamedKey& mine = named_keys[slot];
        return stxlib::stx_hash::TextOverflowKey{.reversed = stxlib::stx_hash::reversed64(mine.hash),
                                                 .bytes = reinterpret_cast<const stxlib::u8*>(mine.bytes),
                                                 .length = static_cast<u32>(mine.length)};
    }
    [[nodiscard]] stxlib::stx_hash::TextOverflowKey overflow_key() const noexcept { return overflow_query(); }
};

class TextSession final {
public:
    using Table = stxlib::stx_hash::LinearTable<stxlib::stx_hash::TextOrder, 2, 1, 0>;
    using Overflow = Table::Overflow;

    explicit TextSession(const char* const label_text) : label(label_text) {}
    TextSession(const TextSession&) = delete;
    TextSession& operator=(const TextSession&) = delete;

    // step.key is a slot of named_keys.
    void apply(const Step& step, Events& events) {
        const u32 slot = static_cast<u32>(step.key);
        const NamedProbe probe{.slot = slot};
        const u64 hash = named_keys[slot].hash;
        const usize overflow_before = table.overflow().size();
        const bool was_present = present.count(slot) != 0;
        if (step.insert) {
            const Found found = table.find(hash, probe);
            TestFailure::expect(found.found == was_present, label, "find agrees with the model before an insertion");
            if (!found.found) {
                const bool placed = table.insert_absent(hash, slot, probe);
                TestFailure::expect(placed, label, "memory sufficed");
                present.insert(slot);
            }
            if (table.overflow().size() > overflow_before) events.overflowed += 1;
            if (table.overflow().size() < overflow_before) events.brought_back_by_split += 1;
        } else {
            const Found removed = table.erase(hash, probe);
            TestFailure::expect(removed.found == was_present, label, "erase agrees with the model");
            if (removed.found) {
                TestFailure::expect(removed.value == slot, label, "erase gives the key's own slot");
                present.erase(slot);
            }
        }
        verify();
    }

    void verify() const {
        TestFailure::expect(table.size() == present.size(), label, "sizes agree");
        const u32 cells = table.cell_count();
        std::set<u32> seen;
        std::vector<u32> in_overflow(cells, 0);
        for (u32 number = 0; number < cells; ++number) {
            const Table::CellType& cell = table.cell(number);
            TestFailure::expect(cell.count <= 2, label, "a cell within its capacity");
            for (u32 place = 0; place < cell.count; ++place) {
                const u32 slot = cell.value[place];
                const u64 hash = (static_cast<u64>(cell.high[place]) << 32) | static_cast<u64>(cell.low[place]);
                TestFailure::expect(slot < 8 && named_keys[slot].hash == hash, label, "an entry carries its key's hash");
                TestFailure::expect(table.address_of(cell.low[place]) == number, label, "an entry is in its hash's cell");
                TestFailure::expect(seen.insert(slot).second, label, "no key is held twice");
            }
        }
        Overflow::Iterator at = table.overflow().begin();
        while (at != table.overflow().end()) {
            const Overflow::EntryView entry = *at;
            const u32 slot = static_cast<u32>(entry.value);
            TestFailure::expect(slot < 8, label, "an overflow entry names a key");
            const u64 hash = named_keys[slot].hash;
            TestFailure::expect(entry.key.reversed == stxlib::stx_hash::reversed64(hash), label,
                                "an overflow entry is called by its key's reversed hash");
            const u32 number = table.address_of(static_cast<u32>(hash & 0xffffffffULL));
            TestFailure::expect(table.cell(number).count == 2, label, "an overflow entry's cell is full");
            TestFailure::expect(seen.insert(slot).second, label, "no key is in a cell and in the overflow map");
            in_overflow[number] += 1;
            ++at;
        }
        for (u32 number = 0; number < cells; ++number) {
            const bool flagged = table.cell(number).overflowed != 0;
            TestFailure::expect(flagged == (in_overflow[number] != 0), label,
                                "a cell is flagged exactly when the overflow map holds an entry of it");
        }
        TestFailure::expect(seen == present, label, "the table holds exactly the model's keys");
        // Every key, present or not: a key that shares a present key's hash
        // is still absent.
        for (u32 slot = 0; slot < 8; ++slot) {
            const Found found = table.find(named_keys[slot].hash, NamedProbe{.slot = slot});
            TestFailure::expect(found.found == (present.count(slot) != 0), label, "find agrees with the model");
            if (found.found) TestFailure::expect(found.value == slot, label, "find gives the key's own slot");
        }
    }

    const char* label;
    Table table;
    std::set<u32> present;
};

void run_text_from_empty(const usize first) {
    std::vector<Step> steps;
    for (u64 slot = 0; slot < 8; ++slot) {
        steps.push_back(Step{.insert = true, .key = slot});
    }
    for (u64 slot = 0; slot < 8; ++slot) {
        steps.push_back(Step{.insert = false, .key = slot});
    }
    Events events;
    const std::vector<Step> none;
    const usize sequences = run_sequences<TextSession>("text keys", none, steps, 5, static_cast<long>(first), events);
    std::printf("text keys, first step %2zu       ok  %zu sequences; overflowed %zu, brought back by a split %zu\n", first,
                sequences, events.overflowed, events.brought_back_by_split);
}

// ---------------------------------------------------------------------------
// Refused storage.
// ---------------------------------------------------------------------------

struct Budget final {
    bool limited = false;
    usize remaining = 0;
    usize live = 0;
    usize refusals = 0;
};

class BudgetBlocks final {
public:
    explicit BudgetBlocks(Budget* const budget_source) noexcept : budget(budget_source) {}

    [[nodiscard]] void* allocate(const usize bytes, const usize alignment) const noexcept {
        if (!allowed()) return nullptr;
        void* const block = stxlib::memory::allocate(bytes, alignment);
        TestFailure::expect(block != nullptr, "refusals", "the test machine ran out of memory");
        (*budget).live += 1;
        return block;
    }
    void release(void* const block) const noexcept {
        stxlib::memory::release(block);
        (*budget).live -= 1;
    }
    [[nodiscard]] void* allocate_page(stxlib::stx_btree::PageKind, const std::size_t bytes,
                                      const std::size_t alignment) const noexcept {
        void* const page = allocate(bytes, alignment);
        if (page != nullptr) std::memset(page, 0, bytes);
        return page;
    }
    void deallocate_page(stxlib::stx_btree::PageKind, void* const page, std::size_t, std::size_t) const noexcept {
        release(page);
    }
    [[nodiscard]] bool operator==(const BudgetBlocks& other) const noexcept { return budget == other.budget; }

private:
    [[nodiscard]] bool allowed() const noexcept {
        if (!(*budget).limited) return true;
        if ((*budget).remaining == 0) {
            (*budget).refusals += 1;
            return false;
        }
        (*budget).remaining -= 1;
        return true;
    }

    Budget* budget;
};

using RefusalSession = Session<2, 1, 0, BudgetBlocks>;

void run_refusals() {
    Budget budget;
    usize refused = 0;
    usize denser = 0;
    {
        // The crowd of the crowded start, a key at a time; before each key,
        // the same insertion with 0, 1 and 2 allocations allowed.
        RefusalSession session("refusals", BudgetBlocks(&budget));
        Events events;
        for (u64 index = 0; index < 48; ++index) {
            const u64 key = unmix64((index << 32) | ((index % 3) * 4));
            for (usize allowed = 0; allowed < 3; ++allowed) {
                const usize size_before = session.table.size();
                const u32 cells_before = session.core().cell_count();
                budget.limited = true;
                budget.remaining = allowed;
                const usize refusals_before = budget.refusals;
                const Inserted result = session.table.insert(key, RefusalSession::value_of(key));
                budget.limited = false;
                if (result.outcome == Insertion::refused) {
                    refused += 1;
                    TestFailure::expect(session.table.size() == size_before, "refusals", "a refused insertion adds nothing");
                    TestFailure::expect(session.core().cell_count() == cells_before, "refusals",
                                        "a refused insertion grows nothing");
                    session.verify();
                    continue;
                }
                TestFailure::expect(result.outcome == Insertion::inserted, "refusals", "the key was new");
                // An insertion that stood although an allocation was refused:
                // the refusal was a segment's, and growth waits.
                if (budget.refusals > refusals_before) denser += 1;
                session.model.emplace(key, RefusalSession::value_of(key));
                session.verify();
                const Found removed = session.table.erase(key);
                TestFailure::expect(removed.found, "refusals", "the key is taken out again");
                session.model.erase(key);
                session.verify();
            }
            session.apply(Step{.insert = true, .key = key}, events);
        }
    }
    TestFailure::expect(budget.live == 0, "refusals", "every block is given back when the table ends");
    TestFailure::expect(refused > 0, "refusals", "an insertion was refused");
    TestFailure::expect(denser > 0, "refusals", "a refused segment postponed growth and the insertion stood");
    std::printf("refused storage                ok  %zu insertions refused, %zu stood on a denser table\n", refused, denser);
}

} // namespace

int main(const int argument_count, char** const arguments) {
    stxlib_tests::Shard shard;
    if (!stxlib_tests::shard_from_arguments(argument_count, arguments, shard)) {
        std::fprintf(stderr, "usage: stxlib_linear_table_tests [--shard K/N]\n");
        return 2;
    }
    const u64 probes[4] = {0, 1, 0xdeadbeefcafef00dULL, ~u64{0}};
    for (usize index = 0; index < 4; ++index) {
        TestFailure::expect(stxlib::stx_hash::mix64(unmix64(probes[index])) == probes[index], "mix", "unmix inverts mix");
        TestFailure::expect(unmix64(stxlib::stx_hash::mix64(probes[index])) == probes[index], "mix", "mix inverts unmix");
        TestFailure::expect(stxlib::stx_hash::reversed64(stxlib::stx_hash::reversed64(probes[index])) == probes[index],
                            "mix", "reversal is its own inverse");
    }
    TestFailure::expect(stxlib::stx_hash::reversed64(1) == (u64{1} << 63), "mix", "bit 0 reverses to bit 63");
    unsigned long long item = 0;
    for (usize first = 0; first < 16; ++first) {
        if (shard.owns(item)) run_tiny_from_empty(first);
        item += 1;
    }
    if (shard.owns(item)) run_tiny_from_crowd();
    item += 1;
    if (shard.owns(item)) run_production();
    item += 1;
    for (usize first = 0; first < 16; ++first) {
        if (shard.owns(item)) run_text_from_empty(first);
        item += 1;
    }
    if (shard.owns(item)) run_refusals();
    item += 1;
    std::printf("stx_hash linear table, shard %llu/%llu of %llu items: ok\n", shard.index, shard.count, item);
    return 0;
}
