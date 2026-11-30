// stxlib::xml: the bounded storage (include/stxlib/xml.hpp, docs/XML.md).
// Part of the bounded core (core.hpp): the block is the caller's, carved
// once at set-up in the order storage_bytes() counts it, and a read passes
// the reader no growth, so a full table is that table's named failure and
// nothing is ever allocated.

#include "algorithms/xml/core.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/xml.hpp"

#include <new>

namespace stxlib::xml {

namespace {

// The position of a refusal made before any input is read.
constexpr SourcePosition start_of_input{.byte_offset = 0, .line = 1, .column = 1};

// Hands out consecutive tables from the block, each rounded up to
// storage_alignment as storage_bytes() counts them. The block is at least
// storage_bytes(limits) long (checked before carving), so no table passes
// its end, and every table starts at a multiple of storage_alignment from
// a block aligned to it.
class Carver final {
public:
    explicit Carver(unsigned char* const base) noexcept : base_(base) {}

    // The bytes of the next table of `count` entries of `entry_bytes`; null
    // for none.
    [[nodiscard]] unsigned char* take(const usize count, const usize entry_bytes) noexcept {
        usize bytes = 0;
        // Representable: storage_bytes() added the same tables.
        const bool fits = detail::add_table_bytes(bytes, count, entry_bytes);
        if (!fits || count == 0U) return nullptr;
        unsigned char* const table = base_ + used_;
        used_ += bytes;
        return table;
    }

private:
    unsigned char* base_;
    usize used_{0};
};

// Creates a table of `count` value-initialised Entry objects in `bytes`
// (an array object, so indexing it is indexing that array), and returns
// its first element through storage_as: the table starts at a multiple of
// storage_alignment, which is a multiple of alignof(Entry). Null for none.
template <typename Entry>
[[nodiscard]] Entry* create_table(unsigned char* const bytes, const usize count) noexcept {
    static_assert(storage_alignment % alignof(Entry) == 0U, "every table start is aligned for its entries");
    if (bytes == nullptr || count == 0U) return nullptr;
    ::new (static_cast<void*>(bytes)) Entry[count]();
    Entry* const table = storage_as<Entry, storage_alignment>(bytes);
    return table;
}

} // namespace

SetUp Storage::set_up(void* const memory, const usize bytes, const StorageLimits& limits) noexcept {
    if (ready_) return SetUp::refused_already_set_up;
    if (!storage_limits_valid(limits)) return SetUp::refused_invalid_limits;
    const usize needed = storage_bytes(limits);
    if (needed == 0U) return SetUp::refused_invalid_limits;
    if (memory == nullptr || bytes < needed) return SetUp::refused_too_small;
    if (address_value(memory) % storage_alignment != 0U) return SetUp::refused_misaligned;

    // The order is storage_bytes()'s. The typed tables are created here,
    // once, at set-up; a read only fills them. The arena and the entity
    // text are bytes of the block, written and read as char.
    Carver carver(static_cast<unsigned char*>(memory));
    detail::ReadTables tables{};
    tables.nodes = create_table<detail::Node>(carver.take(limits.maximum_nodes, sizeof(detail::Node)),
                                              limits.maximum_nodes);
    tables.node_capacity = limits.maximum_nodes;
    tables.attributes = create_table<detail::Attribute>(
        carver.take(limits.maximum_attributes, sizeof(detail::Attribute)), limits.maximum_attributes);
    tables.attribute_capacity = limits.maximum_attributes;
    if (limits.locations) {
        tables.element_locations = create_table<ElementLocation>(
            carver.take(limits.maximum_nodes, sizeof(ElementLocation)), limits.maximum_nodes);
        tables.attribute_locations = create_table<AttributeLocation>(
            carver.take(limits.maximum_attributes, sizeof(AttributeLocation)), limits.maximum_attributes);
    }
    tables.frames = create_table<detail::ReaderFrame>(
        carver.take(limits.maximum_depth, sizeof(detail::ReaderFrame)), limits.maximum_depth);
    tables.frame_capacity = limits.maximum_depth;
    unsigned char* const arena = carver.take(limits.maximum_arena_bytes, 1);
    tables.arena = arena == nullptr ? nullptr : byte_view<char>(arena);
    tables.arena_capacity = limits.maximum_arena_bytes;
    unsigned char* const entity_text = carver.take(limits.maximum_entity_bytes, 1);
    tables.entity_text = entity_text == nullptr ? nullptr : byte_view<char>(entity_text);
    tables.entity_capacity = limits.maximum_entity_bytes;

    tables_ = tables;
    limits_ = limits;
    ready_ = true;
    return SetUp::accepted;
}

// Generations: a lent document carries one of 1 to u64_max - 1; u64_max is
// never lent, so a storage that reaches it has no current document left.
void Storage::reset() noexcept {
    if (generation_ != u64_max) ++generation_;
}

ReadResult Storage::read(const View<char> utf8, const Limits& limits, const ReadMode mode) noexcept {
    // A new generation first: the documents lent so far end here, whether
    // this read succeeds or fails.
    if (generation_ >= u64_max - 1U) {
        generation_ = u64_max;
        const ReadFailure exhausted{.error = Error::generation_exhausted, .position = start_of_input};
        ReadResult refused = ReadResult::failure(exhausted);
        return refused;
    }
    ++generation_;
    if (!ready_) {
        const ReadFailure not_ready{.error = Error::storage_not_ready, .position = start_of_input};
        ReadResult refused = ReadResult::failure(not_ready);
        return refused;
    }
    // A copy: the reader writes capacities only through growth, and there
    // is none, but the storage's own record stays as set up regardless.
    detail::ReadTables tables = tables_;
    detail::ReadCounts counts{};
    ReadFailure failure{};
    const bool completed = detail::read_into(utf8, limits, mode, tables, nullptr, counts, failure);
    if (!completed) {
        ReadResult refused = ReadResult::failure(failure);
        return refused;
    }
    const detail::DocumentTables filled = detail::tables_of(tables, counts);
    ReadResult result = ReadResult::success(detail::DocumentAccess::borrowed(filled, *this, generation_));
    return result;
}

} // namespace stxlib::xml
