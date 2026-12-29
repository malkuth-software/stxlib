#pragma once

// OrderedIndex and OrderedTextIndex: mutable ordered maps from a key to a
// slot (owner, 2026-12-01: a mutable ordered map on the stx_btree that
// FrozenMap sits beside, "fast, solid, reliable, with bounded worst case
// behavior").
//
// The compiled facades over stx_btree's single-threaded B-tree map
// (src/algorithms/stx_btree/unsync_map.hpp; its templates stay private to
// STXlib). As HashIndex does (hash_map.hpp, whose result types these calls
// share), an index gives each key a slot when it is inserted and takes it
// back when the key is erased; slots are dense and a key keeps its slot.
//
// Two key types:
// - OrderedIndex: u64 keys in numeric order;
// - OrderedTextIndex: text keys (well-formed UTF-8, copied in; a key may
//   hold zero bytes and may be empty) in byte order, which is code point
//   order.
//
// Walking in order. first, last, at_or_after, after and before each answer
// with one descent and keep nothing between calls, so a walk stays good
// while keys are inserted and erased around it:
//     for (HashSlot at = index.first(); at.found; at = index.after(index.key_at(at.slot)))
//
// Bounds (proofs/stx_btree_graph.md, the audit of 2026-12-01). Every call
// here but clear() and destruction reads a number of nodes bounded by the
// tree's height h, at most 12 for 2^32 keys: find and the walks about h,
// and an insertion or a removal that splits or merges up to the root about
// 100 h^2 at worst. Nothing is linear in the number of keys.
//
// Determinism: two runs that make the same calls build the same tree and
// assign the same slots.
//
// Failure. insert reports `refused` when storage cannot be had or the
// index holds key_limit keys; no key or slot has changed then. No call
// fails fast.
//
// Storage: everything comes from STXlib's allocator. A moved-from index is
// empty. Execution: one writer, or any number of readers and no writer.
//
// OrderedMap<Value> and OrderedTextMap<Value> (below) are the typed maps:
// an index and one Value a slot in storage that never moves.
//
// tests/ordered_map_tests.cpp compares the indexes and the typed maps with
// a model; tests/stx_btree/unsync_map_exhaustive_test.cpp enumerates the
// tree underneath at the boundaries of its fill rule.

#include "stxlib/hash_map.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

class OrderedIndex final {
public:
    static constexpr usize key_limit = 0xfffffffe;

    // The empty index.
    OrderedIndex() noexcept = default;
    OrderedIndex(OrderedIndex&& other) noexcept;
    OrderedIndex& operator=(OrderedIndex&& other) noexcept;
    OrderedIndex(const OrderedIndex&) = delete;
    OrderedIndex& operator=(const OrderedIndex&) = delete;
    ~OrderedIndex();

    [[nodiscard]] usize count() const noexcept;
    [[nodiscard]] bool empty() const noexcept { return count() == 0; }
    // Every slot in use is below this.
    [[nodiscard]] u32 slot_end() const noexcept;

    [[nodiscard]] HashSlot find(u64 key) const noexcept;
    [[nodiscard]] bool contains(u64 key) const noexcept { return find(key).found; }
    // Gives the key a slot unless it has one.
    [[nodiscard]] HashInserted insert(u64 key) noexcept;
    // Takes the key out; the slot it had, when it was there.
    [[nodiscard]] HashSlot erase(u64 key) noexcept;
    void clear() noexcept;

    [[nodiscard]] bool slot_in_use(u32 slot) const noexcept;
    // The key in `slot`; 0 for a slot not in use.
    [[nodiscard]] u64 key_at(u32 slot) const noexcept;

    // The slot of the least key, and of the greatest.
    [[nodiscard]] HashSlot first() const noexcept;
    [[nodiscard]] HashSlot last() const noexcept;
    // The slot of the least key not below `key`; above `key`; and of the
    // greatest key below `key`.
    [[nodiscard]] HashSlot at_or_after(u64 key) const noexcept;
    [[nodiscard]] HashSlot after(u64 key) const noexcept;
    [[nodiscard]] HashSlot before(u64 key) const noexcept;

private:
    void* state_{nullptr};
};

class OrderedTextIndex final {
public:
    static constexpr usize key_limit = 0xfffffffe;
    static constexpr usize key_bytes_limit = 0xffffffff;

    // The empty index.
    OrderedTextIndex() noexcept = default;
    OrderedTextIndex(OrderedTextIndex&& other) noexcept;
    OrderedTextIndex& operator=(OrderedTextIndex&& other) noexcept;
    OrderedTextIndex(const OrderedTextIndex&) = delete;
    OrderedTextIndex& operator=(const OrderedTextIndex&) = delete;
    ~OrderedTextIndex();

    [[nodiscard]] usize count() const noexcept;
    [[nodiscard]] bool empty() const noexcept { return count() == 0; }
    [[nodiscard]] u32 slot_end() const noexcept;

    [[nodiscard]] HashSlot find(TextView key) const noexcept;
    [[nodiscard]] bool contains(TextView key) const noexcept { return find(key).found; }
    // Copies the key in and gives it a slot, unless it has one. Refused
    // also for a key longer than key_bytes_limit.
    [[nodiscard]] HashInserted insert(TextView key) noexcept;
    [[nodiscard]] HashSlot erase(TextView key) noexcept;
    void clear() noexcept;

    [[nodiscard]] bool slot_in_use(u32 slot) const noexcept;
    // The key in `slot`, borrowed from the index until that key is erased
    // or the index is cleared, moved from or destroyed. Empty for a slot
    // not in use.
    [[nodiscard]] TextView key_at(u32 slot) const& noexcept;
    TextView key_at(u32 slot) const&& = delete;

