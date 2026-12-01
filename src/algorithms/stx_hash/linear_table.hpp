#pragma once

// stx_hash::LinearTable: the core of STXlib's hash map for 64-bit keys. It
// maps a key to a 32-bit value (a slot number in its owner's storage) with
// a stated, structural bound on every operation, for every set of keys.
// In-house (owner, 2026-12-01; design in the projects repository,
// desks/coordinator/roadmap/MAPS_DESIGN_2026-12-01.md, section 9); private
// to STXlib, with the compiled facade to follow (the FrozenMap precedent).
//
// Two levels, as the allocator's index of free runs has them
// (src/state/stx_minmallocpp/region.hpp, after TLSF: "no slow path with an
// unpredictable cost"):
//   first level   a fixed table of segments, indexed by floor(log2) of a
//                 cell's number: segment 0 holds cells 0 .. 2^F - 1, and
//                 segment s >= 1 holds cells 2^(F+s-1) .. 2^(F+s) - 1;
//   second level  the cell inside its segment.
// A cell is found by arithmetic. Nothing is searched, the table of segments
// never grows, and no cell ever moves to another address.
//
// Growth is linear hashing (Litwin, "Linear hashing: a new tool for file
// and table addressing", VLDB 1980; Larson, "Dynamic hash tables", CACM
// 31(4), 1988, whose directory of segments is the first level here). With
// 2^level + split cells, a key's cell is its hash's low `level` bits, or
// its low `level + 1` bits when that number is below `split`. An insertion
// that takes the load past `SplitLoad` entries a cell splits one cell: cell
// `split` shares its entries with the new cell 2^level + split by one hash
// bit. So the index is never rebuilt, and an insertion does the work of at
// most one split. A new segment is one allocation, taken whole and
// untouched: its cells are written as splits reach them.
//
// A cell holds up to `Capacity` entries: each the whole 64-bit hash (two
// words) and the value. The hash is a bijection of the key (mix64), so
// equal hashes are equal keys and no key is stored or read elsewhere: a
// lookup that finds its key reads one cell.
//
// Overflow. An entry whose cell is full goes to an ordered map
// (stx_btree's unsync map) keyed by the bit-reversed hash, and the cell is
// flagged. Bit reversal puts a cell's entries in one contiguous range of
// that map (its number's bits lead the key), at every depth. A lookup
// consults the map only from a flagged cell. A split, or a removal from a
// flagged cell, brings entries back while there is room, and clears the
// flag when the range is empty. Two facts hold after every operation:
//   - an entry in the overflow map belongs to a full cell;
//   - a cell is flagged exactly when the overflow map holds an entry of it.
// The overflow map is what bounds the worst case. Keys chosen to share a
// cell (the mix is fixed and invertible, so they can be) cost a descent of
// that map, O(log n), never a scan, and never unbounded growth.
//
// Bounds, per operation (C = Capacity, h = the overflow map's height):
//   find     one cell; from a flagged cell that lacks the key, one descent;
//   insert   find, then one cell write or one map insertion; then at most
//            one split: C entries shared out, and at most 2 C + 2 map
//            operations to refill the two cells;
//   erase    find, then at most one refill of at most one entry and one
//            more map lookup.
// The one cost not bounded by this file is the allocator's, for a new
// segment or a map page.
//
// Failure. An insertion that needs an overflow page the allocator refuses
// is refused and changes nothing. A segment the allocator refuses only
// postpones growth: the table stays denser and the insertion stands.
//
// Not here: shrinking (cells never merge; std::unordered_map does not
// shrink either), keys that are not 64-bit integers, and allocation by an
// injected allocator (so a refused first segment is not yet tested).
//
// Execution: one writer, or any number of readers and no writer.
//
// tests/stx_hash/linear_table_test.cpp enumerates every sequence of
// operations to a stated depth on a table of two-entry cells against a
// model, with both facts above checked after every step.

#include "algorithms/stx_btree/unsync_map.hpp"
#include "core/checked.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/types.hpp"

