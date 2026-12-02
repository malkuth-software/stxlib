// set_heights and the allocator (btree audit finding W2,
// proofs/stx_btree_graph_sequence.md): set_heights reserves pages for its
// worst case (W / C + W / m + 2 commits, two leaves and H + 1 branches
// each) before its first change, so that a refused edit leaves the tree
// unchanged, and gives back what it did not use, keeping only the few
// spares a tree holds between edits. This measures what that costs, so the
// fix (a tighter bound, or keeping spares between edits) can be chosen from
// numbers; it changes nothing in the tree.
//
// The tree is the facade's (RowHeightConfig: C = 127, m = 31, branch
// minimum 5) on a counting allocator that wraps MemoryPageAllocator. It
// starts from --rows estimated rows (10,000,000), every row then measured,
// so leaves are dense; at that size the reservation's height bound H is 7,
// the height the audit's example uses (printed, with the leaves and the
// depth). Then, for each window of 50, 300 and 1,000 rows, --calls calls
// (2,000) of set_heights at random rows with random heights, over
// --rounds rounds (3), the best round reported:
//
//   W <rows> H <bound> calls <n> ns/call <t> allocate/call <a>
//     release/call <r> allocator ns/call <u> allocator share <percent>
//
// Each round runs twice: once untimed inside the allocator (ns/call), once
// with each allocator call timed (allocator ns/call, less what an empty
// timed interval reads, measured first and printed). The share is allocator
// time over ns/call. The clock's tick can be coarser than one allocator call
// (Apple silicon's steady clock ticks at 24 MHz, 41.7 ns), so a single
// interval reads 0 or one tick; averaged over hundreds of thousands of calls
// whose phase against the tick is arbitrary, the mean is the call's cost,
// and the empty interval, read the same way, is the bias to take off. For the integrator to run by hand on the M4; not a ctest: a
// measurement, no ceiling is applied.

#include "algorithms/stx_btree/page_allocator.hpp"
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
using stx_btree::MemoryPageAllocator;
using stx_btree::PageKind;
using stx_btree::RowCount;
using stx_btree_tests::SplitMix64;

constexpr std::size_t window_sizes[] = {50, 300, 1000};

struct Options final {
    std::uint64_t rows{10000000};
    std::size_t calls{2000};
    std::size_t rounds{3};
};

[[noreturn]] void fail(const char* what) {
    std::fprintf(stderr, "set_heights_bench: %s\n", what);
    std::exit(1);
}

[[nodiscard]] double nanoseconds(const Clock::duration elapsed) {
    return std::chrono::duration<double, std::nano>(elapsed).count();
}

// What the counting allocator saw. Outlives every tree that borrows it.
struct Tally final {
    bool timed{false};
    std::uint64_t allocations{0};
    std::uint64_t releases{0};
    Clock::duration inside{};
};

class CountingPageAllocator final {
public:
    explicit CountingPageAllocator(Tally* tally) noexcept : tally_(tally) {}

    [[nodiscard]] void* allocate_page(PageKind kind, std::size_t bytes, std::size_t alignment) const noexcept {
        const MemoryPageAllocator global{};
        (*tally_).allocations += 1;
        if (!(*tally_).timed) {
            void* const page = global.allocate_page(kind, bytes, alignment);
            return page;
        }
        const Clock::time_point start = Clock::now();
        void* const page = global.allocate_page(kind, bytes, alignment);
        (*tally_).inside += Clock::now() - start;
        return page;
    }

    void deallocate_page(PageKind kind, void* page, std::size_t bytes, std::size_t alignment) const noexcept {
        const MemoryPageAllocator global{};
        (*tally_).releases += 1;
        if (!(*tally_).timed) {
            global.deallocate_page(kind, page, bytes, alignment);
            return;
        }
        const Clock::time_point start = Clock::now();
        global.deallocate_page(kind, page, bytes, alignment);
        (*tally_).inside += Clock::now() - start;
    }

    [[nodiscard]] bool operator==(const CountingPageAllocator& other) const noexcept {
        const bool same = tally_ == other.tally_;
        return same;
    }

private:
    Tally* tally_;
};

using Tree = stx_btree::detail::SequenceTree<stx_btree::RowHeightConfig, CountingPageAllocator>;

