#pragma once

// The JSON reader's core (RFC 8259): one flat state machine that reads a
// text into a value tape over two blocks the caller supplies. It is the one
// JSON parser of STXlib, GUI.Forms and the stx packages: stxlib::JsonDocument
// (json.hpp) reads through it, so do stx_json (the standard-typed package)
// and the appliance's web interface (runtime/web/json.h), which links these
// sources alone. So this header needs nothing but stxlib/types.hpp, and the
// sources behind it (src/algorithms/json/tape_reader.cpp, number.cpp) call
// no allocator, no host and no STXlib state. Design and proofs:
// src/algorithms/json/DESIGN.md.
//
// The tape. Every value, and every member's name, is one 16-byte node in one
// array, in document order of its start (a container before its contents).
// An array's elements, and an object's members, are linked by index; a
// member's name is the node just before its value. Strings are decoded in
// place inside the arena, the reader's own copy of the input, so a read
// holds the input's bytes once and one node per value, whatever the shape.
// Nothing recurses.
//
// A read in two steps (JsonTapeReader):
//   1. prepare(): checks the limits and the input's size, copies the input
//      into the arena (the input's size) and, in the same pass, counts the
//      bytes that can introduce a node ('[', '{', ',' and ':'). That count
//      bounds the nodes any parse of this input writes, valid or not
//      (DESIGN.md, "The node bound"), which sizes the node block.
//   2. read(): one pass over the arena with an explicit stack of at most
//      JsonLimits::depth frames, kept in the node block, writing nodes,
//      decoding strings in place and checking every rule and limit.
// The copy-and-count and the string scanner each have a scalar reference
// and a 128-bit vector form (SSE2, NEON); the caller picks one (json.hpp
// picks by stxlib::simd::selected_level). Both give the same tape for every
// input; the fuzz targets compare them.
//
// The rules, beyond RFC 8259's grammar:
// - the input is UTF-8; a byte order mark is refused (byte_order_mark), as
//   are UTF-16 and UTF-32 (they fail as syntax or UTF-8 errors). Strings must
//   be well-formed UTF-8 (Unicode table 3-7); outside strings only ASCII may
//   appear;
// - an escaped surrogate must be a high one followed at once by an escaped
//   low one; a lone or reversed surrogate is invalid_unicode_escape;
// - a raw byte below 0x20 in a string is refused (control_character, or
//   nul_character for 0x00); an escaped U+0000 is accepted unless
//   JsonOptions::refuse_nul;
// - an object naming one member twice is refused (duplicate_name) unless
//   JsonOptions::duplicates is keep, which keeps both in document order;
//   objects of up to eight members are checked pair by pair as each name is
//   read, larger ones by sorting their names when they close (no hash an
//   input could flood);
// - numbers are checked against the grammar only and keep their text
//   (json_read_signed, json_read_unsigned and json_read_double read them).
// Each limit, exceeded, gives its own JsonError and where it was met. When
// two problems are in one input, the one met first in reading order is
// reported, except that a repeated name in an object of more than eight
// members is found when that object closes.

#include "stxlib/types.hpp"

