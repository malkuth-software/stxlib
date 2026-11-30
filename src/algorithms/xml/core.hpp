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

namespace stxlib::xml::detail {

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
