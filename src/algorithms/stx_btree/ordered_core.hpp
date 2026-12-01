#pragma once

// The ordered indexes behind OrderedIndex and OrderedTextIndex
// (include/stxlib/ordered_map.hpp), as templates over their storage, so
// that tests can refuse it (tests/stx_hash/index_refusal_test.cpp). The
// facades (src/algorithms/ordered_map.cpp) instantiate them on
// stx_hash::MemoryBlocks.
//
// An index is the single-threaded B-tree map (unsync_map.hpp; audited in
// proofs/stx_btree_graph.md), which maps a key to a slot, and the slot
// ledger of the hash indexes (stx_hash/index_core.hpp): slot_end, and a
// list of erased slots threaded through one record a slot, in LogSegments,
// so no record moves. A text key in the tree is a view of bytes its record
// holds (stx_hash/text_record.hpp), in FrozenTextMap's key encoding
// (text_view_key.hpp).
//
// Order of an insertion: pick the slot (the first erased one, or a new one
// whose record is first made reachable); for text, find, then copy the key
// into the record or a block; insert into the tree; only then take the
// slot. A refusal at any step leaves the ledger as it was and gives back a
// long key's block.
//
// Walks (first, last, at_or_after, after, before) are one descent each and
// keep nothing between calls.

#include "algorithms/stx_btree/text_view_key.hpp"
#include "algorithms/stx_btree/unsync_map.hpp"
#include "algorithms/stx_hash/index_core.hpp"
#include "algorithms/stx_hash/linear_table.hpp"
#include "algorithms/stx_hash/log_segments.hpp"
#include "algorithms/stx_hash/text_record.hpp"
#include "stxlib/types.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

namespace stxlib::stx_btree {

template <typename Blocks>
class OrderedIntegerCore final {
public:
    using Tree = unsync::BBTreeMap<std::uint64_t, std::uint32_t, Blocks>;
    using Found = stx_hash::Found;
    using Inserted = stx_hash::Inserted;

    OrderedIntegerCore() noexcept = default;
    explicit OrderedIntegerCore(const Blocks& blocks) noexcept : tree_(blocks), records_(blocks) {}
    OrderedIntegerCore(const OrderedIntegerCore&) = delete;
    OrderedIntegerCore& operator=(const OrderedIntegerCore&) = delete;
    // Built in place in a block its map moves by pointer: nothing moves a core.
    OrderedIntegerCore(OrderedIntegerCore&&) = delete;
    OrderedIntegerCore& operator=(OrderedIntegerCore&&) = delete;
    ~OrderedIntegerCore() = default;

    [[nodiscard]] usize count() const noexcept { return tree_.size(); }
    [[nodiscard]] u32 slot_end() const noexcept { return slot_end_; }

    [[nodiscard]] Found find(const u64 key) const noexcept {
        const std::uint32_t* const stored = tree_.find(static_cast<std::uint64_t>(key));
        if (stored == nullptr) return Found{};
        return Found{.found = true, .value = static_cast<u32>(*stored)};
    }

    [[nodiscard]] Inserted insert(const u64 key) noexcept {
        const bool reused = erased_head_ != stx_hash::text_no_slot;
        u32 slot = slot_end_;
        if (reused) {
            slot = erased_head_;
        } else if (slot_end_ >= stx_hash::index_key_limit || !records_.reach(slot_end_)) {
            // No slot to offer: the key may still be there.
            const Found present = find(key);
            if (present.found) return Inserted{.outcome = stx_hash::Insertion::present, .value = present.value};
            return Inserted{};
        }
        // One descent for a new key: the tree takes the slot unless the key
        // is there. No slot has been taken from the ledger yet.
        const bool placed = tree_.try_insert(static_cast<std::uint64_t>(key), static_cast<std::uint32_t>(slot));
        if (!placed) {
            // A page that could not be had (no entry changed), or the key is there.
            if (tree_.out_of_memory()) return Inserted{};
            const Found present = find(key);
            return Inserted{.outcome = stx_hash::Insertion::present, .value = present.value};
        }
        if (reused) {
            erased_head_ = records_.at(slot).next;
        } else {
            slot_end_ += 1;
        }
        records_.at(slot) = stx_hash::IntegerRecord{.key = key, .next = stx_hash::text_slot_in_use};
        return Inserted{.outcome = stx_hash::Insertion::inserted, .value = slot};
    }

