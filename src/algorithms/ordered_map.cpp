// OrderedIndex and OrderedTextIndex (include/stxlib/ordered_map.hpp): the
// compiled facades over stx_btree's ordered indexes (src/algorithms/
// stx_btree/ordered_core.hpp: the single-threaded B-tree map and a slot
// ledger), on STXlib's allocator. Each facade holds its index behind one
// pointer, made at the first insertion.

#include "stxlib/ordered_map.hpp"

#include "algorithms/stx_btree/ordered_core.hpp"
#include "algorithms/stx_hash/linear_table.hpp"
#include "stxlib/memory.hpp"

#include <new>

namespace stxlib {

namespace {

using IntegerCore = stx_btree::OrderedIntegerCore<stx_hash::MemoryBlocks>;
using TextCore = stx_btree::OrderedTextCore<stx_hash::MemoryBlocks>;

static_assert(OrderedIndex::key_limit == stx_hash::index_key_limit && OrderedTextIndex::key_limit == stx_hash::index_key_limit,
              "the facades state the cores' limit");

[[nodiscard]] IntegerCore* integer_core(void* const state) noexcept {
    return static_cast<IntegerCore*>(state);
}

[[nodiscard]] TextCore* text_core(void* const state) noexcept {
    return static_cast<TextCore*>(state);
}

void destroy_integer_core(void* const state) noexcept {
    if (state == nullptr) return;
    (*integer_core(state)).~IntegerCore();
    memory::release(state);
}

void destroy_text_core(void* const state) noexcept {
    if (state == nullptr) return;
    (*text_core(state)).~TextCore();
    memory::release(state);
}

[[nodiscard]] HashSlot slot_of(const stx_hash::Found found) noexcept {
    return HashSlot{.found = found.found, .slot = found.value};
}

[[nodiscard]] HashInserted inserted_of(const stx_hash::Inserted inserted) noexcept {
    if (inserted.outcome == stx_hash::Insertion::inserted) {
        return HashInserted{.outcome = HashInsertion::inserted, .slot = inserted.value};
    }
    if (inserted.outcome == stx_hash::Insertion::present) {
        return HashInserted{.outcome = HashInsertion::present, .slot = inserted.value};
    }
    return HashInserted{};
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
    destroy_integer_core(previous);
    return *this;
}

OrderedIndex::~OrderedIndex() { destroy_integer_core(state_); }

usize OrderedIndex::count() const noexcept {
    if (state_ == nullptr) return 0;
    return (*integer_core(state_)).count();
}

u32 OrderedIndex::slot_end() const noexcept {
    if (state_ == nullptr) return 0;
    return (*integer_core(state_)).slot_end();
}

HashSlot OrderedIndex::find(const u64 key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*integer_core(state_)).find(key));
}

HashInserted OrderedIndex::insert(const u64 key) noexcept {
    if (state_ == nullptr) {
        void* const block = memory::allocate(sizeof(IntegerCore), alignof(IntegerCore));
        if (block == nullptr) return HashInserted{};
        ::new (block) IntegerCore();
        state_ = block;
    }
    return inserted_of((*integer_core(state_)).insert(key));
}

HashSlot OrderedIndex::erase(const u64 key) noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*integer_core(state_)).erase(key));
}

void OrderedIndex::clear() noexcept {
    destroy_integer_core(state_);
    state_ = nullptr;
}

bool OrderedIndex::slot_in_use(const u32 slot) const noexcept {
    if (state_ == nullptr) return false;
    return (*integer_core(state_)).slot_in_use(slot);
}

u64 OrderedIndex::key_at(const u32 slot) const noexcept {
    if (!slot_in_use(slot)) return 0;
    return (*integer_core(state_)).key_at(slot);
}

HashSlot OrderedIndex::first() const noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*integer_core(state_)).first());
}

HashSlot OrderedIndex::last() const noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*integer_core(state_)).last());
}

HashSlot OrderedIndex::at_or_after(const u64 key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*integer_core(state_)).at_or_after(key));
}

HashSlot OrderedIndex::after(const u64 key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*integer_core(state_)).after(key));
}

HashSlot OrderedIndex::before(const u64 key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*integer_core(state_)).before(key));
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
    destroy_text_core(previous);
    return *this;
}

OrderedTextIndex::~OrderedTextIndex() { destroy_text_core(state_); }

usize OrderedTextIndex::count() const noexcept {
    if (state_ == nullptr) return 0;
    return (*text_core(state_)).count();
}

u32 OrderedTextIndex::slot_end() const noexcept {
    if (state_ == nullptr) return 0;
    return (*text_core(state_)).slot_end();
}

HashSlot OrderedTextIndex::find(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    return slot_of((*text_core(state_)).find(key.data(), static_cast<u32>(key.count())));
}

HashInserted OrderedTextIndex::insert(const TextView key) noexcept {
    if (key.count() > key_bytes_limit) return HashInserted{};
    if (state_ == nullptr) {
        void* const block = memory::allocate(sizeof(TextCore), alignof(TextCore));
        if (block == nullptr) return HashInserted{};
        ::new (block) TextCore();
        state_ = block;
    }
    return inserted_of((*text_core(state_)).insert(key.data(), static_cast<u32>(key.count())));
}

HashSlot OrderedTextIndex::erase(const TextView key) noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    return slot_of((*text_core(state_)).erase(key.data(), static_cast<u32>(key.count())));
}

void OrderedTextIndex::clear() noexcept {
    destroy_text_core(state_);
    state_ = nullptr;
}

bool OrderedTextIndex::slot_in_use(const u32 slot) const noexcept {
    if (state_ == nullptr) return false;
    return (*text_core(state_)).slot_in_use(slot);
}

TextView OrderedTextIndex::key_at(const u32 slot) const& noexcept {
    if (!slot_in_use(slot)) return TextView();
    const TextCore& core = *text_core(state_);
    const u32 length = core.key_length(slot);
    if (length == 0) return TextView();
    return detail::TextViewAccess::adopt_validated(core.key_bytes(slot), length);
}

HashSlot OrderedTextIndex::first() const noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*text_core(state_)).first());
}

HashSlot OrderedTextIndex::last() const noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*text_core(state_)).last());
}

HashSlot OrderedTextIndex::at_or_after(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    return slot_of((*text_core(state_)).at_or_after(key.data(), static_cast<u32>(key.count())));
}

HashSlot OrderedTextIndex::after(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    return slot_of((*text_core(state_)).after(key.data(), static_cast<u32>(key.count())));
}

HashSlot OrderedTextIndex::before(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    return slot_of((*text_core(state_)).before(key.data(), static_cast<u32>(key.count())));
}

} // namespace stxlib
