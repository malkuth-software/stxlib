#pragma once

// Text keys for stx_hash::LinearTable (linear_table.hpp).
//
// A text key's hash is not its identity: two keys can share all 64 bits,
// by chance or by design. So:
// - in a cell, the caller's probe compares the bytes of each entry whose
//   hash matches (at most a cell's worth);
// - in the overflow map, a key is called by its reversed hash and then its
//   bytes (TextOverflowKey), so keys with one hash are still ordered, and
//   one of them is found by a descent, never by a scan.
// The bytes belong to the table's owner and must stay where they are while
// their entry is in the table: the overflow map keeps a pointer to them.
//
// hash_bytes is fixed and unkeyed, as mix64 is: the table's bounds do not
// rest on it (linear_table.hpp, "Overflow").

#include "algorithms/stx_btree/inline_key.hpp"
#include "algorithms/stx_hash/linear_table.hpp"
#include "stxlib/types.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace stxlib::stx_hash {

// The hash of bytes[0, length): each 8 bytes (little-endian, the last word
// zero-padded) folded in by one mix64, then the length.
[[nodiscard]] STXLIB_MODULAR inline u64 hash_bytes(const u8* const bytes, const usize length) noexcept {
    u64 hash = 0x9e3779b97f4a7c15ULL;
    usize offset = 0;
    while (offset + 8 <= length) {
        u64 word = 0;
        std::memcpy(&word, bytes + offset, 8);
        hash = mix64(hash ^ word) + 0x9e3779b97f4a7c15ULL;
        offset += 8;
    }
    if (offset < length) {
        u64 word = 0;
        std::memcpy(&word, bytes + offset, length - offset);
        hash = mix64(hash ^ word) + 0x9e3779b97f4a7c15ULL;
    }
    return mix64(hash ^ static_cast<u64>(length));
}

// A text key's name in the overflow map: its reversed hash, then its bytes.
// Trivially copyable; `bytes` is borrowed from the table's owner.
struct TextOverflowKey final {
    u64 reversed = 0;
    const u8* bytes = nullptr;
    u32 length = 0;
};

struct TextOrder final {
    using Key = TextOverflowKey;
    // Below every key with this reversed hash: no bytes.
    [[nodiscard]] static Key lowest(const u64 reversed) noexcept {
        return TextOverflowKey{.reversed = reversed, .bytes = nullptr, .length = 0};
    }
    [[nodiscard]] static u64 reversed_of(const Key& key) noexcept { return key.reversed; }
};

} // namespace stxlib::stx_hash

namespace stxlib::stx_btree {

// The encoding of a TextOverflowKey: the 8 bytes of its reversed hash,
// big-endian, then its bytes. Comparisons never trust a known-equal length:
// they compare the hash, then the bytes, then the lengths, which agrees
// with the order of the zero-padded encodings wherever those differ.
template <>
struct InlineKeyTraits<stx_hash::TextOverflowKey> final : InlineKeyWindows<InlineKeyTraits<stx_hash::TextOverflowKey>> {
    using Key = stx_hash::TextOverflowKey;
    using Query = stx_hash::TextOverflowKey;
    using Windows = InlineKeyWindows<InlineKeyTraits<stx_hash::TextOverflowKey>>;
    static constexpr InlineWidth leaf_width = InlineWidth::two;
    static constexpr InlineWidth internal_width = InlineWidth::two;
    static constexpr bool has_hash_tags = false;
    // The key points at its bytes.
    static constexpr bool orders_by_own_bytes = false;
    static constexpr bool tag_is_length = false;
    static constexpr std::size_t hash_bytes = 8;

    [[nodiscard]] static const Query& query_of(const Key& key) noexcept {
        return key;
    }
    [[nodiscard]] static InlineWord window(const Query& query, const std::size_t offset) noexcept {
        if (offset >= hash_bytes) {
            return ByteEncoding::window(query.bytes, query.length, offset - hash_bytes);
        }
        if (offset == 0) {
            return static_cast<InlineWord>(query.reversed);
        }
        // The hash's last 8 - offset bytes, then the first `offset` bytes
        // of the text.
        const InlineWord head = static_cast<InlineWord>(query.reversed) << (8 * offset);
        const InlineWord text = ByteEncoding::window(query.bytes, query.length, 0);
        return head | (text >> (8 * (hash_bytes - offset)));
    }
    [[nodiscard]] static i32 compare_from(const Query& query, const Key& stored, std::size_t) noexcept {
        if (query.reversed != stored.reversed) {
            return query.reversed < stored.reversed ? -1 : 1;
        }
        return ByteEncoding::compare_from(query.bytes, query.length, stored.bytes, stored.length, 0);
    }
    [[nodiscard]] static bool equal_from(const Query& query, const Key& stored, std::size_t) noexcept {
        if (query.reversed != stored.reversed || query.length != stored.length) {
            return false;
        }
        if (query.length == 0) {
            return true;
        }
        return std::memcmp(query.bytes, stored.bytes, query.length) == 0;
    }
    [[nodiscard]] static std::uint8_t hash_tag(const Query&) noexcept {
        return 0;
    }
    [[nodiscard]] static std::size_t encoded_length(const Query& query) noexcept {
        return hash_bytes + query.length;
    }
    [[nodiscard]] static std::size_t common_prefix_length(const Key& a, const Key& b) noexcept {
        if (a.reversed != b.reversed) {
            const InlineWord differing = static_cast<InlineWord>(a.reversed ^ b.reversed);
            return ByteEncoding::leading_zero_bits(differing) / 8;
        }
        const std::size_t limit = a.length > b.length ? a.length : b.length;
        const std::size_t difference = ByteEncoding::first_difference(a.bytes, a.length, b.bytes, b.length, limit);
        if (difference == ByteEncoding::no_difference || difference > Windows::maximum_prefix_length - hash_bytes) {
            return Windows::maximum_prefix_length;
        }
        return hash_bytes + difference;
    }
    [[nodiscard]] static std::size_t leading_bytes(const Query& query, std::uint8_t* out, std::size_t capacity) noexcept {
        return Windows::leading_bytes_by_windows(query, encoded_length(query), out, capacity);
    }
    [[nodiscard]] static std::size_t shared_length(const Query& query, const std::uint8_t* bytes,
                                                   std::size_t length) noexcept {
        return Windows::shared_length_by_windows(query, bytes, length);
    }
    [[nodiscard]] static i32 compare_shared(const Query& query, const std::uint8_t* bytes, std::size_t length) noexcept {
        return Windows::compare_shared_by_windows(query, bytes, length);
    }
};

} // namespace stxlib::stx_btree
