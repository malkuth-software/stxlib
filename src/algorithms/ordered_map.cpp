// OrderedIndex and OrderedTextIndex (include/stxlib/ordered_map.hpp): the
// compiled facades over stx_btree's single-threaded map (src/algorithms/
// stx_btree/unsync_map.hpp), audited in proofs/stx_btree_graph.md.
//
// Each index is the tree, which maps a key to a slot, and the slot ledger
// hash_map.cpp describes: the slots ever made, and a list of the erased
// ones threaded through a record per slot, in LogSegments, so no record
// moves. The text index's tree keys are views of key bytes its records own
// (in the record for a short key, else one block a key: text_record.hpp),
// with FrozenTextMap's key encoding (stx_btree/text_view_key.hpp: eight
// bytes of each key in a leaf's windows, and its length as a tag).
//
// Order of an insertion: find; take a slot; for text, copy the key into a
// block; insert into the tree. A refusal at any step gives back what the
// earlier steps took.

#include "stxlib/ordered_map.hpp"

#include "algorithms/stx_btree/unsync_map.hpp"
#include "algorithms/stx_hash/linear_table.hpp"
#include "algorithms/stx_hash/log_segments.hpp"
#include "algorithms/stx_btree/text_view_key.hpp"
#include "algorithms/stx_hash/text_record.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/memory.hpp"

#include <cstdint>
#include <cstring>
#include <new>
#include <optional>
#include <string_view>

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

using TextTree = stx_btree::unsync::BBTreeMap<std::string_view, std::uint32_t, Blocks>;
using stx_hash::TextRecord;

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
        TextRecord& record = (*typed).records.at(slot);
        if (record.next == stx_hash::text_slot_in_use) stx_hash::erase_text_record(record, no_slot);
    }
    (*typed).~TextState();
    memory::release(state);
}

// The tree's name for these bytes.
[[nodiscard]] std::string_view tree_key(const char* const bytes, const usize length) noexcept {
    if (length == 0) return std::string_view();
    return std::string_view(bytes, length);
}

[[nodiscard]] HashSlot slot_at(const TextTree& tree, const TextTree::Iterator& at) noexcept {
    if (at == tree.end()) return HashSlot{};
    const TextTree::EntryView entry = *at;
    return HashSlot{.found = true, .slot = static_cast<u32>(entry.value)};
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
    const bool reused = state.erased_head != no_slot;
    u32 slot = state.slot_end;
    if (reused) {
        slot = state.erased_head;
    } else if (static_cast<usize>(state.slot_end) >= key_limit || !state.records.reach(state.slot_end)) {
        // No slot to offer: the key may still be there.
        const std::uint32_t* const stored = state.tree.find(static_cast<std::uint64_t>(key));
        if (stored != nullptr) return HashInserted{.outcome = HashInsertion::present, .slot = static_cast<u32>(*stored)};
        return HashInserted{};
    }
    // One descent for a new key: the tree takes the slot unless the key is
    // there. No slot has been taken from the ledger yet.
    const bool placed = state.tree.try_insert(static_cast<std::uint64_t>(key), static_cast<std::uint32_t>(slot));
    if (!placed) {
        // A page that could not be had (nothing changed), or the key is there.
        if (state.tree.out_of_memory()) return HashInserted{};
        const std::uint32_t* const stored = state.tree.find(static_cast<std::uint64_t>(key));
        return HashInserted{.outcome = HashInsertion::present, .slot = static_cast<u32>(*stored)};
    }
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
    u32 next_erased = no_slot;
    if (reused) {
        slot = state.erased_head;
        next_erased = state.records.at(slot).next;
    } else {
        if (static_cast<usize>(state.slot_end) >= key_limit) return HashInserted{};
        if (!state.records.reach(state.slot_end)) return HashInserted{};
    }
    // The key's own copy, in the record or a block the record owns: the
    // tree's key is a view of it.
    TextRecord& record = state.records.at(slot);
    const u32 length = static_cast<u32>(key.count());
    if (!stx_hash::fill_text_record(record, key.data(), length)) return HashInserted{};
    const bool placed = state.tree.try_insert(tree_key(stx_hash::text_bytes(record), length), static_cast<std::uint32_t>(slot));
    if (!placed) {
        // Back on the erased list where it was, or past slot_end again.
        stx_hash::erase_text_record(record, next_erased);
        return HashInserted{};
    }
    if (reused) {
        state.erased_head = next_erased;
    } else {
        state.slot_end += 1;
    }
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
    stx_hash::erase_text_record(state.records.at(slot), state.erased_head);
    state.erased_head = slot;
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
    return state.records.at(slot).next == stx_hash::text_slot_in_use;
}

TextView OrderedTextIndex::key_at(const u32 slot) const& noexcept {
    if (!slot_in_use(slot)) return TextView();
    const TextRecord& record = (*text_state(state_)).records.at(slot);
    if (record.length == 0) return TextView();
    return detail::TextViewAccess::adopt_validated(stx_hash::text_bytes(record), record.length);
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
    const std::string_view query = tree_key(key.data(), key.count());
    TextTree::Iterator at = tree.lower_bound(query);
    if (at == tree.end()) return HashSlot{};
    const TextTree::EntryView entry = *at;
    if (entry.key == query) ++at;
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
