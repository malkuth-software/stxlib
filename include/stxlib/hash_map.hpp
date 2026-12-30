#pragma once

// HashIndex and HashTextIndex: hash maps from a key to a slot, with a
// stated bound on every operation for every set of keys (owner,
// 2026-12-01: an in-house hash map, "fast, solid, reliable, with bounded
// worst case behavior", on the allocator's two-level structure).
//
// The compiled facades over stx_hash's table (src/algorithms/stx_hash/
// linear_table.hpp; its templates stay private to STXlib, the FrozenMap
// precedent). An index maps each key it holds to a slot: a small number it
// assigns when the key is inserted and takes back when the key is erased.
// A caller keeps whatever belongs to the key in storage of its own,
// indexed by slot.
//
// Two key types:
// - HashIndex: u64 keys (numbers, identities, handles);
// - HashTextIndex: text keys (well-formed UTF-8, copied in; a key may hold
//   zero bytes and may be empty).
//
// Slots. A slot is below slot_end(), which only grows (clear() returns it
// to 0). Slots are dense: the index gives an erased key's slot to a later
// key before it makes a new one. A key keeps its slot until it is erased.
//
// Bounds. No operation's work depends on how many keys the index holds,
// except through the height of an ordered map that holds the keys of
// overfull cells (a logarithm, and usually not consulted at all):
// - find: one cell of two cache lines; from a full cell that lacks the
//   key, one descent of that map;
// - insert: a find, one write, and at most one cell split;
// - erase: a find, and at most one entry brought back from that map.
// Growth never rebuilds the index and never moves an entry to make room:
// one cell splits at a time. Keys chosen to collide cost the descent, never
// a scan. clear() and destruction are linear. The allocator's own cost for
// a new block is the one cost outside these bounds.
//
// Determinism: the hash functions are fixed, so two runs that make the
// same calls build the same index and assign the same slots.
//
// Failure. insert reports `refused` when storage cannot be had or the
// index holds key_limit keys; nothing has changed then. No call fails fast.
//
// Storage: everything comes from STXlib's allocator. A moved-from index is
// empty. Execution: one writer, or any number of readers and no writer.
//
// HashMap<Value> and HashTextMap<Value> (below) are the typed maps: an
// index, and one Value a slot in storage that never moves, so a pointer to
// a value stays good until that key is erased or the map is cleared, moved
// from or destroyed (what std::unordered_map promises of its elements).
// They iterate by slot: 0 .. slot_end() - 1, skipping slots not in use,
// which is the same order for the same calls in every run.
//
// tests/hash_map_tests.cpp compares both indexes with a model;
// tests/stx_hash/linear_table_test.cpp enumerates the table underneath.

#include "stxlib/casts.hpp"
#include "stxlib/detail/construct.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/optional.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

// A key's slot, when the index holds the key.
struct HashSlot final {
    bool found{false};
    u32 slot{0};
};

namespace detail {
struct LiveSlotAccess;
} // namespace detail

// A slot that holds a value (state-machine audit H1): made only by the
// map's own walk (first_live, next_live, live), so value_at reads no slot
// that is ended or was never made. Valid until that slot's key is erased
// or the map is cleared; it names a slot of the map that made it.
class LiveSlot final {
public:
    [[nodiscard]] constexpr u32 index() const noexcept { return slot_; }

private:
    friend struct detail::LiveSlotAccess;
    explicit constexpr LiveSlot(const u32 slot) noexcept : slot_(slot) {}
    u32 slot_;
};

namespace detail {
// The maps' one way to make a LiveSlot.
struct LiveSlotAccess final {
    [[nodiscard]] static constexpr LiveSlot make(const u32 slot) noexcept { return LiveSlot(slot); }
    // The first slot in use at or after `from`, of `index`'s slots.
    template <typename Index>
    [[nodiscard]] static Optional<LiveSlot> scan(const Index& index, u32 from) noexcept {
        const u32 end = index.slot_end();
        for (; from < end; ++from) {
            if (index.slot_in_use(from)) return Optional<LiveSlot>::of(LiveSlot(from));
        }
        return Optional<LiveSlot>::none();
    }
};
} // namespace detail

enum class HashInsertion : u8 {
    inserted,
    // The key was there; `slot` is the slot it has.
    present,
    // Storage could not be had, or the index is full; nothing changed.
    refused,
};

