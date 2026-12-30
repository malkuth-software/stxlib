// The fixed-region backend (STXC G1; src/hosted/fixed_region/
// minmallocpp_os_fixed.cpp): stx_minmallocpp over one block, its memory
// bounded by the build's STXLIB_MINMALLOCPP_FIXED_BYTES.
//
// Built from the allocator's sources with the backend and a 64 MiB budget:
// natively placement 2 (one host reservation at start-up, 1 GiB regions),
// on the web placement 0 (static storage in the image, wasm32's 16 MiB
// regions, the placement the web's pages run on), each with its own
// geometry (layout.hpp; the unit below is unit_bytes). Built twice: with the
// block where the host's reservation or the linker puts it
// (stxlib_stx_minmallocpp_fixed_region), and with it one granule below a
// region boundary, the address at which a heap table reserved first once
// pushed every region out of the block
// (stxlib_stx_minmallocpp_fixed_worst_address;
// STXLIB_MINMALLOCPP_FIXED_TEST_WORST_ADDRESS). The two cases through
// os.hpp directly (R4, R5) run first, on the empty block: with wasm32's
// geometry the allocator's regions take the whole region zone (4 of the
// span's 5 regions) and never give it back, so after the other cases only
// the slack, under a region, would be free, too little for R4's run past
// the budget or R5's 600 runs (37.5 MiB). Properties checked:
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
//   R7  the census's in-use figure (fixed_region_usage) is committed less
//       the idle units, so released memory held for reuse is not counted
//       as the program's, and its peak stays within the peak committed;
//   R8  a refusal records the refused request's size (FixedRegionUsage
//       refused_last): the large fill's block size after R1's refusal and
//       the small fill's after R3's (4096 is a class's own block size), so
//       the two refusals of different paths (allocate_general, a class
//       refill) each report their own, not a stale one;
//   R9  a wholly empty region gives its address space back before a
//       refusal: with every region of the zone made (one singleton each)
//       and then emptied, a request larger than the singleton limit (a
//       huge mapping, which needs one free run of the block's address
//       space) and larger than any gap outside the regions is served,
//       because the refusal releases the empty regions (heap.hpp,
//       reclaim_after_refusal, whose trim retires them: region.hpp, "Retiring a region"). The
//       control, checked first: the same request with the release off is
//       refused. It needs a zone of two regions or more (wasm32's 16 MiB
//       regions; a 64-bit build's one 1 GiB region has gaps larger than the
//       budget, so there it says so and is skipped);
//   R10 the census (stxlib::fixed_region_census) shows a block's bytes
//       by class, and on wasm32 a block above class_served_limit is a page
//       of one block of its own slices, never a large class's 4 MiB page;
//       the control, the wide build, finds them in their classes' pages;
//   R6  memory the allocator holds unused is given back before it refuses:
//       with the block full and 8 units released (idle, still committed:
//       region.hpp, "Commit units"), a block larger than any released run
//       and larger than the budget left (the control, checked first: the
//       host must refuse the fresh commit it needs) is still served,
//       because the refusal trims and retries (heap.hpp,
//       reclaim_after_refusal); the committed bytes stay within the budget.
//       With wasm32's geometry the fill makes every region of the zone and
//       no region keeps a run that long, so the block, a page of one block
//       there, is served as a mapping of its own beside the zone
//       (allocator.cpp, allocate_general).
//   R11 idle committed memory is budget: a region left wholly idle keeps
//       up to idle_unit_limit units committed (region.cpp, give_run), and a
//       mapping the budget can hold only without them is met, with no
//       trim of its own, through the retirement its refusal starts (heap.hpp,
//       reclaim_after_refusal, from allocate_general). Where the block leaves room for the mapping's
//       reservation (the worst-address build always does: two whole
//       regions), the refusal is the commit's; elsewhere it may be the
//       reservation's first. The negative control replays the budget on a
//       model of an allocator that retires on a refused reservation only:
//       it refuses the same mapping.
//   R12 the growable area (STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES, 16 MiB
//       here) is its own: reserve_growable takes all of it and then
//       refuses while the heap's reserve still succeeds outside it, a
//       released run is taken again, and its commits count against the one
//       budget (control: before the area is taken, a growable run of a
//       granule is given). And R5 holds there too: the area is kept in the
//       same free bitmap as the heap, and 600 runs of 16 KiB, every other
//       one released, then the rest, four rounds over, are all met and
//       span the same addresses each round.

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/layout.hpp"
#include "state/stx_minmallocpp/page.hpp"
#include "state/stx_minmallocpp/region.hpp"
#include "state/stx_minmallocpp/os.hpp"
#include "stxlib/fixed_region.hpp"
#include "test_support.hpp"