namespace stxlib {

enum class JsonError : u8 {
    none = 0,
    // A limit is zero (input_bytes and string_bytes may be zero) or depth is
    // above json_depth_ceiling.
    invalid_limits = 1,
    input_too_large = 2,
    byte_order_mark = 3,
    invalid_utf8 = 4,
    unexpected_end = 5,
    syntax_error = 6,
    // A value starting t, f or n that is not true, false or null.
    invalid_literal = 7,
    invalid_number = 8,
    number_too_long = 9,
    invalid_escape = 10,
    invalid_unicode_escape = 11,
    control_character = 12,
    nul_character = 13,
    string_too_long = 14,
    depth_exceeded = 15,
    value_limit_exceeded = 16,
    member_limit_exceeded = 17,
    duplicate_name = 18,
    content_after_value = 19,
    // An allocating read could not get its blocks.
    out_of_memory = 20,
    // A block smaller than its step asked for, or misaligned.
    block_too_small = 21,
    // A step called out of order.
    misuse = 22,
    // A node past the node bound, which the block's size rules out: a
    // defect, never an input's fault.
    internal = 23,
};

// A stable lower-case name ("duplicate_name"), NUL-terminated, static;
// "unknown" for a value outside the set.
[[nodiscard]] const char* json_error_text(JsonError error) noexcept;

// Every bound a read enforces. Each one, exceeded, gives its own JsonError.
struct JsonLimits final {
    usize input_bytes{static_cast<usize>(4) * 1024 * 1024};
    // The outermost value is at depth 1; a scalar inside one array is at
    // depth 2. At most json_depth_ceiling.
    u32 depth{64};
    // Values in the document, containers included, names not.
    u32 values{1u << 20};
    // Elements of one array, or members of one object.
    u32 members{1u << 20};
    // One string or member name, in bytes once decoded.
    usize string_bytes{static_cast<usize>(4) * 1024 * 1024};
    // One number's text.
    usize number_bytes{4096};
};

// The largest JsonLimits::depth accepted: one 16-byte frame per open
// container, in the node block.
inline constexpr u32 json_depth_ceiling = 1024;

enum class JsonDuplicates : u8 {
    // A repeated name is duplicate_name (RFC 8259 section 4: names SHOULD be
    // unique; a repeated name has no agreed meaning).
    refuse = 0,
    // Both members are kept, in document order.
    keep = 1,
};

enum class JsonScan : u8 {
    // The kernels of the process's SIMD level (json.hpp's readers ask
    // stxlib::simd; JsonTapeReader takes the choice as an argument).
    selected = 0,
    // The scalar reference kernels, for differential tests and benchmarks.
    scalar = 1,
};

struct JsonOptions final {
    JsonDuplicates duplicates{JsonDuplicates::refuse};
    // Refuses an escaped U+0000 (nul_character), for consumers that pass
    // strings to C interfaces.
    bool refuse_nul{false};
    JsonScan scan{JsonScan::selected};
};

// Where a problem was found. Lines and columns count from 1; a column
// counts Unicode scalar values from the start of its line (an ill-formed
// byte counts as one); CR LF, CR and LF each end one line. byte_offset
// counts bytes from the start of the input. All zero for a failure that
// belongs to no position (invalid_limits, block_too_small, misuse,
// out_of_memory).
struct JsonPosition final {
    usize byte_offset{0};
    u32 line{0};
    u32 column{0};
};

struct JsonFailure final {
    JsonError error{JsonError::none};
    JsonPosition position{};
};

namespace detail {

// What a node is. A member's name is a name node.
enum class JsonNodeKind : u8 {
    null_value = 0,
    false_value = 1,
    true_value = 2,
    number = 3,
    string = 4,
    array = 5,
    object = 6,
    name = 7,
};

// JsonNode::flags.
inline constexpr u8 json_node_member = 1;   // a member's value: its name is the node before it
inline constexpr u8 json_node_integral = 2; // a number without fraction or exponent
inline constexpr u8 json_node_negative = 4; // a number with a leading '-'

// One node of the tape (16 bytes).
// - number: offset and bytes are its text in the arena (as written);
// - string and name: offset and bytes are its decoded text in the arena;
// - array and object: offset is the index one past its last descendant,
//   bytes its child count (members for an object);
// - next is the next element or member value of the same parent, or 0 for
//   the last (0 is the root, never a child); a name's next is 0.
// A plain aggregate: the reader writes every field of each node it adds,
// and only nodes [0, count) are read.
struct JsonNode final {
    u32 offset;
    u32 bytes;
    u32 next;
    JsonNodeKind kind;
    u8 flags;
    u16 reserved;
};
static_assert(sizeof(JsonNode) == 16, "a JSON node is 16 bytes");

// A reader frame: one open container (16 bytes), kept in the node block.
struct JsonFrame final {
    u32 container;
    // The last child added (0 while none).
    u32 last_child;
    u32 members;
    JsonNodeKind kind;
    u8 reserved[3];
};
static_assert(sizeof(JsonFrame) == 16, "a JSON frame is 16 bytes");

// Members of an object checked for a repeated name as each name is read; a
// larger object is checked, all of it, when it closes.
inline constexpr u32 json_small_object_members = 8;

[[nodiscard]] constexpr usize json_smaller(const usize left, const usize right) noexcept {
    return left < right ? left : right;
}

// The node bound (DESIGN.md): a parse of an n-byte input, valid or not,
// writes at most
//   - 1 + (bytes that are '[', '{', ',' or ':');
//   - (n + 1 + depth) / 2 + 1;
//   - 2 * values + 1.
[[nodiscard]] constexpr usize json_node_capacity(const usize input_bytes, const usize node_bytes,
                                                 const JsonLimits& limits) noexcept {
    const usize by_structure = node_bytes + 1;
    const usize by_size = (input_bytes + 1 + static_cast<usize>(limits.depth)) / 2 + 1;
    const usize by_values = static_cast<usize>(limits.values) * 2 + 1;
    const usize capacity = json_smaller(by_structure, json_smaller(by_size, by_values));
    return capacity;
}

// Names one large object can hold: one per colon, and no more than there
// are values; none when names are kept or no object can be large.
[[nodiscard]] constexpr usize json_scratch_capacity(const usize colon_bytes, const JsonLimits& limits,
                                                    const JsonDuplicates duplicates) noexcept {
    if (duplicates != JsonDuplicates::refuse || colon_bytes <= json_small_object_members) return 0;
    const usize capacity = json_smaller(colon_bytes, static_cast<usize>(limits.values));
    return capacity;
}

} // namespace detail

// Caller node blocks are aligned to this.
inline constexpr usize json_block_alignment = 16;

// Where the node block's three tables start, and its size: the frames
// (JsonLimits::depth of them), the nodes, then the name scratch (u32 each).
struct JsonBlockLayout final {
    usize frames_offset{0};
    usize nodes_offset{0};
    usize scratch_offset{0};
    usize bytes{0};
};

[[nodiscard]] constexpr JsonBlockLayout json_block_layout(const u32 depth, const usize node_capacity,
                                                          const usize scratch_capacity) noexcept {
    JsonBlockLayout layout{};
    layout.frames_offset = 0;
    layout.nodes_offset = static_cast<usize>(depth) * sizeof(detail::JsonFrame);
    layout.scratch_offset = layout.nodes_offset + node_capacity * sizeof(detail::JsonNode);
    const usize unrounded = layout.scratch_offset + scratch_capacity * sizeof(u32);
    layout.bytes = (unrounded + json_block_alignment - 1) / json_block_alignment * json_block_alignment;
    return layout;
}

// Whether a read accepts `limits`.
[[nodiscard]] constexpr bool json_limits_valid(const JsonLimits& limits) noexcept {
    const bool valid = limits.depth != 0 && limits.depth <= json_depth_ceiling && limits.values != 0 &&
                       limits.members != 0 && limits.number_bytes != 0;
    return valid;
}

// The largest node block any input of `input_bytes` asks for under
// `limits`, whatever it holds (every byte may introduce a node and be a
// colon). Constant, so fixed storage can be sized at compile time (the web
// interface's document). 0 for invalid limits.
[[nodiscard]] constexpr usize json_node_block_bound(const usize input_bytes, const JsonLimits& limits) noexcept {
    if (!json_limits_valid(limits)) return 0;
    const usize nodes = detail::json_node_capacity(input_bytes, input_bytes, limits);
    const usize scratch = detail::json_scratch_capacity(input_bytes, limits, JsonDuplicates::refuse);
    const JsonBlockLayout layout = json_block_layout(limits.depth, nodes, scratch);
    return layout.bytes;
}

// The most bytes a read of `input_bytes` takes under `limits`: the arena
// (the input's size, one byte at least) and the node block's bound.
[[nodiscard]] constexpr usize json_read_bytes_bound(const usize input_bytes, const JsonLimits& limits) noexcept {
    if (!json_limits_valid(limits)) return 0;
    const usize arena = input_bytes == 0 ? 1 : input_bytes;
    const usize bound = arena + json_node_block_bound(input_bytes, limits);
    return bound;
}

// A read tape: the nodes [0, count) and the arena their texts are in, both
// in the caller's blocks.
struct JsonTape final {
    const detail::JsonNode* nodes{nullptr};
    u32 count{0};
    const char* arena{nullptr};
};

// One read over caller blocks. A reader reads one input; its blocks must
// outlive the tape it gives, which points into them.
class JsonTapeReader final {
public:
    JsonTapeReader() noexcept = default;
    JsonTapeReader(const JsonTapeReader&) = delete;
    JsonTapeReader& operator=(const JsonTapeReader&) = delete;
    JsonTapeReader(JsonTapeReader&&) = delete;
    JsonTapeReader& operator=(JsonTapeReader&&) = delete;
    ~JsonTapeReader() = default;

