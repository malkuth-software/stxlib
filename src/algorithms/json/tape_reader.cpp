// The JSON reader's core (include/stxlib/json_tape.hpp): prepare's checks
// and the node bound, then one flat state machine that reads the input once
// and writes the tape, copying string and number text into the arena as it
// goes. No allocation, no host call, no STXlib state: the web interface
// links this file alone (runtime/web/json.cpp).

#include "stxlib/json_tape.hpp"

#include "algorithms/json/scan.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/view.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace stxlib {

namespace {

using detail::JsonFrame;
using detail::JsonNode;
using detail::JsonNodeKind;

using detail::json_small_object_members;

// The largest input a tape can index (offsets are 32-bit, and one past the
// end must fit).
constexpr usize largest_input = static_cast<usize>(u32_max) - 1;

// ---- UTF-8 and positions ----------------------------------------------------

// The length of the well-formed UTF-8 sequence at `at` (1 to 4), or 0 when
// the bytes there are ill-formed (Unicode 15, table 3-7: no overlong form,
// no surrogate, nothing above U+10FFFF, no truncation).
[[nodiscard]] std::size_t utf8_sequence_length(const char* const bytes, const std::size_t at,
                                               const std::size_t end) noexcept {
    const unsigned char lead = static_cast<unsigned char>(bytes[at]);
    if (lead < 0x80U) return 1U;
    std::size_t length = 0U;
    unsigned char second_low = 0x80U;
    unsigned char second_high = 0xBFU;
    if (lead >= 0xC2U && lead <= 0xDFU) {
        length = 2U;
    } else if (lead == 0xE0U) {
        length = 3U;
        second_low = 0xA0U;
    } else if ((lead >= 0xE1U && lead <= 0xECU) || lead == 0xEEU || lead == 0xEFU) {
        length = 3U;
    } else if (lead == 0xEDU) {
        length = 3U;
        second_high = 0x9FU;
    } else if (lead == 0xF0U) {
        length = 4U;
        second_low = 0x90U;
    } else if (lead >= 0xF1U && lead <= 0xF3U) {
        length = 4U;
    } else if (lead == 0xF4U) {
        length = 4U;
        second_high = 0x8FU;
    } else {
        return 0U;
    }
    if (end - at < length) return 0U;
    const unsigned char second = static_cast<unsigned char>(bytes[at + 1U]);
    if (second < second_low || second > second_high) return 0U;
    for (std::size_t index = 2U; index < length; ++index) {
        const unsigned char follower = static_cast<unsigned char>(bytes[at + index]);
        if ((follower & 0xC0U) != 0x80U) return 0U;
    }
    return length;
}

// The line and column of `offset` in `text` (JsonPosition's rules).
[[nodiscard]] JsonPosition position_of(const std::string_view text, const std::size_t offset) noexcept {
    JsonPosition position{};
    position.byte_offset = offset;
    position.line = 1U;
    position.column = 1U;
    std::size_t index = 0U;
    while (index < offset && index < text.size()) {
        const char character = text[index];
        if (character == '\r' || character == '\n') {
            const bool pair = character == '\r' && index + 1U < text.size() && text[index + 1U] == '\n';
            index += pair ? 2U : 1U;
            position.line += 1U;
            position.column = 1U;
            continue;
        }
        const std::size_t length = utf8_sequence_length(text.data(), index, text.size());
        index += length == 0U ? 1U : length;
        position.column += 1U;
    }
    return position;
}

[[nodiscard]] JsonFailure failure_at(const JsonError error, const JsonPosition position) noexcept {
    JsonFailure failure{};
    failure.error = error;
    failure.position = position;
    return failure;
}

[[nodiscard]] JsonFailure no_failure() noexcept {
    const JsonFailure failure{};
    return failure;
}

// ---- the tape writer --------------------------------------------------------

[[nodiscard]] inline bool decimal_digit(const unsigned char byte) noexcept {
    const bool digit = byte >= '0' && byte <= '9';
    return digit;
}

// Past a run of decimal digits from `at`: eight bytes at a time where eight
// are left (a byte is a digit when, less '0', it is below 10; the first
// byte that is not is found by its flag's position), then byte by byte.
[[nodiscard]] inline std::size_t skip_digits(const char* const text, std::size_t at, const std::size_t size) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        while (size - at >= 8U) {
            std::uint64_t chunk = 0U;
            std::memcpy(&chunk, text + at, sizeof(chunk));
            const std::uint64_t less_zero = chunk ^ 0x3030303030303030U;
            const std::uint64_t not_digit =
                (((less_zero & 0x7F7F7F7F7F7F7F7FU) + 0x7676767676767676U) | less_zero) & 0x8080808080808080U;
            if (not_digit != 0U) {
                const std::size_t digits = static_cast<std::size_t>(std::countr_zero(not_digit)) / 8U;
                return at + digits;
            }
            at += 8U;
        }
    }
    while (at < size && decimal_digit(static_cast<unsigned char>(text[at]))) at += 1U;
    return at;
}

[[nodiscard]] i32 hex_value(const unsigned char byte) noexcept {
    if (byte >= '0' && byte <= '9') return static_cast<i32>(byte - '0');
    if (byte >= 'a' && byte <= 'f') return static_cast<i32>(byte - 'a') + 10;
    if (byte >= 'A' && byte <= 'F') return static_cast<i32>(byte - 'A') + 10;
    return -1;
}

