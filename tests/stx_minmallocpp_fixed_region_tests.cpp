// The fixed-region backend (STXC G1; src/hosted/fixed_region/
// minmallocpp_os_fixed.cpp): stx_minmallocpp over one block, its memory
// bounded by the build's STXLIB_MINMALLOCPP_FIXED_BYTES.
//
// Built from the allocator's sources with the backend (placement 2, one
// host reservation at start-up, a 64 MiB budget; the CMake target
// stxlib_stx_minmallocpp_fixed). Built twice: with the block where the
// host's reservation lands (stxlib_stx_minmallocpp_fixed_region), and with
// it one granule below a region boundary, the address at which a heap table
// reserved first once pushed every region out of the block
// (stxlib_stx_minmallocpp_fixed_worst_address;
// STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS). Properties checked:
//   R1  allocations succeed until the budget is reached, then refuse (null),
//       and the committed bytes never pass the budget;
//   R2  after releasing everything and trimming, the same work fits again
//       (decommitted memory returns to the budget);
//   R3  small blocks fill the block the same way and refuse the same way;
//   R4  through os.hpp directly: a recommitted range reads zero, a range
//       committed twice is charged once, decommit returns it to the budget,
//       and a commit past the budget is refused with nothing changed;
//   R5  a released range is never lost: 600 runs of 64 KiB reserved, every
//       other one released (300 separate free ranges, more than any fixed
//       list held), then the rest, four rounds over: every reservation is
//       met, and after the first round the runs span the same addresses.
//       The negative control replays the rounds on a model of the free list
//       as it was until 2026-12-27 (256 ranges, a range that found it full
//       dropped), whose highest address climbs, and on the model with no
//       capacity, whose does not.
//   R6  idle committed memory is budget: a region left wholly idle keeps
//       up to idle_unit_limit units committed (region.cpp, give_run), and a
//       mapping the budget can hold only without them is met, with no
//       trim, through the retirement its refusal starts (region.cpp,
//       allocate_huge). Where the block leaves room for the mapping's
//       reservation (the worst-address build always does: two whole
//       regions), the refusal is the commit's; elsewhere it may be the
//       reservation's first. The negative control replays the budget on a
//       model of an allocator that retires on a refused reservation only:
//       it refuses the same mapping.

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/os.hpp"
#include "state/stx_minmallocpp/region.hpp"
#include "test_support.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