    [[nodiscard]] Found erase(const u64 key) noexcept {
        const std::optional<typename Tree::Entry> removed = tree_.remove(static_cast<std::uint64_t>(key));
        if (!removed.has_value()) return Found{};
        const u32 slot = static_cast<u32>((*removed).value);
        records_.at(slot) = stx_hash::IntegerRecord{.key = 0, .next = erased_head_};
        erased_head_ = slot;
        return Found{.found = true, .value = slot};
    }

    [[nodiscard]] bool slot_in_use(const u32 slot) const noexcept {
        if (slot >= slot_end_) return false;
        return records_.at(slot).next == stx_hash::text_slot_in_use;
    }
    // Requirement: slot_in_use(slot).
    [[nodiscard]] u64 key_at(const u32 slot) const noexcept { return records_.at(slot).key; }

    [[nodiscard]] Found first() const noexcept { return at(tree_.begin()); }
    [[nodiscard]] Found last() const noexcept {
        if (tree_.empty()) return Found{};
        typename Tree::Iterator position = tree_.end();
        --position;
        return at(position);
    }
    [[nodiscard]] Found at_or_after(const u64 key) const noexcept {
        return at(tree_.lower_bound(static_cast<std::uint64_t>(key)));
    }
    [[nodiscard]] Found after(const u64 key) const noexcept {
        if (key == ~u64{0}) return Found{};
        return at_or_after(key + 1);
    }
    [[nodiscard]] Found before(const u64 key) const noexcept {
        if (tree_.empty()) return Found{};
        typename Tree::Iterator position = tree_.lower_bound(static_cast<std::uint64_t>(key));
        if (position == tree_.begin()) return Found{};
        --position;
        return at(position);
    }

private:
    [[nodiscard]] Found at(const typename Tree::Iterator& position) const noexcept {
        if (position == tree_.end()) return Found{};
        const typename Tree::EntryView entry = *position;
        return Found{.found = true, .value = static_cast<u32>(entry.value)};
    }

    Tree tree_{};
    stx_hash::LogSegments<stx_hash::IntegerRecord, stx_hash::index_record_level, Blocks> records_{};
    u32 slot_end_{0};
    u32 erased_head_{stx_hash::text_no_slot};
};

template <typename Blocks>
class OrderedTextCore final {
public:
    using Tree = unsync::BBTreeMap<std::string_view, std::uint32_t, Blocks>;
    using Found = stx_hash::Found;
    using Inserted = stx_hash::Inserted;
    using TextRecord = stx_hash::TextRecord;

    OrderedTextCore() noexcept = default;
    explicit OrderedTextCore(const Blocks& blocks) noexcept : blocks_(blocks), tree_(blocks), records_(blocks) {}
    OrderedTextCore(const OrderedTextCore&) = delete;
    OrderedTextCore& operator=(const OrderedTextCore&) = delete;
    // Built in place in a block its map moves by pointer: nothing moves a core.
    OrderedTextCore(OrderedTextCore&&) = delete;
    OrderedTextCore& operator=(OrderedTextCore&&) = delete;
    // The tree goes first (its keys are views of the records' bytes), then
    // the long keys' blocks, then the records.
    ~OrderedTextCore() {
        tree_.clear();
        for (u32 slot = 0; slot < slot_end_; ++slot) {
            TextRecord& record = records_.at(slot);
            if (record.next == stx_hash::text_slot_in_use) {
                stx_hash::erase_text_record(blocks_, record, stx_hash::text_no_slot);
            }
        }
    }

    [[nodiscard]] usize count() const noexcept { return tree_.size(); }
    [[nodiscard]] u32 slot_end() const noexcept { return slot_end_; }

    // bytes[0, length); `bytes` may be null when length is 0.
    [[nodiscard]] Found find(const char* const bytes, const u32 length) const noexcept {
        const std::uint32_t* const stored = tree_.find(view_of(bytes, length));
        if (stored == nullptr) return Found{};
        return Found{.found = true, .value = static_cast<u32>(*stored)};
    }

