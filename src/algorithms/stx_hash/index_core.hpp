#pragma once

// The hash indexes behind HashIndex and HashTextIndex
// (include/stxlib/hash_map.hpp), as templates over their storage, so that
// tests can refuse it (tests/stx_hash/index_refusal_test.cpp). The facades
// (src/algorithms/hash_map.cpp) instantiate them on MemoryBlocks.
//
// An index is the table (linear_table.hpp), which maps a key's hash to a
// slot, and a slot ledger: the slots ever made (slot_end), and a list of
// the erased ones threaded through one record a slot. The records live in
// LogSegments, so they never move: the text index's overflow keys point at
// key bytes its records hold (text_record.hpp).
//
// Order of an insertion: find; pick the slot (the first erased one, or a
// new one whose record is first made reachable); for text, copy the key
// into the record or a block; add the entry to the table; only then take
// the slot (advance the erased list, or raise slot_end). A refusal at any
// step leaves the ledger as it was and gives back a long key's block, so a
// refused insertion changes no key and no slot. (The table may have made
// its first segment, and the records a new segment: both hold nothing and
// change no answer.)

#include "algorithms/stx_hash/linear_table.hpp"
#include "algorithms/stx_hash/log_segments.hpp"
#include "algorithms/stx_hash/text_order.hpp"
#include "algorithms/stx_hash/text_record.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/types.hpp"

#include <cstring>

namespace stxlib::stx_hash {

// The production shape (linear_table.hpp, Table64): ten entries a cell, a
// split past four a cell, four cells to start. Slot records start as one
// segment of 64.
inline constexpr u32 index_cell_capacity = 10;
inline constexpr u32 index_split_load = 4;
inline constexpr u32 index_first_level = 2;
inline constexpr u32 index_record_level = 6;
// The most keys an index holds: slots are 32-bit, and two values are marks.
inline constexpr u32 index_key_limit = 0xfffffffeU;

// One slot's 64-bit key. `next` is text_slot_in_use, or the next erased
// slot (text_no_slot ends the list): the marks of text_record.hpp.
struct IntegerRecord final {
    u64 key;
    u32 next;
};

template <typename Blocks>
class IntegerIndexCore final {
public:
    IntegerIndexCore() noexcept = default;
    explicit IntegerIndexCore(const Blocks& blocks) noexcept : table_(blocks), records_(blocks) {}
    IntegerIndexCore(const IntegerIndexCore&) = delete;
    IntegerIndexCore& operator=(const IntegerIndexCore&) = delete;
    // Built in place in a block its map moves by pointer: nothing moves a core.
    IntegerIndexCore(IntegerIndexCore&&) = delete;
    IntegerIndexCore& operator=(IntegerIndexCore&&) = delete;
    ~IntegerIndexCore() = default;

    [[nodiscard]] usize count() const noexcept { return table_.size(); }
    [[nodiscard]] u32 slot_end() const noexcept { return slot_end_; }

    [[nodiscard]] Found find(const u64 key) const noexcept {
        const u64 hash = mix64(key);
        return table_.find(hash, IntegerProbe{.hash = hash});
    }

    [[nodiscard]] Inserted insert(const u64 key) noexcept {
        const u64 hash = mix64(key);
        const IntegerProbe probe{.hash = hash};
        const Found found = table_.find(hash, probe);
        if (found.found) return Inserted{.outcome = Insertion::present, .value = found.value};
        const bool reused = erased_head_ != text_no_slot;
        u32 slot = slot_end_;
        u32 next_erased = text_no_slot;
        if (reused) {
            slot = erased_head_;
            next_erased = records_.at(slot).next;
        } else {
            if (slot_end_ >= index_key_limit) return Inserted{};
            if (!records_.reach(slot_end_)) return Inserted{};
        }
        if (!table_.insert_absent(hash, slot, probe)) return Inserted{};
        records_.at(slot) = IntegerRecord{.key = key, .next = text_slot_in_use};
        if (reused) {
            erased_head_ = next_erased;
        } else {
            slot_end_ += 1;
        }
        return Inserted{.outcome = Insertion::inserted, .value = slot};
    }

    [[nodiscard]] Found erase(const u64 key) noexcept {
        const u64 hash = mix64(key);
        const Found removed = table_.erase(hash, IntegerProbe{.hash = hash});
        if (!removed.found) return Found{};
        records_.at(removed.value) = IntegerRecord{.key = 0, .next = erased_head_};
        erased_head_ = removed.value;
        return removed;
    }