#include <cstddef>
#include <cstdio>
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

static_assert(STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 0 || STXLIB_MINMALLOCPP_FIXED_PLACEMENT == 2,
              "the test build places its block itself: static storage or one host reservation");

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
    CHECK(stxlib::fixed_region_usage().refused_last == size); // R8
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
    CHECK(stxlib::fixed_region_usage().refused_last == size); // R8: the class refill's, not R1's
    drain(blocks);
}

// The build's own commit unit (1 MiB on 64-bit and on wasm32 alike today).
constexpr usize unit = stxlib::stx_minmallocpp::unit_bytes;

// The unit a block lies in (a unit is 1 MiB of a region; regions start on
// a unit).
[[nodiscard]] usize unit_of(const void* const block) {
    const usize result = static_cast<usize>(reinterpret_cast<std::uintptr_t>(block) / unit);
    return result;
}

[[nodiscard]] bool among(const std::vector<usize>& units, const usize at) {
    for (const usize each : units) {
        if (each == at) return true;
    }
    return false;
}

void idle_memory_serves_before_a_refusal() {
    const usize budget = os::fixed_region_budget();
    const usize size = 4096;
    bool within_budget = true;
    bool refused = false;
    std::vector<void*> blocks = fill(size, 2 * budget / size, within_budget, refused);
    CHECK(refused && within_budget);
    // Eight whole units in the middle of the fill, every other one,
    // are released: each goes idle and stays committed, and the runs they
    // free are 1 MiB, separated by units still in use.
    usize first_unit = ~usize{0};
    usize last_unit = 0;
    for (void* const block : blocks) {
        const usize at = unit_of(block);
        if (at < first_unit) first_unit = at;
        if (at > last_unit) last_unit = at;
    }
    CHECK(last_unit > first_unit + 20);
    if (last_unit <= first_unit + 20) {
        drain(blocks);
        return;
    }
    // Every unit of a region is data: its tables are in its book, outside
    // it (layout.hpp, "Books"), so any unit can be chosen.
    std::vector<usize> chosen;
    for (usize at = first_unit + 2; chosen.size() < 8 && at + 2 <= last_unit; at += 2) chosen.push_back(at);
    CHECK(chosen.size() == 8);
    std::vector<void*> kept;
    bool released = true;
    for (void* const block : blocks) {
        if (among(chosen, unit_of(block))) {
            released = released && release(block) == Release::released;
        } else {
            kept.push_back(block);
        }
    }
    CHECK(released);
    // R7: the released units are committed and idle, and the census tells
    // the two apart: in use is committed less exactly the idle units, the
    // peak in use never passes the peak committed. The control: committed
    // alone still counts the eight units, so it cannot size a block.
    const stxlib::FixedRegionUsage held = stxlib::fixed_region_usage();
    const usize idle = stxlib::stx_minmallocpp::idle_unit_bytes();
    CHECK(idle >= 8 * unit);
    CHECK(held.in_use + idle == held.committed);
    CHECK(held.committed - held.in_use >= 8 * unit);
    CHECK(held.in_use <= held.in_use_peak && held.in_use_peak <= held.committed_peak);
    // The control: a block 2 MiB past the budget left needs more fresh
    // commit than the host allows, and no released run (1 MiB) holds it.
    const usize committed = os::fixed_region_committed();
    CHECK(committed <= budget);
    const usize left = budget - committed;
    const usize asked = (left + 2 * unit + 0xFFFF) & ~usize{0xFFFF};
    CHECK(asked > left && asked > unit);
    void* const large = allocate(asked, 16);
    CHECK(large != nullptr); // R6: served once the idle units went back
    CHECK(os::fixed_region_committed() <= budget);
    if (large != nullptr) {
        std::memset(large, 0x3C, asked);
        CHECK(release(large) == Release::released);
    }
    drain(kept);
}

