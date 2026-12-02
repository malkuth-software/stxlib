#pragma once

// InlineKeyTraits<std::string_view>: text keys as views of bytes their
// owner keeps, for stx_btree's maps (FrozenTextMap's static map, and
// OrderedTextIndex's tree). Moved here from src/algorithms/frozen_map.cpp
// unchanged (2026-12-01), so that both facades use one definition.

#include "algorithms/stx_btree/inline_key.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/types.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace stxlib::stx_btree {

// Text keys as views of bytes the facade owns: the template's heap-string
// encoding (inline_key.hpp, InlineKeyTraits<std::string>) with the key a
// view, so no key is a std::string on the global heap. Generated from that specialization by replacing the
// key type; the encoding, the windows and the comparisons are unchanged.
// clang-format off
template <>
struct InlineKeyTraits<std::string_view> final : InlineKeyWindows<InlineKeyTraits<std::string_view>> {
    using Key = std::string_view;
    using Query = std::string_view;
    static constexpr InlineWidth leaf_width = InlineWidth::eight;
    static constexpr InlineWidth internal_width = InlineWidth::four;
    static constexpr bool has_hash_tags = true;
    // A key points at its bytes: no racing copy may be compared (D57).
    static constexpr bool orders_by_own_bytes = false;
    // A tag below 255 is the key's exact length: a key that ends within its
    // leaf window is settled by its window and tag, reading no heap byte.
    static constexpr bool tag_is_length = true;

    [[nodiscard]] static const std::uint8_t* bytes_of(const Query& query) noexcept {
        return stxlib::byte_view<const std::uint8_t>(query.data());
    }
    [[nodiscard]] static Query query_of(const Key& key) noexcept {
        return Query(key.data(), key.size());
    }
    [[nodiscard]] static InlineWord window(const Query& query, std::size_t offset) noexcept {
        return ByteEncoding::window(bytes_of(query), query.size(), offset);
    }
    [[nodiscard]] static i32 compare_from(
        const Query& query, const Key& stored, std::size_t equal_length) noexcept {
        const Query stored_view = query_of(stored);
        return ByteEncoding::compare_from(
            bytes_of(query), query.size(), bytes_of(stored_view), stored_view.size(), equal_length);
    }
    [[nodiscard]] static bool equal_from(
        const Query& query, const Key& stored, std::size_t equal_length) noexcept {
        if (query.size() != stored.size()) {
            return false;
        }
        const i32 order = compare_from(query, stored, equal_length);
        return order == 0;
    }
    [[nodiscard]] static std::uint8_t hash_tag(const Query& query) noexcept {
        if (query.size() >= 255) {
            return 255;
        }
        return static_cast<std::uint8_t>(query.size());
    }
    [[nodiscard]] static std::size_t encoded_length(const Query& query) noexcept {
        return query.size();
    }
    [[nodiscard]] static std::size_t common_prefix_length(const Key& a, const Key& b) noexcept {
        const std::size_t limit = a.size() > b.size() ? a.size() : b.size();
        const std::size_t difference = ByteEncoding::first_difference(
            stxlib::byte_view<const std::uint8_t>(a.data()), a.size(),
            stxlib::byte_view<const std::uint8_t>(b.data()), b.size(), limit);
        if (difference == ByteEncoding::no_difference || difference > maximum_prefix_length) {
            return maximum_prefix_length;
        }
        return difference;
    }
    [[nodiscard]] static std::size_t leading_bytes(
        const Query& query, std::uint8_t* out, std::size_t capacity) noexcept {
        const std::size_t length = query.size() < capacity ? query.size() : capacity;
        // An empty view may hold a null data(), which memcpy may not be given
        // even for no bytes.
        if (length != 0) std::memcpy(out, query.data(), length);
        return length;
    }
    [[nodiscard]] static std::size_t shared_length(
        const Query& query, const std::uint8_t* bytes, std::size_t length) noexcept {
        return ByteEncoding::shared_length(bytes_of(query), query.size(), bytes, length);
    }
    // A query shorter than the shared bytes, and otherwise equal, sorts
    // before every key, which all start with them.
    [[nodiscard]] static i32 compare_shared(
        const Query& query, const std::uint8_t* bytes, std::size_t length) noexcept {
        const std::size_t limit = query.size() < length ? query.size() : length;
        const i32 order = limit == 0 ? 0 : std::memcmp(query.data(), bytes, limit);
        if (order != 0) {
            return order < 0 ? -1 : 1;
        }
        if (query.size() < length) {
            return -1;
        }
        return 0;
    }
};
// clang-format on

} // namespace stxlib::stx_btree