namespace {

using stxlib::usize;
using stxlib::stx_minmallocpp::allocate;
using stxlib::stx_minmallocpp::Release;
using stxlib::stx_minmallocpp::release;
using stxlib::stx_minmallocpp::trim;
namespace os = stxlib::stx_minmallocpp::os;

static_assert(STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 2, "the test build reserves its block from the host");

// Allocates blocks of `size` until the allocator refuses (at most `limit`),
// writing each one whole; returns them. Checks the budget after each.
[[nodiscard]] std::vector<void*> fill(const usize size, const usize limit, bool& within_budget, bool& refused) {
    std::vector<void*> blocks;
    blocks.reserve(limit);
    for (usize index = 0; index < limit; ++index) {
        void* const block = allocate(size, 16);
        if (block == nullptr) {
            refused = true;
            break;
        }
        std::memset(block, 0x5A, size);
        blocks.push_back(block);
        if (os::fixed_region_committed() > os::fixed_region_budget()) within_budget = false;
    }
    return blocks;
}

void drain(std::vector<void*>& blocks) {
    bool all_released = true;
    for (void* const block : blocks) all_released = all_released && release(block) == Release::released;
    CHECK(all_released);
    blocks.clear();
    trim();
}

void large_blocks_fill_and_refuse() {
    const usize budget = os::fixed_region_budget();
    const usize size = usize{1} << 20;
    bool within_budget = true;
    bool refused = false;
    std::vector<void*> first = fill(size, 2 * budget / size, within_budget, refused);
    CHECK(refused);       // R1: the block filled
    CHECK(within_budget); // R1: never past the budget
    CHECK(first.size() * size <= budget);
    CHECK(!first.empty());
    const usize first_count = first.size();
    drain(first);

    within_budget = true;
    refused = false;
    std::vector<void*> second = fill(size, 2 * budget / size, within_budget, refused);
    CHECK(refused && within_budget);
    // R2: the memory came back (the allocator may keep a little more of its
    // own state committed the second time, never more than one block's worth).
    CHECK(second.size() + 1 >= first_count);
    drain(second);
}

void small_blocks_fill_and_refuse() {
    const usize budget = os::fixed_region_budget();
    const usize size = 4096;
    bool within_budget = true;
    bool refused = false;
    std::vector<void*> blocks = fill(size, 2 * budget / size, within_budget, refused);
    CHECK(refused && within_budget); // R3
    drain(blocks);
}

void backend_directly() {
    // R4 and the commit budget, through os.hpp itself: a run of the block's
    // address space, committed, written, decommitted and committed again.
    // The run is granule-aligned and just past the budget, not a region: the
    // block spans the budget's regions plus one region of alignment slack
    // (minmallocpp_os_fixed.cpp), so with a 64 MiB budget it holds one
    // region-aligned region, which the allocator's own region took in the
    // tests above. The rest of the span (a region's worth, split around
    // that region) holds this run.
    const usize piece = usize{1} << 16;
    const usize run = os::fixed_region_budget() + 2 * piece;
    void* const reserved = os::reserve(run, 4096);
    CHECK(reserved != nullptr);
    if (reserved == nullptr) return;
    const usize before = os::fixed_region_committed();
    CHECK(os::commit(reserved, piece));
    CHECK(os::fixed_region_committed() == before + piece);
    CHECK(os::commit(reserved, piece)); // committed again: no charge
    CHECK(os::fixed_region_committed() == before + piece);
    std::memset(reserved, 0x77, piece);
    os::decommit(reserved, piece);
    CHECK(os::fixed_region_committed() == before);
    CHECK(os::commit(reserved, piece));
    const unsigned char* const bytes = static_cast<const unsigned char*>(reserved);
    bool zero = true;
    for (usize index = 0; index < piece; ++index) zero = zero && bytes[index] == 0;
    CHECK(zero); // R4
    os::decommit(reserved, piece);
    // A commit past the budget is refused and changes nothing.
    const usize past = os::fixed_region_budget() + piece;
    CHECK(past <= run);
    CHECK(!os::commit(reserved, past));
    CHECK(os::fixed_region_committed() == before);
    CHECK(os::release(reserved, run, 4096));
    CHECK(os::fixed_region_committed() == before);
}

// A model of a sorted, merged free list of address ranges with `capacity`
// entries, and a break above them (R5's negative control).
struct ModelList final {
    std::vector<std::pair<usize, usize>> ranges{};
    usize capacity{0};
    usize top{0};

    usize take(const usize bytes) {
        for (usize index = 0; index < ranges.size(); ++index) {
            const usize begin = ranges[index].first;
            const usize end = ranges[index].second;
            if (end - begin < bytes) continue;
            ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(index));
            if (end - begin > bytes) give(begin + bytes, end);
            return begin;
        }
        const usize at = top;
        top = top + bytes;
        return at;
    }

    void give(const usize begin, const usize end) {
        usize index = 0;
        while (index < ranges.size() && ranges[index].first < begin) index = index + 1;
        const bool before = index > 0 && ranges[index - 1].second == begin;
        const bool after = index < ranges.size() && ranges[index].first == end;
        if (before && after) {
            ranges[index - 1].second = ranges[index].second;
            ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(index));
        } else if (before) {
            ranges[index - 1].second = end;
        } else if (after) {
            ranges[index].first = begin;
        } else if (ranges.size() < capacity) {
            ranges.insert(ranges.begin() + static_cast<std::ptrdiff_t>(index), std::pair<usize, usize>{begin, end});
        }
    }
};

constexpr usize churn_runs = 600;
constexpr usize churn_bytes = static_cast<usize>(64) * 1024;
constexpr usize churn_rounds = 4;

// The model's highest address after each round.
[[nodiscard]] std::vector<usize> model_rounds(const usize capacity) {
    ModelList list{};
    list.capacity = capacity;
    std::vector<usize> tops{};
    std::vector<usize> held(churn_runs);
    for (usize round = 0; round < churn_rounds; ++round) {
        for (usize run = 0; run < churn_runs; ++run) held[run] = list.take(churn_bytes);
        for (usize run = 1; run < churn_runs; run += 2) list.give(held[run], held[run] + churn_bytes);
        for (usize run = 0; run < churn_runs; run += 2) list.give(held[run], held[run] + churn_bytes);
        tops.push_back(list.top);
    }
    return tops;
}

