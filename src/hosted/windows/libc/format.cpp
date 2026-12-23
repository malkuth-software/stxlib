// The formatted I/O entries Microsoft's headers call (the __stdio_common_*
// family; crt/include/stdio.h and wchar.h hold the inline C forms over them),
// over llvm-libc's printf and scanf cores.
//
// printf: llvm-libc's parser and converters do every conversion but %ls and
// %lc. Its wide string writer reads wchar_t as UTF-32; here wchar_t is UTF-16,
// so this file converts those two itself (to UTF-8, a lone surrogate failing
// with EILSEQ) and hands the bytes to the %s converter. The wide entries
// narrow the format to UTF-8, format, and widen the result; their counts are
// UTF-16 units. The specifiers are ISO C's in every entry (%s is char* in
// the wide functions too): the headers never set Microsoft's legacy wide
// option bit. Microsoft's own forms are translated to ISO C's before the
// parser sees them: the size prefixes I64 (ll), I32 (none) and I (z), and
// the wide forms %S and %C (%ls and %lc; %hS and %hC are narrow) and %ws
// and %wc (%ls and %lc). Any other conversion the parser does not know,
// %n and %Z among them, fails the call with EINVAL before anything is
// written for it (%n is refused, as Microsoft's runtime refuses it by
// default). %p prints 0x and lower-case hexadecimal digits, where
// Microsoft's runtime prints sixteen upper-case digits. Floating-point
// output is correctly rounded whatever the rounding option bit says.
//
// The bounded entries (option bits, Learn "sprintf, _sprintf_l, ...",
// "_snprintf_s, ..."): bit 1 is C's snprintf (truncate, terminate, return the
// full length); bit 0 is Microsoft's legacy _snprintf (an exact fit is not
// terminated, a longer result returns -1); with neither, a result that does
// not fit is truncated, terminated, and returns -2.
//
// scanf: llvm-libc's parser and converters. The result counts assignments:
// a suppressed conversion (%*d), %% and %n assign nothing. An input failure
// before the first conversion completes returns EOF, as C requires (a
// suppressed conversion completes). The secure option bit (sizes after %c,
// %s and %[) is refused as an invalid parameter.

#include "libc_internal.hpp"

#include "src/__support/CPP/string_view.h"
#include "src/__support/arg_list.h"
#include "src/stdio/printf_core/converter.h"
#include "src/stdio/printf_core/core_structs.h"
#include "src/stdio/printf_core/error_mapper.h"
#include "src/stdio/printf_core/parser.h"
#include "src/stdio/printf_core/writer.h"
#include "src/stdio/scanf_core/converter.h"
#include "src/stdio/scanf_core/core_structs.h"
#include "src/stdio/scanf_core/parser.h"
#include "src/stdio/scanf_core/reader.h"

#include <stdarg.h>
#include <string.h>

namespace stxlib::windows_libc {

namespace {

namespace printf_core = LIBC_NAMESPACE::printf_core;
namespace scanf_core = LIBC_NAMESPACE::scanf_core;
using ArgList = LIBC_NAMESPACE::internal::ArgList;
using StringView = LIBC_NAMESPACE::cpp::string_view;
using printf_core::WriteMode;

constexpr WriteMode drop_mode = printf_core::Mode<WriteMode::FILL_BUFF_AND_DROP_OVERFLOW>::value;
constexpr WriteMode flush_mode = printf_core::Mode<WriteMode::FLUSH_TO_STREAM>::value;

constexpr uint64_t legacy_termination = 1;
constexpr uint64_t standard_snprintf = 2;
constexpr uint64_t secure_scanf = 1;

int errno_of(const int code) noexcept {
    if (code == -printf_core::ILLEGAL_WIDE_CHAR || code == -printf_core::MB_CONVERSION_ERROR) return EILSEQ;
    const int mapped = printf_core::internal_error_to_errno(code);
    return mapped;
}

// Text that grows by doubling: a stack buffer first, then the heap.
class Bytes final {
public:
    Bytes() noexcept = default;
    Bytes(const Bytes&) = delete;
    Bytes& operator=(const Bytes&) = delete;
    ~Bytes() {
        if (data_ != small_) own_release(data_);
    }

