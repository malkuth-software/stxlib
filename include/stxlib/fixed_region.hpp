#pragma once

// The fixed-region allocator backend's public calls (STXC G1). A build made
// with STXLIB_MINMALLOCPP_FIXED_REGION serves every STXlib allocation, and
// so every GUI.Forms allocation, from one block whose size is fixed at
// build time; the allocator refuses once the block is full. Where the
// block lives is the build's choice (static storage, main's frame, or one
// host reservation at start-up; src/hosted/fixed_region/
// minmallocpp_os_fixed.cpp).
//
// These calls exist only in such a build (the define is a public compile
// definition of stxlib_state there).

#include "stxlib/types.hpp"

#if defined(STXLIB_MINMALLOCPP_FIXED_REGION)

namespace stxlib {

// The bytes a block given from main's frame must hold (main placement).
struct fixed_region_span_bytes_t final {
    [[nodiscard]] usize operator()() const noexcept;
};
inline constexpr fixed_region_span_bytes_t fixed_region_span_bytes{};

// Main placement: hands the allocator its block, from main's frame, before
// the first allocation. The block must stay alive until the process ends
// and hold fixed_region_span_bytes(); it is zeroed here. False in any other
// placement, when a block was given already, or when it is too small; an
// allocation before the block is given is refused.
struct give_fixed_region_t final {
    [[nodiscard]] bool operator()(void* memory, usize bytes) const noexcept;
};
inline constexpr give_fixed_region_t give_fixed_region{};

// The block's census: its budget (STXLIB_MINMALLOCPP_FIXED_BYTES), the
// address space it spans, what is committed now, the most ever committed
// at once, and what is in use now and at most: committed less the
// allocator's idle units, the memory it keeps committed for reuse with
// nothing in it (up to 8 MiB of each 16 MiB region on wasm32), which it
// gives back before it refuses an allocation. The peak in use is the
// figure a program's block is sized from; the peak committed climbs toward
// the budget as idle units gather, whatever the program needs. In use
// still counts the empty page a thread's heap keeps per size class.
// refused_last is the size of the most recent request refused for want of
// memory (0 before any): read beside in_use where a refusal is caught, it
// says what was asked for and how full the block was.
struct FixedRegionUsage final {
    usize budget{};
    usize span{};
    usize committed{};
    usize committed_peak{};
    usize in_use{};
    usize in_use_peak{};
    usize refused_last{};
};
struct fixed_region_usage_t final {
    [[nodiscard]] FixedRegionUsage operator()() const noexcept;
};
inline constexpr fixed_region_usage_t fixed_region_usage{};
// Where the block's memory is, by owner inside the allocator, read in one
// walk of its regions (a diagnostic's: proportional to the regions' slices,
// taken under the allocator's structure lock; called by a dump, never per
// frame). Index i < classes - 1 is size class i, whose blocks are
// class_block_bytes[i] each; the last index is the pages of one block
// (singletons), whose block_bytes is 0. Per class: the pages' bytes (what
// the class holds in its regions, committed for each unit it touches),
// the live blocks' bytes as their owners have merged them (a page's live
// count; a release not yet merged still counts), and the pages. Then the
// mappings of their own (each one's committed bytes, the first
// mappings_listed of them, and their count and sum), the regions, the
// bytes of the regions' committed tables (header, slice heads, run tables
// and page metadata, and the free and remote words of each committed
// unit), the idle units' bytes (committed, nothing in them), and the free
// runs' bytes and the longest one (what a page or a page of one block can
// still take without a new region).
struct FixedRegionCensus final {
    static constexpr usize classes = 57;
    static constexpr usize mappings_listed = 32;
    usize class_block_bytes[classes]{};
    usize class_page_bytes[classes]{};
    usize class_live_bytes[classes]{};
    usize class_pages[classes]{};
    usize mapping_bytes[mappings_listed]{};
    usize mappings{};
    usize mapping_total{};
    usize regions{};
    usize region_table_bytes{};
    usize idle_bytes{};
    usize free_run_bytes{};
    usize longest_free_run{};
};
struct fixed_region_census_t final {
    void operator()(FixedRegionCensus& census) const noexcept;
};
inline constexpr fixed_region_census_t fixed_region_census{};

} // namespace stxlib

#endif