#include <bit>
#include <cstdint>
#include <cstring>
#include <optional>

namespace stxlib::stx_hash {

// The finalizer of SplitMix64 (Steele, Lea and Flood, "Fast splittable
// pseudorandom number generators", OOPSLA 2014; the constants are David
// Stafford's "Mix13"): each step is invertible, so distinct keys have
// distinct hashes.
[[nodiscard]] STXLIB_MODULAR inline u64 mix64(const u64 key) noexcept {
    u64 mixed = key;
    mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
    mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebULL;
    mixed = mixed ^ (mixed >> 31);
    return mixed;
}

// The 64 bits of `word` in reverse order (its own inverse).
[[nodiscard]] inline u64 reversed64(const u64 word) noexcept {
    u64 bits = word;
    bits = ((bits >> 1) & 0x5555555555555555ULL) | ((bits & 0x5555555555555555ULL) << 1);
    bits = ((bits >> 2) & 0x3333333333333333ULL) | ((bits & 0x3333333333333333ULL) << 2);
    bits = ((bits >> 4) & 0x0f0f0f0f0f0f0f0fULL) | ((bits & 0x0f0f0f0f0f0f0f0fULL) << 4);
    bits = ((bits >> 8) & 0x00ff00ff00ff00ffULL) | ((bits & 0x00ff00ff00ff00ffULL) << 8);
    bits = ((bits >> 16) & 0x0000ffff0000ffffULL) | ((bits & 0x0000ffff0000ffffULL) << 16);
    bits = (bits >> 32) | (bits << 32);
    return bits;
}

// One cell: `count` live entries in places 0 .. count - 1, each a hash in
// two words and its value. Places past the count hold old or zero words,
// never read as entries.
template <u32 Capacity>
struct Cell final {
    u32 count;
    // 1 when the overflow map may hold entries of this cell, else 0.
    u32 overflowed;
    u32 low[Capacity];
    u32 high[Capacity];
    u32 value[Capacity];
};

struct Found final {
    bool found = false;
    u32 value = 0;
};

enum class Insertion : u8 {
    inserted,
    // The key was there; `value` is the value it has.
    present,
    // An overflow page could not be had; nothing changed.
    refused,
};

struct Inserted final {
    Insertion outcome = Insertion::refused;
    u32 value = 0;
};

// Capacity: entries a cell. SplitLoad: entries a cell, on average, past
// which an insertion splits one. FirstLevel: the table starts with
// 2^FirstLevel cells.
template <u32 Capacity, u32 SplitLoad, u32 FirstLevel>
class LinearTable final {
public:
    using CellType = Cell<Capacity>;
    using Overflow = stx_btree::unsync::BBTreeMap<std::uint64_t, std::uint32_t>;

    // 2^31 cells at most, so every mask below fits 32 bits.
    static constexpr u32 maximum_level = 30;
    static constexpr u32 segment_slots = maximum_level - FirstLevel + 2;
    static constexpr usize cell_alignment = 64;

    static_assert(Capacity >= 1 && Capacity <= 31, "a cell's matches fit one 32-bit mask");
    static_assert(SplitLoad >= 1 && SplitLoad <= Capacity, "a cell can hold the average load");
    static_assert(FirstLevel <= maximum_level, "the first segment is within the table");