    [[nodiscard]] bool append(const char* const bytes, const size_t count) noexcept {
        if (length_ + count + 1 > capacity_) {
            size_t grown = capacity_ * 2;
            while (grown < length_ + count + 1) grown = grown * 2;
            char* const larger = static_cast<char*>(own_allocate(grown));
            if (larger == nullptr) return false;
            memcpy(larger, data_, length_);
            if (data_ != small_) own_release(data_);
            data_ = larger;
            capacity_ = grown;
        }
        memcpy(data_ + length_, bytes, count);
        length_ = length_ + count;
        data_[length_] = '\0';
        return true;
    }

    [[nodiscard]] char* data() noexcept { return data_; }
    [[nodiscard]] size_t length() const noexcept { return length_; }

private:
    char small_[256] = {};
    char* data_ = small_;
    size_t capacity_ = sizeof(small_);
    size_t length_ = 0;
};

// %ls and %lc: the UTF-16 argument as UTF-8, then the narrow converter. C's
// precision for %ls counts bytes and never splits a character.
template <WriteMode mode>
int convert_wide(printf_core::Writer<mode>& writer, const printf_core::FormatSection& section) noexcept {
    printf_core::FormatSection narrow = section;
    narrow.length_modifier = printf_core::LengthModifier::none;
    if (section.conv_name == 'c') {
        const wchar_t unit = static_cast<wchar_t>(static_cast<unsigned>(section.conv_val_raw));
        if (unit >= 0xD800 && unit <= 0xDFFF) return printf_core::ILLEGAL_WIDE_CHAR;
        if (unit < 0x80) {
            const int result = printf_core::convert(&writer, narrow);
            return result;
        }
        char bytes[5] = {};
        const int count = encode_utf8(unit, bytes);
        narrow.conv_name = 's';
        narrow.conv_val_ptr = bytes;
        narrow.precision = count;
        const int result = printf_core::convert(&writer, narrow);
        return result;
    }
    const wchar_t* wide = static_cast<const wchar_t*>(section.conv_val_ptr);
    if (wide == nullptr) wide = L"(null)";
    const size_t limit = section.precision < 0 ? static_cast<size_t>(-1) : static_cast<size_t>(section.precision);
    Bytes text;
    // The limit is tested before each read: with a precision the array need
    // not be terminated (C17 7.21.6.1).
    for (size_t index = 0; text.length() < limit && wide[index] != L'\0'; ++index) {
        char32_t point = wide[index];
        if (point >= 0xDC00 && point <= 0xDFFF) return printf_core::ILLEGAL_WIDE_CHAR;
        if (point >= 0xD800 && point <= 0xDBFF) {
            // The pair's four bytes would pass the limit: stop before reading
            // the unit after it, which the precision does not cover.
            if (text.length() + 4 > limit) break;
            const char32_t low = wide[index + 1];
            if (low < 0xDC00 || low > 0xDFFF) return printf_core::ILLEGAL_WIDE_CHAR;
            point = 0x10000 + ((point - 0xD800) << 10) + (low - 0xDC00);
            index = index + 1;
        }
        char bytes[4];
        const int count = encode_utf8(point, bytes);
        if (text.length() + static_cast<size_t>(count) > limit) break;
        if (!text.append(bytes, static_cast<size_t>(count))) return printf_core::ALLOCATION_ERROR;
    }
    narrow.conv_val_ptr = text.data();
    narrow.precision = static_cast<int>(text.length());
    const int result = printf_core::convert(&writer, narrow);
    return result;
}

bool is_conversion_flag(const char character) noexcept {
    const bool result = character == '-' || character == '+' || character == ' ' || character == '#' ||
                        character == '0' || character == '\'';
    return result;
}

bool is_digit(const char character) noexcept {
    const bool result = character >= '0' && character <= '9';
    return result;
}

// Whether text holds a letter Microsoft's forms use (I, S, C, w); a format
// without one is ISO C's already and is not copied.
bool may_need_translation(const char* const text) noexcept {
    for (const char* cursor = text; *cursor != '\0'; ++cursor) {
        const char character = *cursor;
        if (character == 'I' || character == 'S' || character == 'C' || character == 'w') return true;
    }
    return false;
}

bool is_length_letter(const char character) noexcept {
    const bool result = character == 'h' || character == 'l' || character == 'j' || character == 'z' ||
                        character == 't' || character == 'L';
    return result;
}

// Skips a width or a precision at text[at]: digits, or * with an optional
// position (*2$).
size_t skip_amount(const char* const text, size_t at) noexcept {
    if (text[at] == '*') {
        at = at + 1;
        while (is_digit(text[at]) || text[at] == '$') at = at + 1;
        return at;
    }
    while (is_digit(text[at])) at = at + 1;
    return at;
}

// Appends the ISO form of the conversion at text[at] (just after its %) to
// out; returns the index after it. The position, flags, width and precision
// are copied as written; only the length and the conversion change.
size_t translate_conversion(const char* const text, size_t at, Bytes& out, bool& stored) noexcept {
    const size_t start = at;
    while (is_digit(text[at])) at = at + 1;
    at = text[at] == '$' ? at + 1 : start;
    while (is_conversion_flag(text[at])) at = at + 1;
    at = skip_amount(text, at);
    if (text[at] == '.') at = skip_amount(text, at + 1);
    stored = stored && out.append(text + start, at - start);
    // Null: the length is ISO C's and is copied as written.
    const char* replaced = nullptr;
    size_t after = at;
    // The second character only when the first is not the terminator.
    const char next = text[at] == '\0' ? '\0' : text[at + 1];
    if (text[at] == 'I' && next == '6' && text[at + 2] == '4') {
        replaced = "ll";
        after = at + 3;
    } else if (text[at] == 'I' && next == '3' && text[at + 2] == '2') {
        replaced = "";
        after = at + 3;
    } else if (text[at] == 'I') {
        replaced = "z";
        after = at + 1;
    } else if (text[at] == 'w' && (next == 'c' || next == 's' || next == 'C' || next == 'S')) {
        replaced = "l";
        after = at + 1;
    } else {
        while (is_length_letter(text[after])) after = after + 1;
    }
    char conversion = text[after];
    if (conversion == 'S' || conversion == 'C') {
        const bool narrow = after == at + 1 && text[at] == 'h';
        replaced = narrow ? "h" : "l";
        conversion = conversion == 'S' ? 's' : 'c';
    }
    if (replaced == nullptr) {
        stored = stored && out.append(text + at, after - at);
    } else {
        stored = stored && out.append(replaced, strlen(replaced));
    }
    if (conversion == '\0') return after;
    stored = stored && out.append(&conversion, 1);
    return after + 1;
}

// text in ISO C's forms: text itself when it needs no translation, else
// the translation in out; null (errno ENOMEM) when out could not grow.
const char* iso_format(const char* const text, Bytes& out) noexcept {
    if (!may_need_translation(text)) return text;
    bool stored = true;
    size_t at = 0;
    while (text[at] != '\0') {
        if (text[at] != '%') {
            stored = stored && out.append(text + at, 1);
            at = at + 1;
            continue;
        }
        stored = stored && out.append("%", 1);
        at = at + 1;
        if (text[at] == '%') {
            stored = stored && out.append("%", 1);
            at = at + 1;
            continue;
        }
        at = translate_conversion(text, at, out, stored);
    }
    if (!stored) {
        set_errno(ENOMEM);
        return nullptr;
    }
    return out.data();
}

// The printf main loop. Returns the bytes written, or -1 with errno set.
template <WriteMode mode>
int64_t run_format(printf_core::Writer<mode>& writer, const char* const format, ArgList& arguments) noexcept {
    Bytes translated;
    const char* const text = iso_format(format, translated);
    if (text == nullptr) return -1;
    printf_core::Parser<ArgList> parser(text, arguments);
    for (printf_core::FormatSection section = parser.get_next_section(); !section.raw_string.empty();
         section = parser.get_next_section()) {
        int result = 0;
        if (!section.has_conv && section.raw_string[0] == '%') {
            // A conversion the parser does not know (%n, %Z, a bad length).
            set_errno(EINVAL);
            return -1;
        }
        if (!section.has_conv) {
            result = writer.write(section.raw_string);
        } else if (section.length_modifier == printf_core::LengthModifier::l &&
                   (section.conv_name == 's' || section.conv_name == 'c')) {
            result = convert_wide(writer, section);
        } else {
            result = printf_core::convert(&writer, section);
        }
        if (result < 0) {
            set_errno(errno_of(-result));
            return -1;
        }
    }
    const int64_t written = static_cast<int64_t>(writer.get_chars_written());
    return written;
}

// Formats into memory: at most capacity bytes are stored (no terminator);
// returns the full length or -1.
int64_t format_to_memory(char* const buffer, const size_t capacity, const char* const text,
                           va_list arguments) noexcept {
    ArgList list(arguments);
    printf_core::DropOverflowBuffer sink(buffer, capacity);
    printf_core::Writer<drop_mode> writer(sink);
    const int64_t length = run_format(writer, text, list);
    return length;
}

// Formats into a Bytes buffer of the whole result (terminated).
bool format_whole(Bytes& out, const char* const text, va_list arguments) noexcept {
    char first[512];
    const int64_t length = format_to_memory(first, sizeof(first), text, arguments);
    if (length < 0) return false;
    if (static_cast<uint64_t>(length) <= sizeof(first)) {
        const bool appended = out.append(first, static_cast<size_t>(length));
        if (!appended) set_errno(ENOMEM);
        return appended;
    }
    char* const whole = static_cast<char*>(own_allocate(static_cast<size_t>(length)));
    if (whole == nullptr) {
        set_errno(ENOMEM);
        return false;
    }
    const int64_t again = format_to_memory(whole, static_cast<size_t>(length), text, arguments);
    const bool appended = again == length && out.append(whole, static_cast<size_t>(length));
    own_release(whole);
    if (!appended && again == length) set_errno(ENOMEM);
    return appended;
}

int clamp_count(const int64_t count) noexcept {
    if (count > 0x7FFFFFFF) {
        set_errno(EOVERFLOW);
        return -1;
    }
    return static_cast<int>(count);
}

// The bounded-buffer rule shared by the narrow and wide entries: length is
// the full result; the first min(length, count) units are already stored.
template <class Unit>
int finish_bounded(const uint64_t options, Unit* const buffer, const size_t count, const int64_t length) noexcept {
    if (length < 0) {
        if (buffer != nullptr && count > 0) buffer[0] = 0;
        return -1;
    }
    const uint64_t full = static_cast<uint64_t>(length);
    if ((options & standard_snprintf) != 0) {
        if (buffer != nullptr && count > 0) buffer[full < count ? full : count - 1] = 0;
        return clamp_count(length);
    }
    if (full < count) {
        buffer[full] = 0;
        return clamp_count(length);
    }
    if ((options & legacy_termination) != 0) {
        if (full == count) return clamp_count(length);
        return -1;
    }
    if (count > 0) buffer[count - 1] = 0;
    return -2;
}

// The secure rule: count is the buffer size; max_count the most units, or
// _TRUNCATE. Returns the length, -1 for a permitted truncation; a result
// that may not be truncated is an invalid parameter.
template <class Unit>
int finish_secure(Unit* const buffer, const size_t size, const size_t max_count, const int64_t length) noexcept {
    if (length < 0) {
        buffer[0] = 0;
        return -1;
    }
    const uint64_t full = static_cast<uint64_t>(length);
    const bool truncating = max_count == static_cast<size_t>(-1);
    const size_t cap = truncating || max_count >= size ? size - 1 : max_count;
    if (full <= cap) {
        buffer[full] = 0;
        return clamp_count(length);
    }
    if (truncating || max_count < size) {
        buffer[cap] = 0;
        return -1;
    }
    buffer[0] = 0;
    invalid_parameter();
}

// The UTF-8 format of a wide one.
bool narrow_format(Bytes& out, const wchar_t* const wide) noexcept {
    char* const narrowed = narrow(wide);
    if (narrowed == nullptr) return false;
    const bool appended = out.append(narrowed, strlen(narrowed));
    own_release(narrowed);
    if (!appended) set_errno(ENOMEM);
    return appended;
}

// Widens UTF-8 bytes into at most capacity units; returns the full unit count.
int64_t widen_into(const char* const bytes, const size_t length, wchar_t* const out, const size_t capacity) noexcept {
    if (length == 0) return 0;
    if (length > 0x7FFFFFFF) {
        set_errno(EOVERFLOW);
        return -1;
    }
    const int units = MultiByteToWideChar(CP_UTF8, 0, bytes, static_cast<int>(length), nullptr, 0);
    if (units <= 0) {
        set_errno(EILSEQ);
        return -1;
    }
    if (out == nullptr || capacity == 0) return units;
    if (static_cast<size_t>(units) <= capacity) {
        static_cast<void>(MultiByteToWideChar(CP_UTF8, 0, bytes, static_cast<int>(length), out, units));
        return units;
    }
    wchar_t* const whole = static_cast<wchar_t*>(own_allocate(static_cast<size_t>(units) * sizeof(wchar_t)));
    if (whole == nullptr) {
        set_errno(ENOMEM);
        return -1;
    }
    static_cast<void>(MultiByteToWideChar(CP_UTF8, 0, bytes, static_cast<int>(length), whole, units));
    memcpy(out, whole, capacity * sizeof(wchar_t));
    own_release(whole);
    return units;
}

// Formats a wide format into wide memory of capacity units; full count back.
int64_t format_wide(wchar_t* const buffer, const size_t capacity, const wchar_t* const text, va_list arguments) noexcept {
    Bytes format_text;
    if (!narrow_format(format_text, text)) return -1;
    Bytes result;
    if (!format_whole(result, format_text.data(), arguments)) return -1;
    const int64_t units = widen_into(result.data(), result.length(), buffer, capacity);
    return units;
}

int write_hook(const StringView bytes, void* const target) {
    FILE* const stream = static_cast<FILE*>(target);
    const bool written = write_stream_unlocked(stream, bytes.data(), bytes.size());
    const int result = written ? printf_core::WRITE_OK : printf_core::FILE_WRITE_ERROR;
    return result;
}

int format_to_stream(FILE* const stream, const char* const text, va_list arguments) noexcept {
    if (stream == nullptr || text == nullptr) invalid_parameter();
    char chunk[512];
    int64_t length = -1;
    {
        const StreamHold hold(*stream);
        ArgList list(arguments);
        printf_core::FlushingBuffer sink(chunk, sizeof(chunk), &write_hook, stream);
        printf_core::Writer<flush_mode> writer(sink);
        length = run_format(writer, text, list);
        if (sink.flush_to_stream() < 0 && length >= 0) {
            set_errno(EIO);
            length = -1;
        }
    }
    if (length < 0) return -1;
    const int result = clamp_count(length);
    return result;
}

int format_wide_to_stream(FILE* const stream, const wchar_t* const text, va_list arguments) noexcept {
    if (stream == nullptr || text == nullptr) invalid_parameter();
    Bytes format_text;
    if (!narrow_format(format_text, text)) return -1;
    Bytes result;
    if (!format_whole(result, format_text.data(), arguments)) return -1;
    const int64_t units = widen_into(result.data(), result.length(), nullptr, 0);
    if (units < 0) return -1;
    bool written = false;
    {
        const StreamHold hold(*stream);
        written = write_stream_unlocked(stream, result.data(), result.length());
    }
    if (!written) return -1;
    const int count = clamp_count(units);
    return count;
}

// ---- scanf ---------------------------------------------------------------------------

// A reader over at most limit bytes of a string; '\0' marks the end.
class BoundedReader final : public scanf_core::Reader<BoundedReader> {
public:
    BoundedReader(const char* const text, const size_t limit) noexcept : text_(text), limit_(limit) {}

