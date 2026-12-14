#include "core/report.hpp"

#include "hosted/host.hpp"
#include "stxlib/view.hpp"

#include <charconv>

namespace stxlib::report {

void c_text(const char* const text, const usize limit) noexcept {
    if (text == nullptr) return;
    usize length = 0;
    while (length < limit && text[length] != '\0') ++length;
    host::write_standard_error(text, length);
}

void text(const TextView text) noexcept { host::write_standard_error(text.data(), text.count()); }

// 20 digits hold 2^64 - 1; a sign makes 21.
void unsigned_number(const u64 value) noexcept {
    char digits[24]{};
    const MutableView<char> room(digits);
    char* const first = room.data();
    const std::to_chars_result written = std::to_chars(first, first + room.count(), value);
    const usize count = static_cast<usize>(written.ptr - first);
    host::write_standard_error(first, count);
}

void signed_number(const i64 value) noexcept {
    char digits[24]{};
    const MutableView<char> room(digits);
    char* const first = room.data();
    const std::to_chars_result written = std::to_chars(first, first + room.count(), value);
    const usize count = static_cast<usize>(written.ptr - first);
    host::write_standard_error(first, count);
}

void hexadecimal(const u64 value) noexcept {
    char digits[24]{};
    digits[0] = '0';
    digits[1] = 'x';
    const MutableView<char> room(digits);
    char* const first = room.data();
    const std::to_chars_result written = std::to_chars(first + 2, first + room.count(), value, 16);
    const usize count = static_cast<usize>(written.ptr - first);
    host::write_standard_error(first, count);
}

} // namespace stxlib::report
