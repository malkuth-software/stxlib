// OrderedIndex and OrderedTextIndex (include/stxlib/ordered_map.hpp): the
// compiled facades over stx_btree's single-threaded map (src/algorithms/
// stx_btree/unsync_map.hpp), audited in proofs/stx_btree_graph.md.
//
// Each index is the tree, which maps a key to a slot, and the slot ledger
// hash_map.cpp describes: the slots ever made, and a list of the erased
// ones threaded through a record per slot, in LogSegments, so no record
// moves. The text index's tree keys point at key bytes its records own
// (one block a key), as the text hash index's overflow keys do. A text key
// in the tree is stx_hash's TextOverflowKey with a zero hash: eight zero
// bytes, then the key's bytes, so the order is the bytes' order (the tree
// records the eight bytes once, as what every key shares).
//
// Order of an insertion: find; take a slot; for text, copy the key into a
// block; insert into the tree. A refusal at any step gives back what the
// earlier steps took.

#include "stxlib/ordered_map.hpp"

#include "algorithms/stx_btree/unsync_map.hpp"
#include "algorithms/stx_hash/linear_table.hpp"
#include "algorithms/stx_hash/log_segments.hpp"
#include "algorithms/stx_hash/text_order.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/memory.hpp"

#include <cstdint>
#include <cstring>
#include <new>
#include <optional>

