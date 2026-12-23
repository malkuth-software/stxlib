// HashIndex and HashTextIndex (include/stxlib/hash_map.hpp): the compiled
// facades over stx_hash's indexes (src/algorithms/stx_hash/index_core.hpp:
// the two-level table and a slot ledger), on STXlib's allocator. Each
// facade holds its index behind one pointer, made at the first insertion.

#include "stxlib/hash_map.hpp"

#include "algorithms/stx_hash/index_core.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/tracing_marks.hpp"

#include <new>

namespace stxlib {

namespace {

using IntegerCore = stx_hash::IntegerIndexCore<stx_hash::MemoryBlocks>;
using TextCore = stx_hash::TextIndexCore<stx_hash::MemoryBlocks>;

static_assert(HashIndex::key_limit == stx_hash::index_key_limit && HashTextIndex::key_limit == stx_hash::index_key_limit,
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
// HashIndex.
// ---------------------------------------------------------------------------

HashIndex::HashIndex(HashIndex&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }

HashIndex& HashIndex::operator=(HashIndex&& other) noexcept {
    if (this == &other) return *this;
    void* const taken = other.state_;
    other.state_ = nullptr;
    void* const previous = state_;
    state_ = taken;
    destroy_integer_core(previous);
    return *this;
}

HashIndex::~HashIndex() { destroy_integer_core(state_); }

usize HashIndex::count() const noexcept {
    if (state_ == nullptr) return 0;
    return (*integer_core(state_)).count();
}

u32 HashIndex::slot_end() const noexcept {
    if (state_ == nullptr) return 0;
    return (*integer_core(state_)).slot_end();
}

HashSlot HashIndex::find(const u64 key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*integer_core(state_)).find(key));
}

STXLIB_UNTRACED HashInserted HashIndex::insert(const u64 key) noexcept {
    if (state_ == nullptr) {
        void* const block = memory::allocate(sizeof(IntegerCore), alignof(IntegerCore));
        if (block == nullptr) return HashInserted{};
        ::new (block) IntegerCore();
        state_ = block;
    }
    return inserted_of((*integer_core(state_)).insert(key));
}

HashSlot HashIndex::erase(const u64 key) noexcept {
    if (state_ == nullptr) return HashSlot{};
    return slot_of((*integer_core(state_)).erase(key));
}

void HashIndex::clear() noexcept {
    destroy_integer_core(state_);
    state_ = nullptr;
}

bool HashIndex::slot_in_use(const u32 slot) const noexcept {
    if (state_ == nullptr) return false;
    return (*integer_core(state_)).slot_in_use(slot);
}

u64 HashIndex::key_at(const u32 slot) const noexcept {
    if (!slot_in_use(slot)) return 0;
    return (*integer_core(state_)).key_at(slot);
}

// ---------------------------------------------------------------------------
// HashTextIndex.
// ---------------------------------------------------------------------------

HashTextIndex::HashTextIndex(HashTextIndex&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }

HashTextIndex& HashTextIndex::operator=(HashTextIndex&& other) noexcept {
    if (this == &other) return *this;
    void* const taken = other.state_;
    other.state_ = nullptr;
    void* const previous = state_;
    state_ = taken;
    destroy_text_core(previous);
    return *this;
}

HashTextIndex::~HashTextIndex() { destroy_text_core(state_); }

usize HashTextIndex::count() const noexcept {
    if (state_ == nullptr) return 0;
    return (*text_core(state_)).count();
}

u32 HashTextIndex::slot_end() const noexcept {
    if (state_ == nullptr) return 0;
    return (*text_core(state_)).slot_end();
}

HashSlot HashTextIndex::find(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    return slot_of((*text_core(state_)).find(key.data(), static_cast<u32>(key.count())));
}

HashInserted HashTextIndex::insert(const TextView key) noexcept {
    if (key.count() > key_bytes_limit) return HashInserted{};
    if (state_ == nullptr) {
        void* const block = memory::allocate(sizeof(TextCore), alignof(TextCore));
        if (block == nullptr) return HashInserted{};
        ::new (block) TextCore();
        state_ = block;
    }
    return inserted_of((*text_core(state_)).insert(key.data(), static_cast<u32>(key.count())));
}

HashSlot HashTextIndex::erase(const TextView key) noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    return slot_of((*text_core(state_)).erase(key.data(), static_cast<u32>(key.count())));
}

void HashTextIndex::clear() noexcept {
    destroy_text_core(state_);
    state_ = nullptr;
}

bool HashTextIndex::slot_in_use(const u32 slot) const noexcept {
    if (state_ == nullptr) return false;
    return (*text_core(state_)).slot_in_use(slot);
}

TextView HashTextIndex::key_at(const u32 slot) const& noexcept {
    if (!slot_in_use(slot)) return TextView();
    const TextCore& core = *text_core(state_);
    const u32 length = core.key_length(slot);
    if (length == 0) return TextView();
    return detail::TextViewAccess::adopt_validated(core.key_bytes(slot), length);
}

} // namespace stxlib