// Fixed-size loads (one instruction each, any alignment).
[[nodiscard]] inline std::uint64_t load_8(const char* const bytes) noexcept {
    std::uint64_t value = 0U;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

[[nodiscard]] inline std::uint32_t load_4(const char* const bytes) noexcept {
    std::uint32_t value = 0U;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

// Whether two texts of `bytes` bytes each are equal. Up to 16 bytes, two
// overlapping fixed loads per side, all inside [text, text + bytes).
[[nodiscard]] inline bool same_text(const char* const left, const char* const right, const std::size_t bytes) noexcept {
    if (bytes >= 8U && bytes <= 16U) {
        const bool same = load_8(left) == load_8(right) && load_8(left + bytes - 8U) == load_8(right + bytes - 8U);
        return same;
    }
    if (bytes >= 4U && bytes < 8U) {
        const bool same = load_4(left) == load_4(right) && load_4(left + bytes - 4U) == load_4(right + bytes - 4U);
        return same;
    }
    if (bytes < 4U) {
        for (std::size_t index = 0U; index < bytes; ++index) {
            if (left[index] != right[index]) return false;
        }
        return true;
    }
    const bool same = std::memcmp(left, right, bytes) == 0;
    return same;
}

// Only the low 64 bits of the product contribute to the table index.
[[nodiscard]] inline std::uint64_t mix_name_bits(const std::uint64_t bits) noexcept {
    constexpr std::uint64_t multiplier = 0x9E3779B97F4A7C15U;
    std::uint64_t low = 0;
    static_cast<void>(__builtin_mul_overflow(bits, multiplier, &low));
    return low;
}

// A name's hash for the large-object check: every byte counts (eight at a
// time, the last eight overlapping), so names differing anywhere spread.
// An input can still choose colliding names; the check's probe budget
// (check_large_object) turns that into its sorted form, never into
// quadratic work.
[[nodiscard]] inline std::uint64_t name_hash(const char* const bytes, const std::size_t count) noexcept {
    std::uint64_t mixed = mix_name_bits(static_cast<std::uint64_t>(count) + 1U);
    if (count >= 8U) {
        std::size_t at = 0U;
        while (count - at > 8U) {
            mixed = mix_name_bits(mixed ^ load_8(bytes + at));
            mixed ^= mixed >> 32U;
            at += 8U;
        }
        mixed = mix_name_bits(mixed ^ load_8(bytes + count - 8U));
    } else if (count >= 4U) {
        const std::uint64_t word =
            static_cast<std::uint64_t>(load_4(bytes)) | (static_cast<std::uint64_t>(load_4(bytes + count - 4U)) << 32U);
        mixed = mix_name_bits(mixed ^ word);
    } else if (count > 0U) {
        const std::uint64_t word = static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[0])) |
                                   (static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[count / 2U])) << 8U) |
                                   (static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[count - 1U])) << 16U);
        mixed = mix_name_bits(mixed ^ word);
    }
    mixed ^= mixed >> 29U;
    return mixed;
}

// Orders a large object's names by their decoded bytes, then by position,
// so a repeated name's occurrences sit together, earliest first.
struct NameOrder final {
    const JsonNode* nodes{nullptr};
    const char* arena{nullptr};

    [[nodiscard]] bool operator()(const std::uint32_t left, const std::uint32_t right) const noexcept {
        const JsonNode& left_node = nodes[left];
        const JsonNode& right_node = nodes[right];
        const std::string_view left_text(arena + left_node.offset, left_node.bytes);
        const std::string_view right_text(arena + right_node.offset, right_node.bytes);
        const i32 order = left_text.compare(right_text);
        if (order != 0) return order < 0;
        return left < right;
    }
};

[[nodiscard]] inline JsonNode node_of(const JsonNodeKind kind, const std::size_t offset, const std::size_t bytes,
                                      const std::uint8_t flags) noexcept {
    JsonNode node{};
    node.offset = static_cast<std::uint32_t>(offset);
    node.bytes = static_cast<std::uint32_t>(bytes);
    node.next = 0U;
    node.kind = kind;
    node.flags = flags;
    node.reserved = 0U;
    return node;
}

// A string's read: the index just past its closing quote and its decoded
// length, or an error (the writer's error offset set).
struct StringRead final {
    std::size_t end{0U};
    std::size_t bytes{0U};
    JsonError error{JsonError::none};
};

// An escape's read: where reading and writing continue, or an error.
struct EscapeRead final {
    std::size_t read{0U};
    std::size_t write{0U};
    JsonError error{JsonError::none};
};

// A number's read: the index just past it and its flags, or an error.
struct NumberRead final {
    std::size_t end{0U};
    std::uint8_t flags{0U};
    JsonError error{JsonError::none};
};

// One pass over the input. It reads `text` (never written) and writes the
// arena at the same offsets: each string's decoded bytes from just after
// its opening quote, each number's text where it stands. Structure is not
// copied. The machine's own state (position, depth, counts) is held in
// locals of run(), so the arena's char stores cannot alias it.
template <typename ScanPolicy>
class TapeWriter final {
public:
    TapeWriter(const char* const text, char* const arena, const std::size_t size, const JsonLimits& limits,
               const JsonOptions& options, JsonFrame* const frames, JsonNode* const nodes,
               const std::size_t node_capacity, std::uint32_t* const scratch, const std::size_t scratch_capacity) noexcept
        : text_(text), arena_(arena), size_(size), limits_(limits), options_(options), frames_(frames), nodes_(nodes),
          node_capacity_(node_capacity), scratch_(scratch), scratch_capacity_(scratch_capacity) {}

