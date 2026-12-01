// HashIndex and HashTextIndex (include/stxlib/hash_map.hpp): the compiled
// facades over stx_hash's two-level table (src/algorithms/stx_hash/
// linear_table.hpp, text_order.hpp).
//
// Each index is the table, which maps a key's hash to a slot, and a slot
// ledger: the slots ever made (slot_end), and a list of the erased ones
// threaded through a record per slot. The records live in LogSegments, so
// they never move: the text index's overflow keys point at key bytes its
// records own, and those bytes are one block a key, never moved either.
//
// Order of an insertion (both indexes): find; take a slot (an erased one,
// or a new one whose record is first made reachable); for text, copy the
// key into a block; add the entry to the table. A refusal at any step
// gives back what the earlier steps took, so a refused insertion leaves
// the index as it was. The table itself may have grown its first segment:
// that holds no entry and changes no answer.

#include "stxlib/hash_map.hpp"

#include "algorithms/stx_hash/linear_table.hpp"
#include "algorithms/stx_hash/log_segments.hpp"
#include "algorithms/stx_hash/text_order.hpp"
#include "algorithms/stx_hash/text_record.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/memory.hpp"

#include <cstring>
#include <new>

namespace stxlib {

namespace {

using Blocks = stx_hash::MemoryBlocks;

// The production shape (linear_table.hpp, Table64): ten entries a cell,
// a split past four a cell, four cells to start.
constexpr u32 cell_capacity = 10;
constexpr u32 split_load = 4;
constexpr u32 first_level = 2;
// Slot records start as one segment of 64.
constexpr u32 record_level = 6;

// The end of the list of erased slots.
constexpr u32 no_slot = 0xffffffffU;
// A record's `next` while its slot holds a key.
constexpr u32 slot_in_use_mark = 0xfffffffeU;

// A slot taken for an insertion, and how to give it back.
struct TakenSlot final {
    bool taken = false;
    u32 slot = 0;
    // Made now (slot_end is raised when the insertion stands), or reused
    // from the erased list.
    bool fresh = false;
};

// ---------------------------------------------------------------------------
// HashIndex.
// ---------------------------------------------------------------------------

// One slot's key. `next` is slot_in_use_mark, or the next erased slot.
struct IntegerRecord final {
    u64 key;
    u32 next;
};

struct IntegerState final {
    stx_hash::LinearTable<stx_hash::IntegerOrder, cell_capacity, split_load, first_level, Blocks> table;
    stx_hash::LogSegments<IntegerRecord, record_level, Blocks> records;
    u32 slot_end = 0;
    u32 erased_head = no_slot;
};

[[nodiscard]] TakenSlot take_slot(IntegerState& state) noexcept {
    if (state.erased_head != no_slot) {
        const u32 slot = state.erased_head;
        state.erased_head = state.records.at(slot).next;
        return TakenSlot{.taken = true, .slot = slot, .fresh = false};
    }
    if (static_cast<usize>(state.slot_end) >= HashIndex::key_limit) return TakenSlot{};
    if (!state.records.reach(state.slot_end)) return TakenSlot{};
    return TakenSlot{.taken = true, .slot = state.slot_end, .fresh = true};
}

void put_on_erased_list(IntegerState& state, const u32 slot) noexcept {
    state.records.at(slot) = IntegerRecord{.key = 0, .next = state.erased_head};
    state.erased_head = slot;
}

void give_back(IntegerState& state, const TakenSlot taken) noexcept {
    if (taken.fresh) return;
    put_on_erased_list(state, taken.slot);
}

[[nodiscard]] IntegerState* integer_state(void* const state) noexcept {
    return static_cast<IntegerState*>(state);
}

void destroy_integer_state(void* const state) noexcept {
    if (state == nullptr) return;
    IntegerState* const typed = integer_state(state);
    (*typed).~IntegerState();
    memory::release(state);
}

// ---------------------------------------------------------------------------
// HashTextIndex.
// ---------------------------------------------------------------------------

using stx_hash::TextRecord;

struct TextState final {
    stx_hash::LinearTable<stx_hash::TextOrder, cell_capacity, split_load, first_level, Blocks> table;
    // One record a slot (text_record.hpp): short keys inside it.
    stx_hash::LogSegments<TextRecord, record_level, Blocks> records;
    u32 slot_end = 0;
    u32 erased_head = no_slot;
};

// A text key's probe: these bytes against a slot's.
struct TextProbe final {
    const TextState* state = nullptr;
    const char* bytes = nullptr;
    u32 length = 0;
    u64 reversed = 0;

