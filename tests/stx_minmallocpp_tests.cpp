// Exhaustive checks of stx_minmallocpp's arithmetic (src/state/
// stx_minmallocpp/layout.hpp, page.hpp, region.hpp). Each loop covers its
// whole domain, so a pass is a proof by enumeration of the property named
// (proofs/REPORT.md, stx_minmallocpp):
//
//   classes     for every size from 1 to 524,288, its class holds it and no
//               smaller class does;
//   alignment   for every alignment from 16 to 65,536 and every size whose
//               rounding stays within the classes, the class of the rounded
//               size has a block size that is a multiple of the alignment;
//   index       for every class and every byte offset of its page, the
//               multiply-and-shift block index equals the division, and
//               the product's low bits say exactly whether the offset is a
//               block's first byte; the same for a page of one block over
//               every offset up to 32 MiB;
//   run lists   for every run length from 1 to 16,383, the list that holds
//               it starts at or below it and the next list starts above it,
//               and list floors increase.
//
// Header-only: nothing of the allocator is linked.

#include "state/stx_minmallocpp/region.hpp"

#include "test_support.hpp"

namespace {

using stxlib::u64;
using stxlib::usize;
using namespace stxlib::stx_minmallocpp;

void classes_hold_every_size() {
    bool holds = true;
    bool smallest = true;
    for (usize bytes = 1; bytes <= largest_class_bytes; ++bytes) {
        const usize index = class_of(bytes);
        if (index >= class_count || class_bytes(index) < bytes) holds = false;
        if (index > 0 && class_bytes(index - 1) >= bytes) smallest = false;
    }
    CHECK(holds);
    CHECK(smallest);
}

void rounded_sizes_are_aligned() {
    bool aligned = true;
    usize cases = 0;
    for (usize alignment = block_alignment; alignment <= class_alignment_limit; alignment *= 2) {
        for (usize bytes = 1; bytes <= largest_class_bytes; ++bytes) {
            const usize rounded = round_up(bytes, alignment);
            if (rounded > largest_class_bytes) break;
            if (class_bytes(class_of(rounded)) % alignment != 0) aligned = false;
            cases = cases + 1;
        }
    }
    CHECK(aligned);
    CHECK(cases > 6000000);
}

void block_index_is_the_division() {
    bool exact = true;
    bool starts = true;
    for (usize index = 0; index < class_count; ++index) {
        const ClassShape& shape = class_table.shapes[index];
        const u64 page_bytes = static_cast<u64>(shape.page_slices) * slice_bytes;
        for (u64 offset = 0; offset < page_bytes; ++offset) {
            const u64 scaled = offset * shape.divide_magic;
            if (block_index(offset, shape.divide_magic) != offset / shape.block_bytes) exact = false;
            if (block_starts_at(scaled, shape.divide_magic) != (offset % shape.block_bytes == 0)) starts = false;
        }
    }
    CHECK(exact);
    CHECK(starts);
    // A page of one block (magic 1): every offset is in block 0, and only
    // offset 0 is a block's first byte.
    bool alone = true;
    for (u64 offset = 0; offset < static_cast<u64>(huge_threshold); ++offset) {
        if (block_index(offset, 1) != 0 || block_starts_at(offset, 1) != (offset == 0)) alone = false;
    }
    CHECK(alone);
}

// The list after `list`, in the order the index is searched.
[[nodiscard]] RunList next_list(const RunList list) {
    RunList result = list;
    const usize seconds = list.first < 2 ? (static_cast<usize>(1) << list.first) : run_second_levels;
    result.second = result.second + 1;
    if (result.second == seconds) {
        result.first = result.first + 1;
        result.second = 0;
    }
    return result;
}

void run_lists_partition_the_lengths() {
    bool floor_at_or_below = true;
    bool next_above = true;
    bool first_in_range = true;
    for (usize length = 1; length < region_slices; ++length) {
        const RunList list = run_list_of(length);
        if (list.first >= run_first_levels || list.second >= run_second_levels) first_in_range = false;
        if (run_list_floor(list) > length) floor_at_or_below = false;
        const RunList after = next_list(list);
        if (after.first < run_first_levels && run_list_floor(after) <= length) next_above = false;
    }
    CHECK(first_in_range);
    CHECK(floor_at_or_below);
    CHECK(next_above);
    // The lengths the allocator asks for most are a list's smallest.
    CHECK(run_list_floor(run_list_of(small_page_slices)) == small_page_slices);
    CHECK(run_list_floor(run_list_of(medium_page_slices)) == medium_page_slices);
    CHECK(run_list_floor(run_list_of(large_page_slices)) == large_page_slices);
}

void layout_adds_up() {
    if constexpr (wide_addresses) {
        CHECK(region_bytes == static_cast<usize>(1) << 30);
        CHECK(book_bytes == 277 * slice_bytes && book_eager_bytes == 21 * slice_bytes);
        CHECK(book_alignment == unit_bytes && book_stride == 18 * unit_bytes);
        CHECK(huge_threshold / slice_bytes == 512);
        CHECK(directory_cells == static_cast<usize>(1) << 18);
    } else {
        // wasm32 (layout.hpp, 32-bit addresses).
        CHECK(region_bytes == static_cast<usize>(1) << 24);
        CHECK(book_bytes == 5 * slice_bytes && book_eager_bytes == slice_bytes);
        CHECK(book_alignment == slice_bytes && book_stride == book_bytes);
        CHECK(huge_threshold / slice_bytes == 64);
        CHECK(singleton_limit / slice_bytes == 224);
        CHECK(directory_cells == 128);
    }
    // At both widths: every slice is data, the run names hold a slice
    // index, a slice head holds a cell and a slice index, the highest
    // address considered is a defined shift, a page of one block at the
    // largest size and alignment fits a new region (region.hpp), and a
    // whole region's run is a list's smallest length (its retirement test).
    CHECK((static_cast<usize>(1) << run_slice_bits) == region_slices);
    CHECK(head_of_code(head_code(region_bytes * 3, region_slices - 1)) == region_slices - 1);
    CHECK(head_code_names(head_code(region_bytes * 3, 0), 3) && !head_code_names(0, 3));
    CHECK(address_bits < sizeof(stxlib::uptr) * 8);
    CHECK(fitting_floor(2 * (huge_threshold >> slice_shift) - 1) <= run_list_floor(run_list_of(region_slices)));
    CHECK(run_list_floor(run_list_of(region_slices)) == region_slices);
    CHECK(class_table.shapes[0].capacity == page_blocks_limit);
    CHECK(class_table.shapes[class_count - 1].capacity == 8);
}

} // namespace

int main() {
    classes_hold_every_size();
    rounded_sizes_are_aligned();
    block_index_is_the_division();
    run_lists_partition_the_lengths();
    layout_adds_up();
    const int status = stxlib_tests::finish("stxlib stx_minmallocpp arithmetic");
    return status;
}