    // Reads the whole input. JsonError::none with node_count() nodes written,
    // or the error and error_offset().
    //
    // The machine's states are places in this loop, not a variable: the
    // outer loop reads one value; after a scalar or a closed container the
    // inner loop takes separators and closers until a ',' leads to the next
    // value (an object's member name and ':' read on the way), or the root
    // closes. Each state still names what any other byte does: a refusal at
    // that byte.
    [[nodiscard]] JsonError run() noexcept {
        const char* const text = text_;
        const std::size_t size = size_;
        JsonNode* const nodes = nodes_;
        JsonFrame* const frames = frames_;
        const std::size_t node_capacity = node_capacity_;
        const std::uint32_t depth_limit = limits_.depth;
        const std::uint32_t value_limit = limits_.values;
        const std::uint32_t member_limit = limits_.members;
        std::size_t at = 0U;
        std::uint32_t count = 0U;
        std::uint32_t depth = 0U;
        std::uint32_t values = 0U;
        // Whether the innermost open container is an object.
        bool in_object = false;
        while (true) {
            // State: a value.
            at = ScanPolicy::skip_space(text, at, size);
            if (at == size) return fail(JsonError::unexpected_end, at);
            if (depth + 1U > depth_limit) return fail(JsonError::depth_exceeded, at);
            if (values == value_limit) return fail(JsonError::value_limit_exceeded, at);
            // Every value writes one node; the block's size rules out passing
            // the bound (DESIGN.md), so reaching it is a defect.
            if (count == node_capacity) return fail(JsonError::internal, at);
            values += 1U;
            const std::uint32_t index = count;
            std::uint8_t member = 0U;
            if (depth != 0U) {
                JsonFrame& parent = frames[depth - 1U];
                if (parent.last_child != 0U) nodes[parent.last_child].next = index;
                parent.last_child = index;
                parent.members += 1U;
                member = parent.member_flag;
            }
            const unsigned char first = static_cast<unsigned char>(text[at]);
            if (first == '"') {
                const StringRead read = read_string(at + 1U);
                if (read.error != JsonError::none) return read.error;
                nodes[index] = node_of(JsonNodeKind::string, at + 1U, read.bytes, member);
                count += 1U;
                at = read.end;
            } else if (first == '-' || decimal_digit(first)) {
                const NumberRead read = read_number(at);
                if (read.error != JsonError::none) return read.error;
                nodes[index] =
                    node_of(JsonNodeKind::number, at, read.end - at, static_cast<std::uint8_t>(read.flags | member));
                count += 1U;
                at = read.end;
            } else if (first == '{' || first == '[') {
                const bool object = first == '{';
                const JsonNodeKind kind = object ? JsonNodeKind::object : JsonNodeKind::array;
                nodes[index] = node_of(kind, 0U, 0U, member);
                count += 1U;
                JsonFrame& frame = frames[depth];
                frame.container = index;
                frame.last_child = 0U;
                frame.members = 0U;
                frame.kind = kind;
                frame.member_flag = object ? detail::json_node_member : std::uint8_t{0U};
                frame.reserved[0] = 0U;
                frame.reserved[1] = 0U;
                depth += 1U;
                in_object = object;
                at = ScanPolicy::skip_space(text, at + 1U, size);
                if (at == size) return fail(JsonError::unexpected_end, at);
                if (text[at] != (object ? '}' : ']')) {
                    // State: the first member's name, or the first element.
                    if (object) {
                        const NameRead name = read_member_name(at, frame, count);
                        if (name.error != JsonError::none) return name.error;
                        count += 1U;
                        at = name.at;
                    }
                    continue;
                }
                // An empty container closes at once.
                at += 1U;
                const JsonError closed = close_container(frame, count, at);
                if (closed != JsonError::none) return closed;
                depth -= 1U;
                in_object = depth != 0U && frames[depth - 1U].member_flag != 0U;
            } else {
                const LiteralRead literal = read_literal(at, first);
                if (literal.length == 0U) return fail(literal.error, at);
                nodes[index] = node_of(literal.kind, 0U, 0U, member);
                count += 1U;
                at += literal.length;
            }
            // State: after a value, until the next one.
            while (true) {
                at = ScanPolicy::skip_space(text, at, size);
                if (depth == 0U) {
                    if (at != size) return fail(JsonError::content_after_value, at);
                    count_ = count;
                    return JsonError::none;
                }
                if (at == size) return fail(JsonError::unexpected_end, at);
                const JsonFrame& frame = frames[depth - 1U];
                const char next = text[at];
                if (next == ',') {
                    at += 1U;
                    if (frame.members >= member_limit) return fail(JsonError::member_limit_exceeded, at);
                    if (in_object) {
                        // State: a member's name.
                        at = ScanPolicy::skip_space(text, at, size);
                        const NameRead name = read_member_name(at, frame, count);
                        if (name.error != JsonError::none) return name.error;
                        count += 1U;
                        at = name.at;
                    }
                    break;
                }
                if (next != (in_object ? '}' : ']')) return fail(JsonError::syntax_error, at);
                at += 1U;
                const JsonError closed = close_container(frame, count, at);
                if (closed != JsonError::none) return closed;
                depth -= 1U;
                in_object = depth != 0U && frames[depth - 1U].member_flag != 0U;
            }
        }
    }