namespace stxlib {

namespace {

using Blocks = stx_hash::MemoryBlocks;

// Slot records start as one segment of 64.
constexpr u32 record_level = 6;
// The end of the list of erased slots.
constexpr u32 no_slot = 0xffffffffU;
// A record's `next` while its slot holds a key.
constexpr u32 slot_in_use_mark = 0xfffffffeU;

// ---------------------------------------------------------------------------
// OrderedIndex.
// ---------------------------------------------------------------------------

using IntegerTree = stx_btree::unsync::BBTreeMap<std::uint64_t, std::uint32_t, Blocks>;

struct IntegerRecord final {
    u64 key;
    u32 next;
};

struct IntegerState final {
    IntegerTree tree;
    stx_hash::LogSegments<IntegerRecord, record_level, Blocks> records;
    u32 slot_end = 0;
    u32 erased_head = no_slot;
};

[[nodiscard]] IntegerState* integer_state(void* const state) noexcept {
    return static_cast<IntegerState*>(state);
}

void destroy_integer_state(void* const state) noexcept {
    if (state == nullptr) return;
    IntegerState* const typed = integer_state(state);
    (*typed).~IntegerState();
    memory::release(state);
}

[[nodiscard]] HashSlot slot_at(const IntegerTree& tree, const IntegerTree::Iterator& at) noexcept {
    if (at == tree.end()) return HashSlot{};
    const IntegerTree::EntryView entry = *at;
    return HashSlot{.found = true, .slot = static_cast<u32>(entry.value)};
}

// ---------------------------------------------------------------------------
// OrderedTextIndex.
// ---------------------------------------------------------------------------

using TextTree = stx_btree::unsync::BBTreeMap<stx_hash::TextOverflowKey, std::uint32_t, Blocks>;

// One slot's key: its bytes (a block of its own; null for the empty key)
// and their count. `next` is slot_in_use_mark, or the next erased slot.
struct TextRecord final {
    char* bytes;
    u32 length;
    u32 next;
};

struct TextState final {
    TextTree tree;
    stx_hash::LogSegments<TextRecord, record_level, Blocks> records;
    u32 slot_end = 0;
    u32 erased_head = no_slot;
};

[[nodiscard]] TextState* text_state(void* const state) noexcept {
    return static_cast<TextState*>(state);
}

void destroy_text_state(void* const state) noexcept {
    if (state == nullptr) return;
    TextState* const typed = text_state(state);
    for (u32 slot = 0; slot < (*typed).slot_end; ++slot) {
        const TextRecord& record = (*typed).records.at(slot);
        if (record.next == slot_in_use_mark && record.bytes != nullptr) memory::release(record.bytes);
    }
    (*typed).~TextState();
    memory::release(state);
}

// The tree's name for these bytes.
[[nodiscard]] stx_hash::TextOverflowKey tree_key(const char* const bytes, const usize length) noexcept {
    return stx_hash::TextOverflowKey{
        .reversed = 0, .bytes = length == 0 ? nullptr : byte_view<const u8>(bytes), .length = static_cast<u32>(length)};
}

[[nodiscard]] bool same_bytes(const stx_hash::TextOverflowKey& a, const stx_hash::TextOverflowKey& b) noexcept {
    if (a.length != b.length) return false;
    if (a.length == 0) return true;
    return std::memcmp(a.bytes, b.bytes, a.length) == 0;
}

[[nodiscard]] HashSlot slot_at(const TextTree& tree, const TextTree::Iterator& at) noexcept {
    if (at == tree.end()) return HashSlot{};
    const TextTree::EntryView entry = *at;
    return HashSlot{.found = true, .slot = static_cast<u32>(entry.value)};
}

void put_on_erased_list(TextState& state, const u32 slot) noexcept {
    state.records.at(slot) = TextRecord{.bytes = nullptr, .length = 0, .next = state.erased_head};
    state.erased_head = slot;
}

} // namespace

// ---------------------------------------------------------------------------
// OrderedIndex.
// ---------------------------------------------------------------------------

OrderedIndex::OrderedIndex(OrderedIndex&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }

OrderedIndex& OrderedIndex::operator=(OrderedIndex&& other) noexcept {
    if (this == &other) return *this;
    void* const taken = other.state_;
    other.state_ = nullptr;
    void* const previous = state_;
    state_ = taken;
    destroy_integer_state(previous);
    return *this;
}

OrderedIndex::~OrderedIndex() { destroy_integer_state(state_); }

usize OrderedIndex::count() const noexcept {
    if (state_ == nullptr) return 0;
    return (*integer_state(state_)).tree.size();
}

u32 OrderedIndex::slot_end() const noexcept {
    if (state_ == nullptr) return 0;
    return (*integer_state(state_)).slot_end;
}

HashSlot OrderedIndex::find(const u64 key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    const IntegerState& state = *integer_state(state_);
    const std::uint32_t* const stored = state.tree.find(static_cast<std::uint64_t>(key));
    if (stored == nullptr) return HashSlot{};
    return HashSlot{.found = true, .slot = static_cast<u32>(*stored)};
}

HashInserted OrderedIndex::insert(const u64 key) noexcept {
    if (state_ == nullptr) {
        void* const block = memory::allocate(sizeof(IntegerState), alignof(IntegerState));
        if (block == nullptr) return HashInserted{};
        ::new (block) IntegerState();
        state_ = block;
    }
    IntegerState& state = *integer_state(state_);
    const std::uint32_t* const stored = state.tree.find(static_cast<std::uint64_t>(key));
    if (stored != nullptr) return HashInserted{.outcome = HashInsertion::present, .slot = static_cast<u32>(*stored)};
    const bool reused = state.erased_head != no_slot;
    u32 slot = state.slot_end;
    if (reused) {
        slot = state.erased_head;
    } else {
        if (static_cast<usize>(state.slot_end) >= key_limit) return HashInserted{};
        if (!state.records.reach(state.slot_end)) return HashInserted{};
    }
    // The key is absent, so a false here is a page that could not be had:
    // the tree holds what it held, and no slot has been taken yet.
    const bool placed = state.tree.try_insert(static_cast<std::uint64_t>(key), static_cast<std::uint32_t>(slot));
    if (!placed) return HashInserted{};
    if (reused) {
        state.erased_head = state.records.at(slot).next;
    } else {
        state.slot_end += 1;
    }
    state.records.at(slot) = IntegerRecord{.key = key, .next = slot_in_use_mark};
    return HashInserted{.outcome = HashInsertion::inserted, .slot = slot};
}

HashSlot OrderedIndex::erase(const u64 key) noexcept {
    if (state_ == nullptr) return HashSlot{};
    IntegerState& state = *integer_state(state_);
    const std::optional<IntegerTree::Entry> removed = state.tree.remove(static_cast<std::uint64_t>(key));
    if (!removed.has_value()) return HashSlot{};
    const u32 slot = static_cast<u32>((*removed).value);
    state.records.at(slot) = IntegerRecord{.key = 0, .next = state.erased_head};
    state.erased_head = slot;
    return HashSlot{.found = true, .slot = slot};
}

void OrderedIndex::clear() noexcept {
    destroy_integer_state(state_);
    state_ = nullptr;
}

bool OrderedIndex::slot_in_use(const u32 slot) const noexcept {
    if (state_ == nullptr) return false;
    const IntegerState& state = *integer_state(state_);
    if (slot >= state.slot_end) return false;
    return state.records.at(slot).next == slot_in_use_mark;
}

u64 OrderedIndex::key_at(const u32 slot) const noexcept {
    if (!slot_in_use(slot)) return 0;
    return (*integer_state(state_)).records.at(slot).key;
}

HashSlot OrderedIndex::first() const noexcept {
    if (state_ == nullptr) return HashSlot{};
    const IntegerTree& tree = (*integer_state(state_)).tree;
    return slot_at(tree, tree.begin());
}

HashSlot OrderedIndex::last() const noexcept {
    if (state_ == nullptr) return HashSlot{};
    const IntegerTree& tree = (*integer_state(state_)).tree;
    if (tree.empty()) return HashSlot{};
    IntegerTree::Iterator at = tree.end();
    --at;
    return slot_at(tree, at);
}

HashSlot OrderedIndex::at_or_after(const u64 key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    const IntegerTree& tree = (*integer_state(state_)).tree;
    return slot_at(tree, tree.lower_bound(static_cast<std::uint64_t>(key)));
}

HashSlot OrderedIndex::after(const u64 key) const noexcept {
    if (key == ~u64{0}) return HashSlot{};
    return at_or_after(key + 1);
}

HashSlot OrderedIndex::before(const u64 key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    const IntegerTree& tree = (*integer_state(state_)).tree;
    if (tree.empty()) return HashSlot{};
    IntegerTree::Iterator at = tree.lower_bound(static_cast<std::uint64_t>(key));
    if (at == tree.begin()) return HashSlot{};
    --at;
    return slot_at(tree, at);
}

// ---------------------------------------------------------------------------
// OrderedTextIndex.
// ---------------------------------------------------------------------------

OrderedTextIndex::OrderedTextIndex(OrderedTextIndex&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }

OrderedTextIndex& OrderedTextIndex::operator=(OrderedTextIndex&& other) noexcept {
    if (this == &other) return *this;
    void* const taken = other.state_;
    other.state_ = nullptr;
    void* const previous = state_;
    state_ = taken;
    destroy_text_state(previous);
    return *this;
}

OrderedTextIndex::~OrderedTextIndex() { destroy_text_state(state_); }

usize OrderedTextIndex::count() const noexcept {
    if (state_ == nullptr) return 0;
    return (*text_state(state_)).tree.size();
}

u32 OrderedTextIndex::slot_end() const noexcept {
    if (state_ == nullptr) return 0;
    return (*text_state(state_)).slot_end;
}

HashSlot OrderedTextIndex::find(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    const TextState& state = *text_state(state_);
    const std::uint32_t* const stored = state.tree.find(tree_key(key.data(), key.count()));
    if (stored == nullptr) return HashSlot{};
    return HashSlot{.found = true, .slot = static_cast<u32>(*stored)};
}

HashInserted OrderedTextIndex::insert(const TextView key) noexcept {
    if (key.count() > key_bytes_limit) return HashInserted{};
    if (state_ == nullptr) {
        void* const block = memory::allocate(sizeof(TextState), alignof(TextState));
        if (block == nullptr) return HashInserted{};
        ::new (block) TextState();
        state_ = block;
    }
    TextState& state = *text_state(state_);
    const std::uint32_t* const stored = state.tree.find(tree_key(key.data(), key.count()));
    if (stored != nullptr) return HashInserted{.outcome = HashInsertion::present, .slot = static_cast<u32>(*stored)};
    const bool reused = state.erased_head != no_slot;
    u32 slot = state.slot_end;
    if (reused) {
        slot = state.erased_head;
    } else {
        if (static_cast<usize>(state.slot_end) >= key_limit) return HashInserted{};
        if (!state.records.reach(state.slot_end)) return HashInserted{};
    }
    // The key's own copy, which its record owns and the tree points at.
    char* copy = nullptr;
    if (key.count() != 0) {
        copy = static_cast<char*>(memory::allocate(key.count(), 1));
        if (copy == nullptr) return HashInserted{};
        std::memcpy(copy, key.data(), key.count());
    }
    const bool placed = state.tree.try_insert(tree_key(copy, key.count()), static_cast<std::uint32_t>(slot));
    if (!placed) {
        if (copy != nullptr) memory::release(copy);
        return HashInserted{};
    }
    if (reused) {
        state.erased_head = state.records.at(slot).next;
    } else {
        state.slot_end += 1;
    }
    state.records.at(slot) = TextRecord{.bytes = copy, .length = static_cast<u32>(key.count()), .next = slot_in_use_mark};
    return HashInserted{.outcome = HashInsertion::inserted, .slot = slot};
}

HashSlot OrderedTextIndex::erase(const TextView key) noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    TextState& state = *text_state(state_);
    const std::optional<TextTree::Entry> removed = state.tree.remove(tree_key(key.data(), key.count()));
    if (!removed.has_value()) return HashSlot{};
    const u32 slot = static_cast<u32>((*removed).value);
    // The key is out of the tree, so nothing points at its bytes.
    char* const bytes = state.records.at(slot).bytes;
    if (bytes != nullptr) memory::release(bytes);
    put_on_erased_list(state, slot);
    return HashSlot{.found = true, .slot = slot};
}