    LinearTable() noexcept = default;
    LinearTable(const LinearTable&) = delete;
    LinearTable& operator=(const LinearTable&) = delete;
    LinearTable(LinearTable&& other) noexcept
        : level_(other.level_), split_(other.split_), entries_(other.entries_),
          overflow_(static_cast<Overflow&&>(other.overflow_)) {
        for (u32 slot = 0; slot < segment_slots; ++slot) {
            segments_[slot] = other.segments_[slot];
            other.segments_[slot] = nullptr;
        }
        other.level_ = FirstLevel;
        other.split_ = 0;
        other.entries_ = 0;
    }
    // The source is taken into a local first: it may live inside storage
    // that releasing this table's own ends.
    LinearTable& operator=(LinearTable&& other) noexcept {
        if (this != &other) {
            LinearTable taken(static_cast<LinearTable&&>(other));
            release_segments();
            for (u32 slot = 0; slot < segment_slots; ++slot) {
                segments_[slot] = taken.segments_[slot];
                taken.segments_[slot] = nullptr;
            }
            level_ = taken.level_;
            split_ = taken.split_;
            entries_ = taken.entries_;
            overflow_ = static_cast<Overflow&&>(taken.overflow_);
            taken.level_ = FirstLevel;
            taken.split_ = 0;
            taken.entries_ = 0;
        }
        return *this;
    }
    ~LinearTable() { release_segments(); }

    [[nodiscard]] usize size() const noexcept { return entries_; }

    [[nodiscard]] Found find(const u64 key) const noexcept {
        if (segments_[0] == nullptr) return Found{};
        const u64 hash = mix64(key);
        const u32 low = static_cast<u32>(hash & 0xffffffffULL);
        const u32 high = static_cast<u32>(hash >> 32);
        const CellType& cell = cell_at(address_of(low));
        const u32 matched = matches(cell, low, high);
        if (matched != 0) {
            const u32 place = static_cast<u32>(std::countr_zero(matched));
            return Found{.found = true, .value = cell.value[place]};
        }
        if (cell.overflowed == 0) return Found{};
        const std::uint32_t* const stored = overflow_.find(static_cast<std::uint64_t>(reversed64(hash)));
        if (stored == nullptr) return Found{};
        return Found{.found = true, .value = static_cast<u32>(*stored)};
    }

    // Inserts the key with `value` unless the key is present.
    [[nodiscard]] Inserted insert(const u64 key, const u32 value) noexcept {
        if (segments_[0] == nullptr) {
            const usize bytes = (usize{1} << FirstLevel) * sizeof(CellType);
            void* const block = memory::allocate(bytes, cell_alignment);
            if (block == nullptr) return Inserted{.outcome = Insertion::refused, .value = 0};
            std::memset(block, 0, bytes);
            segments_[0] = static_cast<CellType*>(block);
        }
        const u64 hash = mix64(key);
        const u32 low = static_cast<u32>(hash & 0xffffffffULL);
        const u32 high = static_cast<u32>(hash >> 32);
        CellType& cell = cell_at(address_of(low));
        const u32 matched = matches(cell, low, high);
        if (matched != 0) {
            const u32 place = static_cast<u32>(std::countr_zero(matched));
            return Inserted{.outcome = Insertion::present, .value = cell.value[place]};
        }
        const std::uint64_t overflow_key = static_cast<std::uint64_t>(reversed64(hash));
        if (cell.overflowed != 0) {
            const std::uint32_t* const stored = overflow_.find(overflow_key);
            if (stored != nullptr) return Inserted{.outcome = Insertion::present, .value = static_cast<u32>(*stored)};
        }
        if (cell.count < Capacity) {
            put(cell, low, high, value);
        } else {
            // The key is absent, so a false here is a page that could not be
            // had: nothing has changed.
            const bool placed = overflow_.try_insert(overflow_key, static_cast<std::uint32_t>(value));
            if (!placed) return Inserted{.outcome = Insertion::refused, .value = 0};
            cell.overflowed = 1;
        }
        entries_ += 1;
        grow_one_step();
        return Inserted{.outcome = Insertion::inserted, .value = value};
    }

