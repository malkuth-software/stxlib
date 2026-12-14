#pragma once

// One slot's text key, for the text indexes (src/algorithms/hash_map.cpp,
// ordered_map.cpp). A key of at most `near_bytes` bytes lives in the record
// itself; a longer one in a block of its own (`far`). Records live in
// LogSegments and never move, so a pointer to a key's bytes stays good,
// near or far, until the key is erased: the indexes' ordered maps keep such
// pointers.
//
// Measured on the M4 (stxlib_map_bench, 2026-12-01): with every key in a
// block of its own, a text lookup read the cell, the record and then the
// block; keys of this length now end at the record.

#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

#include <cstring>

namespace stxlib::stx_hash {

// `next` is text_slot_in_use, or the next erased slot (text_no_slot ends
// the list).
inline constexpr u32 text_no_slot = 0xffffffffU;
inline constexpr u32 text_slot_in_use = 0xfffffffeU;

struct TextRecord final {
    static constexpr u32 near_bytes = 16;

    u32 length;
    u32 next;
    // The key's block when length > near_bytes; else null.
    char* far;
    char near[near_bytes];
};

// The key's bytes (null for the empty key).
[[nodiscard]] inline const char* text_bytes(const TextRecord& record) noexcept {
    if (record.length == 0) return nullptr;
    return record.length <= TextRecord::near_bytes ? View<char>(record.near).data() : record.far;
}

// Makes `record` hold a copy of bytes[0, length), in use. False, with the
// record untouched, when a block for a long key cannot be had. `blocks`
// gives and takes back long keys' blocks (linear_table.hpp, MemoryBlocks).
template <typename Blocks>
[[nodiscard]] bool fill_text_record(const Blocks& blocks, TextRecord& record, const char* const bytes,
                                    const u32 length) noexcept {
    char* far = nullptr;
    if (length > TextRecord::near_bytes) {
        far = static_cast<char*>(blocks.allocate(length, 1));
        if (far == nullptr) return false;
        std::memcpy(far, bytes, length);
    }
    record.length = length;
    record.next = text_slot_in_use;
    record.far = far;
    std::memset(MutableView<char>(record.near).data(), 0, TextRecord::near_bytes);
    if (length != 0 && length <= TextRecord::near_bytes) std::memcpy(MutableView<char>(record.near).data(), bytes, length);
    return true;
}

// Gives back a long key's block and makes the record an erased slot's,
// linked to `next`.
template <typename Blocks>
void erase_text_record(const Blocks& blocks, TextRecord& record, const u32 next) noexcept {
    if (record.next == text_slot_in_use && record.far != nullptr) blocks.release(record.far);
    record.length = 0;
    record.next = next;
    record.far = nullptr;
}

} // namespace stxlib::stx_hash
