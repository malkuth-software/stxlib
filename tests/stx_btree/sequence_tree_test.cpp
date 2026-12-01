// The sequence tree's proved properties as tests (study
// src/algorithms/stx_btree/ORDER_STATISTIC_RESEARCH.md §8.2), beside the exhaustive
// small-scope check (sequence_tree_exhaustive_test.cpp):
//
// - Lemma S: splitting a run at any row keeps every row's height, and the
//   run's inverse and rows_within agree with its prefix (every run of up to
//   16 rows and 80 units, every split).
// - Coarsen: offsets outside a coarsened range are unchanged bit for bit,
//   and rows inside follow Lemma S, for every range of a 40-row sequence
//   of mixed states, in the smallest configuration and the production one.
// - Finger: seek_offset_from from every row equals seek_offset at every
//   row boundary and one unit either side, in a deep small-capacity tree.
// - Cursors: a walk equals extent_of; a stale cursor re-seeks.
// - Failure: every allocation an edit makes can fail; on each failure the
//   edit is refused with out_of_memory() and the tree is unchanged (every
//   extent, count, total and invariant), and the edit then succeeds when
//   allocation is allowed. A tree whose first page fails holds nothing and
//   leaks nothing. Refusals leave the tree unchanged.
// - RowHeightIndex: a deterministic chat-like schedule at production
//   capacities against a flat model, invariants I1-I6 after every step.
//
// Ported from stx_auxlib's btree/tests/sequence_tree_test.cpp at b6e330a.
// Changed with the adaptation points (src/algorithms/stx_btree/
// sequence_tree.hpp): the budget allocator returns a null page where it
// threw std::bad_alloc, and the failure check reads the refusal and
// out_of_memory() where it caught the exception; erase and coarsen
// results are checked; the constructor's failure is checked (new).

#include "algorithms/stx_btree/row_height_index.hpp"
#include "algorithms/stx_btree/sequence_tree.hpp"
#include "btree_test_support.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

namespace {

namespace stx_btree = stxlib::stx_btree;

using stx_btree::HeightUnits;
using stx_btree::MemoryPageAllocator;
using stx_btree::PageKind;
using stx_btree::RowCount;
using stx_btree::RowExtent;
using stx_btree::RowHeightIndex;
using stx_btree::RowIndex;
using stx_btree::RowState;
using stx_btree::detail::InvariantReport;
using stx_btree::detail::Run;
using stx_btree::detail::RunArithmetic;
using stx_btree::detail::SequenceConfig;
using stx_btree::detail::SequenceExtent;
using stx_btree::detail::SequenceTree;
using stx_btree::detail::Units;
using stx_btree_tests::SplitMix64;
using stx_btree_tests::TestFailure;

using SmallConfig = SequenceConfig<4, 3, true, true>;
using SmallLinearConfig = SequenceConfig<4, 3, false, true>;
using ProductionConfig = stx_btree::RowHeightConfig;

// An allocator that allows a set number of page allocations, then returns
// null pages, and counts live pages. The budget outlives every tree that
// borrows it.
struct AllocationBudget final {
    bool limited{};
    std::size_t remaining{};
    std::size_t live{};
};

class BudgetPageAllocator final {
public:
    explicit BudgetPageAllocator(AllocationBudget* budget) noexcept : budget_(budget) {}

    [[nodiscard]] void* allocate_page(PageKind kind, std::size_t bytes, std::size_t alignment) const noexcept {
        if ((*budget_).limited) {
            if ((*budget_).remaining == 0) {
                return nullptr;
            }
            (*budget_).remaining -= 1;
        }
        const MemoryPageAllocator global{};
        void* page = global.allocate_page(kind, bytes, alignment);
        TestFailure::expect(page != nullptr, "failure", "the test machine ran out of memory");
        (*budget_).live += 1;
        return page;
    }

    void deallocate_page(PageKind kind, void* page, std::size_t bytes, std::size_t alignment) const noexcept {
        const MemoryPageAllocator global{};
        global.deallocate_page(kind, page, bytes, alignment);
        (*budget_).live -= 1;
    }