    // Removes the key; its value, when it was present.
    [[nodiscard]] Found erase(const u64 key) noexcept {
        if (segments_[0] == nullptr) return Found{};
        const u64 hash = mix64(key);
        const u32 low = static_cast<u32>(hash & 0xffffffffULL);
        const u32 high = static_cast<u32>(hash >> 32);
        const u32 number = address_of(low);
        CellType& cell = cell_at(number);
        const u32 matched = matches(cell, low, high);
        if (matched != 0) {
            const u32 place = static_cast<u32>(std::countr_zero(matched));
            const u32 value = cell.value[place];
            const u32 last = cell.count - 1;
            cell.low[place] = cell.low[last];
            cell.high[place] = cell.high[last];
            cell.value[place] = cell.value[last];
            cell.count = last;
            entries_ -= 1;
            if (cell.overflowed != 0) refill(cell, number);
            return Found{.found = true, .value = value};
        }
        if (cell.overflowed == 0) return Found{};
        const std::optional<typename Overflow::Entry> removed =
            overflow_.remove(static_cast<std::uint64_t>(reversed64(hash)));
        if (!removed.has_value()) return Found{};
        entries_ -= 1;
        cell.overflowed = first_overflow(range_of(number)).found ? 1 : 0;
        return Found{.found = true, .value = static_cast<u32>((*removed).value)};
    }

    void clear() noexcept {
        release_segments();
        overflow_.clear();
        level_ = FirstLevel;
        split_ = 0;
        entries_ = 0;
    }

    // --- For the tests' invariant check. -------------------------------------

    [[nodiscard]] u32 level() const noexcept { return level_; }
    [[nodiscard]] u32 split() const noexcept { return split_; }
    // 0 before the first insertion.
    [[nodiscard]] u32 cell_count() const noexcept {
        if (segments_[0] == nullptr) return 0;
        return (u32{1} << level_) + split_;
    }
    [[nodiscard]] const CellType& cell(const u32 number) const noexcept { return cell_at(number); }
    [[nodiscard]] const Overflow& overflow() const noexcept { return overflow_; }
    [[nodiscard]] u32 address_of(const u32 low) const noexcept {
        const u32 narrow = low & ((u32{1} << level_) - 1);
        const u32 wide = low & ((u32{2} << level_) - 1);
        return narrow < split_ ? wide : narrow;
    }

private:
    // The bits of a hash that pick cell `number`: one more for a cell that
    // has split, or was made by a split, at this level.
    [[nodiscard]] u32 depth_of(const u32 number) const noexcept {
        const bool wide = number < split_ || number >= (u32{1} << level_);
        return wide ? level_ + 1 : level_;
    }

    [[nodiscard]] CellType& cell_at(const u32 number) const noexcept {
        const u32 first = u32{1} << FirstLevel;
        if (number < first) return segments_[0][number];
        const u32 top = static_cast<u32>(std::bit_width(number)) - 1;
        return segments_[top - FirstLevel + 1][number - (u32{1} << top)];
    }

    // Bit p set: place p holds the hash. Every place is compared, and the
    // places past the count are masked off.
    [[nodiscard]] static u32 matches(const CellType& cell, const u32 low, const u32 high) noexcept {
        u32 mask = 0;
        for (u32 place = 0; place < Capacity; ++place) {
            const u32 equal = static_cast<u32>(cell.low[place] == low) & static_cast<u32>(cell.high[place] == high);
            mask |= equal << place;
        }
        const u32 live = (u32{1} << cell.count) - 1;
        return mask & live;
    }

    static void put(CellType& cell, const u32 low, const u32 high, const u32 value) noexcept {
        cell.low[cell.count] = low;
        cell.high[cell.count] = high;
        cell.value[cell.count] = value;
        cell.count += 1;
    }

    // The overflow keys of one cell: its number's bits, reversed, lead them.
    struct Range final {
        u64 first = 0;
        u64 last = 0;
    };

    [[nodiscard]] Range range_of(const u32 number) const noexcept {
        const u32 depth = depth_of(number);
        if (depth == 0) return Range{.first = 0, .last = ~u64{0}};
        const u64 first = reversed64(u64{number});
        return Range{.first = first, .last = first | (~u64{0} >> depth)};
    }

    struct Candidate final {
        bool found = false;
        u64 key = 0;
        u32 value = 0;
    };

