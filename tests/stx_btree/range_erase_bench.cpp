// Range erases and their leaf commits (btree audit finding W1, option 3 of
// 2026-12-01): an erase makes at most one leaf commit per leaf its range
// covers, each a descent from the root. This measures what a range erase
// costs in commits and time, so the choice of a true range erase (one
// structural edit for the whole range, option 2) can be made from numbers.
//
// The tree is the facade's (RowHeightConfig) on STXlib's allocator. It
// starts from --rows estimated rows (10,000,000), every row then measured;
// in the "mixed" shape a short approximate run every 97 rows also puts
// packed leaves beside dense ones (where an underfull leaf borrows). For
// each range of 50, 300 and 1,000 rows, --calls erases (2,000) at random
// rows are timed one by one; after each, the rows are put back (inserted
// and measured, untimed) so the tree keeps its size and shape. Over
// --rounds rounds (3) the best round is reported:
//
//   <shape> W <rows> calls <n> commits/call <c> ns/call <t>
//
// For the integrator to run by hand on the M4; not a ctest: a measurement,
// no ceiling is applied.

#include "algorithms/stx_btree/row_height_index.hpp"
#include "algorithms/stx_btree/sequence_tree.hpp"
#include "stxlib/memory.hpp"

#include "btree_test_support.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <span>
#include <vector>

namespace {

namespace stx_btree = stxlib::stx_btree;

using Clock = std::chrono::steady_clock;
using stx_btree::RowCount;
using stx_btree_tests::SplitMix64;
using Tree = stx_btree::detail::SequenceTree<stx_btree::RowHeightConfig>;

constexpr std::size_t range_sizes[] = {50, 300, 1000};
constexpr std::size_t approximate_every = 97;

struct Options final {
    std::uint64_t rows{10000000};
    std::size_t calls{2000};
    std::size_t rounds{3};
};

[[noreturn]] void fail(const char* what) {
    std::fprintf(stderr, "range_erase_bench: %s\n", what);
    std::exit(1);
}

// The tree on STXlib's allocator, as the facade holds it (it is large).
class TreeHolder final {
public:
    TreeHolder() {
        storage_ = stxlib::memory::allocate(sizeof(Tree), alignof(Tree));
        if (storage_ == nullptr) fail("no memory for the tree");
        tree_ = ::new (storage_) Tree(5728);
        if (!(*tree_).constructed()) fail("the tree has no first page");
    }
    TreeHolder(const TreeHolder&) = delete;
    TreeHolder& operator=(const TreeHolder&) = delete;
    TreeHolder(TreeHolder&&) = delete;
    TreeHolder& operator=(TreeHolder&&) = delete;
    ~TreeHolder() {
        (*tree_).~Tree();
        stxlib::memory::release(storage_);
    }
    [[nodiscard]] Tree& tree() noexcept { return *tree_; }

private:
    void* storage_{nullptr};
    Tree* tree_{nullptr};
};

[[nodiscard]] std::int64_t random_height(SplitMix64& random) {
    return 64 * (20 + static_cast<std::int64_t>(random.below(40)));
}

void measure(Tree& tree, std::uint64_t first, std::uint64_t rows, SplitMix64& random) {
    constexpr std::size_t window = 48;
    std::vector<std::int64_t> heights(window);
    for (std::uint64_t row = first; row < first + rows; row += window) {
        const std::uint64_t left = first + rows - row;
        const std::size_t length = static_cast<std::size_t>(left < window ? left : window);
        for (std::size_t index = 0; index < length; index += 1) heights[index] = random_height(random);
        if (!tree.set_heights(static_cast<RowCount>(row), std::span<const std::int64_t>(heights.data(), length))) {
            fail("measure");
        }
    }
}

void build(Tree& tree, const Options& options, bool mixed, SplitMix64& random) {
    if (!tree.assign(static_cast<RowCount>(options.rows), 5728)) fail("assign");
    measure(tree, 0, options.rows, random);
    if (!mixed) return;
    for (std::uint64_t row = 5; row + 2 < options.rows; row += approximate_every) {
        if (!tree.coarsen(static_cast<RowCount>(row), 2)) fail("coarsen");
    }
}

struct Round final {
    double nanoseconds_per_call{0};
    double commits_per_call{0};
};

[[nodiscard]] Round run_round(Tree& tree, const std::vector<std::uint64_t>& starts, std::size_t width,
                              SplitMix64& random) {
    Clock::duration erasing{};
    std::uint64_t commits = 0;
    for (const std::uint64_t start : starts) {
        const std::uint64_t before = tree.leaf_commits();
        const Clock::time_point begin = Clock::now();
        if (!tree.erase(static_cast<RowCount>(start), static_cast<RowCount>(width))) fail("erase refused");
        erasing += Clock::now() - begin;
        commits += tree.leaf_commits() - before;
        if (!tree.insert(static_cast<RowCount>(start), static_cast<RowCount>(width))) fail("insert refused");
        measure(tree, start, width, random);
    }
    const double calls = static_cast<double>(starts.size());
    Round round{};
    round.nanoseconds_per_call = std::chrono::duration<double, std::nano>(erasing).count() / calls;
    round.commits_per_call = static_cast<double>(commits) / calls;
    return round;
}

[[nodiscard]] bool parse_count(const char* text, std::uint64_t& value) {
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0' || parsed == 0) return false;
    value = static_cast<std::uint64_t>(parsed);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    Options options{};
    for (int index = 1; index + 1 < argc; index += 2) {
        std::uint64_t value = 0;
        if (!parse_count(argv[index + 1], value)) fail("a count must be a positive integer");
        if (std::strcmp(argv[index], "--rows") == 0) {
            options.rows = value;
        } else if (std::strcmp(argv[index], "--calls") == 0) {
            options.calls = static_cast<std::size_t>(value);
        } else if (std::strcmp(argv[index], "--rounds") == 0) {
            options.rounds = static_cast<std::size_t>(value);
        } else {
            fail("options: --rows N --calls C --rounds R");
        }
    }
    if (options.rows < 2000) fail("--rows must be at least 2000");
    SplitMix64 random(0x7a46'e4a5'2026'1201ULL);
    for (int shape = 0; shape < 2; shape += 1) {
        const bool mixed = shape == 1;
        TreeHolder holder;
        Tree& tree = holder.tree();
        build(tree, options, mixed, random);
        std::printf("%s rows %llu leaves %zu depth %zu\n", mixed ? "mixed" : "measured",
                    static_cast<unsigned long long>(options.rows), tree.leaf_count(), tree.depth());
        for (const std::size_t width : range_sizes) {
            std::vector<std::uint64_t> starts(options.calls);
            for (std::size_t call = 0; call < options.calls; call += 1) starts[call] = random.below(options.rows - width);
            Round best{};
            for (std::size_t round = 0; round < options.rounds; round += 1) {
                const Round got = run_round(tree, starts, width, random);
                if (round == 0 || got.nanoseconds_per_call < best.nanoseconds_per_call) best = got;
            }
            std::printf("%s W %zu calls %zu commits/call %.2f ns/call %.0f\n", mixed ? "mixed" : "measured", width,
                        options.calls, best.commits_per_call, best.nanoseconds_per_call);
        }
    }
    return 0;
}