    [[nodiscard]] std::uint32_t node_count() const noexcept { return count_; }
    [[nodiscard]] std::size_t error_offset() const noexcept { return error_offset_; }

private:
    // A literal's read: its kind and length, or length 0 and the error.
    struct LiteralRead final {
        JsonNodeKind kind{JsonNodeKind::null_value};
        std::size_t length{0U};
        JsonError error{JsonError::none};
    };

    // A member name's read: the index just past its ':', or an error.
    struct NameRead final {
        std::size_t at{0U};
        JsonError error{JsonError::none};
    };

    [[nodiscard]] JsonError fail(const JsonError error, const std::size_t at) noexcept {
        error_offset_ = at;
        return error;
    }

    // A member's name at `at` (whitespace before it skipped), written as
    // node `name` (the caller counts it on success), checked against the
    // object's earlier names when the object is small, and its ':'. The name
    // path (this and read_string) runs once per member, from two places in
    // the machine: inlined there so a member costs no call and the
    // machine's position stays in a register.
    [[nodiscard]] [[gnu::always_inline]] inline NameRead read_member_name(const std::size_t at,
                                                                          const JsonFrame& frame,
                                                                          const std::uint32_t name) noexcept {
        NameRead result{};
        if (at == size_) {
            result.error = fail(JsonError::unexpected_end, at);
            return result;
        }
        if (text_[at] != '"') {
            result.error = fail(JsonError::syntax_error, at);
            return result;
        }
        if (name == node_capacity_) {
            result.error = fail(JsonError::internal, at);
            return result;
        }
        const StringRead read = read_string(at + 1U);
        if (read.error != JsonError::none) {
            result.error = read.error;
            return result;
        }
        nodes_[name] = node_of(JsonNodeKind::name, at + 1U, read.bytes, 0U);
        if (options_.duplicates == JsonDuplicates::refuse && frame.members < json_small_object_members &&
            repeats_earlier_name(frame, name)) {
            result.error = fail(JsonError::duplicate_name, at);
            return result;
        }
        const std::size_t colon = ScanPolicy::skip_space(text_, read.end, size_);
        if (colon == size_) {
            result.error = fail(JsonError::unexpected_end, colon);
            return result;
        }
        if (text_[colon] != ':') {
            result.error = fail(JsonError::syntax_error, colon);
            return result;
        }
        result.at = colon + 1U;
        return result;
    }

    // true, false or null at `at`, whose first byte is `first`; anything
    // else that cannot start a value is a syntax error.
    [[nodiscard]] LiteralRead read_literal(const std::size_t at, const unsigned char first) const noexcept {
        const char* const text = text_ + at;
        const std::size_t left = size_ - at;
        LiteralRead read{};
        read.error = JsonError::invalid_literal;
        if (first == 't') {
            if (left >= 4U && load_4(text) == load_4("true")) {
                read.kind = JsonNodeKind::true_value;
                read.length = 4U;
            }
            return read;
        }
        if (first == 'f') {
            if (left >= 5U && load_4(text) == load_4("fals") && text[4] == 'e') {
                read.kind = JsonNodeKind::false_value;
                read.length = 5U;
            }
            return read;
        }
        if (first == 'n') {
            if (left >= 4U && load_4(text) == load_4("null")) {
                read.kind = JsonNodeKind::null_value;
                read.length = 4U;
            }
            return read;
        }
        read.error = JsonError::syntax_error;
        return read;
    }

    // Whether name node `name` repeats a name of the object's members so
    // far (each the node before its value).
    [[nodiscard]] bool repeats_earlier_name(const JsonFrame& frame, const std::uint32_t name) const noexcept {
        const JsonNode& named = nodes_[name];
        const char* const name_text = arena_ + named.offset;
        std::uint32_t value = frame.members == 0U ? 0U : frame.container + 2U;
        while (value != 0U) {
            const JsonNode& other = nodes_[value - 1U];
            if (other.bytes == named.bytes && same_text(arena_ + other.offset, name_text, named.bytes)) return true;
            value = nodes_[value].next;
        }
        return false;
    }

    // Closes a container: its end and count, and a large object's check for
    // a repeated name. `count` is the node count now, `at` just past the
    // closer. The caller pops the frame.
    [[nodiscard]] JsonError close_container(const JsonFrame& frame, const std::uint32_t count,
                                            const std::size_t at) noexcept {
        JsonNode& container = nodes_[frame.container];
        container.offset = count;
        container.bytes = frame.members;
        if (frame.member_flag != 0U && options_.duplicates == JsonDuplicates::refuse &&
            frame.members > json_small_object_members) {
            const JsonError checked = check_large_object(frame, at);
            return checked;
        }
        return JsonError::none;
    }