    // The least overflow entry in the range.
    [[nodiscard]] Candidate first_overflow(const Range range) const noexcept {
        const typename Overflow::Iterator at = overflow_.lower_bound(static_cast<std::uint64_t>(range.first));
        if (at == overflow_.end()) return Candidate{};
        const typename Overflow::EntryView entry = *at;
        const u64 key = static_cast<u64>(entry.key);
        if (key > range.last) return Candidate{};
        return Candidate{.found = true, .key = key, .value = static_cast<u32>(entry.value)};
    }

    // Brings the cell's overflow entries back while it has room, and leaves
    // its flag saying whether any remain. At most Capacity entries move.
    void refill(CellType& cell, const u32 number) noexcept {
        const Range range = range_of(number);
        while (cell.count < Capacity) {
            const Candidate candidate = first_overflow(range);
            if (!candidate.found) {
                cell.overflowed = 0;
                return;
            }
            const std::optional<typename Overflow::Entry> taken =
                overflow_.remove(static_cast<std::uint64_t>(candidate.key));
            static_cast<void>(taken);
            const u64 hash = reversed64(candidate.key);
            put(cell, static_cast<u32>(hash & 0xffffffffULL), static_cast<u32>(hash >> 32), candidate.value);
        }
        cell.overflowed = first_overflow(range).found ? 1 : 0;
    }

    // Splits cell `split_` when the load is past SplitLoad a cell. Does
    // nothing when the table is at its largest or a segment cannot be had.
    void grow_one_step() noexcept {
        const u64 cells = (u64{1} << level_) + split_;
        if (static_cast<u64>(entries_) <= u64{SplitLoad} * cells) return;
        if (level_ >= maximum_level) return;
        const u32 bit = u32{1} << level_;
        const u32 segment = level_ - FirstLevel + 1;
        if (segments_[segment] == nullptr) {
            const usize most = ~usize{0} / sizeof(CellType);
            if ((most >> level_) == 0) return;
            const usize bytes = (usize{1} << level_) * sizeof(CellType);
            void* const block = memory::allocate(bytes, cell_alignment);
            if (block == nullptr) return;
            segments_[segment] = static_cast<CellType*>(block);
        }
        const u32 old_number = split_;
        const u32 fresh_number = bit + split_;
        CellType& old = cell_at(old_number);
        CellType& fresh = cell_at(fresh_number);
        std::memset(&fresh, 0, sizeof(CellType));
        const u32 before = old.count;
        u32 kept = 0;
        for (u32 place = 0; place < before; ++place) {
            if ((old.low[place] & bit) != 0) {
                put(fresh, old.low[place], old.high[place], old.value[place]);
            } else {
                old.low[kept] = old.low[place];
                old.high[kept] = old.high[place];
                old.value[kept] = old.value[place];
                kept += 1;
            }
        }
        old.count = kept;
        const bool had_overflow = old.overflowed != 0;
        split_ += 1;
        if (split_ == bit) {
            level_ += 1;
            split_ = 0;
        }
        if (had_overflow) {
            refill(old, old_number);
            refill(fresh, fresh_number);
        }
    }

    void release_segments() noexcept {
        for (u32 slot = 0; slot < segment_slots; ++slot) {
            if (segments_[slot] != nullptr) memory::release(segments_[slot]);
            segments_[slot] = nullptr;
        }
    }

    // The first level: segment s's cells, or null before the table reaches it.
    CellType* segments_[segment_slots]{};
    u32 level_{FirstLevel};
    u32 split_{0};
    usize entries_{0};
    Overflow overflow_{};
};

// The production shape: a cell of two cache lines (8 bytes of header and
// ten entries of 12), split past six entries a cell, four cells to start.
// The Python model of this file (linear_table_model.py, beside the design
// note) had 3.9% of 4,786 random keys in the overflow map at this load;
// the load is to be tuned by measurement on the M4.
using Table64 = LinearTable<10, 6, 2>;
static_assert(sizeof(Cell<10>) == 128, "a production cell is two cache lines");

} // namespace stxlib::stx_hash