    [[nodiscard]] bool operator==(const BudgetPageAllocator& other) const noexcept {
        const bool same = budget_ == other.budget_;
        return same;
    }

private:
    AllocationBudget* budget_;
};

// Every row's extent, with the count and total: what "unchanged" compares.
struct Snapshot final {
    RowCount count{};
    Units total{};
    std::vector<SequenceExtent> extents;
};

template <typename Tree>
void take_snapshot(const Tree& tree, Snapshot& snapshot) {
    snapshot.count = tree.count();
    snapshot.total = tree.total();
    snapshot.extents.clear();
    snapshot.extents.reserve(static_cast<std::size_t>(tree.count()));
    for (RowCount row = 0; row < tree.count(); row += 1) {
        snapshot.extents.push_back(tree.extent_of(row));
    }
}

[[nodiscard]] bool same_snapshot(const Snapshot& left, const Snapshot& right) {
    if (left.count != right.count || left.total != right.total || left.extents.size() != right.extents.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.extents.size(); index += 1) {
        const SequenceExtent& a = left.extents[index];
        const SequenceExtent& b = right.extents[index];
        if (a.top != b.top || a.height != b.height || a.state != b.state) {
            return false;
        }
    }
    return true;
}

template <typename Tree>
void expect_invariants(const Tree& tree, const char* label) {
    const InvariantReport report = tree.check_invariants();
    if (!report.ok) {
        std::fprintf(stderr, "invariant: %s\n", report.failure);
    }
    TestFailure::expect(report.ok, label, "invariants I1-I6");
}

// ---- Lemma S ----------------------------------------------------------------

void check_lemma_s() {
    for (RowCount count = 1; count <= 16; count += 1) {
        for (Units total = 0; total <= 80; total += 1) {
            const Run run{count, total, RowState::approximate};
            Units prefix = 0;
            for (RowCount row = 0; row < count; row += 1) {
                TestFailure::expect(RunArithmetic::prefix(run, row) == prefix, "lemma S", "prefix is the heights' sum");
                const Units height = RunArithmetic::height_at(run, row);
                for (Units offset = prefix; offset < prefix + height; offset += 1) {
                    TestFailure::expect(RunArithmetic::inverse(run, offset) == row, "lemma S", "inverse");
                }
                prefix = prefix + height;
            }
            TestFailure::expect(prefix == total, "lemma S", "heights sum to the total");
            for (Units limit = 0; limit <= total + 2; limit += 1) {
                const RowCount within = RunArithmetic::rows_within(run, limit);
                const bool fits = RunArithmetic::prefix(run, within) <= limit;
                const bool most = within == count || RunArithmetic::prefix(run, within + 1) > limit;
                TestFailure::expect(fits && most, "lemma S", "rows_within is the most rows within the limit");
            }
            for (RowCount split = 1; split < count; split += 1) {
                Run back = run;
                const Run front = RunArithmetic::take_front(back, split);
                for (RowCount row = 0; row < count; row += 1) {
                    const Units whole = RunArithmetic::height_at(run, row);
                    const Units part = row < split ? RunArithmetic::height_at(front, row)
                                                   : RunArithmetic::height_at(back, row - split);
                    TestFailure::expect(whole == part, "lemma S", "a split keeps every row's height");
                }
            }
        }
    }
}

// ---- coarsen ------------------------------------------------------------------

// 40 rows: measured, estimated and approximate stretches, dense-eligible
// and not.
template <typename Tree>
void build_mixed(Tree& tree) {
    TestFailure::expect(tree.assign(40, 3), "coarsen", "assign");
    for (RowCount row = 0; row < 40; row += 1) {
        if (row % 3 == 0) {
            const Units height = 5 + static_cast<Units>((row * 7) % 13);
            TestFailure::expect(tree.set_height(row, HeightUnits{height}), "coarsen", "set_height");
        }
    }
    const HeightUnits tall[] = {HeightUnits{stx_btree::detail::dense_height_limit + 9}, HeightUnits{0},
                                HeightUnits{1}};
    TestFailure::expect(tree.set_heights(20, std::span<const HeightUnits>(tall, 3)), "coarsen", "set_heights");
    TestFailure::expect(tree.coarsen(30, 5), "coarsen", "coarsen");
    TestFailure::expect(tree.forget(33, 1), "coarsen", "forget");
}

template <typename Config>
void check_coarsen_ranges(const char* label) {
    using Tree = SequenceTree<Config>;
    Snapshot before;
    for (RowCount first = 0; first < 40; first += 1) {
        for (RowCount rows = 1; rows <= 42 - first; rows += 1) {
            Tree tree(3);
            build_mixed(tree);
            take_snapshot(tree, before);
            const RowCount end = first + rows < 40 ? first + rows : 40;
            TestFailure::expect(tree.coarsen(first, rows), label, "coarsen");
            expect_invariants(tree, label);
            TestFailure::expect(tree.count() == 40 && tree.total() == before.total, label, "count and total kept");
            // Outside the range: every offset bit for bit.
            for (RowCount row = 0; row <= 40; row += 1) {
                if (row > first && row < end) {
                    continue;
                }
                const Units expected = row < 40 ? before.extents[static_cast<std::size_t>(row)].top : before.total;
                TestFailure::expect(tree.offset_of(row) == expected, label, "offset outside the range moved");
                if (row < 40 && (row < first || row >= end)) {
                    const SequenceExtent extent = tree.extent_of(row);
                    const SequenceExtent& old = before.extents[static_cast<std::size_t>(row)];
                    TestFailure::expect(extent.height == old.height && extent.state == old.state, label,
                                        "row outside the range changed");
                }
            }
            // Inside: one approximate run, Lemma S.
            const Units start = before.extents[static_cast<std::size_t>(first)].top;
            const Units finish = end < 40 ? before.extents[static_cast<std::size_t>(end)].top : before.total;
            const Run run{end - first, finish - start, RowState::approximate};
            for (RowCount within = 0; within < end - first; within += 1) {
                const SequenceExtent extent = tree.extent_of(first + within);
                const bool top = extent.top == start + RunArithmetic::prefix(run, within);
                const bool height = extent.height == RunArithmetic::height_at(run, within);
                TestFailure::expect(top && height && extent.state == RowState::approximate, label,
                                    "Lemma S inside the range");
            }
        }
    }
}

// ---- finger seeks -------------------------------------------------------------

template <typename Config>
void check_finger(const char* label) {
    using Tree = SequenceTree<Config>;
    Tree tree(4);
    TestFailure::expect(tree.assign(600, 4), label, "assign");
    for (RowCount row = 0; row < 600; row += 1) {
        if (row % 5 != 4) {
            const Units height = static_cast<Units>((row * 11) % 17);
            static_cast<void>(tree.set_height(row, HeightUnits{height}));
        }
    }
    TestFailure::expect(tree.coarsen(100, 37), label, "coarsen");
    expect_invariants(tree, label);
    TestFailure::expect(tree.depth() >= 4, label, "a deep tree");
    std::vector<Units> targets;
    for (RowCount row = 0; row < tree.count(); row += 1) {
        const Units top = tree.offset_of(row);
        targets.push_back(top - 1);
        targets.push_back(top);
        targets.push_back(top + 1);
    }
    targets.push_back(tree.total());
    typename Tree::Cursor finger{};
    typename Tree::Cursor fresh{};
    for (RowCount start = 0; start < tree.count(); start += 1) {
        for (const Units target : targets) {
            tree.seek_row(finger, start);
            tree.seek_offset_from(finger, target);
            tree.seek_offset(fresh, target);
            const RowCount expected = tree.row_at(target);
            const bool same = finger.row() == expected && fresh.row() == expected &&
                              finger.top() == tree.offset_of(expected) && fresh.top() == finger.top() &&
                              finger.height() == fresh.height() && !finger.at_end();
            TestFailure::expect(same, label, "seek_offset_from equals seek_offset");
        }
    }
}

// ---- cursors --------------------------------------------------------------------

void check_cursors() {
    using Tree = SequenceTree<SmallConfig>;
    Tree tree(2);
    TestFailure::expect(tree.assign(200, 2), "cursor", "assign");
    for (RowCount row = 0; row < 200; row += 3) {
        static_cast<void>(tree.set_height(row, HeightUnits{static_cast<Units>(row % 9)}));
    }
    typename Tree::Cursor cursor{};
    tree.seek_row(cursor, 0);
    for (RowCount row = 0; row < 200; row += 1) {
        const SequenceExtent extent = tree.extent_of(row);
        const bool same = !cursor.at_end() && cursor.row() == row && cursor.top() == extent.top &&
                          cursor.height() == extent.height && cursor.state() == extent.state;
        TestFailure::expect(same, "cursor", "a walk equals extent_of");
        tree.advance(cursor);
    }
    TestFailure::expect(cursor.at_end() && cursor.height() == 0, "cursor", "the walk ends");
    // A stale cursor: an edit before its row moves the row's top.
    tree.seek_row(cursor, 150);
    TestFailure::expect(tree.insert(10, 7), "cursor", "insert");
    tree.seek_offset_from(cursor, tree.offset_of(120));
    TestFailure::expect(cursor.row() == 120 && cursor.top() == tree.offset_of(120), "cursor",
                        "a stale cursor re-seeks");
    tree.seek_row(cursor, 50);
    TestFailure::expect(tree.erase(0, 5), "cursor", "erase");
    tree.advance(cursor);
    TestFailure::expect(cursor.row() == 51 && cursor.top() == tree.offset_of(51), "cursor",
                        "a stale cursor advances from its row");
    // A cursor from another tree.
    Tree other(2);
    TestFailure::expect(other.assign(10, 5), "cursor", "assign");
    tree.seek_offset_from(cursor, 0);
    other.seek_offset_from(cursor, 12);
    TestFailure::expect(cursor.row() == 2 && cursor.top() == 10, "cursor", "a foreign cursor re-seeks");
}

// ---- failure -----------------------------------------------------------------------

enum class EditKind : std::uint8_t { set_height, set_heights, insert, erase, forget, coarsen, assign, assign_tall };

template <typename Tree>
bool apply_edit(Tree& tree, EditKind kind, RowCount row) {
    switch (kind) {
    case EditKind::set_height:
        return tree.set_height(row, HeightUnits{stx_btree::detail::dense_height_limit + 1});
    case EditKind::set_heights: {
        std::vector<HeightUnits> heights;
        for (Units index = 0; index < 40; index += 1) {
            heights.push_back(HeightUnits{index % 3 == 0 ? stx_btree::detail::dense_height_limit + index : index});
        }
        return tree.set_heights(row, std::span<const HeightUnits>(heights.data(), heights.size()));
    }
    case EditKind::insert:
        return tree.insert(row, 5);
    case EditKind::erase:
        return tree.erase(row, 23);
    case EditKind::forget:
        return tree.forget(row, 17);
    case EditKind::coarsen:
        return tree.coarsen(row, 19);
    case EditKind::assign:
        return tree.assign(300, 7);
    case EditKind::assign_tall:
        // 40 rows of 2^36 units: three rows a packed piece, so 14 pieces
        // in five segments.
        return tree.assign(40, static_cast<Units>(1) << 36);
    default:
        return false;
    }
}

// A tree of mixed runs (dense and packed leaves) deep enough that edits
// split and merge pages at several levels. Rows 100-119 are 2^36 units
// tall, so forget and coarsen over them insert runs of several pieces in
// segments.
template <typename Tree>
void build_for_failure(Tree& tree) {
    TestFailure::expect(tree.assign(300, 3), "failure", "assign");
    for (RowCount row = 0; row < 300; row += 1) {
        if (row % 7 != 3) {
            static_cast<void>(tree.set_height(row, HeightUnits{1 + static_cast<Units>(row % 5)}));
        }
    }
    std::vector<HeightUnits> tall(20, HeightUnits{static_cast<Units>(1) << 36});
    TestFailure::expect(tree.set_heights(100, std::span<const HeightUnits>(tall.data(), tall.size())), "failure",
                        "set_heights");
    TestFailure::expect(tree.coarsen(200, 9), "failure", "coarsen");
}

void check_allocation_failure() {
    using Tree = SequenceTree<SmallConfig, BudgetPageAllocator>;
    const EditKind kinds[] = {EditKind::set_height, EditKind::set_heights, EditKind::insert,
                              EditKind::erase,      EditKind::forget,      EditKind::coarsen,
                              EditKind::assign,     EditKind::assign_tall};
    const RowCount rows[] = {0, 1, 2, 57, 100, 110, 150, 151, 298, 299};
    Snapshot before;
    Snapshot after;
    Snapshot expected;
    for (const EditKind kind : kinds) {
        for (const RowCount row : rows) {
            AllocationBudget budget{};
            {
                // The reference: the same edit with unlimited pages.
                Tree reference(3, BudgetPageAllocator(&budget));
                build_for_failure(reference);
                const bool reference_result = apply_edit(reference, kind, row);
                take_snapshot(reference, expected);

                Tree tree(3, BudgetPageAllocator(&budget));
                build_for_failure(tree);
                take_snapshot(tree, before);
                bool succeeded = false;
                for (std::size_t allowed = 0; allowed < 4096 && !succeeded; allowed += 1) {
                    budget.limited = true;
                    budget.remaining = allowed;
                    const bool result = apply_edit(tree, kind, row);
                    const bool refused_for_memory = !result && tree.out_of_memory();
                    budget.limited = false;
                    if (refused_for_memory) {
                        take_snapshot(tree, after);
                        TestFailure::expect(same_snapshot(before, after), "failure",
                                            "a failed allocation left the tree changed");
                        expect_invariants(tree, "failure");
                        continue;
                    }
                    succeeded = true;
                    TestFailure::expect(result == reference_result, "failure", "result differs from the reference");
                    take_snapshot(tree, after);
                    TestFailure::expect(same_snapshot(after, expected), "failure",
                                        "edit after failures differs from the reference");
                    expect_invariants(tree, "failure");
                }
                TestFailure::expect(succeeded, "failure", "the edit never succeeded");
            }
            TestFailure::expect(budget.live == 0, "failure", "pages leaked");
        }
    }
    // The first page: a tree that cannot have it holds nothing, says so,
    // and is destroyed without a leak.
    AllocationBudget budget{};
    budget.limited = true;
    budget.remaining = 0;
    {
        const Tree tree(3, BudgetPageAllocator(&budget));
        TestFailure::expect(!tree.constructed(), "failure", "a tree without its first page reports it");
    }
    TestFailure::expect(budget.live == 0, "failure", "the unconstructed tree leaked");
    budget.remaining = 1;
    {
        const Tree tree(3, BudgetPageAllocator(&budget));
        TestFailure::expect(tree.constructed() && tree.count() == 0, "failure", "one page constructs a tree");
    }
    TestFailure::expect(budget.live == 0, "failure", "pages leaked");
}

void check_refusals() {
    using Limited = SequenceConfig<4, 3, true, true, (static_cast<Units>(1) << 33), 200>;
    using Tree = SequenceTree<Limited>;
    Tree tree(3);
    TestFailure::expect(tree.assign(150, 3), "refusal", "assign");
    TestFailure::expect(tree.coarsen(40, 30), "refusal", "coarsen");
    static_cast<void>(tree.set_height(5, HeightUnits{9}));
    Snapshot before;
    Snapshot after;
    take_snapshot(tree, before);
    const HeightUnits bad[] = {HeightUnits{4}, HeightUnits{-1}};
    const HeightUnits past[] = {HeightUnits{4}, HeightUnits{4}};
    const bool refused = !tree.set_height(150, HeightUnits{4}) && !tree.set_height(3, HeightUnits{-1}) &&
                         !tree.set_height(3, HeightUnits{stx_btree::detail::sequence_height_limit + 1}) &&
                         !tree.set_height(5, HeightUnits{9}) &&
                         !tree.set_heights(10, std::span<const HeightUnits>(bad, 2)) &&
                         !tree.set_heights(149, std::span<const HeightUnits>(past, 2)) && !tree.insert(0, 51) &&
                         !tree.assign(201, 3) && !tree.assign(3, static_cast<Units>(1) << 32);
    TestFailure::expect(refused, "refusal", "invalid edits refused");
    take_snapshot(tree, after);
    TestFailure::expect(same_snapshot(before, after), "refusal", "a refusal changed the tree");
    // The total limit: 2^33 units.
    TestFailure::expect(!tree.set_height(0, HeightUnits{static_cast<Units>(1) << 33}), "refusal", "total limit");
    take_snapshot(tree, after);
    TestFailure::expect(same_snapshot(before, after), "refusal", "a refusal changed the tree");
    expect_invariants(tree, "refusal");
}

// ---- RowHeightIndex at production capacities ------------------------------------

// The model: one height and state per row.
struct FlatRows final {
    std::vector<Units> heights;
    std::vector<RowState> states;
};

void check_row_height_index(SplitMix64& random) {
    RowHeightIndex<> index(HeightUnits{5728});
    FlatRows model{};
    const RowCount start_rows = 20000;
    TestFailure::expect(index.assign(start_rows, HeightUnits{5728}), "index", "assign");
    model.heights.assign(static_cast<std::size_t>(start_rows), 5728);
    model.states.assign(static_cast<std::size_t>(start_rows), RowState::estimated);
    std::vector<HeightUnits> window;
    for (std::size_t step = 0; step < 400; step += 1) {
        const std::size_t count = model.heights.size();
        const RowCount at = random.below(static_cast<std::uint64_t>(count));
        const std::uint64_t choice = random.below(10);
        if (choice < 5) {
            // A window of measurements.
            const std::size_t length = static_cast<std::size_t>(1 + random.below(300));
            const std::size_t first = static_cast<std::size_t>(at);
            const std::size_t taken = length < count - first ? length : count - first;
            window.clear();
            for (std::size_t offset = 0; offset < taken; offset += 1) {
                const Units height = 64 * (40 + static_cast<Units>(random.below(200)));
                window.push_back(HeightUnits{height});
                model.heights[first + offset] = height;
                model.states[first + offset] = RowState::measured;
            }
            TestFailure::expect(index.set_heights(RowIndex{at}, std::span<const HeightUnits>(window.data(), taken)),
                                "index", "set_heights");
        } else if (choice < 7) {
            // Appends and inserts.
            const RowCount rows = 1 + random.below(50);
            const std::size_t place = choice == 5 ? count : static_cast<std::size_t>(at);
            TestFailure::expect(index.insert(RowIndex{static_cast<std::uint64_t>(place)}, rows), "index", "insert");
            model.heights.insert(model.heights.begin() + static_cast<std::ptrdiff_t>(place),
                                 static_cast<std::size_t>(rows), 5728);
            model.states.insert(model.states.begin() + static_cast<std::ptrdiff_t>(place),
                                static_cast<std::size_t>(rows), RowState::estimated);
        } else if (choice < 8) {
            const RowCount rows = 1 + random.below(40);
            TestFailure::expect(index.erase(RowIndex{at}, rows), "index", "erase");
            const std::size_t first = static_cast<std::size_t>(at);
            const std::size_t taken = static_cast<std::size_t>(rows) < count - first ? static_cast<std::size_t>(rows)
                                                                                     : count - first;
            model.heights.erase(model.heights.begin() + static_cast<std::ptrdiff_t>(first),
                                model.heights.begin() + static_cast<std::ptrdiff_t>(first + taken));
            model.states.erase(model.states.begin() + static_cast<std::ptrdiff_t>(first),
                               model.states.begin() + static_cast<std::ptrdiff_t>(first + taken));
        } else {
            // Coarsen a far stretch, as the run budget does.
            const RowCount rows = 1 + random.below(3000);
            const std::size_t first = static_cast<std::size_t>(at);
            const std::size_t taken = static_cast<std::size_t>(rows) < count - first ? static_cast<std::size_t>(rows)
                                                                                     : count - first;
            Units sum = 0;
            for (std::size_t offset = 0; offset < taken; offset += 1) {
                sum = sum + model.heights[first + offset];
            }
            const Units base = sum / static_cast<Units>(taken);
            const Units taller = sum % static_cast<Units>(taken);
            for (std::size_t offset = 0; offset < taken; offset += 1) {
                model.heights[first + offset] = base + (static_cast<Units>(offset) < taller ? 1 : 0);
                model.states[first + offset] = RowState::approximate;
            }
            TestFailure::expect(index.coarsen(RowIndex{at}, rows), "index", "coarsen");
        }
        expect_invariants(index, "index");
        TestFailure::expect(index.count() == static_cast<RowCount>(model.heights.size()), "index", "count");
        if (step % 50 != 49) {
            continue;
        }
        // Every row, by cursor walk and by query.
        RowHeightIndex<>::Cursor cursor{};
        index.seek_row(cursor, RowIndex{0});
        Units top = 0;
        for (std::size_t row = 0; row < model.heights.size(); row += 1) {
            const bool walk = !cursor.at_end() && cursor.top().value == top &&
                              cursor.height().value == model.heights[row] && cursor.state() == model.states[row];
            TestFailure::expect(walk, "index", "cursor walk against the model");
            if (row % 97 == 0) {
                const RowExtent extent = index.extent_of(RowIndex{static_cast<std::uint64_t>(row)});
                const bool query = extent.top.value == top && index.offset_of(RowIndex{static_cast<std::uint64_t>(row)}).value == top &&
                                   index.row_at(HeightUnits{top}).value == row;
                TestFailure::expect(query, "index", "queries against the model");
            }
            top = top + model.heights[row];
            index.advance(cursor);
        }
        TestFailure::expect(cursor.at_end() && index.total().value == top, "index", "total");
        std::size_t measured = 0;
        for (const RowState state : model.states) {
            if (state == RowState::measured) {
                measured += 1;
            }
        }
        TestFailure::expect(index.measured_count() == static_cast<RowCount>(measured), "index", "measured_count");
    }
    TestFailure::expect(index.node_count() > 0 && index.page_bytes() > 0 && index.depth() >= 2, "index",
                        "storage statistics");
}

// ---- leaf joins and borrows (leaf minimum above one) ----------------------------

// The exhaustive test's configurations have a leaf minimum of one, where a
// leaf is never underfull while it holds a row. These configurations have a
// minimum of two to four, so an erase can leave a leaf below it and the
// tree joins it with a sibling or borrows from it. Every row is compared
// with a flat model after every step.
template <typename Tree>
void expect_rows(const Tree& tree, const FlatRows& model, const char* label) {
    expect_invariants(tree, label);
    TestFailure::expect(tree.count() == static_cast<RowCount>(model.heights.size()), label, "count");
    Units top = 0;
    std::size_t measured = 0;
    for (std::size_t row = 0; row < model.heights.size(); row += 1) {
        const SequenceExtent extent = tree.extent_of(static_cast<RowCount>(row));
        const bool same = extent.top == top && extent.height == model.heights[row] && extent.state == model.states[row];
        TestFailure::expect(same, label, "a row against the model");
        top = top + model.heights[row];
        if (model.states[row] == RowState::measured) {
            measured += 1;
        }
    }
    TestFailure::expect(tree.total() == top, label, "total");
    TestFailure::expect(tree.measured_count() == static_cast<RowCount>(measured), label, "measured count");
}

void model_erase(FlatRows& model, std::size_t first, std::size_t rows) {
    const std::size_t count = model.heights.size();
    const std::size_t taken = rows < count - first ? rows : count - first;
    model.heights.erase(model.heights.begin() + static_cast<std::ptrdiff_t>(first),
                        model.heights.begin() + static_cast<std::ptrdiff_t>(first + taken));
    model.states.erase(model.states.begin() + static_cast<std::ptrdiff_t>(first),
                       model.states.begin() + static_cast<std::ptrdiff_t>(first + taken));
}

template <typename Tree>
void measure_window(Tree& tree, FlatRows& model, SplitMix64& random, std::size_t first, std::size_t length,
                    const char* label) {
    const std::size_t count = model.heights.size();
    const std::size_t taken = length < count - first ? length : count - first;
    std::vector<HeightUnits> window;
    for (std::size_t offset = 0; offset < taken; offset += 1) {
        const Units height = 64 * (40 + static_cast<Units>(random.below(200)));
        window.push_back(HeightUnits{height});
        model.heights[first + offset] = height;
        model.states[first + offset] = RowState::measured;
    }
    TestFailure::expect(tree.set_heights(static_cast<RowCount>(first), std::span<const HeightUnits>(window.data(), taken)),
                        label, "set_heights");
}

template <typename Config>
void check_leaf_rebalance(const char* label, SplitMix64& random) {
    using Tree = SequenceTree<Config>;
    static_assert(Tree::leaf_minimum >= 2, "this test is for a leaf minimum above one");
    const Units estimate = 5728;
    std::size_t joins_seen = 0;
    for (std::size_t round = 0; round < 6; round += 1) {
        Tree tree(estimate);
        FlatRows model{};
        const std::size_t start_rows = 300 + 100 * round;
        TestFailure::expect(tree.assign(static_cast<RowCount>(start_rows), estimate), label, "assign");
        model.heights.assign(start_rows, estimate);
        model.states.assign(start_rows, RowState::estimated);
        // A mixed tree: measured stretches (dense leaves where admitted),
        // approximate runs, estimated gaps, inserts and erases.
        for (std::size_t step = 0; step < 500; step += 1) {
            const std::size_t count = model.heights.size();
            if (count == 0) {
                break;
            }
            const std::size_t at = static_cast<std::size_t>(random.below(static_cast<std::uint64_t>(count)));
            const std::uint64_t choice = random.below(12);
            if (choice < 5) {
                measure_window(tree, model, random, at, static_cast<std::size_t>(1 + random.below(60)), label);
            } else if (choice < 7 && count < 900) {
                const std::size_t rows = static_cast<std::size_t>(1 + random.below(20));
                const std::size_t place = choice == 5 ? count : at;
                TestFailure::expect(tree.insert(static_cast<RowCount>(place), static_cast<RowCount>(rows)), label, "insert");
                model.heights.insert(model.heights.begin() + static_cast<std::ptrdiff_t>(place), rows, estimate);
                model.states.insert(model.states.begin() + static_cast<std::ptrdiff_t>(place), rows, RowState::estimated);
            } else if (choice < 9) {
                const std::size_t rows = static_cast<std::size_t>(1 + random.below(choice == 7 ? 3 : 30));
                TestFailure::expect(tree.erase(static_cast<RowCount>(at), static_cast<RowCount>(rows)), label, "erase");
                model_erase(model, at, rows);
            } else if (choice < 10) {
                const std::size_t rows = static_cast<std::size_t>(1 + random.below(12));
                const std::size_t taken = rows < count - at ? rows : count - at;
                TestFailure::expect(tree.forget(static_cast<RowCount>(at), static_cast<RowCount>(rows)), label, "forget");
                for (std::size_t offset = 0; offset < taken; offset += 1) {
                    model.heights[at + offset] = estimate;
                    model.states[at + offset] = RowState::estimated;
                }
            } else {
                const std::size_t rows = static_cast<std::size_t>(1 + random.below(25));
                const std::size_t taken = rows < count - at ? rows : count - at;
                Units sum = 0;
                for (std::size_t offset = 0; offset < taken; offset += 1) {
                    sum = sum + model.heights[at + offset];
                }
                const Units base = sum / static_cast<Units>(taken);
                const Units taller = sum % static_cast<Units>(taken);
                for (std::size_t offset = 0; offset < taken; offset += 1) {
                    model.heights[at + offset] = base + (static_cast<Units>(offset) < taller ? 1 : 0);
                    model.states[at + offset] = RowState::approximate;
                }
                TestFailure::expect(tree.coarsen(static_cast<RowCount>(at), static_cast<RowCount>(rows)), label, "coarsen");
            }
            expect_rows(tree, model, label);
        }
        // Before the drain, odd rounds measure every row and scatter short
        // approximate runs: dense leaves that the drain joins until they
        // are nearly full, beside small packed leaves. That is where a join
        // would need three leaves and the tree borrows instead.
        if (round % 2 == 1 && !model.heights.empty()) {
            measure_window(tree, model, random, 0, model.heights.size(), label);
            for (std::size_t at = 7; at + 2 < model.heights.size(); at += 23 + 11 * round) {
                const Units sum = model.heights[at] + model.heights[at + 1];
                model.heights[at] = sum / 2 + sum % 2;
                model.heights[at + 1] = sum / 2;
                model.states[at] = RowState::approximate;
                model.states[at + 1] = RowState::approximate;
                TestFailure::expect(tree.coarsen(static_cast<RowCount>(at), 2), label, "coarsen two rows");
            }
            expect_rows(tree, model, label);
        }
        // Drain one row at a time. One row's erase takes at most one piece
        // from a leaf and joins at most two neighbours into one, so a leaf
        // of two or more entries is never emptied by it: every leaf that
        // goes away here went through the join. (A leaf can also be added:
        // a row taken from inside an approximate run leaves two runs.)
        while (model.heights.size() > 1) {
            const std::size_t count = model.heights.size();
            const std::size_t at = static_cast<std::size_t>(random.below(static_cast<std::uint64_t>(count)));
            const std::size_t leaves_before = tree.leaf_count();
            TestFailure::expect(tree.erase(static_cast<RowCount>(at), 1), label, "erase one row");
            model_erase(model, at, 1);
            expect_rows(tree, model, label);
            if (tree.leaf_count() < leaves_before) {
                joins_seen += 1;
            }
        }
        TestFailure::expect(tree.leaf_count() == 1 && tree.depth() == 1, label, "drained to one leaf");
    }
    TestFailure::expect(joins_seen >= 20, label, "leaf joins were reached");
}

// A short approximate run at every place in a fully measured tree, then the
// rows before it (or after it) erased one at a time: the run's packed leaf
// shrinks below the minimum beside a dense leaf that was not touched, the
// one after it or, for a parent's last leaf, the one before.
template <typename Config>
void check_leaf_borrow_scan(const char* label, bool rows_after, SplitMix64& random) {
    using Tree = SequenceTree<Config>;
    const Units estimate = 5728;
    const std::size_t capacity = Tree::packed_capacity;
    for (std::size_t rows = 2 * capacity; rows <= 8 * capacity; rows += 1) {
        for (std::size_t place = 2; place + 2 <= rows; place += 1) {
            Tree tree(estimate);
            FlatRows model{};
            TestFailure::expect(tree.assign(static_cast<RowCount>(rows), estimate), label, "assign");
            model.heights.assign(rows, estimate);
            model.states.assign(rows, RowState::estimated);
            measure_window(tree, model, random, 0, rows, label);
            const Units sum = model.heights[place] + model.heights[place + 1];
            model.heights[place] = sum / 2 + sum % 2;
            model.heights[place + 1] = sum / 2;
            model.states[place] = RowState::approximate;
            model.states[place + 1] = RowState::approximate;
            TestFailure::expect(tree.coarsen(static_cast<RowCount>(place), 2), label, "coarsen two rows");
            expect_rows(tree, model, label);
            if (!rows_after) {
                std::size_t before = place;
                for (std::size_t step = 0; step < capacity + 2 && before > 0; step += 1) {
                    before -= 1;
                    TestFailure::expect(tree.erase(static_cast<RowCount>(before), 1), label, "erase one row");
                    model_erase(model, before, 1);
                    expect_rows(tree, model, label);
                }
                continue;
            }
            for (std::size_t step = 0; step < capacity + 2 && place + 2 < model.heights.size(); step += 1) {
                TestFailure::expect(tree.erase(static_cast<RowCount>(place + 2), 1), label, "erase one row");
                model_erase(model, place + 2, 1);
                expect_rows(tree, model, label);
            }
        }
    }
}

// The borrow from the leaf before. Joins go to the leaf after, so a dense
// leaf is filled from its left: each leaf before it is cut to three rows
// and joins into it. The leaf sizes that set_heights makes are found first,
// on a tree built the same way, by erasing row 0 until one leaf is left and
// counting the erases between the joins.
template <typename Tree>
void build_measured(Tree& tree, FlatRows& model, std::size_t rows, const char* label) {
    const Units estimate = 5728;
    TestFailure::expect(tree.assign(static_cast<RowCount>(rows), estimate), label, "assign");
    model.heights.clear();
    model.states.assign(rows, RowState::measured);
    std::vector<HeightUnits> window;
    for (std::size_t row = 0; row < rows; row += 1) {
        const Units height = 64 * (40 + static_cast<Units>(row % 200));
        model.heights.push_back(height);
        window.push_back(HeightUnits{height});
    }
    TestFailure::expect(tree.set_heights(0, std::span<const HeightUnits>(window.data(), rows)), label, "set_heights");
}

void check_leaf_borrow_from_before() {
    using Tree = SequenceTree<SequenceConfig<8, 16, true, true>>;
    const char* const label = "borrow from the leaf before";
    const std::size_t minimum = Tree::leaf_minimum;
    const std::size_t dense = Tree::dense_capacity;
    std::size_t constructions = 0;
    for (std::size_t rows = 90; rows <= 128; rows += 1) {
        std::vector<std::size_t> sizes;
        {
            Tree probe(5728);
            FlatRows model{};
            build_measured(probe, model, rows, label);
            std::size_t erased = 0;
            while (probe.count() > 0) {
                const std::size_t leaves_before = probe.leaf_count();
                TestFailure::expect(probe.erase(0, 1), label, "probe erase");
                erased += 1;
                if (probe.leaf_count() < leaves_before || probe.count() == 0) {
                    sizes.push_back(erased);
                    erased = 0;
                }
            }
            // The first leaf joined when it fell below the minimum; every
            // later one had taken minimum - 1 rows from the one before.
            sizes[0] = sizes[0] + (minimum - 1);
            sizes[sizes.size() - 1] = sizes[sizes.size() - 1] - (minimum - 1);
        }
        std::size_t sum = 0;
        for (const std::size_t size : sizes) {
            sum += size;
        }
        TestFailure::expect(sum == rows, label, "the probe's leaf sizes add up");
        const std::size_t leaves = sizes.size();
        if (leaves < 3 || leaves > 8) {
            continue;
        }
        Tree tree(5728);
        FlatRows model{};
        build_measured(tree, model, rows, label);
        TestFailure::expect(tree.leaf_count() == leaves, label, "the probe's leaf count");
        // The last leaf: its second and third rows one approximate run (an
        // edit at its first row would go to the leaf before).
        if (sizes[leaves - 1] < minimum + 2 || sizes[leaves - 1] > Tree::packed_capacity + 1) {
            continue;
        }
        const std::size_t tail_start = rows - sizes[leaves - 1];
        const std::size_t place = tail_start + 1;
        const Units pair = model.heights[place] + model.heights[place + 1];
        model.heights[place] = pair / 2 + pair % 2;
        model.heights[place + 1] = pair / 2;
        model.states[place] = RowState::approximate;
        model.states[place + 1] = RowState::approximate;
        TestFailure::expect(tree.coarsen(static_cast<RowCount>(place), 2), label, "coarsen two rows");
        expect_rows(tree, model, label);
        if (tree.leaf_count() != leaves) {
            continue;
        }
        // Fill the leaf before the last from its left.
        std::size_t filled = sizes[leaves - 2];
        std::size_t next = leaves - 2;
        std::size_t start = tail_start - sizes[leaves - 2];
        while (next > 0 && filled + (minimum - 1) <= dense && filled + minimum <= dense) {
            next -= 1;
            start -= sizes[next];
            const std::size_t leaves_before = tree.leaf_count();
            for (std::size_t cut = minimum - 1; cut < sizes[next]; cut += 1) {
                TestFailure::expect(tree.erase(static_cast<RowCount>(start), 1), label, "erase one row");
                model_erase(model, start, 1);
                expect_rows(tree, model, label);
            }
            TestFailure::expect(tree.leaf_count() + 1 == leaves_before, label, "a cut leaf joined the one after it");
            filled += minimum - 1;
        }
        if (filled + (minimum - 1) <= dense) {
            continue;
        }
        // Cut the last leaf below the minimum from its end: it has no leaf
        // after it, and with the full leaf before it its pieces need three
        // leaves, so it borrows.
        const std::size_t leaves_before = tree.leaf_count();
        const std::size_t tail_pieces = sizes[leaves - 1] - 1;
        for (std::size_t cut = minimum - 1; cut < tail_pieces; cut += 1) {
            const std::size_t last = model.heights.size() - 1;
            TestFailure::expect(tree.erase(static_cast<RowCount>(last), 1), label, "erase the last row");
            model_erase(model, last, 1);
            expect_rows(tree, model, label);
        }
        TestFailure::expect(tree.leaf_count() == leaves_before, label, "a borrow keeps both leaves");
        constructions += 1;
        // And on down to nothing.
        while (!model.heights.empty()) {
            const std::size_t last = model.heights.size() - 1;
            TestFailure::expect(tree.erase(static_cast<RowCount>(last / 2), 1), label, "drain");
            model_erase(model, last / 2, 1);
            expect_rows(tree, model, label);
        }
    }
    // Counted once with a print in commit_leaf_edit (2026-12-01): this
    // function takes the borrow from the leaf before six times, and the scan
    // above takes the borrow from the leaf after twenty times.
    TestFailure::expect(constructions >= 5, label, "the construction was reached");
}

// Range edits over many leaves (audit W1, option 3 of 2026-12-01): an
// erase, forget or coarsen draws exactly one revision, gives the model's
// rows, and makes at most one leaf commit per leaf its range covers. A
// range of r rows covers at most r / leaf_minimum + 2 leaves (every leaf
// it covers whole holds at least leaf_minimum rows), so that bounds the
// erase's commits; forget and coarsen add their insertion's few. The bound
// is checked where every non-root branch has at least three children (the
// production configuration has five); the small configurations check the
// model and the revision only. The tree
// is fully measured with short approximate runs scattered through it:
// packed leaves beside dense ones, where an underfull leaf borrowed rows
// still in the range and then took one commit per borrowed row.
template <typename Config>
void check_range_edits(const char* label, std::size_t start_rows, SplitMix64& random) {
    using Tree = SequenceTree<Config>;
    const Units estimate = 5728;
    const std::size_t minimum = Tree::leaf_minimum;
    for (std::size_t round = 0; round < 4; round += 1) {
        Tree tree(estimate);
        FlatRows model{};
        TestFailure::expect(tree.assign(static_cast<RowCount>(start_rows), estimate), label, "assign");
        model.heights.assign(start_rows, estimate);
        model.states.assign(start_rows, RowState::estimated);
        measure_window(tree, model, random, 0, start_rows, label);
        for (std::size_t at = 5 + round; at + 2 < model.heights.size(); at += 3 * minimum + 7 * round + 5) {
            const Units sum = model.heights[at] + model.heights[at + 1];
            model.heights[at] = sum / 2 + sum % 2;
            model.heights[at + 1] = sum / 2;
            model.states[at] = RowState::approximate;
            model.states[at + 1] = RowState::approximate;
            TestFailure::expect(tree.coarsen(static_cast<RowCount>(at), 2), label, "coarsen two rows");
        }
        expect_rows(tree, model, label);
        while (model.heights.size() > 4 * minimum) {
            const std::size_t count = model.heights.size();
            const std::size_t at = static_cast<std::size_t>(random.below(static_cast<std::uint64_t>(count - 2)));
            const std::size_t span = 2 + static_cast<std::size_t>(random.below(static_cast<std::uint64_t>(6 * minimum)));
            const std::size_t taken = span < count - at ? span : count - at;
            const std::uint64_t choice = random.below(4);
            const std::uint64_t commits_before = tree.leaf_commits();
            // The probe draws the revision just before the edit's own draw.
            const Tree probe(estimate);
            std::uint64_t allowed = taken / minimum + 2;
            if (choice < 2) {
                TestFailure::expect(tree.erase(static_cast<RowCount>(at), static_cast<RowCount>(span)), label, "erase");
                model_erase(model, at, span);
            } else if (choice == 2) {
                TestFailure::expect(tree.forget(static_cast<RowCount>(at), static_cast<RowCount>(span)), label, "forget");
                for (std::size_t offset = 0; offset < taken; offset += 1) {
                    model.heights[at + offset] = estimate;
                    model.states[at + offset] = RowState::estimated;
                }
                allowed += 2;
            } else {
                Units sum = 0;
                for (std::size_t offset = 0; offset < taken; offset += 1) {
                    sum = sum + model.heights[at + offset];
                }
                const Units base = sum / static_cast<Units>(taken);
                const Units taller = sum % static_cast<Units>(taken);
                for (std::size_t offset = 0; offset < taken; offset += 1) {
                    model.heights[at + offset] = base + (static_cast<Units>(offset) < taller ? 1 : 0);
                    model.states[at + offset] = RowState::approximate;
                }
                TestFailure::expect(tree.coarsen(static_cast<RowCount>(at), static_cast<RowCount>(span)), label,
                                    "coarsen");
                allowed += 2;
            }
            TestFailure::expect(tree.revision() == probe.revision() + 1, label, "one revision drawn per edit");
            // A leaf parent of exactly two children (branch minimum 2) does
            // not take a sibling along (erase_rows), so the bound is the
            // production shape's, where every non-root branch has five.
            if (Tree::branch_minimum > 2) {
                TestFailure::expect(tree.leaf_commits() - commits_before <= allowed, label,
                                    "at most one commit per leaf the range covers");
            }
            expect_rows(tree, model, label);
            // Measure a stretch again now and then, so dense leaves keep
            // meeting packed ones.
            if (random.below(3) == 0 && model.heights.size() > 2) {
                const std::size_t first = static_cast<std::size_t>(random.below(model.heights.size() - 1));
                measure_window(tree, model, random, first, 1 + static_cast<std::size_t>(random.below(4 * minimum)),
                               label);
                expect_rows(tree, model, label);
            }
        }
    }
}

} // namespace