void OrderedTextIndex::clear() noexcept {
    destroy_text_state(state_);
    state_ = nullptr;
}

bool OrderedTextIndex::slot_in_use(const u32 slot) const noexcept {
    if (state_ == nullptr) return false;
    const TextState& state = *text_state(state_);
    if (slot >= state.slot_end) return false;
    return state.records.at(slot).next == slot_in_use_mark;
}

TextView OrderedTextIndex::key_at(const u32 slot) const& noexcept {
    if (!slot_in_use(slot)) return TextView();
    const TextRecord& record = (*text_state(state_)).records.at(slot);
    if (record.length == 0) return TextView();
    return detail::TextViewAccess::adopt_validated(record.bytes, record.length);
}

HashSlot OrderedTextIndex::first() const noexcept {
    if (state_ == nullptr) return HashSlot{};
    const TextTree& tree = (*text_state(state_)).tree;
    return slot_at(tree, tree.begin());
}

HashSlot OrderedTextIndex::last() const noexcept {
    if (state_ == nullptr) return HashSlot{};
    const TextTree& tree = (*text_state(state_)).tree;
    if (tree.empty()) return HashSlot{};
    TextTree::Iterator at = tree.end();
    --at;
    return slot_at(tree, at);
}

HashSlot OrderedTextIndex::at_or_after(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    const TextTree& tree = (*text_state(state_)).tree;
    return slot_at(tree, tree.lower_bound(tree_key(key.data(), key.count())));
}

HashSlot OrderedTextIndex::after(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    const TextTree& tree = (*text_state(state_)).tree;
    const stx_hash::TextOverflowKey query = tree_key(key.data(), key.count());
    TextTree::Iterator at = tree.lower_bound(query);
    if (at == tree.end()) return HashSlot{};
    const TextTree::EntryView entry = *at;
    if (same_bytes(entry.key, query)) ++at;
    return slot_at(tree, at);
}

HashSlot OrderedTextIndex::before(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    const TextTree& tree = (*text_state(state_)).tree;
    if (tree.empty()) return HashSlot{};
    TextTree::Iterator at = tree.lower_bound(tree_key(key.data(), key.count()));
    if (at == tree.begin()) return HashSlot{};
    --at;
    return slot_at(tree, at);
}

} // namespace stxlib