    [[nodiscard]] bool same(const u32 slot) const noexcept {
        const TextRecord& record = (*state).records.at(slot);
        if (record.length != length) return false;
        if (length == 0) return true;
        return std::memcmp(stx_hash::text_bytes(record), bytes, length) == 0;
    }
    [[nodiscard]] stx_hash::TextOverflowKey overflow_query() const noexcept {
        return stx_hash::TextOverflowKey{
            .reversed = reversed, .bytes = bytes == nullptr ? nullptr : byte_view<const u8>(bytes), .length = length};
    }
    [[nodiscard]] stx_hash::TextOverflowKey overflow_key() const noexcept { return overflow_query(); }
};

[[nodiscard]] u64 text_hash(const TextView key) noexcept {
    if (key.count() == 0) return stx_hash::hash_bytes(nullptr, 0);
    return stx_hash::hash_bytes(byte_view<const u8>(key.data()), key.count());
}

[[nodiscard]] TextProbe probe_of(const TextState& state, const TextView key, const u64 hash) noexcept {
    return TextProbe{.state = &state,
                     .bytes = key.count() == 0 ? nullptr : key.data(),
                     .length = static_cast<u32>(key.count()),
                     .reversed = stx_hash::reversed64(hash)};
}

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
    destroy_integer_state(previous);
    return *this;
}

HashIndex::~HashIndex() { destroy_integer_state(state_); }

usize HashIndex::count() const noexcept {
    if (state_ == nullptr) return 0;
    return (*integer_state(state_)).table.size();
}

u32 HashIndex::slot_end() const noexcept {
    if (state_ == nullptr) return 0;
    return (*integer_state(state_)).slot_end;
}

HashSlot HashIndex::find(const u64 key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    const IntegerState& state = *integer_state(state_);
    const u64 hash = stx_hash::mix64(key);
    const stx_hash::Found found = state.table.find(hash, stx_hash::IntegerProbe{.hash = hash});
    return HashSlot{.found = found.found, .slot = found.value};
}

HashInserted HashIndex::insert(const u64 key) noexcept {
    if (state_ == nullptr) {
        void* const block = memory::allocate(sizeof(IntegerState), alignof(IntegerState));
        if (block == nullptr) return HashInserted{};
        ::new (block) IntegerState();
        state_ = block;
    }
    IntegerState& state = *integer_state(state_);
    const u64 hash = stx_hash::mix64(key);
    const stx_hash::IntegerProbe probe{.hash = hash};
    const stx_hash::Found found = state.table.find(hash, probe);
    if (found.found) return HashInserted{.outcome = HashInsertion::present, .slot = found.value};
    const TakenSlot taken = take_slot(state);
    if (!taken.taken) return HashInserted{};
    const bool placed = state.table.insert_absent(hash, taken.slot, probe);
    if (!placed) {
        give_back(state, taken);
        return HashInserted{};
    }
    state.records.at(taken.slot) = IntegerRecord{.key = key, .next = slot_in_use_mark};
    if (taken.fresh) state.slot_end += 1;
    return HashInserted{.outcome = HashInsertion::inserted, .slot = taken.slot};
}

HashSlot HashIndex::erase(const u64 key) noexcept {
    if (state_ == nullptr) return HashSlot{};
    IntegerState& state = *integer_state(state_);
    const u64 hash = stx_hash::mix64(key);
    const stx_hash::Found removed = state.table.erase(hash, stx_hash::IntegerProbe{.hash = hash});
    if (!removed.found) return HashSlot{};
    put_on_erased_list(state, removed.value);
    return HashSlot{.found = true, .slot = removed.value};
}

void HashIndex::clear() noexcept {
    destroy_integer_state(state_);
    state_ = nullptr;
}

bool HashIndex::slot_in_use(const u32 slot) const noexcept {
    if (state_ == nullptr) return false;
    const IntegerState& state = *integer_state(state_);
    if (slot >= state.slot_end) return false;
    return state.records.at(slot).next == slot_in_use_mark;
}

u64 HashIndex::key_at(const u32 slot) const noexcept {
    if (!slot_in_use(slot)) return 0;
    return (*integer_state(state_)).records.at(slot).key;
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
    destroy_text_state(previous);
    return *this;
}

HashTextIndex::~HashTextIndex() { destroy_text_state(state_); }

usize HashTextIndex::count() const noexcept {
    if (state_ == nullptr) return 0;
    return (*text_state(state_)).table.size();
}

u32 HashTextIndex::slot_end() const noexcept {
    if (state_ == nullptr) return 0;
    return (*text_state(state_)).slot_end;
}

HashSlot HashTextIndex::find(const TextView key) const noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    const TextState& state = *text_state(state_);
    const u64 hash = text_hash(key);
    const stx_hash::Found found = state.table.find(hash, probe_of(state, key, hash));
    return HashSlot{.found = found.found, .slot = found.value};
}