    [[nodiscard]] bool slot_in_use(const u32 slot) const noexcept {
        if (slot >= slot_end_) return false;
        return records_.at(slot).next == text_slot_in_use;
    }
    // Requirement: slot_in_use(slot).
    [[nodiscard]] u64 key_at(const u32 slot) const noexcept { return records_.at(slot).key; }

private:
    LinearTable<IntegerOrder, index_cell_capacity, index_split_load, index_first_level, Blocks> table_{};
    LogSegments<IntegerRecord, index_record_level, Blocks> records_{};
    u32 slot_end_{0};
    u32 erased_head_{text_no_slot};
};

template <typename Blocks>
class TextIndexCore final {
public:
    TextIndexCore() noexcept = default;
    explicit TextIndexCore(const Blocks& blocks) noexcept : blocks_(blocks), table_(blocks), records_(blocks) {}
    TextIndexCore(const TextIndexCore&) = delete;
    TextIndexCore& operator=(const TextIndexCore&) = delete;
    // Built in place in a block its map moves by pointer: nothing moves a core.
    TextIndexCore(TextIndexCore&&) = delete;
    TextIndexCore& operator=(TextIndexCore&&) = delete;
    // The table goes first (it points at the keys), then the long keys'
    // blocks, then the records.
    ~TextIndexCore() {
        table_.clear();
        for (u32 slot = 0; slot < slot_end_; ++slot) {
            TextRecord& record = records_.at(slot);
            if (record.next == text_slot_in_use) erase_text_record(blocks_, record, text_no_slot);
        }
    }

    [[nodiscard]] usize count() const noexcept { return table_.size(); }
    [[nodiscard]] u32 slot_end() const noexcept { return slot_end_; }

    // bytes[0, length); `bytes` may be null when length is 0.
    [[nodiscard]] Found find(const char* const bytes, const u32 length) const noexcept {
        const u64 hash = hash_of(bytes, length);
        return table_.find(hash, Probe{.core = this, .bytes = bytes, .length = length, .reversed = reversed64(hash)});
    }

    [[nodiscard]] Inserted insert(const char* const bytes, const u32 length) noexcept {
        const u64 hash = hash_of(bytes, length);
        const Probe probe{.core = this, .bytes = bytes, .length = length, .reversed = reversed64(hash)};
        const Found found = table_.find(hash, probe);
        if (found.found) return Inserted{.outcome = Insertion::present, .value = found.value};
        const bool reused = erased_head_ != text_no_slot;
        u32 slot = slot_end_;
        u32 next_erased = text_no_slot;
        if (reused) {
            slot = erased_head_;
            next_erased = records_.at(slot).next;
        } else {
            if (slot_end_ >= index_key_limit) return Inserted{};
            if (!records_.reach(slot_end_)) return Inserted{};
        }
        // The key's own copy, in the record or a block the record owns: the
        // overflow map may point at it.
        TextRecord& record = records_.at(slot);
        if (!fill_text_record(blocks_, record, bytes, length)) return Inserted{};
        const Probe stored{.core = this, .bytes = text_bytes(record), .length = length, .reversed = probe.reversed};
        if (!table_.insert_absent(hash, slot, stored)) {
            // The long key's block goes back, and the record is an erased
            // slot's again, linked where it was (or it is past slot_end).
            erase_text_record(blocks_, record, next_erased);
            return Inserted{};
        }
        if (reused) {
            erased_head_ = next_erased;
        } else {
            slot_end_ += 1;
        }
        return Inserted{.outcome = Insertion::inserted, .value = slot};
    }

    [[nodiscard]] Found erase(const char* const bytes, const u32 length) noexcept {
        const u64 hash = hash_of(bytes, length);
        const Found removed =
            table_.erase(hash, Probe{.core = this, .bytes = bytes, .length = length, .reversed = reversed64(hash)});
        if (!removed.found) return Found{};
        // The entry is out of the table and the overflow map, so nothing
        // points at the bytes.
        erase_text_record(blocks_, records_.at(removed.value), erased_head_);
        erased_head_ = removed.value;
        return removed;
    }

    [[nodiscard]] bool slot_in_use(const u32 slot) const noexcept {
        if (slot >= slot_end_) return false;
        return records_.at(slot).next == text_slot_in_use;
    }
    // Requirement: slot_in_use(slot). The key's bytes (null when empty) and
    // their count.
    [[nodiscard]] const char* key_bytes(const u32 slot) const noexcept { return text_bytes(records_.at(slot)); }
    [[nodiscard]] u32 key_length(const u32 slot) const noexcept { return records_.at(slot).length; }

private:
    // A text key's probe: these bytes against a slot's.
    struct Probe final {
        const TextIndexCore* core = nullptr;
        const char* bytes = nullptr;
        u32 length = 0;
        u64 reversed = 0;

        [[nodiscard]] bool same(const u32 slot) const noexcept {
            const TextRecord& record = (*core).records_.at(slot);
            if (record.length != length) return false;
            if (length == 0) return true;
            return std::memcmp(text_bytes(record), bytes, length) == 0;
        }
        [[nodiscard]] TextOverflowKey overflow_query() const noexcept {
            return TextOverflowKey{
                .reversed = reversed, .bytes = length == 0 ? nullptr : byte_view<const u8>(bytes), .length = length};
        }
        [[nodiscard]] TextOverflowKey overflow_key() const noexcept { return overflow_query(); }
    };

    [[nodiscard]] static u64 hash_of(const char* const bytes, const u32 length) noexcept {
        if (length == 0) return hash_bytes(nullptr, 0);
        return hash_bytes(byte_view<const u8>(bytes), length);
    }

    [[no_unique_address]] Blocks blocks_{};
    LinearTable<TextOrder, index_cell_capacity, index_split_load, index_first_level, Blocks> table_{};
    LogSegments<TextRecord, index_record_level, Blocks> records_{};
    u32 slot_end_{0};
    u32 erased_head_{text_no_slot};
};

} // namespace stxlib::stx_hash
