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
// Keys with chosen hashes are made by inverting the mix (checked here).
//
// A run fails if it does not reach the events it names (a split, a new
// level, an entry sent to the overflow map, entries brought back by a split
// and by a removal).
//
// The same enumeration was first run on a Python model of the table
// (projects ~/Developer/work/maps/linear_table_model.py), which passed.
//
// Not covered: a refused allocation (the table takes its segments from
// memory::allocate with no injection point yet).

#include "algorithms/stx_hash/linear_table.hpp"

#include "../shard.hpp"
#include "../stx_btree/btree_test_support.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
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
template <u32 Capacity, u32 SplitLoad, u32 FirstLevel>
class Session final {
public:
    using Table = stxlib::stx_hash::LinearTable<Capacity, SplitLoad, FirstLevel>;
    using Overflow = typename Table::Overflow;
    using Model = std::map<u64, u32>;

    explicit Session(const char* const label_text) : label(label_text) {}
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    [[nodiscard]] static u32 value_of(const u64 key) noexcept {
        return static_cast<u32>((key ^ (key >> 32)) & 0xffffffffULL);
    }

    void apply(const Step& step, Events& events) {
        const u32 cells_before = table.cell_count();
        const u32 level_before = table.level();
        const usize overflow_before = table.overflow().size();
        if (step.insert) {
            const Inserted result = table.insert(step.key, value_of(step.key));
            TestFailure::expect(result.outcome != Insertion::refused, label, "memory sufficed");
            const Model::const_iterator found = model.find(step.key);
            const bool was_present = found != model.end();
            TestFailure::expect((result.outcome == Insertion::present) == was_present, label,
                                "insert agrees with the model");
            TestFailure::expect(result.value == value_of(step.key), label, "insert's value");
            model.emplace(step.key, value_of(step.key));
            if (cells_before != 0 && table.cell_count() > cells_before) events.split += 1;
            if (table.level() > level_before) events.level += 1;
            if (table.overflow().size() > overflow_before) events.overflowed += 1;
            if (table.overflow().size() < overflow_before) events.brought_back_by_split += 1;
        } else {
            const std::uint64_t overflow_key =
                static_cast<std::uint64_t>(stxlib::stx_hash::reversed64(stxlib::stx_hash::mix64(step.key)));
            const bool was_in_overflow = table.overflow().find(overflow_key) != nullptr;
            const Found result = table.erase(step.key);
            const Model::iterator found = model.find(step.key);
            TestFailure::expect(result.found == (found != model.end()), label, "erase agrees with the model");
            if (result.found) {
                TestFailure::expect(result.value == (*found).second, label, "erase's value");
                model.erase(found);
            }
            if (!was_in_overflow && table.overflow().size() < overflow_before) events.brought_back_by_removal += 1;
        }
        verify();
    }

    void verify() const {
        TestFailure::expect(table.size() == model.size(), label, "sizes agree");
        const u32 cells = table.cell_count();
        if (cells == 0) {
            TestFailure::expect(model.empty(), label, "a table with no cell holds nothing");
            return;
        }
        std::set<u64> seen;
        usize counted = 0;
        for (u32 number = 0; number < cells; ++number) {
            const typename Table::CellType& cell = table.cell(number);
            TestFailure::expect(cell.count <= Capacity, label, "a cell within its capacity");
            for (u32 place = 0; place < cell.count; ++place) {
                const u64 hash = (static_cast<u64>(cell.high[place]) << 32) | static_cast<u64>(cell.low[place]);
                TestFailure::expect(table.address_of(cell.low[place]) == number, label, "an entry is in its hash's cell");
                TestFailure::expect(seen.insert(hash).second, label, "no hash is held twice");
                const Model::const_iterator expected = model.find(unmix64(hash));
                TestFailure::expect(expected != model.end(), label, "a cell's entry is in the model");
                TestFailure::expect((*expected).second == cell.value[place], label, "a cell's value");
                counted += 1;
            }
        }
        std::vector<u32> in_overflow(cells, 0);
        typename Overflow::Iterator at = table.overflow().begin();
        while (at != table.overflow().end()) {
            const typename Overflow::EntryView entry = *at;
            const u64 hash = stxlib::stx_hash::reversed64(static_cast<u64>(entry.key));
            const u32 number = table.address_of(static_cast<u32>(hash & 0xffffffffULL));
            TestFailure::expect(table.cell(number).count == Capacity, label, "an overflow entry's cell is full");
            TestFailure::expect(seen.insert(hash).second, label, "no hash is in a cell and in the overflow map");
            const Model::const_iterator expected = model.find(unmix64(hash));
            TestFailure::expect(expected != model.end(), label, "an overflow entry is in the model");
            TestFailure::expect((*expected).second == static_cast<u32>(entry.value), label, "an overflow value");
            in_overflow[number] += 1;
            counted += 1;
            ++at;
        }
        for (u32 number = 0; number < cells; ++number) {
            const bool flagged = table.cell(number).overflowed != 0;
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
using ProductionSession = Session<10, 6, 2>;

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
usize run_sequences(const char* const label, const std::vector<Step>& prefix, const std::vector<Step>& steps,
                    const usize depth, const long first, Events& events) {
    std::vector<usize> digits(depth, 0);
    if (first >= 0) digits[0] = static_cast<usize>(first);
    usize sequences = 0;
    while (true) {
        TinySession session(label);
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
    const usize sequences = run_sequences("tiny table", none, steps, 5, static_cast<long>(first), events);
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
    const usize sequences = run_sequences("crowded start", prefix, steps, 3, -1, events);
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
        TestFailure::expect(flood.table.overflow().size() == count - 10, "flood", "all but one cell's worth overflowed");
        for (u64 index = 0; index < count; ++index) {
            flood.apply(Step{.insert = false, .key = unmix64((index << 32) | 5)}, events);
        }
        TestFailure::expect(flood.table.overflow().size() == 0, "flood", "the overflow map drained");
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
            if (random.table.overflow().size() > most_overflow) most_overflow = random.table.overflow().size();
        }
        random.verify();
        TestFailure::expect(events.split > 0 && events.level > 0, "random", "the table grew");
        std::printf("production shape               ok  %zu entries in %u cells, %zu in the overflow map (%zu at most)\n",
                    random.table.size(), random.table.cell_count(), random.table.overflow().size(), most_overflow);
    }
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
    std::printf("stx_hash linear table, shard %llu/%llu of %llu items: ok\n", shard.index, shard.count, item);
    return 0;
}