struct HashInserted final {
    HashInsertion outcome{HashInsertion::refused};
    u32 slot{0};
};

class HashIndex final {
public:
    static constexpr usize key_limit = 0xfffffffe;

    // The empty index.
    HashIndex() noexcept = default;
    HashIndex(HashIndex&& other) noexcept;
    HashIndex& operator=(HashIndex&& other) noexcept;
    HashIndex(const HashIndex&) = delete;
    HashIndex& operator=(const HashIndex&) = delete;
    ~HashIndex();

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
    // Takes every key out and gives back every block.
    void clear() noexcept;

    // Whether `slot` holds a key now.
    [[nodiscard]] bool slot_in_use(u32 slot) const noexcept;
    // The key in `slot`; 0 for a slot not in use.
    [[nodiscard]] u64 key_at(u32 slot) const noexcept;

private:
    // The private table and slot ledger, on memory::allocate; null until
    // the first insertion.
    void* state_{nullptr};
};

class HashTextIndex final {
public:
    static constexpr usize key_limit = 0xfffffffe;
    // A key's bytes are counted in 32 bits.
    static constexpr usize key_bytes_limit = 0xffffffff;

    // The empty index.
    HashTextIndex() noexcept = default;
    HashTextIndex(HashTextIndex&& other) noexcept;
    HashTextIndex& operator=(HashTextIndex&& other) noexcept;
    HashTextIndex(const HashTextIndex&) = delete;
    HashTextIndex& operator=(const HashTextIndex&) = delete;
    ~HashTextIndex();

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

    // Whether `slot` holds a key now.
    [[nodiscard]] bool slot_in_use(u32 slot) const noexcept;
    // The key in `slot`, borrowed from the index until that key is erased
    // or the index is cleared, moved from or destroyed. Empty for a slot
    // not in use.
    [[nodiscard]] TextView key_at(u32 slot) const& noexcept;
    TextView key_at(u32 slot) const&& = delete;

private:
    void* state_{nullptr};
};

namespace detail {

// One Value a slot, in segments that never move (the index's own rule:
// segment 0 holds slots 0 .. 63, and segment s >= 1 holds slots
// 2^(s+5) .. 2^(s+6) - 1). A slot's record is written when the slot first
// holds a value, and every slot below the index's slot_end() has held one.
template <typename Value>
class HashSlotValues final {
public:
    HashSlotValues() noexcept = default;
    HashSlotValues(HashSlotValues&& other) noexcept {
        for (u32 segment = 0; segment < segment_slots; ++segment) {
            segments_[segment] = other.segments_[segment];
            other.segments_[segment] = nullptr;
        }
    }
    HashSlotValues(const HashSlotValues&) = delete;
    HashSlotValues& operator=(const HashSlotValues&) = delete;
    HashSlotValues& operator=(HashSlotValues&&) = delete;
    // The owner ends the values first (end_values): this only gives the
    // segments back.
    ~HashSlotValues() { release(); }

    // Makes `slot` reachable. False when its segment cannot be had.
    [[nodiscard]] bool reach(const u32 slot) noexcept {
        const u32 segment = segment_of(slot);
        if (segments_[segment] != nullptr) return true;
        const u32 level = segment == 0 ? first_level : first_level + segment - 1;
        const usize most = ~usize{0} / sizeof(Record);
        if ((most >> level) == 0) return false;
        void* const block = memory::allocate((usize{1} << level) * sizeof(Record), alignof(Record));
        if (block == nullptr) return false;
        segments_[segment] = static_cast<Record*>(block);
        return true;
    }

    template <typename... Arguments>
    Value* begin_value(const u32 slot, Arguments&&... arguments) noexcept {
        Record& record = at(slot);
        record.live = true;
        return construct<Value>(storage_slot(record.storage, 0), static_cast<Arguments&&>(arguments)...);
    }
    void end_value(const u32 slot) noexcept {
        Record& record = at(slot);
        (*storage_object(record.storage, 0)).~Value();
        record.live = false;
    }
    // Ends every live value below `slot_end`.
    void end_values(const u32 slot_end) noexcept {
        for (u32 slot = 0; slot < slot_end; ++slot) {
            if (at(slot).live) end_value(slot);
        }
    }
    [[nodiscard]] Value* value(const u32 slot) const noexcept { return storage_object(at(slot).storage, 0); }

