// The JSON reader's core (include/stxlib/json_tape.hpp): prepare's
// copy-and-count, the node bound, and one flat state machine over the arena
// that writes the tape. No allocation, no host call, no STXlib state: the
// web interface links this file alone (runtime/web/json.cpp).

#include "stxlib/json_tape.hpp"

#include "algorithms/json/scan.hpp"
#include "stxlib/casts.hpp"

#include <algorithm>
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

[[nodiscard]] bool json_whitespace(const unsigned char byte) noexcept {
    const bool space = byte == ' ' || byte == '\n' || byte == '\r' || byte == '\t';
    return space;
}

[[nodiscard]] bool decimal_digit(const unsigned char byte) noexcept {
    const bool digit = byte >= '0' && byte <= '9';
    return digit;
}

[[nodiscard]] int hex_value(const unsigned char byte) noexcept {
    if (byte >= '0' && byte <= '9') return static_cast<int>(byte - '0');
    if (byte >= 'a' && byte <= 'f') return static_cast<int>(byte - 'a') + 10;
    if (byte >= 'A' && byte <= 'F') return static_cast<int>(byte - 'A') + 10;
    return -1;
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
        const int order = left_text.compare(right_text);
        if (order != 0) return order < 0;
        return left < right;
    }
};

// What the state machine expects next.
enum class Step : std::uint8_t {
    value = 0,
    name = 1,
    after_value = 2,
    done = 3,
};

template <typename ScanPolicy>
class TapeWriter final {
public:
    TapeWriter(char* const arena, const std::size_t size, const JsonLimits& limits, const JsonOptions& options,
               JsonFrame* const frames, JsonNode* const nodes, const std::size_t node_capacity,
               std::uint32_t* const scratch, const std::size_t scratch_capacity) noexcept
        : arena_(arena), size_(size), limits_(limits), options_(options), frames_(frames), nodes_(nodes),
          node_capacity_(node_capacity), scratch_(scratch), scratch_capacity_(scratch_capacity) {}

    // Reads the whole input. JsonError::none with node_count() nodes written,
    // or the error and error_offset().
    [[nodiscard]] JsonError run() noexcept {
        Step step = Step::value;
        while (true) {
            JsonError error = JsonError::none;
            switch (step) {
            case Step::value:
                error = read_value(step);
                break;
            case Step::name:
                error = read_name(step);
                break;
            case Step::after_value:
                error = read_after_value(step);
                break;
            case Step::done:
                return JsonError::none;
            default:
                return fail(JsonError::internal, at_);
            }
            if (error != JsonError::none) return error;
        }
    }

    [[nodiscard]] std::uint32_t node_count() const noexcept { return count_; }
    [[nodiscard]] std::size_t error_offset() const noexcept { return error_offset_; }

private:
    [[nodiscard]] unsigned char byte(const std::size_t at) const noexcept {
        return static_cast<unsigned char>(arena_[at]);
    }

    [[nodiscard]] JsonError fail(const JsonError error, const std::size_t at) noexcept {
        error_offset_ = at;
        return error;
    }

    void skip_whitespace() noexcept {
        while (at_ < size_ && json_whitespace(byte(at_))) at_ += 1U;
    }

    // Adds a node and, unless it is a name, links it into the open
    // container as its next child. False past the node bound, which the
    // block's size rules out (DESIGN.md): reaching it is a defect.
    [[nodiscard]] bool add_node(const JsonNodeKind kind, const std::uint32_t offset, const std::uint32_t bytes,
                                std::uint8_t flags) noexcept {
        if (count_ == node_capacity_) return false;
        const std::uint32_t index = count_;
        count_ += 1U;
        if (kind != JsonNodeKind::name && depth_ != 0U) {
            JsonFrame& parent = frames_[depth_ - 1U];
            if (parent.last_child != 0U) nodes_[parent.last_child].next = index;
            parent.last_child = index;
            parent.members += 1U;
            if (parent.kind == JsonNodeKind::object) flags = static_cast<std::uint8_t>(flags | detail::json_node_member);
        }
        JsonNode& node = nodes_[index];
        node.offset = offset;
        node.bytes = bytes;
        node.next = 0U;
        node.kind = kind;
        node.flags = flags;
        node.reserved = 0U;
        return true;
    }

