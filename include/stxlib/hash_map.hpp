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
// tests/hash_map_tests.cpp compares both indexes with a model;
// tests/stx_hash/linear_table_test.cpp enumerates the table underneath.

#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"

namespace stxlib {

// A key's slot, when the index holds the key.
struct HashSlot final {
    bool found{false};
    u32 slot{0};
};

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

} // namespace stxlib