    void release() noexcept {
        for (u32 segment = 0; segment < segment_slots; ++segment) {
            if (segments_[segment] != nullptr) memory::release(segments_[segment]);
            segments_[segment] = nullptr;
        }
    }

    void take(HashSlotValues& other) noexcept {
        for (u32 segment = 0; segment < segment_slots; ++segment) {
            segments_[segment] = other.segments_[segment];
            other.segments_[segment] = nullptr;
        }
    }

private:
    struct Record final {
        bool live;
        StorageFor<Value, 1> storage;
    };

    static constexpr u32 first_level = 6;
    static constexpr u32 segment_slots = 32 - first_level + 1;

    [[nodiscard]] static u32 top_bit(const u32 slot) noexcept { return 31U - static_cast<u32>(__builtin_clz(slot)); }
    [[nodiscard]] static u32 segment_of(const u32 slot) noexcept {
        if (slot < (u32{1} << first_level)) return 0;
        return top_bit(slot) - first_level + 1;
    }
    [[nodiscard]] Record& at(const u32 slot) const noexcept {
        if (slot < (u32{1} << first_level)) return segments_[0][slot];
        const u32 top = top_bit(slot);
        return segments_[top - first_level + 1][slot - (u32{1} << top)];
    }

    Record* segments_[segment_slots]{};
};

} // namespace detail

// What an insertion gives: the key's value (the new one, or the one it
// already had), and whether it was inserted. `value` is null when the
// insertion was refused; nothing has changed then.
template <typename Value>
struct HashPut final {
    Value* value{nullptr};
    bool inserted{false};
};

// u64 keys to Values. A Value is constructed in place and never moved.
template <typename Value>
class HashMap final {
public:
    HashMap() noexcept = default;
    HashMap(HashMap&& other) noexcept
        : index_(static_cast<HashIndex&&>(other.index_)), values_(static_cast<detail::HashSlotValues<Value>&&>(other.values_)) {}
    HashMap& operator=(HashMap&& other) noexcept {
        if (this == &other) return *this;
        // The source is taken first: it may live in one of this map's
        // values, which the clear below ends, and nothing reads it after.
        HashMap taken(static_cast<HashMap&&>(other));
        clear();
        index_ = static_cast<HashIndex&&>(taken.index_);
        values_.take(taken.values_);
        return *this;
    }
    HashMap(const HashMap&) = delete;
    HashMap& operator=(const HashMap&) = delete;
    ~HashMap() { values_.end_values(index_.slot_end()); }

    [[nodiscard]] usize count() const noexcept { return index_.count(); }
    [[nodiscard]] bool empty() const noexcept { return index_.count() == 0; }

    // The key's value, or null. Borrowed from the map until the key is
    // erased or the map is cleared, moved from or destroyed.
    [[nodiscard]] Value* find(const u64 key) & noexcept {
        const HashSlot slot = index_.find(key);
        return slot.found ? values_.value(slot.slot) : nullptr;
    }
    [[nodiscard]] const Value* find(const u64 key) const& noexcept {
        const HashSlot slot = index_.find(key);
        return slot.found ? values_.value(slot.slot) : nullptr;
    }
    Value* find(u64 key) && = delete;
    [[nodiscard]] bool contains(const u64 key) const noexcept { return index_.find(key).found; }

    // Constructs a Value from `arguments` for the key, unless it has one.
    template <typename... Arguments>
    [[nodiscard]] HashPut<Value> insert(const u64 key, Arguments&&... arguments) & noexcept {
        // The slot the index may assign is reachable before it assigns it.
        if (!values_.reach(index_.slot_end())) return HashPut<Value>{};
        const HashInserted put = index_.insert(key);
        if (put.outcome == HashInsertion::refused) return HashPut<Value>{};
        if (put.outcome == HashInsertion::present) return HashPut<Value>{.value = values_.value(put.slot), .inserted = false};
        Value* const made = values_.begin_value(put.slot, static_cast<Arguments&&>(arguments)...);
        return HashPut<Value>{.value = made, .inserted = true};
    }