    // The value the state machine needs: a container opens, a scalar is
    // read whole.
    [[nodiscard]] JsonError read_value(Step& step) noexcept {
        skip_whitespace();
        if (at_ == size_) return fail(JsonError::unexpected_end, at_);
        if (depth_ + 1U > limits_.depth) return fail(JsonError::depth_exceeded, at_);
        if (values_ == limits_.values) return fail(JsonError::value_limit_exceeded, at_);
        values_ += 1U;
        const unsigned char first = byte(at_);
        if (first == '{' || first == '[') {
            const JsonNodeKind kind = first == '{' ? JsonNodeKind::object : JsonNodeKind::array;
            const std::uint32_t index = count_;
            if (!add_node(kind, 0U, 0U, 0U)) return fail(JsonError::internal, at_);
            JsonFrame& frame = frames_[depth_];
            frame.container = index;
            frame.last_child = 0U;
            frame.members = 0U;
            frame.kind = kind;
            depth_ += 1U;
            at_ += 1U;
            skip_whitespace();
            if (at_ == size_) return fail(JsonError::unexpected_end, at_);
            const unsigned char closer = kind == JsonNodeKind::object ? '}' : ']';
            if (byte(at_) == closer) {
                at_ += 1U;
                step = Step::after_value;
                const JsonError closed = close_container();
                return closed;
            }
            step = kind == JsonNodeKind::object ? Step::name : Step::value;
            return JsonError::none;
        }
        step = Step::after_value;
        if (first == '"') {
            const JsonError read = read_string(JsonNodeKind::string);
            return read;
        }
        if (first == '-' || decimal_digit(first)) {
            const JsonError read = read_number();
            return read;
        }
        if (first == 't') {
            const JsonError read = read_literal("true", JsonNodeKind::true_value);
            return read;
        }
        if (first == 'f') {
            const JsonError read = read_literal("false", JsonNodeKind::false_value);
            return read;
        }
        if (first == 'n') {
            const JsonError read = read_literal("null", JsonNodeKind::null_value);
            return read;
        }
        return fail(JsonError::syntax_error, at_);
    }

    // After a value: the end of the document, a separator, or its
    // container's closer.
    [[nodiscard]] JsonError read_after_value(Step& step) noexcept {
        skip_whitespace();
        if (depth_ == 0U) {
            if (at_ != size_) return fail(JsonError::content_after_value, at_);
            step = Step::done;
            return JsonError::none;
        }
        if (at_ == size_) return fail(JsonError::unexpected_end, at_);
        const JsonFrame& frame = frames_[depth_ - 1U];
        const unsigned char next = byte(at_);
        if (next == ',') {
            at_ += 1U;
            if (frame.members >= limits_.members) return fail(JsonError::member_limit_exceeded, at_);
            step = frame.kind == JsonNodeKind::object ? Step::name : Step::value;
            return JsonError::none;
        }
        const unsigned char closer = frame.kind == JsonNodeKind::object ? '}' : ']';
        if (next != closer) return fail(JsonError::syntax_error, at_);
        at_ += 1U;
        step = Step::after_value;
        const JsonError closed = close_container();
        return closed;
    }

