// stx_minmallocpp: regions, the free-run index and huge mappings
// (region.hpp states the structure and the bounds).
//
// Every function here that touches Structure runs with Structure::lock
// held by its caller, except allocate_huge and release_huge, which take it
// themselves. None calls anything but the host layer (os.hpp), which cannot
// unwind or be cancelled, so each leaves the tables whole.

#include "state/stx_minmallocpp/region.hpp"

namespace stxlib::stx_minmallocpp {

constinit uptr directory[directory_cells]{};
constinit Structure structure{};

namespace {

// Every region's idle units together (os.hpp, idle_unit_bytes): changed
// with each RegionHeader::idle_units, under the structure lock; read
// without it.
constinit std::atomic<usize> idle_unit_total{0};

// The size of the most recent request refused for want of memory (os.hpp,
// refused_request_bytes): written on a refusal only, read without a lock.
constinit std::atomic<usize> refused_last{0};

// Whether retire_idle_regions retires regions (region.hpp,
// set_empty_region_release): on, but for the test's control.
constinit std::atomic<bool> empty_region_release{true};

void add_idle_units(RegionHeader& header, const u32 count) noexcept {
    header.idle_units = header.idle_units + count;
    static_cast<void>(idle_unit_total.fetch_add(count, std::memory_order_relaxed));
}

void take_idle_units(RegionHeader& header, const u32 count) noexcept {
    header.idle_units = header.idle_units - count;
    static_cast<void>(idle_unit_total.fetch_sub(count, std::memory_order_relaxed));
}

// ---- the run tables of one region --------------------------------------------------

// Plain integers in the region's book, created where the host maps them
// (page.hpp, "The host hands these tables over"); add_region marks where
// their lifetimes begin. Each starts aligned to its type in a book aligned
// to book_alignment.
static_assert(book_alignment % alignof(u32) == 0 && book_lengths_offset % alignof(u16) == 0 &&
                  book_nexts_offset % alignof(u32) == 0 && book_previouses_offset % alignof(u32) == 0,
              "each run table starts aligned to its type");

[[nodiscard]] u16* run_lengths(const uptr book) noexcept {
    u16* const result = reinterpret_cast<u16*>(book + book_lengths_offset);
    return result;
}

[[nodiscard]] u32* run_nexts(const uptr book) noexcept {
    u32* const result = reinterpret_cast<u32*>(book + book_nexts_offset);
    return result;
}

[[nodiscard]] u32* run_previouses(const uptr book) noexcept {
    u32* const result = reinterpret_cast<u32*>(book + book_previouses_offset);
    return result;
}

// The book of the region, and the first slice, a run's name stands for.
[[nodiscard]] uptr book_of_run(const u32 name) noexcept {
    const uptr result = structure.region_books[(name >> run_slice_bits) - 1];
    return result;
}

[[nodiscard]] usize slice_of_run(const u32 name) noexcept {
    const usize result = static_cast<usize>(name) & (region_slices - 1);
    return result;
}

// Sets the run that follows, or precedes, the free run `name` in its list.
void set_run_next(const u32 name, const u32 following) noexcept {
    u32* const nexts = run_nexts(book_of_run(name));
    nexts[slice_of_run(name)] = following;
}

void set_run_previous(const u32 name, const u32 preceding) noexcept {
    u32* const previouses = run_previouses(book_of_run(name));
    previouses[slice_of_run(name)] = preceding;
}

// ---- the index -------------------------------------------------------------------

// Files the free run [slice, slice + length) of the region with book
// `book`: writes its two boundary tags and puts it first in its list.
void insert_run(const uptr book, const usize slice, const usize length) noexcept {
    STX_MINMALLOCPP_CHECK(length >= 1 && slice + length <= region_slices);
    u16* const lengths = run_lengths(book);
    lengths[slice] = static_cast<u16>(length);
    lengths[slice + length - 1] = static_cast<u16>(length);
    const RunList list = run_list_of(length);
    const u32 name = run_name(header_of(book).index, slice);
    const u32 following = structure.run_heads[list.first][list.second];
    set_run_next(name, following);
    set_run_previous(name, no_run);
    if (following != no_run) set_run_previous(following, name);
    structure.run_heads[list.first][list.second] = name;
    structure.run_second_level[list.first] =
        static_cast<u8>(structure.run_second_level[list.first] | (static_cast<u32>(1) << list.second));
    structure.run_first_level = structure.run_first_level | (static_cast<u32>(1) << list.first);
}

// Takes the free run [slice, slice + length) out of its list. Its tags are
// left for the caller to overwrite.
void remove_run(const uptr book, const usize slice, const usize length) noexcept {
    STX_MINMALLOCPP_CHECK(run_lengths(book)[slice] == length && run_lengths(book)[slice + length - 1] == length);
    const RunList list = run_list_of(length);
    const u32 before = run_previouses(book)[slice];
    const u32 after = run_nexts(book)[slice];
    if (before != no_run) {
        set_run_next(before, after);
    } else {
        structure.run_heads[list.first][list.second] = after;
    }
    if (after != no_run) set_run_previous(after, before);
    if (structure.run_heads[list.first][list.second] != no_run) return;
    structure.run_second_level[list.first] =
        static_cast<u8>(structure.run_second_level[list.first] & ~(static_cast<u32>(1) << list.second));
    if (structure.run_second_level[list.first] != 0) return;
    structure.run_first_level = structure.run_first_level & ~(static_cast<u32>(1) << list.first);
}

// The first non-empty list all of whose runs have at least `need` slices;
// first == run_first_levels when there is none. Requires
// 1 <= need < region_slices. No list is walked: two bitmap tests.
[[nodiscard]] RunList fitting_list(const usize need) noexcept {
    STX_MINMALLOCPP_CHECK(need >= 1 && need < region_slices);
    const RunList none{.first = run_first_levels, .second = 0};
    RunList list = run_list_of(need);
    if (run_list_floor(list) < need) {
        list.second = list.second + 1;
        if (list.second == run_second_levels) {
            list.first = list.first + 1;
            list.second = 0;
        }
    }
    if (list.first >= run_first_levels) return none;
    const u32 at_or_above = static_cast<u32>(0xf) << list.second;
    const u32 seconds = static_cast<u32>(structure.run_second_level[list.first]) & at_or_above;
    if (seconds != 0) {
        list.second = static_cast<usize>(std::countr_zero(seconds));
        return list;
    }
    const u32 through = (static_cast<u32>(2) << list.first) - 1;
    const u32 firsts = structure.run_first_level & ~through;
    if (firsts == 0) return none;
    list.first = static_cast<usize>(std::countr_zero(firsts));
    list.second = static_cast<usize>(std::countr_zero(static_cast<u32>(structure.run_second_level[list.first])));
    return list;
}

// Files the run [slice, slice + count), joined with the free runs that end
// just before it and start just after it (the boundary tags say so).
void coalesce_and_insert(const uptr book, const usize slice, const usize count) noexcept {
    u16* const lengths = run_lengths(book);
    usize first = slice;
    usize length = count;
    if (first > 0 && lengths[first - 1] != 0) {
        const usize before = lengths[first - 1];
        remove_run(book, first - before, before);
        first = first - before;
        length = length + before;
    }
    const usize end = slice + count;
    if (end < region_slices && lengths[end] != 0) {
        const usize after = lengths[end];
        remove_run(book, end, after);
        length = length + after;
    }
    insert_run(book, first, length);
}

// ---- commit units ----------------------------------------------------------------

// `address` rounded down, and up, to the host's page size.
[[nodiscard]] uptr floor_to_page(const uptr address) noexcept {
    const uptr result = address & ~static_cast<uptr>(structure.os_page - 1);
    return result;
}

[[nodiscard]] uptr ceiling_to_page(const uptr address) noexcept {
    const uptr mask = static_cast<uptr>(structure.os_page - 1);
    const uptr result = (address + mask) & ~mask;
    return result;
}

// Commits the data of `count` consecutive units from `unit` of the region
// at `base`, and the free and remote words of their slices in its book:
// three host calls. The word ranges are rounded outward to host pages;
// they stay inside their tables, which start and end on slices. A range
// that is already committed is committed again, which changes nothing.
[[nodiscard]] bool commit_units(const uptr book, const uptr base, const usize unit, const usize count) noexcept {
    const usize words_bytes = unit_slices * page_words * sizeof(u64);
    const uptr free_first = book + book_free_offset + unit * words_bytes;
    const uptr remote_first = book + book_remote_offset + unit * words_bytes;
    const uptr free_start = floor_to_page(free_first);
    const uptr remote_start = floor_to_page(remote_first);
    const usize free_length = static_cast<usize>(ceiling_to_page(free_first + count * words_bytes) - free_start);
    const usize remote_length = static_cast<usize>(ceiling_to_page(remote_first + count * words_bytes) - remote_start);
    if (!os::commit(reinterpret_cast<void*>(free_start), free_length)) return false;
    if (!os::commit(reinterpret_cast<void*>(remote_start), remote_length)) return false;
    // The units have no committed data, so no page uses their words: new
    // ones, or ones a freed page left zero. The host-page rounding beyond
    // them (a neighbour's words) is left alone.
    begin_table_lifetimes<TableWord<u64>>(free_first, count * unit_slices * page_words);
    begin_table_lifetimes<TableWord<u64>>(remote_first, count * unit_slices * page_words);
    const bool data = os::commit(reinterpret_cast<void*>(base + unit * unit_bytes), count * unit_bytes);
    return data;
}

// Whether the unit's data is committed.
[[nodiscard]] bool unit_committed(const RegionHeader& header, const usize unit) noexcept {
    const u64 word = header.unit_committed[unit / word_bits];
    const bool result = ((word >> (unit % word_bits)) & 1) != 0;
    return result;
}

void set_unit_committed(RegionHeader& header, const usize unit, const bool committed) noexcept {
    const u64 bit = static_cast<u64>(1) << (unit % word_bits);
    const u64 word = header.unit_committed[unit / word_bits];
    header.unit_committed[unit / word_bits] = committed ? (word | bit) : (word & ~bit);
}

// The slices of [first, end) that lie in `unit`.
[[nodiscard]] usize slices_in_unit(const usize first, const usize end, const usize unit) noexcept {
    const usize unit_first = unit * unit_slices;
    const usize unit_end = unit_first + unit_slices;
    const usize from = first > unit_first ? first : unit_first;
    const usize to = end < unit_end ? end : unit_end;
    const usize result = to - from;
    return result;
}

// Commits what [first, first + count) needs and counts its slices as used.
// Each contiguous range of uncommitted units is committed in one step. On a
// refused commit nothing is counted; ranges committed before the refusal
// stay committed and idle.
[[nodiscard]] bool commit_run(const uptr book, const usize first, const usize count) noexcept {
    RegionHeader& header = header_of(book);
    const uptr base = header.base;
    const usize end = first + count;
    const usize first_unit = first / unit_slices;
    const usize last_unit = (end - 1) / unit_slices;
    usize unit = first_unit;
    while (unit <= last_unit) {
        if (unit_committed(header, unit)) {
            unit = unit + 1;
            continue;
        }
        usize range_end = unit + 1;
        while (range_end <= last_unit && !unit_committed(header, range_end)) range_end = range_end + 1;
        if (!commit_units(book, base, unit, range_end - unit)) return false;
        for (usize committed = unit; committed < range_end; ++committed) {
            set_unit_committed(header, committed, true);
            add_idle_units(header, 1);
        }
        unit = range_end;
    }
    for (usize used_unit = first_unit; used_unit <= last_unit; ++used_unit) {
        if (header.unit_used[used_unit] == 0) take_idle_units(header, 1);
        const usize used = static_cast<usize>(header.unit_used[used_unit]) + slices_in_unit(first, end, used_unit);
        STX_MINMALLOCPP_CHECK(used <= unit_slices);
        header.unit_used[used_unit] = static_cast<u8>(used);
    }
#if defined(STXLIB_MINMALLOCPP_FIXED_REGION)
    // Idle units taken back into use need no commit: the block's peak in
    // use is brought up to date here.
    os::fixed_region_note_use();
#endif
    return true;
}

// ---- regions ----------------------------------------------------------------------

// The book of region slot `slot`: the one it already has, else a new one,
// from the arena while it has one left, else reserved on its own (layout.hpp,
// "The book arena"). 0 when the host refuses. A book is the slot's for the
// program's life.
[[nodiscard]] uptr book_of_slot(const usize slot) noexcept {
    const uptr kept = structure.region_books[slot];
    if (kept != 0) return kept;
    uptr book = 0;
    if (structure.book_arena_used < structure.book_arena_books) {
        book = structure.book_arena + structure.book_arena_used * book_stride;
        structure.book_arena_used = structure.book_arena_used + 1;
    } else {
        book = reinterpret_cast<uptr>(os::reserve(book_bytes, book_alignment));
    }
    structure.region_books[slot] = book;
    return book;
}

// A free region slot, taken; region_capacity when there is none.
[[nodiscard]] usize take_region_slot() noexcept {
    if (structure.free_region_count != 0) {
        structure.free_region_count = structure.free_region_count - 1;
        const usize reused = structure.free_region_slots[structure.free_region_count];
        return reused;
    }
    if (structure.region_count == region_capacity) return region_capacity;
    const usize made = structure.region_count;
    structure.region_count = made + 1;
    return made;
}

void give_region_slot(const usize slot) noexcept {
    structure.free_region_slots[structure.free_region_count] = static_cast<u16>(slot);
    structure.free_region_count = structure.free_region_count + 1;
}

// Reserves a region, commits its book's eager part, enters it in the
// directory and files its data as one free run. One reservation (several
// host calls inside os::reserve), one commit, and a book reservation the
// first time a slot is used where there is no arena.
[[nodiscard]] bool add_region() noexcept {
    const usize slot = take_region_slot();
    if (slot == region_capacity) return false;
    const uptr book = book_of_slot(slot);
    if (book == 0) {
        give_region_slot(slot);
        return false;
    }
    void* const reserved = os::reserve(region_bytes, region_bytes);
    if (reserved == nullptr) {
        give_region_slot(slot);
        return false;
    }
    const uptr base = reinterpret_cast<uptr>(reserved);
    // Never cell 0 (page.hpp, head_code).
    const bool placed = base != 0 && (base >> address_bits) == 0 && ((base + region_bytes - 1) >> address_bits) == 0;
    if (!placed || !os::commit(reinterpret_cast<void*>(book), book_eager_bytes)) {
        release_reservation(reserved, region_bytes, region_bytes);
        give_region_slot(slot);
        return false;
    }
    // The header's lifetime begins here (page.hpp, RegionHeader); a book
    // that held a region before is built over, its other tables as
    // retire_region left them.
    RegionHeader& header = *::new (reinterpret_cast<void*>(book + book_header_offset)) RegionHeader{};
    // The eager tables' objects, in the zero pages just committed (page.hpp).
    begin_table_lifetimes<TableWord<u32>>(book + book_heads_offset, region_slices);
    begin_table_lifetimes<u16>(book + book_lengths_offset, region_slices);
    begin_table_lifetimes<u32>(book + book_nexts_offset, region_slices);
    begin_table_lifetimes<u32>(book + book_previouses_offset, region_slices);
    begin_table_lifetimes<PageMeta>(book + book_metas_offset, region_slices);
    header.base = base;
    header.index = static_cast<u32>(slot);
    structure.live_regions = structure.live_regions + 1;
    insert_run(book, 0, region_slices);
    set_directory_cell(static_cast<usize>(base >> region_shift), region_cell(book));
    return true;
}

// Retires the region in `slot`, which is wholly idle (region.hpp,
// "Retiring a region"). In this order: its one run leaves the index; its
// cell reads cell_none (a release from then on finds no region there);
// its slot is freed and its book's header says so; its address range is
// released, which gives the host the data's memory back whatever was
// committed of it (os.hpp, release). Its book is kept: its heads are all
// 0 already, its PageMetas all owner_none, its remote words 0 (a page is
// freed only with none pending) and its run tags cleared here, so a
// region added in the slot later starts from tables as add_region needs
// them.
void retire_region(const usize slot) noexcept {
    const uptr book = structure.region_books[slot];
    RegionHeader& header = header_of(book);
    const uptr base = header.base;
    STX_MINMALLOCPP_CHECK(run_lengths(book)[0] == region_slices);
    remove_run(book, 0, region_slices);
    u16* const lengths = run_lengths(book);
    lengths[0] = 0;
    lengths[region_slices - 1] = 0;
    set_directory_cell(static_cast<usize>(base >> region_shift), cell_none);
    for (usize word = 0; word < (region_units + word_bits - 1) / word_bits; ++word) header.unit_committed[word] = 0;
    take_idle_units(header, header.idle_units);
    header.base = 0;
    give_region_slot(slot);
    structure.live_regions = structure.live_regions - 1;
    structure.retired_regions = structure.retired_regions + 1;
    release_reservation(reinterpret_cast<void*>(base), region_bytes, region_bytes);
}

} // namespace

bool reserve_book_arena() noexcept {
    const usize limit = os::fixed_memory_bytes();
    if (limit == 0) return true;
    void* const arena = os::reserve(book_arena_bytes(limit), book_alignment);
    if (arena == nullptr) return false;
    structure.book_arena = reinterpret_cast<uptr>(arena);
    structure.book_arena_books = book_arena_books(limit);
    return true;
}

namespace {

// Whether the region in `slot` is live and wholly idle. The lock is held.
[[nodiscard]] bool wholly_idle(const usize slot) noexcept {
    const uptr book = structure.region_books[slot];
    if (book == 0 || header_of(book).base == 0) return false;
    const bool result = run_lengths(book)[0] == region_slices;
    return result;
}

} // namespace

usize retire_idle_regions() noexcept {
    usize retired = 0;
    if (!empty_region_release.load(std::memory_order_relaxed)) return retired;
    for (usize slot = 0; slot < structure.region_count; ++slot) {
        if (!wholly_idle(slot)) continue;
        retire_region(slot);
        retired = retired + 1;
    }
    return retired;
}

usize wholly_idle_regions() noexcept {
    const LockScope scope(structure.lock);
    usize result = 0;
    for (usize slot = 0; slot < structure.region_count; ++slot) {
        if (wholly_idle(slot)) result = result + 1;
    }
    return result;
}

// ---- taking and giving runs ---------------------------------------------------------

RunPlace take_run(const usize count, const usize alignment_slices) noexcept {
    STX_MINMALLOCPP_CHECK(count >= 1 && std::has_single_bit(alignment_slices));
    const RunPlace none{};
    const usize need = count + alignment_slices - 1;
    RunList list = fitting_list(need);
    if (list.first == run_first_levels) {
        // No run fits, so no region is wholly idle (its run of
        // region_slices would): nothing to retire before a new one.
        if (!add_region()) return none;
        list = fitting_list(need);
        if (list.first == run_first_levels) return none;
    }
    const u32 name = structure.run_heads[list.first][list.second];
    const uptr book = book_of_run(name);
    const usize start = slice_of_run(name);
    u16* const lengths = run_lengths(book);
    const usize length = lengths[start];
    remove_run(book, start, length);
    const usize first = (start + alignment_slices - 1) & ~(alignment_slices - 1);
    const usize taken_end = first + count;
    const usize end = start + length;
    STX_MINMALLOCPP_CHECK(taken_end <= end);
    // An allocated run's two boundary tags are 0 (region.hpp).
    lengths[first] = 0;
    lengths[taken_end - 1] = 0;
    if (first > start) insert_run(book, start, first - start);
    if (end > taken_end) insert_run(book, taken_end, end - taken_end);
    if (!commit_run(book, first, count)) {
        coalesce_and_insert(book, first, count);
        return none;
    }
    const RunPlace result{.base = header_of(book).base, .book = book, .slice = first};
    return result;
}

void give_run(const uptr book, const usize slice, const usize count) noexcept {
    STX_MINMALLOCPP_CHECK(count >= 1 && slice + count <= region_slices);
    RegionHeader& header = header_of(book);
    const uptr base = header.base;
    const usize end = slice + count;
    const usize first_unit = slice / unit_slices;
    const usize last_unit = (end - 1) / unit_slices;
    // Units that go idle past the limit are decommitted, each contiguous
    // range of them in one host call.
    usize range_first = 0;
    usize range_count = 0;
    for (usize unit = first_unit; unit <= last_unit; ++unit) {
        const usize in_unit = slices_in_unit(slice, end, unit);
        STX_MINMALLOCPP_CHECK(header.unit_used[unit] >= in_unit);
        const usize used = static_cast<usize>(header.unit_used[unit]) - in_unit;
        header.unit_used[unit] = static_cast<u8>(used);
        bool drop = false;
        if (used == 0) {
            if (header.idle_units < idle_unit_limit) {
                add_idle_units(header, 1);
            } else {
                drop = true;
            }
        }
        if (drop) {
            if (range_count == 0) range_first = unit;
            range_count = range_count + 1;
            set_unit_committed(header, unit, false);
            continue;
        }
        if (range_count != 0) {
            os::decommit(reinterpret_cast<void*>(base + range_first * unit_bytes), range_count * unit_bytes);
            range_count = 0;
        }
    }
    if (range_count != 0) {
        os::decommit(reinterpret_cast<void*>(base + range_first * unit_bytes), range_count * unit_bytes);
    }
    coalesce_and_insert(book, slice, count);
}

bool extend_run(const uptr book, const usize slice, const usize count, const usize extra) noexcept {
    STX_MINMALLOCPP_CHECK(count >= 1 && extra >= 1);
    const usize end = slice + count;
    if (end >= region_slices || extra > region_slices - end) return false;
    // The slice after a taken run starts the next run; its tag is that
    // run's length if it is free and 0 if it is taken (region.hpp).
    u16* const lengths = run_lengths(book);
    const usize length = lengths[end];
    if (length < extra) return false;
    remove_run(book, end, length);
    const usize taken_end = end + extra;
    lengths[taken_end - 1] = 0;
    if (length > extra) insert_run(book, taken_end, length - extra);
    if (!commit_run(book, end, extra)) {
        // The run's last tag (end - 1) is 0, so this joins the slices with
        // the rest of the free run only.
        coalesce_and_insert(book, end, extra);
        return false;
    }
    return true;
}

void shorten_run(const uptr book, const usize slice, const usize count, const usize keep) noexcept {
    STX_MINMALLOCPP_CHECK(keep >= 1 && keep < count);
    // The kept run's new last tag, so the tail does not coalesce with it.
    run_lengths(book)[slice + keep - 1] = 0;
    give_run(book, slice + keep, count - keep);
}

void decommit_idle_units() noexcept {
    for (usize slot = 0; slot < structure.region_count; ++slot) {
        const uptr book = structure.region_books[slot];
        if (book == 0) continue;
        RegionHeader& header = header_of(book);
        if (header.base == 0 || header.idle_units == 0) continue;
        for (usize unit = 0; unit < region_units; ++unit) {
            if (header.unit_used[unit] != 0 || !unit_committed(header, unit)) continue;
            os::decommit(reinterpret_cast<void*>(header.base + unit * unit_bytes), unit_bytes);
            set_unit_committed(header, unit, false);
        }
        take_idle_units(header, header.idle_units);
    }
}

void set_empty_region_release(const bool on) noexcept { empty_region_release.store(on, std::memory_order_relaxed); }

#if defined(STXLIB_MINMALLOCPP_FIXED_REGION)
static_assert(FixedRegionCensus::classes == class_count + 1, "the census has a row per class and one for singletons");

void region_census(FixedRegionCensus& census) noexcept {
    census = FixedRegionCensus{};
    for (usize index = 0; index < class_count; ++index) census.class_block_bytes[index] = class_table.shapes[index].block_bytes;
    // The free and remote words a committed unit's slices have (commit_units).
    constexpr usize unit_words_bytes = 2 * unit_slices * page_words * sizeof(u64);
    const LockScope scope(structure.lock);
    for (usize slot = 0; slot < structure.region_count; ++slot) {
        const uptr book = structure.region_books[slot];
        if (book == 0) continue;
        const RegionHeader& header = header_of(book);
        if (header.base == 0) continue;
        census.regions = census.regions + 1;
        usize committed_units = 0;
        for (usize unit = 0; unit < region_units; ++unit) {
            if (unit_committed(header, unit)) committed_units = committed_units + 1;
        }
        // The book's eager tables, and the free and remote words of each
        // committed unit (the book sits outside the region, layout.hpp).
        census.region_table_bytes = census.region_table_bytes + book_eager_bytes + committed_units * unit_words_bytes;
        census.idle_bytes = census.idle_bytes + static_cast<usize>(header.idle_units) * unit_bytes;
        const TableWord<u32>* const heads = slice_heads(book);
        const PageMeta* const metas = page_metas(book);
        const u16* const lengths = run_lengths(book);
        const usize cell = static_cast<usize>(header.base >> region_shift);
        usize slice = 0;
        while (slice < region_slices) {
            const u32 head = heads[slice].load(std::memory_order_relaxed);
            if (head != 0 && head_code_names(head, cell) && head_of_code(head) == slice) {
                const PageMeta& page = metas[slice];
                const usize row = page.class_index < class_count ? page.class_index : class_count;
                const usize bytes = static_cast<usize>(page.slices) * slice_bytes;
                // The live count is the owner's: read relaxed, as usable_size
                // reads block_bytes.
                const std::atomic_ref<u32> live(const_cast<u32&>(page.live));
                const usize block = static_cast<usize>(block_bytes_of(page));
                census.class_page_bytes[row] = census.class_page_bytes[row] + bytes;
                census.class_live_bytes[row] =
                    census.class_live_bytes[row] + static_cast<usize>(live.load(std::memory_order_relaxed)) * block;
                census.class_pages[row] = census.class_pages[row] + 1;
                slice = slice + (page.slices == 0 ? 1 : page.slices);
            } else if (lengths[slice] != 0) {
                const usize run = static_cast<usize>(lengths[slice]) * slice_bytes;
                census.free_run_bytes = census.free_run_bytes + run;
                if (run > census.longest_free_run) census.longest_free_run = run;
                slice = slice + lengths[slice];
            } else {
                slice = slice + 1;
            }
        }
    }
    for (usize index = 0; index < structure.huge_made; ++index) {
        const usize bytes = structure.huge[index].block.load(std::memory_order_relaxed) == 0
                                ? 0
                                : structure.huge[index].committed_bytes.load(std::memory_order_relaxed);
        if (bytes == 0) continue;
        if (census.mappings < FixedRegionCensus::mappings_listed) census.mapping_bytes[census.mappings] = bytes;
        census.mappings = census.mappings + 1;
        census.mapping_total = census.mapping_total + bytes;
    }
}
#endif

// ---- reservations --------------------------------------------------------------------

void release_reservation(void* const address, const usize bytes, const usize alignment) noexcept {
    if (!os::release(address, bytes, alignment)) integrity_stop(Integrity::released_unreserved);
}

// ---- huge mappings -------------------------------------------------------------------

namespace {

// The index of a free huge record, taken; huge_capacity when all are in
// use. Takes the lock.
[[nodiscard]] usize take_huge_record() noexcept {
    const LockScope scope(structure.lock);
    if (structure.free_huge_count != 0) {
        structure.free_huge_count = structure.free_huge_count - 1;
        const usize reused = structure.free_huge_records[structure.free_huge_count];
        return reused;
    }
    if (structure.huge_made == huge_capacity) return huge_capacity;
    const usize made = structure.huge_made;
    structure.huge_made = made + 1;
    return made;
}

void give_huge_record(const usize index) noexcept {
    const LockScope scope(structure.lock);
    structure.free_huge_records[structure.free_huge_count] = static_cast<u16>(index);
    structure.free_huge_count = structure.free_huge_count + 1;
}

// The bytes a huge mapping reserves for `committed` bytes (region.hpp,
// "huge mappings"): whole regions where addresses are wide, where address
// space costs nothing until committed; the committed bytes themselves on
// wasm32, where every reserved byte is linear memory.
[[nodiscard]] constexpr usize huge_reservation(const usize committed) noexcept {
    if constexpr (wide_addresses) return round_up(committed, region_bytes);
    return committed;
}

// The directory cells a huge mapping of `reserved` bytes covers (wide
// addresses only: on wasm32 only the cell of its start is recorded). Each
// family uses only its own of these helpers, hence maybe_unused.
[[maybe_unused]] [[nodiscard]] constexpr usize huge_cells(const usize reserved) noexcept { return reserved >> region_shift; }

// The alignment a huge mapping's reservation asks (region.hpp, "huge
// mappings").
[[nodiscard]] usize huge_alignment(const usize alignment) noexcept {
    if constexpr (wide_addresses) return region_bytes;
    return alignment > structure.os_page ? alignment : structure.os_page;
}

[[nodiscard]] u32 huge_start_slot(const usize cell, const usize slot) noexcept {
    const std::atomic_ref<u32> value(structure.huge_starts[cell][slot]);
    const u32 result = value.load(std::memory_order_acquire);
    return result;
}

void set_huge_start_slot(const usize cell, const usize slot, const u32 value) noexcept {
    const std::atomic_ref<u32> place(structure.huge_starts[cell][slot]);
    place.store(value, std::memory_order_release);
}

// wasm32: lists record `index` in its start's cell, and marks the cell.
// False when the list is full (region.hpp says why it cannot be). Takes
// the lock.
[[maybe_unused]] [[nodiscard]] bool list_huge_start(const uptr address, const usize index) noexcept {
    const usize cell = static_cast<usize>(address >> region_shift);
    const LockScope scope(structure.lock);
    for (usize slot = 0; slot < huge_starts_per_cell; ++slot) {
        if (huge_start_slot(cell, slot) != 0) continue;
        set_huge_start_slot(cell, slot, static_cast<u32>(index) + 1);
        set_directory_cell(cell, cell_huge_first);
        return true;
    }
    return false;
}

// wasm32: takes record `index` out of its start's cell's list, and unmarks
// the cell when the list is empty. Takes the lock.
[[maybe_unused]] void unlist_huge_start(const uptr address, const usize index) noexcept {
    const usize cell = static_cast<usize>(address >> region_shift);
    const LockScope scope(structure.lock);
    bool others = false;
    for (usize slot = 0; slot < huge_starts_per_cell; ++slot) {
        const u32 value = huge_start_slot(cell, slot);
        if (value == static_cast<u32>(index) + 1) {
            set_huge_start_slot(cell, slot, 0);
        } else if (value != 0) {
            others = true;
        }
    }
    if (!others) set_directory_cell(cell, cell_none);
}

// The record of the live huge block that starts at `address`, which
// directory cell value `cell` names; huge_capacity when there is none.
// Takes no lock. Where addresses are wide the cell names the record; on
// wasm32 the start's cell lists it.
[[nodiscard]] usize huge_record_of(const uptr cell, const uptr address) noexcept {
    if (address == 0 || !is_huge_cell(cell)) return huge_capacity;
    if constexpr (wide_addresses) {
        const usize index = huge_index_of_cell(cell);
        return index < huge_capacity ? index : huge_capacity;
    }
    const usize start_cell = static_cast<usize>(address >> region_shift);
    for (usize slot = 0; slot < huge_starts_per_cell; ++slot) {
        const u32 value = huge_start_slot(start_cell, slot);
        if (value == 0 || value > huge_capacity) continue;
        const usize index = static_cast<usize>(value - 1);
        if (structure.huge[index].block.load(std::memory_order_acquire) == address) return index;
    }
    return huge_capacity;
}

} // namespace

void* allocate_huge(const usize bytes, const usize alignment) noexcept {
    // The record first, so that the host calls are made outside the lock
    // and only when the mapping can be recorded.
    const usize index = take_huge_record();
    if (index == huge_capacity) return nullptr;
    const usize committed = round_up(bytes, structure.os_page);
    const usize reserved = huge_reservation(committed);
    const usize placed_at = huge_alignment(alignment);
    // One try. A refusal reaches allocate_general (allocator.cpp), which
    // gives back what is held unused, the wholly idle regions retired
    // among it (heap.cpp, reclaim_after_refusal), and asks once more
    // (region.hpp, "Retiring a region").
    void* const block = os::reserve(reserved, placed_at);
    if (block == nullptr) {
        give_huge_record(index);
        return nullptr;
    }
    const uptr placed = reinterpret_cast<uptr>(block);
    const bool below_limit = (placed >> address_bits) == 0 && ((placed + reserved - 1) >> address_bits) == 0;
    if (!below_limit || !os::commit(block, committed)) {
        release_reservation(block, reserved, placed_at);
        give_huge_record(index);
        return nullptr;
    }
    const uptr address = reinterpret_cast<uptr>(block);
    HugeRecord& record = structure.huge[index];
    record.reserved_bytes = reserved;
    record.committed_bytes.store(committed, std::memory_order_relaxed);
    record.block.store(address);
    if constexpr (wide_addresses) {
        const usize first_cell = static_cast<usize>(address >> region_shift);
        const usize cells = huge_cells(reserved);
        for (usize cell = 0; cell < cells; ++cell) {
            set_directory_cell(first_cell + cell, huge_cell(index));
        }
    } else if (!list_huge_start(address, index)) {
        record.block.store(0);
        release_reservation(block, reserved, placed_at);
        give_huge_record(index);
        return nullptr;
    }
    return block;
}

bool release_huge(const uptr cell, const uptr address) noexcept {
    const usize index = huge_record_of(cell, address);
    if (index >= huge_capacity) return false;
    HugeRecord& record = structure.huge[index];
    // Taking the address out of the record is the release: a second one, or
    // a release of any other address in the mapping, finds no match.
    uptr expected = address;
    if (!record.block.compare_exchange_strong(expected, 0)) return false;
    const usize reserved = record.reserved_bytes;
    if constexpr (wide_addresses) {
        const usize first_cell = static_cast<usize>(address >> region_shift);
        const usize cells = huge_cells(reserved);
        for (usize cell_index = 0; cell_index < cells; ++cell_index) {
            set_directory_cell(first_cell + cell_index, cell_none);
        }
    } else {
        unlist_huge_start(address, index);
    }
    // The wasm32 host layers take a range back whatever its alignment
    // (os.hpp, release); the wide hosts get their region alignment.
    release_reservation(reinterpret_cast<void*>(address), reserved, huge_alignment(1));
    give_huge_record(index);
    return true;
}

usize huge_usable_size(const uptr cell, const uptr address) noexcept {
    const usize index = huge_record_of(cell, address);
    if (index >= huge_capacity) return 0;
    const HugeRecord& record = structure.huge[index];
    if (record.block.load(std::memory_order_acquire) != address) return 0;
    const usize bytes = record.committed_bytes.load(std::memory_order_relaxed);
    return bytes;
}

usize resize_huge(const uptr cell, const uptr address, const usize bytes) noexcept {
    const usize index = huge_record_of(cell, address);
    if (index >= huge_capacity) return 0;
    HugeRecord& record = structure.huge[index];
    if (record.block.load(std::memory_order_acquire) != address) return 0;
    const usize wanted = round_up(bytes, structure.os_page);
    if (wanted > record.reserved_bytes) return 0;
    const usize committed = record.committed_bytes.load(std::memory_order_relaxed);
    if (wanted > committed) {
        void* const gained = reinterpret_cast<void*>(address + committed);
        if (!os::commit(gained, wanted - committed)) return 0;
    } else if (wanted < committed) {
        // If the host refuses, the tail stays committed: memory, not
        // correctness (os.hpp); it is the block's no longer either way.
        os::decommit(reinterpret_cast<void*>(address + wanted), committed - wanted);
    }
    record.committed_bytes.store(wanted, std::memory_order_relaxed);
    return wanted;
}

#if defined(STXLIB_STATE_PRIVATE)
void release_regions_locked() noexcept {
    idle_unit_total.store(0, std::memory_order_relaxed);
    const uptr arena = structure.book_arena;
    const uptr arena_end = arena + structure.book_arena_books * book_stride;
    for (usize index = 0; index < structure.region_count; ++index) {
        const uptr book = structure.region_books[index];
        if (book == 0) continue;
        const uptr base = header_of(book).base;
        if (base != 0) release_reservation(reinterpret_cast<void*>(base), region_bytes, region_bytes);
        // A book of the arena goes with it, below; one reserved alone here.
        if (book < arena || book >= arena_end) release_reservation(reinterpret_cast<void*>(book), book_bytes, book_alignment);
    }
    if (arena != 0) {
        release_reservation(reinterpret_cast<void*>(arena), structure.book_arena_books * book_stride, book_alignment);
    }
    for (usize index = 0; index < structure.huge_made; ++index) {
        HugeRecord& record = structure.huge[index];
        const uptr block = record.block.load(std::memory_order_relaxed);
        if (block != 0 && record.reserved_bytes != 0) {
            release_reservation(reinterpret_cast<void*>(block), record.reserved_bytes, huge_alignment(1));
        }
    }
    for (usize cell = 0; cell < directory_cells; ++cell) directory[cell] = 0;
    for (usize cell = 0; cell < huge_start_cells; ++cell) {
        for (usize slot = 0; slot < huge_starts_per_cell; ++slot) structure.huge_starts[cell][slot] = 0;
    }
}
#endif

usize idle_unit_bytes() noexcept {
    const usize result = idle_unit_total.load(std::memory_order_relaxed) * unit_bytes;
    return result;
}

void note_refused_request(const usize bytes) noexcept { refused_last.store(bytes, std::memory_order_relaxed); }

usize refused_request_bytes() noexcept {
    const usize result = refused_last.load(std::memory_order_relaxed);
    return result;
}

} // namespace stxlib::stx_minmallocpp