    char getc() noexcept {
        if (position_ >= limit_ || text_[position_] == '\0') {
            ended_ = true;
            position_ = position_ + 1;
            return '\0';
        }
        const char next = text_[position_];
        position_ = position_ + 1;
        return next;
    }
    void ungetc(const int character) noexcept {
        static_cast<void>(character);
        if (position_ > 0) position_ = position_ - 1;
    }
    [[nodiscard]] bool ended() const noexcept { return ended_; }

private:
    const char* text_;
    size_t limit_;
    size_t position_ = 0;
    bool ended_ = false;
};

// A reader over a locked stream.
class StreamReader final : public scanf_core::Reader<StreamReader> {
public:
    explicit StreamReader(FILE* const stream) noexcept : stream_(stream) {}

    char getc() noexcept {
        const int next = getc_stream_unlocked(stream_);
        if (next == EOF || next == 0) {
            ended_ = true;
            return '\0';
        }
        return static_cast<char>(next);
    }
    void ungetc(const int character) noexcept {
        if (character != 0) ungetc_stream_unlocked(stream_, static_cast<unsigned char>(character));
    }
    [[nodiscard]] bool ended() const noexcept { return ended_; }

private:
    FILE* stream_;
    bool ended_ = false;
};

// llvm-libc's parser takes an argument for %%, which has none, and would
// then store every later value through the wrong pointer. So %% is matched
// here, and a new parser goes on behind it with the arguments not yet used:
// `arguments` is advanced beside the parser's own copy.
template <class Source>
int scan(Source& reader, const char* const text, ArgList& arguments) noexcept {
    int status = scanf_core::READ_OK;
    // Conversions completed (for the EOF rule) and assignments (the result).
    int completed = 0;
    int assigned = 0;
    const char* rest = text;
    while (*rest != '\0' && status == scanf_core::READ_OK) {
        if (rest[0] == '%' && rest[1] == '%') {
            // White space before it is skipped (C17 7.21.6.2, paragraph 8).
            status = scanf_core::raw_match(&reader, " %");
            rest = rest + 2;
            continue;
        }
        scanf_core::Parser<ArgList> parser(rest, arguments);
        while (*rest != '\0' && status == scanf_core::READ_OK && !(rest[0] == '%' && rest[1] == '%')) {
            const scanf_core::FormatSection section = parser.get_next_section();
            if (rest[0] == '%' && (section.flags & scanf_core::FormatFlags::NO_WRITE) == 0) {
                static_cast<void>(arguments.next_var<void*>());
            }
            rest = rest + section.raw_string.size();
            if (!section.has_conv) {
                status = scanf_core::raw_match(&reader, section.raw_string);
                continue;
            }
            status = scanf_core::convert(&reader, section);
            if (section.conv_name != 'n' && status == scanf_core::READ_OK) {
                completed = completed + 1;
                if ((section.flags & scanf_core::FormatFlags::NO_WRITE) == 0) assigned = assigned + 1;
            }
        }
    }
    if (status != scanf_core::READ_OK && completed == 0 && reader.ended()) return EOF;
    return assigned;
}

}  // namespace

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

int __cdecl __stdio_common_vsprintf(const unsigned long long options, char* const buffer, const size_t count,
                                    const char* const format, const _locale_t locale, va_list arguments) {
    static_cast<void>(locale);
    if (format == nullptr || (buffer == nullptr && count != 0)) libc::invalid_parameter();
    const int64_t length = libc::format_to_memory(buffer, buffer == nullptr ? 0 : count, format, arguments);
    const int result = libc::finish_bounded(options, buffer, count, length);
    return result;
}

int __cdecl __stdio_common_vsprintf_s(const unsigned long long options, char* const buffer, const size_t count,
                                      const char* const format, const _locale_t locale, va_list arguments) {
    static_cast<void>(options);
    static_cast<void>(locale);
    if (format == nullptr || buffer == nullptr || count == 0) libc::invalid_parameter();
    const int64_t length = libc::format_to_memory(buffer, count - 1, format, arguments);
    if (length >= 0 && static_cast<uint64_t>(length) >= count) {
        buffer[0] = '\0';
        libc::invalid_parameter();
    }
    const int result = libc::finish_secure(buffer, count, count - 1, length);
    return result;
}

int __cdecl __stdio_common_vsnprintf_s(const unsigned long long options, char* const buffer, const size_t count,
                                       const size_t max_count, const char* const format, const _locale_t locale,
                                       va_list arguments) {
    static_cast<void>(options);
    static_cast<void>(locale);
    if (format == nullptr || buffer == nullptr || count == 0) libc::invalid_parameter();
    const int64_t length = libc::format_to_memory(buffer, count - 1, format, arguments);
    const int result = libc::finish_secure(buffer, count, max_count, length);
    return result;
}

int __cdecl __stdio_common_vfprintf(const unsigned long long options, FILE* const stream, const char* const format,
                                    const _locale_t locale, va_list arguments) {
    static_cast<void>(options);
    static_cast<void>(locale);
    const int result = libc::format_to_stream(stream, format, arguments);
    return result;
}

int __cdecl __stdio_common_vfprintf_s(const unsigned long long options, FILE* const stream, const char* const format,
                                      const _locale_t locale, va_list arguments) {
    static_cast<void>(options);
    static_cast<void>(locale);
    const int result = libc::format_to_stream(stream, format, arguments);
    return result;
}

int __cdecl __stdio_common_vswprintf(const unsigned long long options, wchar_t* const buffer, const size_t count,
                                     const wchar_t* const format, const _locale_t locale, va_list arguments) {
    static_cast<void>(locale);
    if (format == nullptr || (buffer == nullptr && count != 0)) libc::invalid_parameter();
    const int64_t units = libc::format_wide(buffer, buffer == nullptr ? 0 : count, format, arguments);
    const int result = libc::finish_bounded(options, buffer, count, units);
    return result;
}

int __cdecl __stdio_common_vswprintf_s(const unsigned long long options, wchar_t* const buffer, const size_t count,
                                       const wchar_t* const format, const _locale_t locale, va_list arguments) {
    static_cast<void>(options);
    static_cast<void>(locale);
    if (format == nullptr || buffer == nullptr || count == 0) libc::invalid_parameter();
    const int64_t units = libc::format_wide(buffer, count - 1, format, arguments);
    if (units >= 0 && static_cast<uint64_t>(units) >= count) {
        buffer[0] = L'\0';
        libc::invalid_parameter();
    }
    const int result = libc::finish_secure(buffer, count, count - 1, units);
    return result;
}

int __cdecl __stdio_common_vsnwprintf_s(const unsigned long long options, wchar_t* const buffer, const size_t count,
                                        const size_t max_count, const wchar_t* const format, const _locale_t locale,
                                        va_list arguments) {
    static_cast<void>(options);
    static_cast<void>(locale);
    if (format == nullptr || buffer == nullptr || count == 0) libc::invalid_parameter();
    const int64_t units = libc::format_wide(buffer, count - 1, format, arguments);
    const int result = libc::finish_secure(buffer, count, max_count, units);
    return result;
}

int __cdecl __stdio_common_vfwprintf(const unsigned long long options, FILE* const stream,
                                     const wchar_t* const format, const _locale_t locale, va_list arguments) {
    static_cast<void>(options);
    static_cast<void>(locale);
    const int result = libc::format_wide_to_stream(stream, format, arguments);
    return result;
}

int __cdecl __stdio_common_vfwprintf_s(const unsigned long long options, FILE* const stream,
                                       const wchar_t* const format, const _locale_t locale, va_list arguments) {
    static_cast<void>(options);
    static_cast<void>(locale);
    const int result = libc::format_wide_to_stream(stream, format, arguments);
    return result;
}

int __cdecl __stdio_common_vsscanf(const unsigned long long options, const char* const buffer, const size_t count,
                                   const char* const format, const _locale_t locale, va_list arguments) {
    static_cast<void>(locale);
    if (buffer == nullptr || format == nullptr || (options & libc::secure_scanf) != 0) libc::invalid_parameter();
    libc::ArgList list(arguments);
    libc::BoundedReader reader(buffer, count);
    const int result = libc::scan(reader, format, list);
    return result;
}

int __cdecl __stdio_common_vfscanf(const unsigned long long options, FILE* const stream, const char* const format,
                                   const _locale_t locale, va_list arguments) {
    static_cast<void>(locale);
    if (stream == nullptr || format == nullptr || (options & libc::secure_scanf) != 0) libc::invalid_parameter();
    libc::ArgList list(arguments);
    const libc::StreamHold hold(*stream);
    libc::StreamReader reader(stream);
    int result = libc::scan(reader, format, list);
    if (result == 0 && libc::stream_failed_unlocked(stream)) result = EOF;
    return result;
}

}  // extern "C"