    // A member's name, unrepeated in a small object, and its ':'.
    [[nodiscard]] JsonError read_name(Step& step) noexcept {
        skip_whitespace();
        if (at_ == size_) return fail(JsonError::unexpected_end, at_);
        if (byte(at_) != '"') return fail(JsonError::syntax_error, at_);
        const std::size_t quote = at_;
        const std::uint32_t name = count_;
        const JsonError read = read_string(JsonNodeKind::name);
        if (read != JsonError::none) return read;
        const JsonFrame& frame = frames_[depth_ - 1U];
        if (options_.duplicates == JsonDuplicates::refuse && frame.members < json_small_object_members &&
            repeats_earlier_name(frame, name)) {
            return fail(JsonError::duplicate_name, quote);
        }
        skip_whitespace();
        if (at_ == size_) return fail(JsonError::unexpected_end, at_);
        if (byte(at_) != ':') return fail(JsonError::syntax_error, at_);
        at_ += 1U;
        step = Step::value;
        return JsonError::none;
    }

    [[nodiscard]] std::string_view node_text(const std::uint32_t index) const noexcept {
        const JsonNode& node = nodes_[index];
        const std::string_view text(arena_ + node.offset, node.bytes);
        return text;
    }

    // Whether name node `name` repeats a name of the object's members so
    // far (each the node before its value).
    [[nodiscard]] bool repeats_earlier_name(const JsonFrame& frame, const std::uint32_t name) const noexcept {
        const std::string_view text = node_text(name);
        std::uint32_t value = frame.members == 0U ? 0U : frame.container + 2U;
        while (value != 0U) {
            if (node_text(value - 1U) == text) return true;
            value = nodes_[value].next;
        }
        return false;
    }

    // Closes the top container: its end and count, and a large object's
    // check for a repeated name.
    [[nodiscard]] JsonError close_container() noexcept {
        const JsonFrame& frame = frames_[depth_ - 1U];
        JsonNode& container = nodes_[frame.container];
        container.offset = count_;
        container.bytes = frame.members;
        if (frame.kind == JsonNodeKind::object && options_.duplicates == JsonDuplicates::refuse &&
            frame.members > json_small_object_members) {
            const JsonError checked = check_large_object(frame);
            if (checked != JsonError::none) return checked;
        }
        depth_ -= 1U;
        return JsonError::none;
    }