    [[nodiscard]] HashSlot first() const noexcept;
    [[nodiscard]] HashSlot last() const noexcept;
    [[nodiscard]] HashSlot at_or_after(TextView key) const noexcept;
    [[nodiscard]] HashSlot after(TextView key) const noexcept;
    [[nodiscard]] HashSlot before(TextView key) const noexcept;

private:
    void* state_{nullptr};
};

namespace detail {

// The typed ordered map over an index: `Key` is u64 (OrderedIndex) or
// TextView (OrderedTextIndex), both what the calls take and what key_at
// gives.
template <typename Index, typename Key, typename Value>
class OrderedSlotMap final {
public:
    OrderedSlotMap() noexcept = default;
    OrderedSlotMap(OrderedSlotMap&& other) noexcept
        : index_(static_cast<Index&&>(other.index_)), values_(static_cast<HashSlotValues<Value>&&>(other.values_)) {}
    OrderedSlotMap& operator=(OrderedSlotMap&& other) noexcept {
        if (this == &other) return *this;
        // The source is taken first: it may live in one of this map's
        // values, which the clear below ends, and nothing reads it after.
        OrderedSlotMap taken(static_cast<OrderedSlotMap&&>(other));
        clear();
        index_ = static_cast<Index&&>(taken.index_);
        values_.take(taken.values_);
        return *this;
    }
    OrderedSlotMap(const OrderedSlotMap&) = delete;
    OrderedSlotMap& operator=(const OrderedSlotMap&) = delete;
    ~OrderedSlotMap() { values_.end_values(index_.slot_end()); }

    [[nodiscard]] usize count() const noexcept { return index_.count(); }
    [[nodiscard]] bool empty() const noexcept { return index_.count() == 0; }

    // The key's value, or null. Borrowed from the map until the key is
    // erased or the map is cleared, moved from or destroyed.
    [[nodiscard]] Value* find(const Key key) & noexcept {
        const HashSlot slot = index_.find(key);
        return slot.found ? values_.value(slot.slot) : nullptr;
    }
    [[nodiscard]] const Value* find(const Key key) const& noexcept {
        const HashSlot slot = index_.find(key);
        return slot.found ? values_.value(slot.slot) : nullptr;
    }
    Value* find(Key key) && = delete;
    [[nodiscard]] bool contains(const Key key) const noexcept { return index_.find(key).found; }

    // Constructs a Value from `arguments` for the key, unless it has one.
    template <typename... Arguments>
    [[nodiscard]] HashPut<Value> insert(const Key key, Arguments&&... arguments) & noexcept {
        // The slot the index may assign is reachable before it assigns it.
        if (!values_.reach(index_.slot_end())) return HashPut<Value>{};
        const HashInserted put = index_.insert(key);
        if (put.outcome == HashInsertion::refused) return HashPut<Value>{};
        if (put.outcome == HashInsertion::present) return HashPut<Value>{.value = values_.value(put.slot), .inserted = false};
        Value* const made = values_.begin_value(put.slot, static_cast<Arguments&&>(arguments)...);
        return HashPut<Value>{.value = made, .inserted = true};
    }

    // Ends the key's value; whether the key was there.
    bool erase(const Key key) noexcept {
        const HashSlot slot = index_.erase(key);
        if (!slot.found) return false;
        values_.end_value(slot.slot);
        return true;
    }

    void clear() noexcept {
        values_.end_values(index_.slot_end());
        values_.release();
        index_.clear();
    }

    // Walking in key order: each call is one descent, and a walk stays good
    // while the map changes.
    //     for (HashSlot at = map.first(); at.found; at = map.after(map.key_at(at.slot)))
    [[nodiscard]] HashSlot first() const noexcept { return index_.first(); }
    [[nodiscard]] HashSlot last() const noexcept { return index_.last(); }
    [[nodiscard]] HashSlot at_or_after(const Key key) const noexcept { return index_.at_or_after(key); }
    [[nodiscard]] HashSlot after(const Key key) const noexcept { return index_.after(key); }
    [[nodiscard]] HashSlot before(const Key key) const noexcept { return index_.before(key); }

    [[nodiscard]] u32 slot_end() const noexcept { return index_.slot_end(); }
    [[nodiscard]] bool slot_in_use(const u32 slot) const noexcept { return index_.slot_in_use(slot); }
    // The slot of a found walk position (first, after, ...): none when
    // `at` found nothing (state-machine audit H1).
    [[nodiscard]] static Optional<LiveSlot> live(const HashSlot at) noexcept {
        if (!at.found) return Optional<LiveSlot>::none();
        return Optional<LiveSlot>::of(LiveSlotAccess::make(at.slot));
    }
    // For text, borrowed from the map until that key is erased.
    [[nodiscard]] Key key_at(const LiveSlot at) const& noexcept { return index_.key_at(at.index()); }
    [[nodiscard]] Key key_at(const u32 slot) const& noexcept { return index_.key_at(slot); }
    [[nodiscard]] Value& value_at(const LiveSlot at) & noexcept { return *values_.value(at.index()); }
    [[nodiscard]] const Value& value_at(const LiveSlot at) const& noexcept { return *values_.value(at.index()); }

private:
    Index index_;
    HashSlotValues<Value> values_;
};

} // namespace detail

// u64 keys, in numeric order, to Values that never move.
template <typename Value>
using OrderedMap = detail::OrderedSlotMap<OrderedIndex, u64, Value>;

// Text keys (copied in), in byte order, to Values that never move.
template <typename Value>
using OrderedTextMap = detail::OrderedSlotMap<OrderedTextIndex, TextView, Value>;

} // namespace stxlib
