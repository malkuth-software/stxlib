// JsonWriter (include/stxlib/json.hpp): JSON text appended to a Utf8String,
// with its structure checked as it goes. Moved from src/mcp/json.cpp when
// the reader there was replaced by the core (json_tape.hpp).

#include "stxlib/json.hpp"

#include "stxlib/numeric_text.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/view.hpp"

namespace stxlib {

namespace {

constexpr Operation write_operation = "stxlib.json.write";

} // namespace

// ---- the writer -----------------------------------------------------------------

JsonWriter::JsonWriter(Utf8String& output, const usize byte_limit) noexcept : output_(output), byte_limit_(byte_limit) {}

void JsonWriter::fail(const ErrorKind kind, const TextView message) noexcept {
    if (failure_.present()) return;
    failure_ = Optional<ErrorRecord>::of(ErrorRecord::make(kind, write_operation, ErrorDetail{.message = message}));
}

void JsonWriter::append(const TextView text) noexcept {
    if (failure_.present()) return;
    if (text.count() > byte_limit_ || output_.count() > byte_limit_ - text.count()) {
        fail(ErrorKind::limit_exceeded, "the JSON text would pass its byte limit");
        return;
    }
    const OperationStatus appended = output_.append(text);
    if (appended.failed()) fail(ErrorKind::out_of_memory, "the JSON text could not grow");
}

usize JsonWriter::output_source_offset(const void* const bytes, const usize count) const noexcept {
    if (bytes == nullptr || count == 0U) return usize_max;
    const TextView written = output_.view();
    const usize base = address_value(written.data());
    const usize source = address_value(bytes);
    if (source < base || source - base > written.count() || count > written.count() - (source - base)) {
        return usize_max;
    }
    return source - base;
}

const char* JsonWriter::output_source(const void* const bytes, const usize source_offset) const noexcept {
    return source_offset == usize_max ? static_cast<const char*>(bytes) : output_.view().data() + source_offset;
}

void JsonWriter::append_escaped(const TextView text, const usize source_offset) noexcept {
    append("\"");
    const usize count = text.count();
    usize run_start = 0;
    usize index = 0;
    while (index < count && !failure_.present()) {
        const char* const bytes = output_source(text.data(), source_offset);
        const unsigned char byte = static_cast<unsigned char>(bytes[index]);
        usize escaped_length = 0;
        const char* replacement = nullptr;
        char hex[7] = {'\\', 'u', '0', '0', '0', '0', 0};
        if (byte == '"') {
            replacement = "\\\"";
            escaped_length = 1;
        } else if (byte == '\\') {
            replacement = "\\\\";
            escaped_length = 1;
        } else if (byte == '\n') {
            replacement = "\\n";
            escaped_length = 1;
        } else if (byte == '\r') {
            replacement = "\\r";
            escaped_length = 1;
        } else if (byte == '\t') {
            replacement = "\\t";
            escaped_length = 1;
        } else if (byte == '\b') {
            replacement = "\\b";
            escaped_length = 1;
        } else if (byte == '\f') {
            replacement = "\\f";
            escaped_length = 1;
        } else if (byte < 0x20 || byte == 0x7F) {
            constexpr char digits[] = "0123456789abcdef";
            hex[4] = digits[byte >> 4];
            hex[5] = digits[byte & 0xF];
            replacement = View<char>(hex).data();
            escaped_length = 1;
        } else if (byte == 0xE2 && index + 2 < count && static_cast<unsigned char>(bytes[index + 1]) == 0x80 &&
                   (static_cast<unsigned char>(bytes[index + 2]) == 0xA8 ||
                    static_cast<unsigned char>(bytes[index + 2]) == 0xA9)) {
            // U+2028 and U+2029: line separators to some readers.
            replacement = static_cast<unsigned char>(bytes[index + 2]) == 0xA8 ? "\\u2028" : "\\u2029";
            escaped_length = 3;
        }
        if (replacement == nullptr) {
            index = index + 1;
            continue;
        }
        // The run before the escape ends at a whole sequence (it ends before
        // an ASCII byte or before U+2028's lead byte), so it is UTF-8.
        if (index > run_start) {
            append(detail::TextViewAccess::adopt_validated(output_source(text.data(), source_offset) + run_start,
                                                            index - run_start));
        }
        usize replacement_count = 0;
        while (replacement[replacement_count] != 0) replacement_count = replacement_count + 1;
        append(detail::TextViewAccess::adopt_validated(replacement, replacement_count));
        index = index + escaped_length;
        run_start = index;
    }
    if (count > run_start) {
        append(detail::TextViewAccess::adopt_validated(output_source(text.data(), source_offset) + run_start,
                                                     count - run_start));
    }
    append("\"");
}

bool JsonWriter::before_value() noexcept {
    if (failure_.present()) return false;
    if (depth_ == 0) {
        if (has_value_[0]) {
            fail(ErrorKind::invalid_argument, "a second top-level JSON value");
            return false;
        }
        return true;
    }
    const Frame top = frames_[depth_ - 1];
    if (top == Frame::object_awaiting_key) {
        fail(ErrorKind::invalid_argument, "a JSON value where a member name is due");
        return false;
    }
    if (top == Frame::array && has_value_[depth_]) append(",");
    return !failure_.present();
}

void JsonWriter::after_value() noexcept {
    if (failure_.present()) return;
    has_value_[depth_] = true;
    if (depth_ > 0 && frames_[depth_ - 1] == Frame::object_awaiting_value) {
        frames_[depth_ - 1] = Frame::object_awaiting_key;
    }
}

void JsonWriter::begin_object() noexcept {
    if (!before_value()) return;
    if (depth_ == json_writer_depth_limit) {
        fail(ErrorKind::limit_exceeded, "JSON nested too deeply to write");
        return;
    }
    append("{");
    frames_[depth_] = Frame::object_awaiting_key;
    depth_ = depth_ + 1;
    has_value_[depth_] = false;
}

void JsonWriter::end_object() noexcept {
    if (failure_.present()) return;
    if (depth_ == 0 || frames_[depth_ - 1] != Frame::object_awaiting_key) {
        fail(ErrorKind::invalid_argument, "end_object without an open object between members");
        return;
    }
    append("}");
    depth_ = depth_ - 1;
    after_value();
}

void JsonWriter::begin_array() noexcept {
    if (!before_value()) return;
    if (depth_ == json_writer_depth_limit) {
        fail(ErrorKind::limit_exceeded, "JSON nested too deeply to write");
        return;
    }
    append("[");
    frames_[depth_] = Frame::array;
    depth_ = depth_ + 1;
    has_value_[depth_] = false;
}

void JsonWriter::end_array() noexcept {
    if (failure_.present()) return;
    if (depth_ == 0 || frames_[depth_ - 1] != Frame::array) {
        fail(ErrorKind::invalid_argument, "end_array without an open array");
        return;
    }
    append("]");
    depth_ = depth_ - 1;
    after_value();
}

void JsonWriter::key(const TextView name) noexcept {
    if (failure_.present()) return;
    if (depth_ == 0 || frames_[depth_ - 1] != Frame::object_awaiting_key) {
        fail(ErrorKind::invalid_argument, "a JSON member name outside an object or before a value");
        return;
    }
    const usize source_offset = output_source_offset(name.data(), name.count());
    if (has_value_[depth_]) append(",");
    append_escaped(name, source_offset);
    append(":");
    frames_[depth_ - 1] = Frame::object_awaiting_value;
}

void JsonWriter::null_value() noexcept {
    if (!before_value()) return;
    append("null");
    after_value();
}

void JsonWriter::boolean(const bool value) noexcept {
    if (!before_value()) return;
    append(value ? TextView("true") : TextView("false"));
    after_value();
}

void JsonWriter::integer(const i64 value) noexcept {
    if (!before_value()) return;
    char digits[32]{};
    const text::Formatted formatted = text::format_signed(MutableView<char>(digits), value);
    if (!formatted.succeeded()) {
        fail(ErrorKind::internal_failure, "an integer did not format");
        return;
    }
    append(*formatted.text());
    after_value();
}

void JsonWriter::unsigned_integer(const u64 value) noexcept {
    if (!before_value()) return;
    char digits[32]{};
    const text::Formatted formatted = text::format_unsigned(MutableView<char>(digits), value);
    if (!formatted.succeeded()) {
        fail(ErrorKind::internal_failure, "an integer did not format");
        return;
    }
    append(*formatted.text());
    after_value();
}

void JsonWriter::number(const double value) noexcept {
    // NaN fails both comparisons; the infinities fail one.
    const bool finite = value >= -1.7976931348623157e308 && value <= 1.7976931348623157e308;
    if (!finite) {
        fail(ErrorKind::invalid_argument, "JSON has no NaN or infinity");
        return;
    }
    if (!before_value()) return;
    char digits[64]{};
    const text::Formatted formatted = text::format_real(MutableView<char>(digits), value);
    if (!formatted.succeeded()) {
        fail(ErrorKind::internal_failure, "a number did not format");
        return;
    }
    append(*formatted.text());
    after_value();
}

void JsonWriter::string(const TextView value) noexcept {
    const usize source_offset = output_source_offset(value.data(), value.count());
    if (!before_value()) return;
    append_escaped(value, source_offset);
    after_value();
}

void JsonWriter::base64(const View<Byte> bytes) noexcept {
    const usize source_offset = output_source_offset(bytes.data(), bytes.count());
    if (!before_value()) return;
    constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    append("\"");
    // Encoded in chunks of 48 input bytes (64 characters), so one append
    // per chunk and no allocation of our own.
    char chunk[64]{};
    usize filled = 0;
    const usize count = bytes.count();
    usize index = 0;
    while (index + 3 <= count && !failure_.present()) {
        const Byte* const data = byte_view<const Byte>(output_source(bytes.data(), source_offset));
        const u32 triple = (static_cast<u32>(data[index]) << 16) | (static_cast<u32>(data[index + 1]) << 8) |
                           static_cast<u32>(data[index + 2]);
        chunk[filled] = alphabet[(triple >> 18) & 0x3F];
        chunk[filled + 1] = alphabet[(triple >> 12) & 0x3F];
        chunk[filled + 2] = alphabet[(triple >> 6) & 0x3F];
        chunk[filled + 3] = alphabet[triple & 0x3F];
        filled = filled + 4;
        index = index + 3;
        if (filled == sizeof chunk) {
            append(detail::TextViewAccess::adopt_validated_prefix(chunk, filled));
            filled = 0;
        }
    }
    const usize rest = count - index;
    if (rest > 0) {
        const Byte* const data = byte_view<const Byte>(output_source(bytes.data(), source_offset));
        const u32 first = static_cast<u32>(data[index]) << 16;
        const u32 second = rest == 2 ? static_cast<u32>(data[index + 1]) << 8 : 0;
        const u32 triple = first | second;
        chunk[filled] = alphabet[(triple >> 18) & 0x3F];
        chunk[filled + 1] = alphabet[(triple >> 12) & 0x3F];
        chunk[filled + 2] = rest == 2 ? alphabet[(triple >> 6) & 0x3F] : '=';
        chunk[filled + 3] = '=';
        filled = filled + 4;
    }
    if (filled > 0) append(detail::TextViewAccess::adopt_validated_prefix(chunk, filled));
    append("\"");
    after_value();
}

void JsonWriter::raw(const TextView json) noexcept {
    const usize source_offset = output_source_offset(json.data(), json.count());
    if (!before_value()) return;
    append(detail::TextViewAccess::adopt_validated(output_source(json.data(), source_offset), json.count()));
    after_value();
}

void JsonWriter::copy(const JsonDocument& document, const JsonRef value) noexcept {
    // An explicit stack of open containers: each frame holds the next child
    // to write, absent once its children are done.
    struct CopyFrame final {
        JsonRef container;
        Optional<JsonRef> next;
        bool object;
    };
    CopyFrame frames[json_writer_depth_limit]{};
    u32 depth = 0;
    JsonRef current = value;
    bool have_current = true;
    while (!failure_.present()) {
        if (have_current) {
            const JsonKind kind = document.kind(current);
            if (kind == JsonKind::object || kind == JsonKind::array) {
                if (depth == json_writer_depth_limit) {
                    fail(ErrorKind::limit_exceeded, "JSON nested too deeply to write");
                    return;
                }
                if (kind == JsonKind::object) {
                    begin_object();
                } else {
                    begin_array();
                }
                frames[depth] = CopyFrame{current, document.first_child(current), kind == JsonKind::object};
                depth = depth + 1;
            } else if (kind == JsonKind::string) {
                string(document.text(current).value_or(TextView()));
            } else if (kind == JsonKind::number) {
                raw(document.number_text(current).value_or(TextView("0")));
            } else if (kind == JsonKind::boolean) {
                boolean(document.boolean(current).value_or(false));
            } else {
                null_value();
            }
            have_current = false;
            continue;
        }
        if (depth == 0) return;
        CopyFrame& top = frames[depth - 1];
        if (top.next.present()) {
            const JsonRef child = *top.next.value();
            top.next = document.next_sibling(child);
            if (top.object) key(document.key(child));
            current = child;
            have_current = true;
            continue;
        }
        if (top.object) {
            end_object();
        } else {
            end_array();
        }
        depth = depth - 1;
    }
}

void JsonWriter::member_string(const TextView name, const TextView value) noexcept {
    const usize source_offset = output_source_offset(value.data(), value.count());
    key(name);
    if (!before_value()) return;
    append_escaped(value, source_offset);
    after_value();
}

void JsonWriter::member_integer(const TextView name, const i64 value) noexcept {
    key(name);
    integer(value);
}

void JsonWriter::member_boolean(const TextView name, const bool value) noexcept {
    key(name);
    boolean(value);
}

void JsonWriter::member_number(const TextView name, const double value) noexcept {
    key(name);
    number(value);
}

void JsonWriter::reset() noexcept {
    depth_ = 0;
    for (u32 level = 0; level <= json_writer_depth_limit; ++level) has_value_[level] = false;
    failure_ = Optional<ErrorRecord>::none();
}

bool JsonWriter::complete() const noexcept {
    const bool result = !failure_.present() && depth_ == 0 && has_value_[0];
    return result;
}

OperationStatus JsonWriter::status() const noexcept {
    if (failure_.present()) return OperationStatus::failure(*failure_.value());
    if (!complete()) {
        const ErrorRecord unfinished = ErrorRecord::make(ErrorKind::invalid_argument, write_operation,
                                                         ErrorDetail{.message = "an unfinished JSON value"});
        return OperationStatus::failure(unfinished);
    }
    return OperationStatus::success();
}

} // namespace stxlib