    [[nodiscard]] Inserted insert(const char* const bytes, const u32 length) noexcept {
        const Found present = find(bytes, length);
        if (present.found) return Inserted{.outcome = stx_hash::Insertion::present, .value = present.value};
        const bool reused = erased_head_ != stx_hash::text_no_slot;
        u32 slot = slot_end_;
        u32 next_erased = stx_hash::text_no_slot;
        if (reused) {
            slot = erased_head_;
            next_erased = records_.at(slot).next;
        } else {
            if (slot_end_ >= stx_hash::index_key_limit) return Inserted{};
            if (!records_.reach(slot_end_)) return Inserted{};
        }
        // The key's own copy, in the record or a block the record owns: the
        // tree's key is a view of it.
        TextRecord& record = records_.at(slot);
        if (!stx_hash::fill_text_record(blocks_, record, bytes, length)) return Inserted{};
        const bool placed = tree_.try_insert(view_of(stx_hash::text_bytes(record), length), static_cast<std::uint32_t>(slot));
        if (!placed) {
            // The long key's block goes back, and the record is an erased
            // slot's again, linked where it was (or it is past slot_end).
            stx_hash::erase_text_record(blocks_, record, next_erased);
            return Inserted{};
        }
        if (reused) {
            erased_head_ = next_erased;
        } else {
            slot_end_ += 1;
        }
        return Inserted{.outcome = stx_hash::Insertion::inserted, .value = slot};
    }

    [[nodiscard]] Found erase(const char* const bytes, const u32 length) noexcept {
        const std::optional<typename Tree::Entry> removed = tree_.remove(view_of(bytes, length));
        if (!removed.has_value()) return Found{};
        const u32 slot = static_cast<u32>((*removed).value);
        // The key is out of the tree, so nothing points at its bytes.
        stx_hash::erase_text_record(blocks_, records_.at(slot), erased_head_);
        erased_head_ = slot;
        return Found{.found = true, .value = slot};
    }

    [[nodiscard]] bool slot_in_use(const u32 slot) const noexcept {
        if (slot >= slot_end_) return false;
        return records_.at(slot).next == stx_hash::text_slot_in_use;
    }
    // Requirement: slot_in_use(slot). The key's bytes (null when empty) and
    // their count.
    [[nodiscard]] const char* key_bytes(const u32 slot) const noexcept { return stx_hash::text_bytes(records_.at(slot)); }
    [[nodiscard]] u32 key_length(const u32 slot) const noexcept { return records_.at(slot).length; }

    [[nodiscard]] Found first() const noexcept { return at(tree_.begin()); }
    [[nodiscard]] Found last() const noexcept {
        if (tree_.empty()) return Found{};
        typename Tree::Iterator position = tree_.end();
        --position;
        return at(position);
    }
    [[nodiscard]] Found at_or_after(const char* const bytes, const u32 length) const noexcept {
        return at(tree_.lower_bound(view_of(bytes, length)));
    }
    [[nodiscard]] Found after(const char* const bytes, const u32 length) const noexcept {
        const std::string_view query = view_of(bytes, length);
        typename Tree::Iterator position = tree_.lower_bound(query);
        if (position == tree_.end()) return Found{};
        const typename Tree::EntryView entry = *position;
        if (entry.key == query) ++position;
        return at(position);
    }
    [[nodiscard]] Found before(const char* const bytes, const u32 length) const noexcept {
        if (tree_.empty()) return Found{};
        typename Tree::Iterator position = tree_.lower_bound(view_of(bytes, length));
        if (position == tree_.begin()) return Found{};
        --position;
        return at(position);
    }

private:
    [[nodiscard]] static std::string_view view_of(const char* const bytes, const u32 length) noexcept {
        if (length == 0) return std::string_view();
        return std::string_view(bytes, length);
    }
    [[nodiscard]] Found at(const typename Tree::Iterator& position) const noexcept {
        if (position == tree_.end()) return Found{};
        const typename Tree::EntryView entry = *position;
        return Found{.found = true, .value = static_cast<u32>(entry.value)};
    }

    [[no_unique_address]] Blocks blocks_{};
    Tree tree_{};
    stx_hash::LogSegments<TextRecord, stx_hash::index_record_level, Blocks> records_{};
    u32 slot_end_{0};
    u32 erased_head_{stx_hash::text_no_slot};
};

} // namespace stxlib::stx_btree
