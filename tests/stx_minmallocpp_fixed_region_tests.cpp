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
//   R5  the growable area (STXLIB_MINMALLOCPP_FIXED_GROWABLE_BYTES, 16 MiB
//       here) is its own: reserve_growable takes all of it and then
//       refuses while the heap's reserve still succeeds outside it, a
//       released run is taken again, and its commits count against the one
//       budget (control: before the area is taken, a growable run of a
//       granule is given).

#include "state/stx_minmallocpp/allocator.hpp"
#include "state/stx_minmallocpp/os.hpp"
#include "test_support.hpp"

#include <cstring>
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

void growable_area_is_its_own() {
    // R5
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
}

} // namespace

int main() {
    large_blocks_fill_and_refuse();
    small_blocks_fill_and_refuse();
    backend_directly();
    growable_area_is_its_own();
    return stxlib_tests::finish("stxlib stx_minmallocpp fixed region");
}