HashInserted HashTextIndex::insert(const TextView key) noexcept {
    if (key.count() > key_bytes_limit) return HashInserted{};
    if (state_ == nullptr) {
        void* const block = memory::allocate(sizeof(TextState), alignof(TextState));
        if (block == nullptr) return HashInserted{};
        ::new (block) TextState();
        state_ = block;
    }
    TextState& state = *text_state(state_);
    const u64 hash = text_hash(key);
    const TextProbe probe = probe_of(state, key, hash);
    const stx_hash::Found found = state.table.find(hash, probe);
    if (found.found) return HashInserted{.outcome = HashInsertion::present, .slot = found.value};
    // The slot: the first erased one, or a new one whose record is made
    // reachable. Nothing is taken until the insertion stands.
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
    // overflow map may point at it.
    TextRecord& record = state.records.at(slot);
    if (!stx_hash::fill_text_record(record, key.data(), probe.length)) return HashInserted{};
    const TextProbe stored{
        .state = &state, .bytes = stx_hash::text_bytes(record), .length = probe.length, .reversed = probe.reversed};
    const bool placed = state.table.insert_absent(hash, slot, stored);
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

HashSlot HashTextIndex::erase(const TextView key) noexcept {
    if (state_ == nullptr) return HashSlot{};
    if (key.count() > key_bytes_limit) return HashSlot{};
    TextState& state = *text_state(state_);
    const u64 hash = text_hash(key);
    const stx_hash::Found removed = state.table.erase(hash, probe_of(state, key, hash));
    if (!removed.found) return HashSlot{};
    // The entry is out of the table and the overflow map, so nothing points
    // at the bytes.
    stx_hash::erase_text_record(state.records.at(removed.value), state.erased_head);
    state.erased_head = removed.value;
    return HashSlot{.found = true, .slot = removed.value};
}

void HashTextIndex::clear() noexcept {
    destroy_text_state(state_);
    state_ = nullptr;
}

bool HashTextIndex::slot_in_use(const u32 slot) const noexcept {
    if (state_ == nullptr) return false;
    const TextState& state = *text_state(state_);
    if (slot >= state.slot_end) return false;
    return state.records.at(slot).next == stx_hash::text_slot_in_use;
}

TextView HashTextIndex::key_at(const u32 slot) const& noexcept {
    if (!slot_in_use(slot)) return TextView();
    const TextRecord& record = (*text_state(state_)).records.at(slot);
    if (record.length == 0) return TextView();
    return detail::TextViewAccess::adopt_validated(stx_hash::text_bytes(record), record.length);
}

} // namespace stxlib