// The tree on STXlib's allocator, as the facade holds it (it is large).
class TreeHolder final {
public:
    explicit TreeHolder(Tally* tally) {
        storage_ = stxlib::memory::allocate(sizeof(Tree), alignof(Tree));
        if (storage_ == nullptr) fail("no memory for the tree");
        tree_ = ::new (storage_) Tree(5728, CountingPageAllocator(tally));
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

// The reservation's height bound for `leaves` leaves, as
// SequenceTree::height_bound computes it (a tree of height h >= 1 has at
// least 2 * 5^(h - 1) leaves at branch minimum 5). For the report only.
[[nodiscard]] std::size_t height_bound(std::size_t leaves) {
    std::size_t height = 0;
    std::size_t least = 2;
    while (least <= leaves && height < 64) {
        height += 1;
        least = least * 5;
    }
    return height;
}

[[nodiscard]] std::int64_t random_height(SplitMix64& random) {
    return 64 * (20 + static_cast<std::int64_t>(random.below(40)));
}

void measure_all(Tree& tree, const Options& options, SplitMix64& random) {
    if (!tree.assign(static_cast<RowCount>(options.rows), 5728)) fail("assign");
    constexpr std::size_t window = 48;
    std::vector<std::int64_t> heights(window);
    for (std::uint64_t row = 0; row < options.rows; row += window) {
        const std::uint64_t left = options.rows - row;
        const std::size_t length = static_cast<std::size_t>(left < window ? left : window);
        for (std::size_t index = 0; index < length; index += 1) heights[index] = random_height(random);
        if (!tree.set_heights(static_cast<RowCount>(row), std::span<const std::int64_t>(heights.data(), length))) {
            fail("measure");
        }
    }
}

// What one timed allocator call reads with nothing between its two clock
// reads: the bias each timed interval carries. (Not the cost of the two
// reads themselves, which is larger: a timed interval holds only the part
// of the reads after the first sample and before the second. Taking off a
// whole pair's cost per call took off more than the allocator's time, and
// the clamp at zero reported allocator ns 0 and share 0.0% while
// allocate/call was 370 at W 1000.)
[[nodiscard]] double empty_interval_nanoseconds() {
    constexpr std::size_t intervals = 1000000;
    Clock::duration sum{};
    for (std::size_t index = 0; index < intervals; index += 1) {
        const Clock::time_point start = Clock::now();
        sum += Clock::now() - start;
    }
    if (sum.count() < 0) fail("clock went backwards");
    return nanoseconds(sum) / static_cast<double>(intervals);
}

// The steady clock's tick in nanoseconds: the smallest nonzero step two
// reads show. For the report only.
[[nodiscard]] double clock_tick_nanoseconds() {
    Clock::duration smallest = Clock::duration::max();
    for (std::size_t index = 0; index < 100000; index += 1) {
        const Clock::time_point start = Clock::now();
        Clock::time_point next = Clock::now();
        while (next == start) next = Clock::now();
        const Clock::duration step = next - start;
        if (step < smallest) smallest = step;
    }
    return nanoseconds(smallest);
}

struct Round final {
    double nanoseconds_per_call{0};
    double allocations_per_call{0};
    double releases_per_call{0};
    double allocator_nanoseconds_per_call{0};
};

// One round of `calls` set_heights of `width` rows from `starts`.
[[nodiscard]] Round run_round(Tree& tree, Tally& tally, const std::vector<std::uint64_t>& starts,
                              const std::vector<std::int64_t>& heights, std::size_t width, double clock_cost) {
    Round round{};
    const std::size_t calls = starts.size();
    for (int pass = 0; pass < 2; pass += 1) {
        tally = Tally{};
        tally.timed = pass == 1;
        const Clock::time_point start = Clock::now();
        for (std::size_t call = 0; call < calls; call += 1) {
            const std::span<const std::int64_t> window(heights.data() + call * width, width);
            if (!tree.set_heights(static_cast<RowCount>(starts[call]), window)) fail("set_heights refused");
        }
        const double elapsed = nanoseconds(Clock::now() - start);
        const double per = static_cast<double>(calls);
        if (pass == 0) {
            round.nanoseconds_per_call = elapsed / per;
            round.allocations_per_call = static_cast<double>(tally.allocations) / per;
            round.releases_per_call = static_cast<double>(tally.releases) / per;
        } else {
            const double calls_made = static_cast<double>(tally.allocations + tally.releases);
            double inside = nanoseconds(tally.inside) - calls_made * clock_cost;
            if (inside < 0) inside = 0;
            round.allocator_nanoseconds_per_call = inside / per;
        }
    }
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
    Tally tally{};
    TreeHolder holder(&tally);
    Tree& tree = holder.tree();
    SplitMix64 random(0x5e7'4e16'2026'1201ULL);
    measure_all(tree, options, random);
    const double clock_cost = empty_interval_nanoseconds();
    std::printf("rows %llu leaves %zu depth %zu H %zu empty interval %.1f ns clock tick %.1f ns\n",
                static_cast<unsigned long long>(options.rows), tree.leaf_count(), tree.depth(),
                height_bound(tree.leaf_count()), clock_cost, clock_tick_nanoseconds());
    for (const std::size_t width : window_sizes) {
        std::vector<std::uint64_t> starts(options.calls);
        std::vector<std::int64_t> heights(options.calls * width);
        for (std::size_t call = 0; call < options.calls; call += 1) {
            starts[call] = random.below(options.rows - width);
            for (std::size_t index = 0; index < width; index += 1) heights[call * width + index] = random_height(random);
        }
        Round best{};
        for (std::size_t round = 0; round < options.rounds; round += 1) {
            const Round got = run_round(tree, tally, starts, heights, width, clock_cost);
            if (round == 0 || got.nanoseconds_per_call < best.nanoseconds_per_call) best = got;
        }
        const double share = best.nanoseconds_per_call > 0
                                 ? 100.0 * best.allocator_nanoseconds_per_call / best.nanoseconds_per_call
                                 : 0.0;
        std::printf("W %zu H %zu calls %zu ns/call %.0f allocate/call %.1f release/call %.1f "
                    "allocator ns/call %.0f allocator share %.1f%%\n",
                    width, height_bound(tree.leaf_count()), options.calls, best.nanoseconds_per_call,
                    best.allocations_per_call, best.releases_per_call, best.allocator_nanoseconds_per_call, share);
    }
    return 0;
}