    // Ends the key's value; whether the key was there.
    bool erase(const u64 key) noexcept {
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

    // Iteration by slot: from first_live(), each next_live(at), reading
    // key_at(at) and value_at(at).
    [[nodiscard]] u32 slot_end() const noexcept { return index_.slot_end(); }
    [[nodiscard]] bool slot_in_use(const u32 slot) const noexcept { return index_.slot_in_use(slot); }
    [[nodiscard]] Optional<LiveSlot> first_live() const noexcept { return detail::LiveSlotAccess::scan(index_, 0); }
    [[nodiscard]] Optional<LiveSlot> next_live(const LiveSlot at) const noexcept {
        return detail::LiveSlotAccess::scan(index_, at.index() + 1U);
    }
    [[nodiscard]] u64 key_at(const LiveSlot at) const noexcept { return index_.key_at(at.index()); }
    [[nodiscard]] u64 key_at(const u32 slot) const noexcept { return index_.key_at(slot); }
    [[nodiscard]] Value& value_at(const LiveSlot at) & noexcept { return *values_.value(at.index()); }
    [[nodiscard]] const Value& value_at(const LiveSlot at) const& noexcept { return *values_.value(at.index()); }

private:
    HashIndex index_;
    detail::HashSlotValues<Value> values_;
};

// Text keys (copied in) to Values. A Value is constructed in place and
// never moved.
template <typename Value>
class HashTextMap final {
public:
    HashTextMap() noexcept = default;
    HashTextMap(HashTextMap&& other) noexcept
        : index_(static_cast<HashTextIndex&&>(other.index_)),
          values_(static_cast<detail::HashSlotValues<Value>&&>(other.values_)) {}
    HashTextMap& operator=(HashTextMap&& other) noexcept {
        if (this == &other) return *this;
        // The source is taken first: it may live in one of this map's
        // values, which the clear below ends, and nothing reads it after.
        HashTextMap taken(static_cast<HashTextMap&&>(other));
        clear();
        index_ = static_cast<HashTextIndex&&>(taken.index_);
        values_.take(taken.values_);
        return *this;
    }
    HashTextMap(const HashTextMap&) = delete;
    HashTextMap& operator=(const HashTextMap&) = delete;
    ~HashTextMap() { values_.end_values(index_.slot_end()); }

    [[nodiscard]] usize count() const noexcept { return index_.count(); }
    [[nodiscard]] bool empty() const noexcept { return index_.count() == 0; }

    [[nodiscard]] Value* find(const TextView key) & noexcept {
        const HashSlot slot = index_.find(key);
        return slot.found ? values_.value(slot.slot) : nullptr;
    }
    [[nodiscard]] const Value* find(const TextView key) const& noexcept {
        const HashSlot slot = index_.find(key);
        return slot.found ? values_.value(slot.slot) : nullptr;
    }
    Value* find(TextView key) && = delete;
    [[nodiscard]] bool contains(const TextView key) const noexcept { return index_.find(key).found; }

    template <typename... Arguments>
    [[nodiscard]] HashPut<Value> insert(const TextView key, Arguments&&... arguments) & noexcept {
        if (!values_.reach(index_.slot_end())) return HashPut<Value>{};
        const HashInserted put = index_.insert(key);
        if (put.outcome == HashInsertion::refused) return HashPut<Value>{};
        if (put.outcome == HashInsertion::present) return HashPut<Value>{.value = values_.value(put.slot), .inserted = false};
        Value* const made = values_.begin_value(put.slot, static_cast<Arguments&&>(arguments)...);
        return HashPut<Value>{.value = made, .inserted = true};
    }

    bool erase(const TextView key) noexcept {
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

    [[nodiscard]] u32 slot_end() const noexcept { return index_.slot_end(); }
    [[nodiscard]] bool slot_in_use(const u32 slot) const noexcept { return index_.slot_in_use(slot); }
    [[nodiscard]] Optional<LiveSlot> first_live() const noexcept { return detail::LiveSlotAccess::scan(index_, 0); }
    [[nodiscard]] Optional<LiveSlot> next_live(const LiveSlot at) const noexcept {
        return detail::LiveSlotAccess::scan(index_, at.index() + 1U);
    }
    // Borrowed from the map until that key is erased.
    [[nodiscard]] TextView key_at(const LiveSlot at) const& noexcept { return index_.key_at(at.index()); }
    [[nodiscard]] TextView key_at(const u32 slot) const& noexcept { return index_.key_at(slot); }
    [[nodiscard]] Value& value_at(const LiveSlot at) & noexcept { return *values_.value(at.index()); }
    [[nodiscard]] const Value& value_at(const LiveSlot at) const& noexcept { return *values_.value(at.index()); }

private:
    HashTextIndex index_;
    detail::HashSlotValues<Value> values_;
};

} // namespace stxlib