    // A large object's names into a hash table in the scratch block, in
    // document order: the first name found already there is the earliest
    // second occurrence of any name. Probing has a budget of twice the
    // member count (plus 64); an input that spends it (colliding names) is
    // checked by sorting instead, so the work is at most linear before the
    // O(m log m) sort, whatever the names.
    [[nodiscard]] JsonError check_large_object(const JsonFrame& frame, const std::size_t at) noexcept {
        const std::size_t members = frame.members;
        std::size_t table_size = 16U;
        while (table_size < 2U * members) table_size *= 2U;
        if (table_size > scratch_capacity_) return fail(JsonError::internal, at);
        std::fill_n(scratch_, table_size, std::uint32_t{0U});
        const std::size_t mask = table_size - 1U;
        std::size_t budget = 2U * members + 64U;
        std::uint32_t value = frame.container + 2U;
        while (value != 0U) {
            const std::uint32_t name = value - 1U;
            const JsonNode& named = nodes_[name];
            const char* const name_text = arena_ + named.offset;
            std::size_t slot = static_cast<std::size_t>(name_hash(name_text, named.bytes)) & mask;
            while (scratch_[slot] != 0U) {
                const JsonNode& other = nodes_[scratch_[slot]];
                if (other.bytes == named.bytes && same_text(arena_ + other.offset, name_text, named.bytes)) {
                    // A name's decoded text starts just after its opening quote.
                    return fail(JsonError::duplicate_name, named.offset - 1U);
                }
                if (budget == 0U) {
                    const JsonError sorted = check_large_object_sorted(frame);
                    return sorted;
                }
                budget -= 1U;
                slot = (slot + 1U) & mask;
            }
            scratch_[slot] = name;
            value = nodes_[value].next;
        }
        return JsonError::none;
    }

    // The same answer by sorting the object's names (scratch holds them:
    // its capacity is at least twice the member count).
    [[nodiscard]] JsonError check_large_object_sorted(const JsonFrame& frame) noexcept {
        std::uint32_t filled = 0U;
        std::uint32_t value = frame.container + 2U;
        while (value != 0U) {
            scratch_[filled] = value - 1U;
            filled += 1U;
            value = nodes_[value].next;
        }
        NameOrder order{};
        order.nodes = nodes_;
        order.arena = arena_;
        std::sort(scratch_, scratch_ + filled, order);
        std::uint32_t earliest_repeat = 0U;
        for (std::uint32_t index = 1U; index < filled; ++index) {
            const JsonNode& earlier = nodes_[scratch_[index - 1U]];
            const std::uint32_t later = scratch_[index];
            const JsonNode& later_node = nodes_[later];
            if (earlier.bytes != later_node.bytes ||
                !same_text(arena_ + earlier.offset, arena_ + later_node.offset, later_node.bytes)) {
                continue;
            }
            if (earliest_repeat == 0U || later < earliest_repeat) earliest_repeat = later;
        }
        if (earliest_repeat == 0U) return JsonError::none;
        return fail(JsonError::duplicate_name, nodes_[earliest_repeat].offset - 1U);
    }

    // The number at `start`, checked against the grammar and its text copied
    // to the arena at the same offset.
    [[nodiscard]] NumberRead read_number(const std::size_t start) noexcept {
        const char* const text = text_;
        const std::size_t size = size_;
        NumberRead read{};
        std::size_t cursor = start;
        std::uint8_t flags = detail::json_node_integral;
        if (text[cursor] == '-') {
            flags = static_cast<std::uint8_t>(flags | detail::json_node_negative);
            cursor += 1U;
        }
        if (cursor == size) {
            read.error = fail(JsonError::invalid_number, cursor);
            return read;
        }
        if (text[cursor] == '0') {
            cursor += 1U;
        } else if (decimal_digit(static_cast<unsigned char>(text[cursor]))) {
            cursor = skip_digits(text, cursor, size);
        } else {
            read.error = fail(JsonError::invalid_number, cursor);
            return read;
        }
        if (cursor < size && text[cursor] == '.') {
            flags = static_cast<std::uint8_t>(flags & ~detail::json_node_integral);
            cursor += 1U;
            if (cursor == size || !decimal_digit(static_cast<unsigned char>(text[cursor]))) {
                read.error = fail(JsonError::invalid_number, cursor);
                return read;
            }
            cursor = skip_digits(text, cursor, size);
        }
        if (cursor < size && (text[cursor] == 'e' || text[cursor] == 'E')) {
            flags = static_cast<std::uint8_t>(flags & ~detail::json_node_integral);
            cursor += 1U;
            if (cursor < size && (text[cursor] == '+' || text[cursor] == '-')) cursor += 1U;
            if (cursor == size || !decimal_digit(static_cast<unsigned char>(text[cursor]))) {
                read.error = fail(JsonError::invalid_number, cursor);
                return read;
            }
            while (cursor < size && decimal_digit(static_cast<unsigned char>(text[cursor]))) cursor += 1U;
        }
        const std::size_t length = cursor - start;
        if (length > limits_.number_bytes) {
            read.error = fail(JsonError::number_too_long, start);
            return read;
        }
        // Fixed 16- or 32-byte copies for the usual numbers (the tail lands
        // where later text, if any, is written again); a long one copies
        // exactly.
        if (length <= 16U && size - start >= 16U) {
            char block[16];
            std::memcpy(MutableView<char>(block).data(), text + start, sizeof(block));
            std::memcpy(arena_ + start, View<char>(block).data(), sizeof(block));
        } else if (length <= 32U && size - start >= 32U) {
            char block[32];
            std::memcpy(MutableView<char>(block).data(), text + start, sizeof(block));
            std::memcpy(arena_ + start, View<char>(block).data(), sizeof(block));
        } else {
            std::memcpy(arena_ + start, text + start, length);
        }
        read.end = cursor;
        read.flags = flags;
        return read;
    }