void empty_regions_make_room() {
    namespace mm = stxlib::stx_minmallocpp;
    const usize budget = os::fixed_region_budget();
    const usize zone = budget / mm::region_bytes;
    if (zone < 2) {
        std::printf("skipped: R9: the zone holds %zu region(s) of %zu bytes; the gaps beside it exceed the %zu-byte budget\n",
                    zone, mm::region_bytes, budget);
        return;
    }
    // Every region of the zone made: a singleton of the largest size each,
    // which leaves too little of its region for another.
    std::vector<void*> singletons;
    for (usize index = 0; index < zone; ++index) {
        void* const block = allocate(mm::singleton_limit, 16);
        CHECK(block != nullptr);
        if (block != nullptr) singletons.push_back(block);
    }
    // Retirement off before the drain: a region left wholly idle is retired
    // when its last block goes (region.hpp, "Retiring a region"), and the
    // control needs the empty regions to hold their address space.
    mm::set_empty_region_release(false);
    drain(singletons);
    // Past the singleton limit (a huge mapping) and past the slack's one
    // region of gaps, within the budget.
    const usize asked = mm::region_bytes + mm::region_bytes / 2;
    CHECK(asked > mm::singleton_limit && asked + mm::region_bytes <= budget);
    void* const control = allocate(asked, 16);
    CHECK(control == nullptr); // the control: the empty regions hold the address space
    if (control != nullptr) CHECK(release(control) == Release::released);
    mm::set_empty_region_release(true);
    void* const served = allocate(asked, 16);
    CHECK(served != nullptr); // R9
    CHECK(os::fixed_region_committed() <= budget);
    if (served != nullptr) {
        std::memset(served, 0x2E, asked);
        CHECK(release(served) == Release::released);
    }
    trim();
}

void backend_directly() {
    // R4 and the commit budget, through os.hpp itself: a run of the block's
    // address space, committed, written, decommitted and committed again.
    // The run is granule-aligned and just past the budget. It runs first,
    // before the allocator has reserved anything (main), so the whole span
    // (the budget's regions plus one region of alignment slack,
    // minmallocpp_os_fixed.cpp) is free for it on every geometry.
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

void growable_area_is_its_own() {
    // R12
    const usize area = os::fixed_region_growable_area();
    CHECK(area == usize{16} << 20);
    if (area == 0) return;
    // Control: a granule of the area is given while it is free.
    void* const probe = os::reserve_growable(4096);
    CHECK(probe != nullptr);
    if (probe != nullptr) CHECK(os::release(probe, 4096, 4096));
    void* const whole = os::reserve_growable(area);
    CHECK(whole != nullptr);
    if (whole == nullptr) return;
    CHECK(whole == probe); // the released run was taken again
    CHECK(os::reserve_growable(4096) == nullptr); // the area is full
    // The heap's reserve still succeeds, and never inside the area.
    void* const heap_run = os::reserve(4096, 4096);
    CHECK(heap_run != nullptr);
    const stxlib::uptr begin = reinterpret_cast<stxlib::uptr>(whole);
    const stxlib::uptr at = reinterpret_cast<stxlib::uptr>(heap_run);
    CHECK(at + 4096 <= begin || at >= begin + area);
    if (heap_run != nullptr) CHECK(os::release(heap_run, 4096, 4096));
    // The area's commits count against the one budget.
    const usize before = os::fixed_region_committed();
    CHECK(os::commit(whole, usize{1} << 20));
    CHECK(os::fixed_region_committed() == before + (usize{1} << 20));
    CHECK(os::release(whole, area, 4096));
    CHECK(os::fixed_region_committed() == before);
    void* const again = os::reserve_growable(4096); // free again
    CHECK(again != nullptr);
    if (again != nullptr) CHECK(os::release(again, 4096, 4096));
    // R5 in the area: the same churn as free_list_never_loses_ranges, in
    // runs of one host page (reserve_growable aligns each run to it) or
    // 16 KiB, whichever is larger: 600 runs, more separate free ranges than
    // the old 256-entry list held, or as many as the area holds (wasm32's
    // 64 KiB pages: 256).
    const usize area_run_bytes = os::page_bytes() > usize{16} * 1024 ? os::page_bytes() : usize{16} * 1024;
    const usize area_runs = area / area_run_bytes < 600 ? area / area_run_bytes : 600;
    std::vector<void*> runs(area_runs, nullptr);
    std::vector<std::uintptr_t> tops(churn_rounds, 0);
    bool every_run = true;
    for (usize round = 0; round < churn_rounds; ++round) {
        std::uintptr_t top = 0;
        for (usize run = 0; run < area_runs; ++run) {
            runs[run] = os::reserve_growable(area_run_bytes);
            if (runs[run] == nullptr) {
                every_run = false;
                continue;
            }
            const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(runs[run]) + area_run_bytes;
            if (end > top) top = end;
        }
        for (usize run = 1; run < area_runs; run += 2) {
            if (runs[run] != nullptr) CHECK(os::release(runs[run], area_run_bytes, 4096));
        }
        for (usize run = 0; run < area_runs; run += 2) {
            if (runs[run] != nullptr) CHECK(os::release(runs[run], area_run_bytes, 4096));
        }
        tops[round] = top;
    }
    CHECK(every_run); // R5, the area
    CHECK(tops.back() == tops.front()); // R5, the area
}

} // namespace

