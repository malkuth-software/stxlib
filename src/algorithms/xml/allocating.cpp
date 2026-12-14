// stxlib::xml: the allocating forms (include/stxlib/xml.hpp): read(), whose
// document owns tables grown through STXlib's allocator, and the Writer
// that appends to a Utf8String. The only file of stxlib::xml that
// allocates; a bounded-only build (STXLIB_XML_BOUNDED_ONLY) does not
// compile it, and the bounded core (core.hpp) never calls into it except
// through the TableGrowth and WriterHost given here.
//
// Tables: every entry type is trivially copyable, so a grown table is a
// new block with the old entries copied in, and the old block released
// after (the old contents survive a refused growth). The arena grows to
// exactly what is asked (the reader asks once, for the input's length,
// and once more in lenient mode for the expansion budget); the node,
// attribute and entity tables by doubling (detail/growth.hpp), so a read
// makes a few allocations per table whatever the document's shape.

#include "algorithms/xml/core.hpp"
#include "stxlib/detail/growth.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/text.hpp"
#include "stxlib/xml.hpp"

#include <cstring>
#include <type_traits>

#if !defined(STXLIB_XML_BOUNDED_ONLY)

namespace stxlib::xml {

namespace {

static_assert(std::is_trivially_copyable_v<detail::Node> && std::is_trivially_copyable_v<detail::Attribute> &&
                  std::is_trivially_copyable_v<ElementLocation> && std::is_trivially_copyable_v<AttributeLocation> &&
                  std::is_trivially_copyable_v<detail::ReaderFrame> && std::is_trivially_copyable_v<detail::WriterFrame>,
              "xml tables are moved by copying their bytes");

constexpr usize table_alignment = alignof(usize) > alignof(u32) ? alignof(usize) : alignof(u32);

// Moves a table of `live` entries of `entry_bytes` into a new block of
// `room` entries; the old block is released only once the new one exists.
// False when the block is refused or the size is not representable (the
// table is then unchanged).
[[nodiscard]] bool regrow(void*& block, const usize live, const usize room, const usize entry_bytes) noexcept {
    if (entry_bytes != 0U && room > usize_max / entry_bytes) return false;
    void* const fresh = memory::allocate(room * entry_bytes, table_alignment);
    if (fresh == nullptr) return false;
    if (block != nullptr && live != 0U) std::memcpy(fresh, block, live * entry_bytes);
    if (block != nullptr) memory::release(block);
    block = fresh;
    return true;
}

// The capacity a doubling table moves to for `wanted`, at most u32_max.
[[nodiscard]] usize doubled(const usize current, const usize wanted, const usize entry_bytes) noexcept {
    const usize next = stxlib::detail::grown_capacity<usize>(current, wanted, entry_bytes);
    if (next > u32_max) {
        if (wanted > u32_max) return 0;
        return u32_max;
    }
    return next;
}

// TableGrowth for read(): the tables hold read()'s blocks. Every table is
// full to its capacity when the reader asks (it asks only then), so the
// live count is the capacity.
bool grow_table(void* const context, detail::ReadTables& tables, const detail::Table table,
                const usize wanted) noexcept {
    static_cast<void>(context);
    switch (table) {
    case detail::Table::nodes: {
        const usize room = doubled(tables.node_capacity, wanted, sizeof(detail::Node));
        if (room == 0U) return false;
        // The location table first. A refusal of the node table after it
        // leaves the location table larger than node_capacity, which is
        // harmless: the reader reads node_capacity.
        void* locations = tables.element_locations;
        if (!regrow(locations, tables.node_capacity, room, sizeof(ElementLocation))) return false;
        tables.element_locations = static_cast<ElementLocation*>(locations);
        void* nodes = tables.nodes;
        if (!regrow(nodes, tables.node_capacity, room, sizeof(detail::Node))) return false;
        tables.nodes = static_cast<detail::Node*>(nodes);
        tables.node_capacity = static_cast<u32>(room);
        return true;
    }
    case detail::Table::attributes: {
        const usize room = doubled(tables.attribute_capacity, wanted, sizeof(detail::Attribute));
        if (room == 0U) return false;
        void* locations = tables.attribute_locations;
        if (!regrow(locations, tables.attribute_capacity, room, sizeof(AttributeLocation))) return false;
        tables.attribute_locations = static_cast<AttributeLocation*>(locations);
        void* attributes = tables.attributes;
        if (!regrow(attributes, tables.attribute_capacity, room, sizeof(detail::Attribute))) return false;
        tables.attributes = static_cast<detail::Attribute*>(attributes);
        tables.attribute_capacity = static_cast<u32>(room);
        return true;
    }
    case detail::Table::arena: {
        void* arena = tables.arena;
        if (!regrow(arena, tables.arena_capacity, wanted, 1)) return false;
        tables.arena = static_cast<char*>(arena);
        tables.arena_capacity = wanted;
        return true;
    }
    case detail::Table::entity_text: {
        const usize room = stxlib::detail::grown_capacity<usize>(tables.entity_capacity, wanted, 1);
        if (room == 0U) return false;
        void* text = tables.entity_text;
        if (!regrow(text, tables.entity_capacity, room, 1)) return false;
        tables.entity_text = static_cast<char*>(text);
        tables.entity_capacity = room;
        return true;
    }
    }
    // A table outside the set is refused.
    return false;
}

void release_block(void* const block) noexcept {
    if (block != nullptr) memory::release(block);
}

// An owning document's release (Document::~Document).
void release_document_tables(detail::DocumentTables& tables) noexcept {
    release_block(tables.nodes);
    release_block(tables.attributes);
    release_block(tables.element_locations);
    release_block(tables.attribute_locations);
    release_block(tables.arena);
}

// The tables only the read itself uses.
void release_read_only_tables(detail::ReadTables& tables) noexcept {
    release_block(tables.frames);
    release_block(tables.entity_text);
    tables.frames = nullptr;
    tables.entity_text = nullptr;
}

// Everything, after a failed read.
void release_all_tables(detail::ReadTables& tables) noexcept {
    release_read_only_tables(tables);
    release_block(tables.nodes);
    release_block(tables.attributes);
    release_block(tables.element_locations);
    release_block(tables.attribute_locations);
    release_block(tables.arena);
    tables = detail::ReadTables{};
}

// ---- the Utf8String writer's calls (detail::WriterHost) -----------------------

bool append_to_string(Utf8String& output, const char* const bytes, const usize count) noexcept {
    // The writer appends only validated UTF-8 or ASCII markup, in whole
    // sequences.
    const TextView piece = stxlib::detail::TextViewAccess::adopt_validated(bytes, count);
    const bool appended = !output.append(piece).failed();
    return appended;
}

const char* string_data(const Utf8String& output) noexcept {
    const char* const data = output.view().data();
    return data;
}

void release_writer_frames(detail::WriterFrame* const frames) noexcept {
    release_block(frames);
}

constexpr detail::WriterHost string_host{
    .append = append_to_string, .data = string_data, .release_frames = release_writer_frames};

} // namespace

ReadResult read_t::operator()(const View<char> utf8, const Limits& limits, const ReadMode mode) const noexcept {
    detail::ReadTables tables{};
    // The frame table, once: maximum_depth entries. With invalid limits
    // none is made, and the reader refuses them before reading.
    if (limits.maximum_depth != 0U && limits.maximum_depth <= depth_ceiling) {
        void* frames = nullptr;
        if (!regrow(frames, 0, limits.maximum_depth, sizeof(detail::ReaderFrame))) {
            const ReadFailure refused{.error = Error::out_of_memory,
                                      .position = SourcePosition{.byte_offset = 0, .line = 1, .column = 1}};
            ReadResult result = ReadResult::failure(refused);
            return result;
        }
        tables.frames = static_cast<detail::ReaderFrame*>(frames);
        tables.frame_capacity = limits.maximum_depth;
    }
    const detail::TableGrowth growth{.context = nullptr, .grow = grow_table};
    detail::ReadCounts counts{};
    ReadFailure failure{};
    const bool completed = detail::read_into(utf8, limits, mode, tables, &growth, counts, failure);
    if (!completed) {
        release_all_tables(tables);
        ReadResult result = ReadResult::failure(failure);
        return result;
    }
    release_read_only_tables(tables);
    const detail::DocumentTables filled = detail::tables_of(tables, counts);
    ReadResult result = ReadResult::success(detail::DocumentAccess::owned(filled, release_document_tables));
    return result;
}

ReadResult read_t::operator()(const View<char> utf8) const noexcept {
    const Limits limits{};
    ReadResult result = read(utf8, limits, ReadMode::strict);
    return result;
}

Writer::Writer(Utf8String& output, const WriteOptions& options, const Limits& limits) noexcept
    : string_(&output), host_(&string_host), options_(options), limits_(limits), start_count_(output.count()) {
    // Invalid limits are begin()'s invalid_limits, reported first.
    if (limits.maximum_depth == 0U || limits.maximum_depth > depth_ceiling) return;
    void* frames = nullptr;
    if (!regrow(frames, 0, limits.maximum_depth, sizeof(detail::WriterFrame))) {
        fail(Error::out_of_memory);
        return;
    }
    frames_ = static_cast<detail::WriterFrame*>(frames);
    frame_capacity_ = limits.maximum_depth;
}

} // namespace stxlib::xml

#endif
