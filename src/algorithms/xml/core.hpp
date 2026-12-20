#pragma once

// stxlib::xml's one reader, behind both read() (allocating.cpp) and
// Storage::read (storage.cpp), and the access that builds documents for
// them. Private to src/algorithms/xml.
//
// The reader fills tables it is given (detail::ReadTables). When a table is
// full it asks `growth`: read() passes one that grows the table through
// STXlib's allocator; Storage::read passes none, and a full table is that
// table's named failure. So the reader itself never allocates, and the
// files that hold it (reader.cpp, document.cpp, writer.cpp, storage.cpp,
// characters.cpp) name no allocator call: the object surface check
// stxlib_xml_bounded_surface (tools/object_surface/xml_bounded.toml) proves
// it on their objects.

#include "stxlib/xml.hpp"
#include "algorithms/xml/characters.hpp"

#include <cstring>
#include <memory>
#include <type_traits>

namespace stxlib::xml::detail {

// Begin the array lifetime without writing all reserved capacity. As in
// fft/complex_reals.hpp, C++20 memmove implicitly creates the array, even
// for a self move. The caller has checked the extent and alignment. Every
// entry is constructed in full before advancing the corresponding count.
template <typename Entry>
[[nodiscard]] Entry* create_table(unsigned char* const bytes, const usize count) noexcept {
    static_assert(storage_alignment % alignof(Entry) == 0U);
    static_assert(std::is_aggregate_v<Entry> && std::is_trivially_copyable_v<Entry> &&
                  std::is_trivially_destructible_v<Entry>);
    if (bytes == nullptr || count == 0U) { return nullptr; }
#if defined(__cpp_lib_start_lifetime_as) && __cpp_lib_start_lifetime_as >= 202207L
    Entry* const table = std::start_lifetime_as_array<Entry>(static_cast<void*>(bytes), count);
#else
    void* const made = std::memmove(static_cast<void*>(bytes), static_cast<const void*>(bytes), count * sizeof(Entry));
    Entry* const table = static_cast<Entry*>(made);
#endif
    return table;
}

// The low seven bits plus 127 cannot carry into a neighbouring byte.
// Together with the original high bit this leaves a clear high bit
// exactly in lanes that were zero. No unaligned loads or endian order
// assumptions. A stopping block is resolved byte by byte.
inline constexpr u64 lane_one = 0x0101010101010101ULL;
inline constexpr u64 lane_high = lane_one * 128U;
[[nodiscard]] constexpr u64 nonzero_bytes(const u64 word) noexcept {
    constexpr u64 low = lane_one * 127U;
    return ((word & low) + low) | word;
}

// Plain XML bytes are ASCII 32..127 excluding the delimiters for this
// context. A prefix can be copied verbatim, without decoding or escaping.
template <char Stop, bool Writing = false>
[[nodiscard]] inline usize plain_prefix(const char* bytes, const usize count) noexcept {
    usize at = 0;
    while (count - at >= sizeof(u64)) {
        u64 word = 0;
        std::memcpy(&word, bytes + at, sizeof(word));
        u64 admitted = ~word & nonzero_bytes(word & (lane_one * 96U)) &
                       nonzero_bytes(word ^ (lane_one * '<')) &
                       nonzero_bytes(word ^ (lane_one * '&')) &
                       nonzero_bytes(word ^ (lane_one * Stop));
        if constexpr (Writing) { admitted &= nonzero_bytes(word ^ (lane_one * '>')); }
        if ((admitted & lane_high) != lane_high) { break; }
        at += sizeof(word);
    }
    while (at < count) {
        const u8 byte = static_cast<u8>(bytes[at]);
        if (byte < 32U || byte >= 128U || byte == '<' || byte == '&' || byte == Stop ||
            (Writing && byte == '>')) { break; }
        ++at;
    }
    return at;
}

// Adjacent Unicode scalars are part of the same verbatim run. Use
// the XML decoder for them and resume the word scan only on returning
// to ASCII. The prefix ends at a whole character even at a table edge.
template <char Stop, bool Writing = false>
[[nodiscard]] inline usize literal_prefix(const char* bytes, const usize count) noexcept {
    usize at = 0;
    while (at < count) {
        if (static_cast<u8>(bytes[at]) < 128U) {
            at += plain_prefix<Stop, Writing>(bytes + at, count - at);
            if (at == count || static_cast<u8>(bytes[at]) < 128U) { break; }
        }
        do {
            const DecodedCharacter scalar = decode_utf8(bytes, count, at);
            if (scalar.length == 0U || !is_xml_character(scalar.scalar)) { return at; }
            at += scalar.length;
        } while (at < count && static_cast<u8>(bytes[at]) >= 128U);
    }
    return at;
}

[[nodiscard]] inline bool ascii_name_byte(const u8 byte, const bool first) noexcept {
    const u8 folded = static_cast<u8>(byte | 32U);
    if ((folded >= 'a' && folded <= 'z') || byte == ':' || byte == '_') { return true; }
    return !first && ((byte >= '0' && byte <= '9') || byte == '-' || byte == '.');
}

// A negative test only. A repeated name always sets the same bit. On a
// collision the original exact comparison still decides. Names are nonempty.
[[nodiscard]] inline usize attribute_bit(const char* name, const usize size) noexcept {
    // Include both trailing digits so sequentially numbered names land
    // in consecutive slots even when a decimal digit rolls over.
    const usize previous = size > 1U ? static_cast<u8>(name[size - 2U]) : 0U;
    const usize key = (size & 63U) * 37U + static_cast<u8>(name[0]) * 13U +
                      static_cast<u8>(name[size / 2]) * 7U + previous * 10U + static_cast<u8>(name[size - 1U]);
    const usize bit = usize{1} << (key % (8U * sizeof(usize)));
    return bit;
}

enum class Table : u8 {
    // nodes, and element_locations with them when recorded
    nodes = 0,
    // attributes, and attribute_locations with them when recorded
    attributes = 1,
    arena = 2,
    entity_text = 3,
};

// Grows `table` of `tables` to hold at least `wanted` entries (bytes for
// the arena and the entity text), keeping what it holds, and updates its
// pointers and capacity. False when the allocation is refused; the tables
// are then unchanged.
struct TableGrowth final {
    void* context{nullptr};
    bool (*grow)(void* context, ReadTables& tables, Table table, usize wanted) noexcept{nullptr};
};

// What a completed read filled.
struct ReadCounts final {
    u32 nodes{0};
    u32 attributes{0};
    usize arena_bytes{0};
    u32 elements{0};
    // The most elements open at once (the root alone is 1).
    u32 depth{0};
};

// Reads one document into `tables`. True when the whole input is one
// document, with `counts` saying what was filled; otherwise `failure` says
// why and where, and the tables hold nothing meaningful. `growth` null:
// bounded (no table grows). Before reading, refuses (invalid_limits) a
// maximum_depth of 0, above depth_ceiling, or above the frame table.
[[nodiscard]] bool read_into(View<char> utf8, const Limits& limits, ReadMode mode, ReadTables& tables,
                             const TableGrowth* growth, ReadCounts& counts, ReadFailure& failure) noexcept;

// The read-only view of what a read filled.
[[nodiscard]] DocumentTables tables_of(const ReadTables& tables, const ReadCounts& counts) noexcept;

class DocumentAccess final {
public:
    [[nodiscard]] static Document borrowed(const DocumentTables& tables, const Storage& lender,
                                           u64 generation) noexcept;
    [[nodiscard]] static Document owned(const DocumentTables& tables, ReleaseTables release) noexcept;
};

} // namespace stxlib::xml::detail