    // Sorts the object's names into the scratch table and reports the
    // earliest second occurrence of any name.
    [[nodiscard]] JsonError check_large_object(const JsonFrame& frame) noexcept {
        if (frame.members > scratch_capacity_) return fail(JsonError::internal, at_);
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
            const std::uint32_t earlier = scratch_[index - 1U];
            const std::uint32_t later = scratch_[index];
            if (node_text(earlier) != node_text(later)) continue;
            if (earliest_repeat == 0U || later < earliest_repeat) earliest_repeat = later;
        }
        if (earliest_repeat == 0U) return JsonError::none;
        // A name's decoded text starts just after its opening quote.
        return fail(JsonError::duplicate_name, nodes_[earliest_repeat].offset - 1U);
    }

    [[nodiscard]] JsonError read_literal(const std::string_view literal, const JsonNodeKind kind) noexcept {
        if (size_ - at_ < literal.size() || std::memcmp(arena_ + at_, literal.data(), literal.size()) != 0) {
            return fail(JsonError::invalid_literal, at_);
        }
        if (!add_node(kind, 0U, 0U, 0U)) return fail(JsonError::internal, at_);
        at_ += literal.size();
        return JsonError::none;
    }

    [[nodiscard]] JsonError read_number() noexcept {
        const std::size_t start = at_;
        std::uint8_t flags = detail::json_node_integral;
        if (byte(at_) == '-') {
            flags = static_cast<std::uint8_t>(flags | detail::json_node_negative);
            at_ += 1U;
        }
        if (at_ == size_) return fail(JsonError::invalid_number, at_);
        if (byte(at_) == '0') {
            at_ += 1U;
        } else if (decimal_digit(byte(at_))) {
            while (at_ < size_ && decimal_digit(byte(at_))) at_ += 1U;
        } else {
            return fail(JsonError::invalid_number, at_);
        }
        if (at_ < size_ && byte(at_) == '.') {
            flags = static_cast<std::uint8_t>(flags & ~detail::json_node_integral);
            at_ += 1U;
            if (at_ == size_ || !decimal_digit(byte(at_))) return fail(JsonError::invalid_number, at_);
            while (at_ < size_ && decimal_digit(byte(at_))) at_ += 1U;
        }
        if (at_ < size_ && (byte(at_) == 'e' || byte(at_) == 'E')) {
            flags = static_cast<std::uint8_t>(flags & ~detail::json_node_integral);
            at_ += 1U;
            if (at_ < size_ && (byte(at_) == '+' || byte(at_) == '-')) at_ += 1U;
            if (at_ == size_ || !decimal_digit(byte(at_))) return fail(JsonError::invalid_number, at_);
            while (at_ < size_ && decimal_digit(byte(at_))) at_ += 1U;
        }
        const std::size_t length = at_ - start;
        if (length > limits_.number_bytes) return fail(JsonError::number_too_long, start);
        if (!add_node(JsonNodeKind::number, static_cast<std::uint32_t>(start), static_cast<std::uint32_t>(length), flags)) {
            return fail(JsonError::internal, start);
        }
        return JsonError::none;
    }

    // Four hexadecimal digits at `at`; -1 with the error offset set when
    // they are not there.
    [[nodiscard]] int read_hex4(const std::size_t at) noexcept {
        if (size_ - at < 4U) {
            error_offset_ = at;
            return -1;
        }
        int value = 0;
        for (std::size_t index = 0U; index < 4U; ++index) {
            const int digit = hex_value(byte(at + index));
            if (digit < 0) {
                error_offset_ = at + index;
                return -1;
            }
            value = value * 16 + digit;
        }
        return value;
    }

    // The escape at `read` (its backslash), decoded and written at `write`;
    // both advance. `start` is where the string's decoded text begins.
    [[nodiscard]] JsonError read_escape(std::size_t& read, std::size_t& write, const std::size_t start) noexcept {
        const std::size_t escape = read;
        if (escape + 1U == size_) return fail(JsonError::unexpected_end, escape + 1U);
        char decoded[4] = {0, 0, 0, 0};
        std::size_t length = 1U;
        std::size_t consumed = 2U;
        const unsigned char letter = byte(escape + 1U);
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
            const int first = read_hex4(escape + 2U);
            if (first < 0) return JsonError::invalid_escape;
            std::uint32_t scalar = static_cast<std::uint32_t>(first);
            consumed = 6U;
            if (scalar >= 0xDC00U && scalar <= 0xDFFFU) return fail(JsonError::invalid_unicode_escape, escape);
            if (scalar >= 0xD800U && scalar <= 0xDBFFU) {
                const std::size_t pair = escape + 6U;
                if (size_ - pair < 2U || byte(pair) != '\\' || byte(pair + 1U) != 'u') {
                    return fail(JsonError::invalid_unicode_escape, escape);
                }
                const int second = read_hex4(pair + 2U);
                if (second < 0) return JsonError::invalid_escape;
                const std::uint32_t low = static_cast<std::uint32_t>(second);
                if (low < 0xDC00U || low > 0xDFFFU) return fail(JsonError::invalid_unicode_escape, escape);
                scalar = 0x10000U + ((scalar - 0xD800U) << 10U) + (low - 0xDC00U);
                consumed = 12U;
            }
            if (scalar == 0U && options_.refuse_nul) return fail(JsonError::nul_character, escape);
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
            return fail(JsonError::invalid_escape, escape);
        }
        if (write - start + length > limits_.string_bytes) return fail(JsonError::string_too_long, escape);
        // The escape's bytes are all read; its decoded form is never longer,
        // and write <= escape, so writing cannot reach unread input.
        std::memcpy(arena_ + write, decoded, length);
        write += length;
        read = escape + consumed;
        return JsonError::none;
    }

    // A string or name from its opening quote at at_, decoded in place:
    // its text moves down over the escapes' extra bytes, never past what is
    // still to be read.
    [[nodiscard]] JsonError read_string(const JsonNodeKind kind) noexcept {
        const std::size_t start = at_ + 1U;
        std::size_t read = start;
        std::size_t write = start;
        while (true) {
            const std::size_t run_end = ScanPolicy::string_run(arena_, read, size_);
            const std::size_t run = run_end - read;
            if (run != 0U) {
                const std::size_t held = write - start;
                if (held + run > limits_.string_bytes) {
                    return fail(JsonError::string_too_long, read + (limits_.string_bytes - held));
                }
                if (write != read) std::memmove(arena_ + write, arena_ + read, run);
                write += run;
                read = run_end;
            }
            if (read == size_) return fail(JsonError::unexpected_end, read);
            const unsigned char stop = byte(read);
            if (stop == '"') break;
            if (stop == '\\') {
                const JsonError escaped = read_escape(read, write, start);
                if (escaped != JsonError::none) return escaped;
                continue;
            }
            if (stop == 0U) return fail(JsonError::nul_character, read);
            if (stop < 0x20U) return fail(JsonError::control_character, read);
            // At or above 0x80: UTF-8 sequences, while they continue.
            while (read < size_ && byte(read) >= 0x80U) {
                const std::size_t length = utf8_sequence_length(arena_, read, size_);
                if (length == 0U) return fail(JsonError::invalid_utf8, read);
                if (write - start + length > limits_.string_bytes) return fail(JsonError::string_too_long, read);
                if (write != read) std::memmove(arena_ + write, arena_ + read, length);
                write += length;
                read += length;
            }
        }
        at_ = read + 1U;
        const std::uint32_t offset = static_cast<std::uint32_t>(start);
        const std::uint32_t bytes = static_cast<std::uint32_t>(write - start);
        if (!add_node(kind, offset, bytes, 0U)) return fail(JsonError::internal, start - 1U);
        return JsonError::none;
    }

    char* arena_;
    std::size_t size_;
    const JsonLimits& limits_;
    const JsonOptions& options_;
    JsonFrame* frames_;
    JsonNode* nodes_;
    std::size_t node_capacity_;
    std::uint32_t* scratch_;
    std::size_t scratch_capacity_;
    std::size_t at_{0U};
    std::uint32_t depth_{0U};
    std::uint32_t values_{0U};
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
[[nodiscard]] TapeOutcome write_tape(char* const arena, const std::size_t size, const JsonLimits& limits,
                                     const JsonOptions& options, JsonFrame* const frames, JsonNode* const nodes,
                                     const std::size_t node_capacity, std::uint32_t* const scratch,
                                     const std::size_t scratch_capacity) noexcept {
    TapeWriter<ScanPolicy> writer(arena, size, limits, options, frames, nodes, node_capacity, scratch,
                                  scratch_capacity);
    TapeOutcome outcome{};
    outcome.error = writer.run();
    outcome.error_offset = writer.error_offset();
    outcome.node_count = writer.node_count();
    return outcome;
}

} // namespace

const char* json_error_text(const JsonError error) noexcept {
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
    detail::StructureCount counted{};
    if (!input.empty()) {
        if (vector_scan) {
            counted = detail::VectorScan::copy_count(input.data(), arena, input.size());
        } else {
            counted = detail::ScalarScan::copy_count(input.data(), arena, input.size());
        }
    }
    text_ = input.data();
    text_bytes_ = input.size();
    limits_ = limits;
    options_ = options;
    vector_scan_ = vector_scan;
    arena_ = arena;
    node_capacity_ = detail::json_node_capacity(input.size(), counted.node_bytes, limits);
    name_scratch_capacity_ = detail::json_scratch_capacity(counted.colon_bytes, limits, options.duplicates);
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
    if (vector_scan_) {
        outcome = write_tape<detail::VectorScan>(arena_, text_bytes_, limits_, options_, frames, nodes, node_capacity_,
                                                 scratch, name_scratch_capacity_);
    } else {
        outcome = write_tape<detail::ScalarScan>(arena_, text_bytes_, limits_, options_, frames, nodes, node_capacity_,
                                                 scratch, name_scratch_capacity_);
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