    // Four hexadecimal digits at `at`; -1 with the error offset set when
    // they are not there.
    [[nodiscard]] i32 read_hex4(const std::size_t at) noexcept {
        if (size_ - at < 4U) {
            error_offset_ = at;
            return -1;
        }
        i32 value = 0;
        for (std::size_t index = 0U; index < 4U; ++index) {
            const i32 digit = hex_value(static_cast<unsigned char>(text_[at + index]));
            if (digit < 0) {
                error_offset_ = at + index;
                return -1;
            }
            value = value * 16 + digit;
        }
        return value;
    }

    // The escape at `escape` (its backslash), decoded and written to the
    // arena at `write`. `start` is where the string's decoded text begins.
    [[nodiscard]] EscapeRead read_escape(const std::size_t escape, const std::size_t write,
                                         const std::size_t start) noexcept {
        EscapeRead read{};
        if (escape + 1U == size_) {
            read.error = fail(JsonError::unexpected_end, escape + 1U);
            return read;
        }
        char decoded[4] = {0, 0, 0, 0};
        std::size_t length = 1U;
        std::size_t consumed = 2U;
        const unsigned char letter = static_cast<unsigned char>(text_[escape + 1U]);
        switch (letter) {
        case '"':
            decoded[0] = '"';
            break;
        case '\\':
            decoded[0] = '\\';
            break;
        case '/':
            decoded[0] = '/';
            break;
        case 'b':
            decoded[0] = '\b';
            break;
        case 'f':
            decoded[0] = '\f';
            break;
        case 'n':
            decoded[0] = '\n';
            break;
        case 'r':
            decoded[0] = '\r';
            break;
        case 't':
            decoded[0] = '\t';
            break;
        case 'u': {
            const i32 first = read_hex4(escape + 2U);
            if (first < 0) {
                read.error = JsonError::invalid_escape;
                return read;
            }
            std::uint32_t scalar = static_cast<std::uint32_t>(first);
            consumed = 6U;
            if (scalar >= 0xDC00U && scalar <= 0xDFFFU) {
                read.error = fail(JsonError::invalid_unicode_escape, escape);
                return read;
            }
            if (scalar >= 0xD800U && scalar <= 0xDBFFU) {
                const std::size_t pair = escape + 6U;
                if (size_ - pair < 2U || text_[pair] != '\\' || text_[pair + 1U] != 'u') {
                    read.error = fail(JsonError::invalid_unicode_escape, escape);
                    return read;
                }
                const i32 second = read_hex4(pair + 2U);
                if (second < 0) {
                    read.error = JsonError::invalid_escape;
                    return read;
                }
                const std::uint32_t low = static_cast<std::uint32_t>(second);
                if (low < 0xDC00U || low > 0xDFFFU) {
                    read.error = fail(JsonError::invalid_unicode_escape, escape);
                    return read;
                }
                scalar = 0x10000U + ((scalar - 0xD800U) << 10U) + (low - 0xDC00U);
                consumed = 12U;
            }
            if (scalar == 0U && options_.refuse_nul) {
                read.error = fail(JsonError::nul_character, escape);
                return read;
            }
            if (scalar < 0x80U) {
                decoded[0] = static_cast<char>(scalar);
            } else if (scalar < 0x800U) {
                decoded[0] = static_cast<char>(0xC0U | (scalar >> 6U));
                decoded[1] = static_cast<char>(0x80U | (scalar & 0x3FU));
                length = 2U;
            } else if (scalar < 0x10000U) {
                decoded[0] = static_cast<char>(0xE0U | (scalar >> 12U));
                decoded[1] = static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU));
                decoded[2] = static_cast<char>(0x80U | (scalar & 0x3FU));
                length = 3U;
            } else {
                decoded[0] = static_cast<char>(0xF0U | (scalar >> 18U));
                decoded[1] = static_cast<char>(0x80U | ((scalar >> 12U) & 0x3FU));
                decoded[2] = static_cast<char>(0x80U | ((scalar >> 6U) & 0x3FU));
                decoded[3] = static_cast<char>(0x80U | (scalar & 0x3FU));
                length = 4U;
            }
            break;
        }
        default:
            read.error = fail(JsonError::invalid_escape, escape);
            return read;
        }
        if (write - start + length > limits_.string_bytes) {
            read.error = fail(JsonError::string_too_long, escape);
            return read;
        }
        // The decoded form is never longer than the escape, and write <=
        // escape, so the arena store stays below what is still to be read.
        std::memcpy(arena_ + write, View<char>(decoded).data(), length);
        read.write = write + length;
        read.read = escape + consumed;
        return read;
    }

    // A string or name whose text starts at `start` (just past its opening
    // quote), decoded into the arena from `start`: its text moves down over
    // the escapes' extra bytes, never past what is still to be read.
    [[nodiscard]] [[gnu::always_inline]] inline StringRead read_string(const std::size_t start) noexcept {
        const char* const text = text_;
        char* const arena = arena_;
        const std::size_t size = size_;
        const std::size_t string_limit = limits_.string_bytes;
        StringRead result{};
        std::size_t read = start;
        std::size_t write = start;
        while (true) {
            const detail::CopiedRun run = ScanPolicy::copy_run(text, arena, read, write, size);
            if (run.write - start > string_limit) {
                const std::size_t held = write - start;
                result.error = fail(JsonError::string_too_long, read + (string_limit - held));
                return result;
            }
            read = run.read;
            write = run.write;
            if (read == size) {
                result.error = fail(JsonError::unexpected_end, read);
                return result;
            }
            const unsigned char stop = static_cast<unsigned char>(text[read]);
            if (stop == '"') break;
            if (stop == '\\') {
                const EscapeRead escaped = read_escape(read, write, start);
                if (escaped.error != JsonError::none) {
                    result.error = escaped.error;
                    return result;
                }
                read = escaped.read;
                write = escaped.write;
                continue;
            }
            if (stop == 0U) {
                result.error = fail(JsonError::nul_character, read);
                return result;
            }
            if (stop < 0x20U) {
                result.error = fail(JsonError::control_character, read);
                return result;
            }
            // At or above 0x80: UTF-8 sequences, while they continue.
            while (read < size && static_cast<unsigned char>(text[read]) >= 0x80U) {
                // Two- and three-byte sequences with four bytes left: one
                // load gives the continuation bytes, one store copies them
                // (the fourth lands where later text is written again; write
                // <= read, so it stays inside the arena). Table 3-7's ranges:
                // a two-byte lead C2-DF; a three-byte lead E1-EC or EE-EF
                // takes any continuation, E0 and ED are left to the general
                // check below, as are four-byte sequences.
                if (size - read >= 4U) {
                    const unsigned char lead = static_cast<unsigned char>(text[read]);
                    const unsigned char second = static_cast<unsigned char>(text[read + 1U]);
                    const unsigned char third = static_cast<unsigned char>(text[read + 2U]);
                    const bool second_follows = (second & 0xC0U) == 0x80U;
                    std::size_t quick = 0U;
                    if (lead >= 0xC2U && lead <= 0xDFU && second_follows) {
                        quick = 2U;
                    } else if (((lead >= 0xE1U && lead <= 0xECU) || lead == 0xEEU || lead == 0xEFU) &&
                               second_follows && (third & 0xC0U) == 0x80U) {
                        quick = 3U;
                    }
                    if (quick != 0U) {
                        if (write - start + quick > string_limit) {
                            result.error = fail(JsonError::string_too_long, read);
                            return result;
                        }
                        char sequence[4];
                        std::memcpy(MutableView<char>(sequence).data(), text + read, sizeof(sequence));
                        std::memcpy(arena + write, View<char>(sequence).data(), sizeof(sequence));
                        write += quick;
                        read += quick;
                        continue;
                    }
                }
                const std::size_t length = utf8_sequence_length(text, read, size);
                if (length == 0U) {
                    result.error = fail(JsonError::invalid_utf8, read);
                    return result;
                }
                if (write - start + length > string_limit) {
                    result.error = fail(JsonError::string_too_long, read);
                    return result;
                }
                for (std::size_t index = 0U; index < length; ++index) arena[write + index] = text[read + index];
                write += length;
                read += length;
            }
        }
        result.end = read + 1U;
        result.bytes = write - start;
        return result;
    }

    const char* text_;
    char* arena_;
    std::size_t size_;
    // Copies, so each use is one load.
    const JsonLimits limits_;
    const JsonOptions options_;
    JsonFrame* frames_;
    JsonNode* nodes_;
    std::size_t node_capacity_;
    std::uint32_t* scratch_;
    std::size_t scratch_capacity_;
    std::uint32_t count_{0U};
    std::size_t error_offset_{0U};
};