void free_list_never_loses_ranges() {
    const std::vector<usize> capped = model_rounds(256);
    const std::vector<usize> uncapped = model_rounds(churn_runs * 2);
    CHECK(capped.back() > capped.front());
    CHECK(uncapped.back() == uncapped.front());

    std::vector<void*> held(churn_runs, nullptr);
    std::vector<std::uintptr_t> highest(churn_rounds, 0);
    bool all_made = true;
    for (usize round = 0; round < churn_rounds; ++round) {
        std::uintptr_t top = 0;
        for (usize run = 0; run < churn_runs; ++run) {
            held[run] = os::reserve(churn_bytes, 4096);
            if (held[run] == nullptr) {
                all_made = false;
                continue;
            }
            const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(held[run]) + churn_bytes;
            if (end > top) top = end;
        }
        for (usize run = 1; run < churn_runs; run += 2) {
            if (held[run] != nullptr) CHECK(os::release(held[run], churn_bytes, 4096));
        }
        for (usize run = 0; run < churn_runs; run += 2) {
            if (held[run] != nullptr) CHECK(os::release(held[run], churn_bytes, 4096));
        }
        highest[round] = top;
    }
    CHECK(all_made); // R5
    CHECK(highest.back() == highest.front()); // R5
}

} // namespace

// The budget, modelled: `held` bytes committed for live use, `idle` more
// committed in a wholly idle region, and a mapping of `request` bytes whose
// reservation the host meets. Its commit is refused past the budget; an
// allocator that retires on a refused commit gives the idle region's
// commits back and commits once more. Returns whether the mapping is met.
[[nodiscard]] bool model_idle_budget(const usize budget, const usize held, const usize idle, const usize request,
                                     const bool retires_on_commit) {
    if (held + idle + request <= budget) return true;
    if (!retires_on_commit) return false;
    const bool result = held + request <= budget;
    return result;
}

void idle_commits_are_budget() {
    namespace mm = stxlib::stx_minmallocpp;
    const usize budget = os::fixed_region_budget();
    const usize mib = usize{1} << 20;
    CHECK(!model_idle_budget(64 * mib, 10 * mib, 8 * mib, 50 * mib, false)); // R6: the control
    CHECK(model_idle_budget(64 * mib, 10 * mib, 8 * mib, 50 * mib, true));

    // A region of its own: no idle region before, then pages of one block
    // (1 MiB, one unit each) made and released, which leaves
    // idle_unit_limit units committed in the idle region.
    trim();
    CHECK(mm::wholly_idle_regions() == 0);
    std::vector<void*> pages;
    pages.reserve(2 * mm::idle_unit_limit);
    for (usize index = 0; index < 2 * mm::idle_unit_limit; ++index) {
        void* const page = allocate(mib, 16);
        CHECK(page != nullptr);
        if (page == nullptr) break;
        pages.push_back(page);
    }
    for (void* const page : pages) CHECK(release(page) == Release::released);
    CHECK(mm::wholly_idle_regions() >= 1);

    // Past what the budget holds beside the idle units, within what it
    // holds without them, and a mapping on every target.
    const usize committed = os::fixed_region_committed();
    CHECK(committed + 4 * mib <= budget);
    const usize request = budget - committed + 4 * mib;
    CHECK(request > mm::singleton_limit);
    const usize retired_before = mm::structure.retired_regions;
    void* const mapping = allocate(request, 16);
    CHECK(mapping != nullptr); // R6
    CHECK(mm::structure.retired_regions > retired_before);
    CHECK(os::fixed_region_committed() <= budget);
    if (mapping != nullptr) {
        std::memset(mapping, 0x5A, request);
        CHECK(release(mapping) == Release::released);
    }
    trim();
}

int main() {
    large_blocks_fill_and_refuse();
    small_blocks_fill_and_refuse();
    backend_directly();
    free_list_never_loses_ranges();
    idle_commits_are_budget();
    return stxlib_tests::finish("stxlib stx_minmallocpp fixed region");
}