    // Step 1. `text` (`text_bytes` bytes) must stay valid until read()
    // returns (failures quote positions in it); `arena` holds at least
    // `text_bytes` bytes. `vector_scan` picks the kernels (options.scan is
    // the caller's to resolve).
    [[nodiscard]] JsonFailure prepare(const char* text, usize text_bytes, const JsonLimits& limits,
                                      const JsonOptions& options, bool vector_scan, char* arena,
                                      usize arena_bytes) noexcept;

    // Step 2: the node block's size (a multiple of json_block_alignment, at
    // most json_node_block_bound), known after prepare; then read into it.
    [[nodiscard]] usize node_block_bytes() const noexcept { return node_block_bytes_; }
    [[nodiscard]] JsonFailure read(void* node_block, usize node_block_size, JsonTape& tape) noexcept;

private:
    enum class Stage : u8 {
        fresh = 0,
        prepared = 1,
        read = 2,
        failed = 3,
    };

    const char* text_{nullptr};
    usize text_bytes_{0};
    JsonLimits limits_{};
    JsonOptions options_{};
    bool vector_scan_{false};
    char* arena_{nullptr};
    usize node_capacity_{0};
    usize name_scratch_capacity_{0};
    usize node_block_bytes_{0};
    Stage stage_{Stage::fresh};
};

// Number text a read has checked against the grammar, to values (pure; no
// allocation). Each writes `value` and answers true, or answers false:
// - json_read_signed, json_read_unsigned: a number written without fraction
//   or exponent, when it fits;
// - json_read_double: the correctly rounded double (round to nearest, ties
//   to even; subnormals and signed zero kept), false when the magnitude
//   rounds past the largest finite double.
[[nodiscard]] bool json_read_signed(const char* text, usize bytes, i64& value) noexcept;
[[nodiscard]] bool json_read_unsigned(const char* text, usize bytes, u64& value) noexcept;
[[nodiscard]] bool json_read_double(const char* text, usize bytes, double& value) noexcept;

} // namespace stxlib