// The tape writer's outcome, kernel set chosen.
struct TapeOutcome final {
    JsonError error{JsonError::none};
    std::size_t error_offset{0U};
    std::uint32_t node_count{0U};
};

template <typename ScanPolicy>
[[nodiscard]] TapeOutcome write_tape(const char* const text, char* const arena, const std::size_t size,
                                     const JsonLimits& limits, const JsonOptions& options, JsonFrame* const frames,
                                     JsonNode* const nodes, const std::size_t node_capacity,
                                     std::uint32_t* const scratch, const std::size_t scratch_capacity) noexcept {
    TapeWriter<ScanPolicy> writer(text, arena, size, limits, options, frames, nodes, node_capacity, scratch,
                                  scratch_capacity);
    TapeOutcome outcome{};
    outcome.error = writer.run();
    outcome.error_offset = writer.error_offset();
    outcome.node_count = writer.node_count();
    return outcome;
}

} // namespace

const char* json_error_text_t::operator()(const JsonError error) const noexcept {
    switch (error) {
    case JsonError::none:
        return "none";
    case JsonError::invalid_limits:
        return "invalid_limits";
    case JsonError::input_too_large:
        return "input_too_large";
    case JsonError::byte_order_mark:
        return "byte_order_mark";
    case JsonError::invalid_utf8:
        return "invalid_utf8";
    case JsonError::unexpected_end:
        return "unexpected_end";
    case JsonError::syntax_error:
        return "syntax_error";
    case JsonError::invalid_literal:
        return "invalid_literal";
    case JsonError::invalid_number:
        return "invalid_number";
    case JsonError::number_too_long:
        return "number_too_long";
    case JsonError::invalid_escape:
        return "invalid_escape";
    case JsonError::invalid_unicode_escape:
        return "invalid_unicode_escape";
    case JsonError::control_character:
        return "control_character";
    case JsonError::nul_character:
        return "nul_character";
    case JsonError::string_too_long:
        return "string_too_long";
    case JsonError::depth_exceeded:
        return "depth_exceeded";
    case JsonError::value_limit_exceeded:
        return "value_limit_exceeded";
    case JsonError::member_limit_exceeded:
        return "member_limit_exceeded";
    case JsonError::duplicate_name:
        return "duplicate_name";
    case JsonError::content_after_value:
        return "content_after_value";
    case JsonError::out_of_memory:
        return "out_of_memory";
    case JsonError::block_too_small:
        return "block_too_small";
    case JsonError::misuse:
        return "misuse";
    case JsonError::internal:
        return "internal";
    default:
        return "unknown";
    }
}