// R10: what a block holds is what the census shows, by class, and on
// wasm32 no block above class_served_limit takes a class's page: one block
// of each large class's size (80 KiB to 512 KiB) is a page of one block
// there, its bytes its slices, never a 4 MiB page. The control is the wide
// build, where the same blocks come from their classes' pages and the
// census shows them there: the census sees class pages, so wasm32's zero
// is the routing's, not a blind walk.
void blocks_take_what_they_need() {
    namespace mm = stxlib::stx_minmallocpp;
    stxlib::FixedRegionCensus before{};
    stxlib::fixed_region_census(before);
    std::vector<void*> blocks;
    usize rounded_total = 0;
    usize large_classes = 0;
    for (usize index = 0; index < mm::class_count; ++index) {
        const usize bytes = mm::class_table.shapes[index].block_bytes;
        if (bytes <= mm::medium_block_limit) continue;
        large_classes = large_classes + 1;
        void* const block = allocate(bytes, 16);
        CHECK(block != nullptr);
        if (block == nullptr) continue;
        blocks.push_back(block);
        rounded_total = rounded_total + mm::round_up(bytes, mm::slice_bytes);
    }
    CHECK(large_classes == 12);
    stxlib::FixedRegionCensus after{};
    stxlib::fixed_region_census(after);
    // The pages the large classes hold now (each block of a distinct class).
    usize class_pages = 0;
    for (usize index = 0; index < mm::class_count; ++index) {
        if (mm::class_table.shapes[index].block_bytes <= mm::medium_block_limit) continue;
        class_pages = class_pages + after.class_pages[index];
    }
    const usize singleton_row = stxlib::FixedRegionCensus::classes - 1;
    const usize singleton_bytes = after.class_page_bytes[singleton_row] - before.class_page_bytes[singleton_row];
    if constexpr (mm::wide_addresses) {
        CHECK(class_pages >= blocks.size()); // the control: each block in its class's page
    } else {
        CHECK(class_pages == 0);
        CHECK(singleton_bytes == rounded_total);
    }
    CHECK(after.regions >= 1 && after.region_table_bytes > 0);
    drain(blocks);
}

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
    CHECK(!model_idle_budget(64 * mib, 10 * mib, 8 * mib, 50 * mib, false)); // R11: the control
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
    CHECK(mapping != nullptr); // R11
    CHECK(mm::structure.retired_regions > retired_before);
    CHECK(os::fixed_region_committed() <= budget);
    if (mapping != nullptr) {
        std::memset(mapping, 0x5A, request);
        CHECK(release(mapping) == Release::released);
    }
    trim();
}

int main() {
    // The backend's own cases first, on the empty block (the file comment).
    backend_directly();
    free_list_never_loses_ranges();
    growable_area_is_its_own();
    large_blocks_fill_and_refuse();
    small_blocks_fill_and_refuse();
    idle_memory_serves_before_a_refusal();
    empty_regions_make_room();
    blocks_take_what_they_need();
    idle_commits_are_budget();
    return stxlib_tests::finish("stxlib stx_minmallocpp fixed region");
}