int main() {
    SplitMix64 random(0x5e97'0ee0'2026ULL);
    check_lemma_s();
    check_coarsen_ranges<SmallConfig>("coarsen small");
    check_coarsen_ranges<ProductionConfig>("coarsen production");
    check_finger<SmallConfig>("finger counting");
    check_finger<SmallLinearConfig>("finger linear");
    check_cursors();
    check_allocation_failure();
    check_refusals();
    check_row_height_index(random);
    check_leaf_rebalance<SequenceConfig<4, 8, true, true>>("leaf minimum two", random);
    check_leaf_rebalance<SequenceConfig<5, 16, true, true>>("leaf minimum four", random);
    check_leaf_rebalance<SequenceConfig<4, 12, false, false>>("leaf minimum three, no dense leaves", random);
    check_leaf_borrow_scan<SequenceConfig<4, 8, true, true>>("borrow scan, leaf minimum two", false, random);
    check_leaf_borrow_scan<SequenceConfig<4, 8, true, true>>("borrow scan, leaf minimum two", true, random);
    check_leaf_borrow_scan<SequenceConfig<5, 16, true, true>>("borrow scan, leaf minimum four", false, random);
    check_leaf_borrow_scan<SequenceConfig<5, 16, true, true>>("borrow scan, leaf minimum four", true, random);
    check_leaf_borrow_from_before();
    check_range_edits<SequenceConfig<5, 16, true, true>>("range edits, leaf minimum four", 600, random);
    check_range_edits<SequenceConfig<8, 16, true, true>>("range edits, leaf minimum four, wide branches", 900, random);
    check_range_edits<ProductionConfig>("range edits, production", 6000, random);
    std::printf("sequence tree tests passed\n");
    return 0;
}