JsonFailure JsonTapeReader::prepare(const char* const text, const usize text_bytes, const JsonLimits& limits,
                                    const JsonOptions& options, const bool vector_scan, char* const arena,
                                    const usize arena_bytes) noexcept {
    if (stage_ != Stage::fresh) return failure_at(JsonError::misuse, JsonPosition{});
    stage_ = Stage::failed;
    if (!json_limits_valid(limits)) return failure_at(JsonError::invalid_limits, JsonPosition{});
    if (text == nullptr && text_bytes != 0U) return failure_at(JsonError::misuse, JsonPosition{});
    const std::string_view input = text_bytes == 0U ? std::string_view{} : std::string_view(text, text_bytes);
    if (input.size() > limits.input_bytes || input.size() > largest_input) {
        JsonPosition position = position_of(input, 0U);
        position.byte_offset = std::min(limits.input_bytes, largest_input);
        return failure_at(JsonError::input_too_large, position);
    }
    if ((arena == nullptr && !input.empty()) || arena_bytes < input.size()) return failure_at(JsonError::block_too_small, JsonPosition{});
    if (input.size() >= 3U && input.substr(0U, 3U) == "\xEF\xBB\xBF") {
        return failure_at(JsonError::byte_order_mark, position_of(input, 0U));
    }
    text_ = input.data();
    text_bytes_ = input.size();
    limits_ = limits;
    options_ = options;
    scan_ = vector_scan ? Scan::intrinsics : Scan::scalar;
    arena_ = arena;
    node_capacity_ = detail::json_node_capacity(input.size(), limits);
    name_scratch_capacity_ = detail::json_scratch_capacity(input.size(), limits, options.duplicates);
    node_block_bytes_ = json_block_layout(limits.depth, node_capacity_, name_scratch_capacity_).bytes;
    stage_ = Stage::prepared;
    return no_failure();
}

JsonFailure JsonTapeReader::read(void* const node_block, const usize node_block_size, JsonTape& tape) noexcept {
    if (stage_ != Stage::prepared) return failure_at(JsonError::misuse, JsonPosition{});
    stage_ = Stage::failed;
    const uptr address = address_value(node_block);
    if (node_block == nullptr || node_block_size < node_block_bytes_ || address % json_block_alignment != 0U) {
        return failure_at(JsonError::block_too_small, JsonPosition{});
    }
    const JsonBlockLayout layout = json_block_layout(limits_.depth, node_capacity_, name_scratch_capacity_);
    // Each table starts at a multiple of json_block_alignment (16-byte
    // frames and nodes), inside a block aligned to it. The tables hold plain
    // aggregates the reader writes field by field before reading.
    unsigned char* const base = static_cast<unsigned char*>(node_block);
    JsonFrame* const frames = storage_as<JsonFrame, json_block_alignment>(base + layout.frames_offset);
    JsonNode* const nodes = storage_as<JsonNode, json_block_alignment>(base + layout.nodes_offset);
    u32* const scratch = storage_as<u32, json_block_alignment>(base + layout.scratch_offset);
    TapeOutcome outcome{};
    if (scan_ == Scan::autovectorized) {
        outcome = write_tape<detail::AutovectorizedScan>(text_, arena_, text_bytes_, limits_, options_, frames,
                                                         nodes, node_capacity_, scratch, name_scratch_capacity_);
    } else if (scan_ == Scan::intrinsics) {
        outcome = write_tape<detail::VectorScan>(text_, arena_, text_bytes_, limits_, options_, frames, nodes,
                                                 node_capacity_, scratch, name_scratch_capacity_);
    } else {
        outcome = write_tape<detail::ScalarScan>(text_, arena_, text_bytes_, limits_, options_, frames, nodes,
                                                 node_capacity_, scratch, name_scratch_capacity_);
    }
    const std::string_view input = text_bytes_ == 0U ? std::string_view{} : std::string_view(text_, text_bytes_);
    if (outcome.error != JsonError::none) return failure_at(outcome.error, position_of(input, outcome.error_offset));
    tape.nodes = nodes;
    tape.count = outcome.node_count;
    tape.arena = arena_;
    stage_ = Stage::read;
    return no_failure();
}

} // namespace stxlib
