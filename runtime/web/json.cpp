// json.cpp: the web interface's JSON reading over STXlib's one JSON reader
// core, and the writer (json.h).

#include "json.h"

#include "stxlib/json_tape.hpp"

#include <cassert>
#include <cstring>

namespace stxweb {

// ---------------------------------------------------------------------------
// Names and outcomes.

const char* json_error_name(JsonError error) noexcept {
    switch (error) {
    case JsonError::empty: return "empty";
    case JsonError::too_large: return "too_large";
    case JsonError::byte_order_mark: return "byte_order_mark";
    case JsonError::unexpected_byte: return "unexpected_byte";
    case JsonError::unexpected_end: return "unexpected_end";
    case JsonError::too_deep: return "too_deep";
    case JsonError::too_many_tokens: return "too_many_tokens";
    case JsonError::literal_malformed: return "literal_malformed";
    case JsonError::number_malformed: return "number_malformed";
    case JsonError::number_not_integer: return "number_not_integer";
    case JsonError::number_out_of_range: return "number_out_of_range";
    case JsonError::string_unterminated: return "string_unterminated";
    case JsonError::string_control_byte: return "string_control_byte";
    case JsonError::escape_malformed: return "escape_malformed";
    case JsonError::surrogate_unpaired: return "surrogate_unpaired";
    case JsonError::utf8_malformed: return "utf8_malformed";
    case JsonError::key_repeated: return "key_repeated";
    case JsonError::trailing_bytes: return "trailing_bytes";
    default: break;
    }
    // Fallback: a value outside the enumeration.
    return "unknown";
}

JsonOutcome::JsonOutcome(const Alternatives& alternatives) noexcept : alternatives_(alternatives) {}

JsonOutcome JsonOutcome::parsed() noexcept {
    const JsonOutcome outcome(Alternatives(std::in_place_type<JsonParsed>));
    return outcome;
}

JsonOutcome JsonOutcome::refused(JsonError error, std::size_t offset) noexcept {
    JsonRefused refusal{};
    refusal.error = error;
    refusal.offset = offset;
    const JsonOutcome outcome(Alternatives(std::in_place_type<JsonRefused>, refusal));
    return outcome;
}

bool JsonOutcome::is_parsed() const noexcept {
    return std::holds_alternative<JsonParsed>(alternatives_);
}

const JsonRefused* JsonOutcome::as_refused() const noexcept {
    return std::get_if<JsonRefused>(&alternatives_);
}

// ---------------------------------------------------------------------------
// UTF-8 and escapes.

namespace {

[[nodiscard]] unsigned int byte_value(char byte) noexcept {
    return static_cast<unsigned int>(static_cast<unsigned char>(byte));
}

[[nodiscard]] bool in_range(unsigned int value, unsigned int low, unsigned int high) noexcept {
    return value >= low && value <= high;
}

}  // namespace

std::size_t utf8_sequence_length(std::span<const char> bytes) noexcept {
    if (bytes.empty()) {
        return 0;
    }
    const unsigned int first = byte_value(bytes[0]);
    if (first <= 0x7fu) {
        return 1;
    }
    // The second byte's range by the first byte (table 3-7); the rest are
    // 80..BF.
    std::size_t length = 0;
    unsigned int second_low = 0x80u;
    unsigned int second_high = 0xbfu;
    if (in_range(first, 0xc2u, 0xdfu)) {
        length = 2;
    } else if (first == 0xe0u) {
        length = 3;
        second_low = 0xa0u;
    } else if (in_range(first, 0xe1u, 0xecu) || in_range(first, 0xeeu, 0xefu)) {
        length = 3;
    } else if (first == 0xedu) {
        length = 3;
        second_high = 0x9fu;
    } else if (first == 0xf0u) {
        length = 4;
        second_low = 0x90u;
    } else if (in_range(first, 0xf1u, 0xf3u)) {
        length = 4;
    } else if (first == 0xf4u) {
        length = 4;
        second_high = 0x8fu;
    } else {
        return 0;
    }
    if (bytes.size() < length || !in_range(byte_value(bytes[1]), second_low, second_high)) {
        return 0;
    }
    for (std::size_t index = 2; index < length; index += 1) {
        if (!in_range(byte_value(bytes[index]), 0x80u, 0xbfu)) {
            return 0;
        }
    }
    return length;
}

// ---------------------------------------------------------------------------
// Reading: the core's tape, then this interface's stricter rules.

namespace {

[[nodiscard]] JsonKind token_kind(const stxlib::detail::JsonNodeKind kind) noexcept {
    switch (kind) {
    case stxlib::detail::JsonNodeKind::object: return JsonKind::object;
    case stxlib::detail::JsonNodeKind::array: return JsonKind::array;
    case stxlib::detail::JsonNodeKind::string: return JsonKind::string;
    case stxlib::detail::JsonNodeKind::name: return JsonKind::string;
    case stxlib::detail::JsonNodeKind::number: return JsonKind::number;
    case stxlib::detail::JsonNodeKind::true_value: return JsonKind::boolean_true;
    case stxlib::detail::JsonNodeKind::false_value: return JsonKind::boolean_false;
    case stxlib::detail::JsonNodeKind::null_value: return JsonKind::null;
    default: break;
    }
    // Fallback: a node kind outside the enumeration, which the core never
    // writes.
    return JsonKind::null;
}

// The core's refusal as this interface's error (json.h keeps its names,
// which the API answers with).
[[nodiscard]] JsonError refusal_of(const stxlib::JsonError error) noexcept {
    switch (error) {
    case stxlib::JsonError::input_too_large: return JsonError::too_large;
    case stxlib::JsonError::string_too_long: return JsonError::too_large;
    case stxlib::JsonError::byte_order_mark: return JsonError::byte_order_mark;
    case stxlib::JsonError::invalid_utf8: return JsonError::utf8_malformed;
    case stxlib::JsonError::unexpected_end: return JsonError::unexpected_end;
    case stxlib::JsonError::syntax_error: return JsonError::unexpected_byte;
    case stxlib::JsonError::invalid_literal: return JsonError::literal_malformed;
    case stxlib::JsonError::invalid_number: return JsonError::number_malformed;
    case stxlib::JsonError::number_too_long: return JsonError::number_out_of_range;
    case stxlib::JsonError::invalid_escape: return JsonError::escape_malformed;
    case stxlib::JsonError::invalid_unicode_escape: return JsonError::surrogate_unpaired;
    case stxlib::JsonError::control_character: return JsonError::string_control_byte;
    case stxlib::JsonError::nul_character: return JsonError::string_control_byte;
    case stxlib::JsonError::depth_exceeded: return JsonError::too_deep;
    case stxlib::JsonError::value_limit_exceeded: return JsonError::too_many_tokens;
    case stxlib::JsonError::member_limit_exceeded: return JsonError::too_many_tokens;
    case stxlib::JsonError::duplicate_name: return JsonError::key_repeated;
    case stxlib::JsonError::content_after_value: return JsonError::trailing_bytes;
    default: break;
    }
    // invalid_limits, block_too_small, misuse, out_of_memory and internal
    // cannot happen with this file's fixed limits and blocks; they are
    // refused as too large rather than accepted.
    return JsonError::too_large;
}

}  // namespace

// ---------------------------------------------------------------------------
// JsonDocument.

JsonDocument::JsonDocument() noexcept : arena_{}, block_{}, tokens_{}, token_count_(0) {}

std::size_t JsonDocument::token_count() const noexcept {
    return token_count_;
}

const JsonToken& JsonDocument::token(std::size_t index) const noexcept {
    assert(index < token_count_);
    return tokens_[index];
}

std::span<const char> JsonDocument::text() const noexcept {
    return std::span<const char>(arena_, arena_bytes_);
}

std::optional<std::size_t> JsonDocument::member(std::size_t object_index, std::span<const char> key) const noexcept {
    if (object_index >= token_count_ || tokens_[object_index].kind != JsonKind::object) {
        return std::nullopt;
    }
    // Members: a key token, then its value; the next key follows the value's
    // contents.
    std::size_t at = object_index + 1u;
    for (std::uint32_t member = 0; member < tokens_[object_index].count; member += 1) {
        if (at + 1u >= token_count_) {
            return std::nullopt;
        }
        if (string_equals(at, key)) {
            return at + 1u;
        }
        at = tokens_[at + 1u].end;
    }
    return std::nullopt;
}

std::optional<std::size_t> JsonDocument::member(std::size_t object_index, const char* key) const noexcept {
    std::size_t length = 0;
    while (key[length] != '\0') {
        length += 1;
    }
    return member(object_index, std::span<const char>(key, length));
}

std::optional<std::size_t> JsonDocument::decode_string(std::size_t index, std::span<char> destination) const noexcept {
    if (index >= token_count_ || tokens_[index].kind != JsonKind::string) {
        return std::nullopt;
    }
    const JsonToken& string = tokens_[index];
    if (string.length > destination.size()) {
        return std::nullopt;
    }
    if (string.length != 0u) {
        std::memcpy(destination.data(), arena_ + string.offset, string.length);
    }
    const std::optional<std::size_t> decoded = static_cast<std::size_t>(string.length);
    return decoded;
}

bool JsonDocument::string_equals(std::size_t index, std::span<const char> bytes) const noexcept {
    if (index >= token_count_ || tokens_[index].kind != JsonKind::string) {
        return false;
    }
    const JsonToken& string = tokens_[index];
    if (string.length != bytes.size()) {
        return false;
    }
    return string.length == 0u || std::memcmp(arena_ + string.offset, bytes.data(), string.length) == 0;
}

JsonOutcome parse_json(std::span<const char> text, JsonDocument& document) noexcept {
    document.token_count_ = 0;
    document.arena_bytes_ = 0;
    if (text.empty()) {
        return JsonOutcome::refused(JsonError::empty, 0);
    }
    if (text.size() > json_document_bytes_max) {
        return JsonOutcome::refused(JsonError::too_large, json_document_bytes_max);
    }
    const stxlib::JsonLimits limits = json_reader_limits();
    stxlib::JsonOptions options{};
    options.duplicates = stxlib::JsonDuplicates::refuse;
    // The appliance's targets (arm64, amd64) all have the 128-bit kernels.
    const bool vector_scan = true;
    stxlib::JsonTapeReader reader{};
    const stxlib::JsonFailure prepared =
        reader.prepare(text.data(), text.size(), limits, options, vector_scan, document.arena_, sizeof(document.arena_));
    if (prepared.error != stxlib::JsonError::none) {
        return JsonOutcome::refused(refusal_of(prepared.error), prepared.position.byte_offset);
    }
    stxlib::JsonTape tape{};
    const stxlib::JsonFailure read = reader.read(document.block_, sizeof(document.block_), tape);
    if (read.error != stxlib::JsonError::none) {
        return JsonOutcome::refused(refusal_of(read.error), read.position.byte_offset);
    }
    if (tape.count > json_tokens_max) {
        return JsonOutcome::refused(JsonError::too_many_tokens, text.size());
    }
    // This interface's own rules: integers only, within +-(2^53 - 1). A
    // number's text sits at its offset in the input (only strings move).
    for (std::uint32_t index = 0; index < tape.count; index += 1) {
        const stxlib::detail::JsonNode& node = tape.nodes[index];
        if (node.kind != stxlib::detail::JsonNodeKind::number) {
            continue;
        }
        if ((node.flags & stxlib::detail::json_node_integral) == 0u) {
            return JsonOutcome::refused(JsonError::number_not_integer, node.offset);
        }
        stxlib::i64 value = 0;
        if (!stxlib::json_read_signed(document.arena_ + node.offset, node.bytes, value) || value > json_integer_max ||
            value < -json_integer_max) {
            return JsonOutcome::refused(JsonError::number_out_of_range, node.offset);
        }
    }
    for (std::uint32_t index = 0; index < tape.count; index += 1) {
        const stxlib::detail::JsonNode& node = tape.nodes[index];
        JsonToken& token = document.tokens_[index];
        token.kind = token_kind(node.kind);
        token.offset = 0;
        token.length = 0;
        token.end = index + 1u;
        token.count = 0;
        token.integer = 0;
        const bool container =
            node.kind == stxlib::detail::JsonNodeKind::array || node.kind == stxlib::detail::JsonNodeKind::object;
        if (container) {
            token.end = node.offset;
            token.count = node.bytes;
        } else if (token.kind == JsonKind::string || token.kind == JsonKind::number) {
            token.offset = node.offset;
            token.length = node.bytes;
        }
        if (token.kind == JsonKind::number) {
            stxlib::i64 value = 0;
            static_cast<void>(stxlib::json_read_signed(document.arena_ + node.offset, node.bytes, value));
            token.integer = static_cast<std::int64_t>(value);
        }
    }
    document.token_count_ = tape.count;
    document.arena_bytes_ = text.size();
    return JsonOutcome::parsed();
}

// ---------------------------------------------------------------------------
// JsonWriter.

JsonWriter::JsonWriter(std::span<char> storage) noexcept
    : storage_(storage), size_(0), failed_(false), top_written_(false), frames_{}, has_element_{}, depth_(0) {}

bool JsonWriter::put(char byte) noexcept {
    if (failed_ || size_ >= storage_.size()) {
        failed_ = true;
        return false;
    }
    storage_[size_] = byte;
    size_ += 1;
    return true;
}

bool JsonWriter::put_text(const char* text) noexcept {
    std::size_t length = 0;
    while (text[length] != '\0') {
        length += 1;
    }
    if (failed_ || length > storage_.size() - size_) {
        failed_ = true;
        return false;
    }
    for (std::size_t index = 0; index < length; index += 1) {
        storage_[size_ + index] = text[index];
    }
    size_ += length;
    return true;
}

bool JsonWriter::begin_value() noexcept {
    if (failed_) {
        return false;
    }
    if (depth_ == 0u) {
        if (top_written_) {
            failed_ = true;
            return false;
        }
        top_written_ = true;
        return true;
    }
    const std::size_t level = depth_ - 1u;
    switch (frames_[level]) {
    case Frame::object_expect_value:
        frames_[level] = Frame::object_expect_key;
        return true;
    case Frame::array:
        if (has_element_[level] && !put(',')) {
            return false;
        }
        has_element_[level] = true;
        return true;
    case Frame::object_expect_key:
        break;
    default:
        break;
    }
    // A value where a key belongs, or an unknown frame.
    failed_ = true;
    return false;
}

void JsonWriter::begin_object() noexcept {
    if (!begin_value()) {
        return;
    }
    if (depth_ >= json_depth_max) {
        failed_ = true;
        return;
    }
    if (!put('{')) {
        return;
    }
    frames_[depth_] = Frame::object_expect_key;
    has_element_[depth_] = false;
    depth_ += 1;
}

void JsonWriter::end_object() noexcept {
    if (failed_ || depth_ == 0u || frames_[depth_ - 1u] != Frame::object_expect_key) {
        failed_ = true;
        return;
    }
    if (put('}')) {
        depth_ -= 1;
    }
}

void JsonWriter::begin_array() noexcept {
    if (!begin_value()) {
        return;
    }
    if (depth_ >= json_depth_max) {
        failed_ = true;
        return;
    }
    if (!put('[')) {
        return;
    }
    frames_[depth_] = Frame::array;
    has_element_[depth_] = false;
    depth_ += 1;
}

void JsonWriter::end_array() noexcept {
    if (failed_ || depth_ == 0u || frames_[depth_ - 1u] != Frame::array) {
        failed_ = true;
        return;
    }
    if (put(']')) {
        depth_ -= 1;
    }
}

void JsonWriter::key(const char* name) noexcept {
    if (failed_ || depth_ == 0u || frames_[depth_ - 1u] != Frame::object_expect_key) {
        failed_ = true;
        return;
    }
    const std::size_t level = depth_ - 1u;
    if (has_element_[level] && !put(',')) {
        return;
    }
    has_element_[level] = true;
    std::size_t length = 0;
    while (name[length] != '\0') {
        length += 1;
    }
    if (!put('"')) {
        return;
    }
    put_string_body(std::span<const char>(name, length));
    if (put('"') && put(':')) {
        frames_[level] = Frame::object_expect_value;
    }
}

void JsonWriter::put_string_body(std::span<const char> bytes) noexcept {
    static const char hex[] = "0123456789abcdef";
    std::size_t position = 0;
    // Each pass consumes at least one byte.
    while (position < bytes.size() && !failed_) {
        const char byte = bytes[position];
        const unsigned int value = byte_value(byte);
        if (value >= 0x80u) {
            const std::size_t length = utf8_sequence_length(bytes.subspan(position));
            if (length == 0u) {
                // Not well-formed UTF-8: U+FFFD for this byte.
                (void)put_text("\xef\xbf\xbd");
                position += 1;
                continue;
            }
            for (std::size_t index = 0; index < length; index += 1) {
                (void)put(bytes[position + index]);
            }
            position += length;
            continue;
        }
        position += 1;
        switch (byte) {
        case '"': (void)put_text("\\\""); continue;
        case '\\': (void)put_text("\\\\"); continue;
        case '\n': (void)put_text("\\n"); continue;
        case '\r': (void)put_text("\\r"); continue;
        case '\t': (void)put_text("\\t"); continue;
        case '\b': (void)put_text("\\b"); continue;
        case '\f': (void)put_text("\\f"); continue;
        default: break;
        }
        if (value < 0x20u) {
            char escape[7] = {'\\', 'u', '0', '0', hex[(value >> 4u) & 0xfu], hex[value & 0xfu], '\0'};
            (void)put_text(escape);
            continue;
        }
        (void)put(byte);
    }
}

void JsonWriter::string(std::span<const char> bytes) noexcept {
    if (!begin_value()) {
        return;
    }
    if (!put('"')) {
        return;
    }
    put_string_body(bytes);
    (void)put('"');
}

void JsonWriter::string(const char* text) noexcept {
    std::size_t length = 0;
    while (text[length] != '\0') {
        length += 1;
    }
    string(std::span<const char>(text, length));
}

void JsonWriter::unsigned_integer(std::uint64_t value) noexcept {
    if (!begin_value()) {
        return;
    }
    char digits[21];
    std::size_t count = 0;
    std::uint64_t remaining = value;
    do {
        digits[19u - count] = static_cast<char>('0' + static_cast<int>(remaining % 10u));
        remaining /= 10u;
        count += 1;
    } while (remaining != 0u);
    digits[20] = '\0';
    (void)put_text(&digits[20u - count]);
}

void JsonWriter::integer(std::int64_t value) noexcept {
    if (value >= 0) {
        unsigned_integer(static_cast<std::uint64_t>(value));
        return;
    }
    if (!begin_value()) {
        return;
    }
    // The magnitude of the most negative value is representable unsigned.
    const std::uint64_t magnitude = static_cast<std::uint64_t>(-(value + 1)) + 1u;
    char digits[21];
    std::size_t count = 0;
    std::uint64_t remaining = magnitude;
    do {
        digits[19u - count] = static_cast<char>('0' + static_cast<int>(remaining % 10u));
        remaining /= 10u;
        count += 1;
    } while (remaining != 0u);
    digits[20] = '\0';
    if (put('-')) {
        (void)put_text(&digits[20u - count]);
    }
}

void JsonWriter::boolean(bool value) noexcept {
    if (begin_value()) {
        (void)put_text(value ? "true" : "false");
    }
}

void JsonWriter::null() noexcept {
    if (begin_value()) {
        (void)put_text("null");
    }
}

bool JsonWriter::ok() const noexcept {
    return !failed_ && depth_ == 0u && top_written_;
}

std::size_t JsonWriter::size() const noexcept {
    return size_;
}

}  // namespace stxweb
