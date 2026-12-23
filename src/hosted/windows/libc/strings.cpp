// The string functions of string.h and wchar.h (C17 7.24, 7.29.4, K.3.7,
// K.3.9.2; Learn for the Microsoft names) that the msvc_runtime string group
// (memchr, memcmp, memcpy, memmove, memset, strchr, strrchr, strstr, wcschr,
// wcsrchr, wcsstr) does not hold. strerror is in errors.cpp, strcoll and
// strxfrm in locale.cpp.
//
// One template serves the narrow and the wide form. Case-insensitive
// comparison and case mapping are the C locale's, the only one: ASCII
// letters only, compared as lower case (Microsoft's _stricmp order, so "_",
// 0x5F, sorts before every letter). The _s functions follow Annex K as Microsoft's
// runtime does: a null or too small destination is an invalid parameter
// (the process ends, invalid_parameter in libc_internal.hpp), and
// _TRUNCATE as the count truncates and returns STRUNCATE.
//
// This library is built with -fno-builtin: the loops here must not become
// calls to the functions they define.

#include "libc_internal.hpp"

#include <string.h>

namespace stxlib::windows_libc {

namespace {

constexpr size_t truncate_count = static_cast<size_t>(-1);

// Units compare as unsigned (C17 7.24.4); wchar_t is unsigned here already.
template <class Unit>
struct UnsignedOf;
template <>
struct UnsignedOf<char> {
    using Type = unsigned char;
};
template <>
struct UnsignedOf<unsigned char> {
    using Type = unsigned char;
};
template <>
struct UnsignedOf<wchar_t> {
    using Type = wchar_t;
};

template <class Unit>
size_t length_of(const Unit* const text) noexcept {
    size_t length = 0;
    while (text[length] != 0) length = length + 1;
    return length;
}

template <class Unit>
size_t bounded_length(const Unit* const text, const size_t maximum) noexcept {
    size_t length = 0;
    while (length < maximum && text[length] != 0) length = length + 1;
    return length;
}

template <class Unit>
Unit* copy(Unit* const destination, const Unit* const source) noexcept {
    size_t index = 0;
    for (; source[index] != 0; ++index) destination[index] = source[index];
    destination[index] = 0;
    return destination;
}

template <class Unit>
Unit* copy_padded(Unit* const destination, const Unit* const source, const size_t count) noexcept {
    size_t index = 0;
    for (; index < count && source[index] != 0; ++index) destination[index] = source[index];
    for (; index < count; ++index) destination[index] = 0;
    return destination;
}

template <class Unit>
Unit* append(Unit* const destination, const Unit* const source) noexcept {
    static_cast<void>(copy(destination + length_of(destination), source));
    return destination;
}

template <class Unit>
Unit* append_bounded(Unit* const destination, const Unit* const source, const size_t count) noexcept {
    Unit* const end = destination + length_of(destination);
    size_t index = 0;
    for (; index < count && source[index] != 0; ++index) end[index] = source[index];
    end[index] = 0;
    return destination;
}

template <class Unit>
int compare(const Unit* const left, const Unit* const right, const size_t count) noexcept {
    for (size_t index = 0; index < count; ++index) {
        using Unsigned = typename UnsignedOf<Unit>::Type;
        const Unsigned a = static_cast<Unsigned>(left[index]);
        const Unsigned b = static_cast<Unsigned>(right[index]);
        if (a != b) return a < b ? -1 : 1;
        if (a == 0) return 0;
    }
    return 0;
}

template <class Unit>
unsigned lower(const Unit unit) noexcept {
    using Unsigned = typename UnsignedOf<Unit>::Type;
    const unsigned value = static_cast<Unsigned>(unit);
    const unsigned folded = value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value;
    return folded;
}

template <class Unit>
int compare_folded(const Unit* const left, const Unit* const right, const size_t count) noexcept {
    for (size_t index = 0; index < count; ++index) {
        const unsigned a = lower(left[index]);
        const unsigned b = lower(right[index]);
        if (a != b) return a < b ? -1 : 1;
        if (a == 0) return 0;
    }
    return 0;
}

template <class Unit>
bool contains(const Unit* const set, const Unit unit) noexcept {
    for (size_t index = 0; set[index] != 0; ++index) {
        if (set[index] == unit) return true;
    }
    return false;
}

template <class Unit>
size_t span(const Unit* const text, const Unit* const set, const bool inside) noexcept {
    size_t index = 0;
    while (text[index] != 0 && contains(set, text[index]) == inside) index = index + 1;
    return index;
}

template <class Unit>
Unit* tokenize(Unit* const text, const Unit* const delimiters, Unit** const context) noexcept {
    Unit* cursor = text != nullptr ? text : *context;
    if (cursor == nullptr) return nullptr;
    cursor = cursor + span(cursor, delimiters, true);
    if (*cursor == 0) {
        *context = cursor;
        return nullptr;
    }
    Unit* const token = cursor;
    cursor = cursor + span(cursor, delimiters, false);
    if (*cursor != 0) {
        *cursor = 0;
        cursor = cursor + 1;
    }
    *context = cursor;
    return token;
}

template <class Unit>
Unit* handed_copy(const Unit* const text, const size_t at_least) noexcept {
    if (text == nullptr) return nullptr;
    const size_t count = length_of(text) + 1;
    const size_t units = count > at_least ? count : at_least;
    // The public malloc: the block is the caller's (hand_out).
    Unit* const copied = static_cast<Unit*>(::malloc(units * sizeof(Unit)));
    if (copied == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    for (size_t index = 0; index < count; ++index) copied[index] = text[index];
    return copied;
}

template <class Unit>
Unit* map_case(Unit* const text, const bool to_upper) noexcept {
    for (size_t index = 0; text[index] != 0; ++index) {
        const Unit unit = text[index];
        if (to_upper && unit >= 'a' && unit <= 'z') text[index] = static_cast<Unit>(unit - ('a' - 'A'));
        if (!to_upper && unit >= 'A' && unit <= 'Z') text[index] = static_cast<Unit>(unit + ('a' - 'A'));
    }
    return text;
}

template <class Unit>
errno_t map_case_s(Unit* const text, const size_t size, const bool to_upper) noexcept {
    if (text == nullptr || size == 0) invalid_parameter();
    if (bounded_length(text, size) == size) {
        text[0] = 0;
        invalid_parameter();
    }
    static_cast<void>(map_case(text, to_upper));
    return 0;
}

template <class Unit>
errno_t copy_s(Unit* const destination, const size_t size, const Unit* const source) noexcept {
    if (destination == nullptr || size == 0) invalid_parameter();
    if (source == nullptr) {
        destination[0] = 0;
        invalid_parameter();
    }
    const size_t length = bounded_length(source, size);
    if (length == size) {
        destination[0] = 0;
        invalid_parameter();
    }
    for (size_t index = 0; index < length; ++index) destination[index] = source[index];
    destination[length] = 0;
    return 0;
}

// strncpy_s and strncat_s: at most count units of source after offset
// units already in destination.
template <class Unit>
errno_t copy_counted_s(Unit* const destination, const size_t size, const size_t offset, const Unit* const source,
                       const size_t count) noexcept {
    const size_t wanted = bounded_length(source, count);
    const size_t room = size - offset - 1;
    if (wanted <= room) {
        for (size_t index = 0; index < wanted; ++index) destination[offset + index] = source[index];
        destination[offset + wanted] = 0;
        return 0;
    }
    if (count == truncate_count) {
        for (size_t index = 0; index < room; ++index) destination[offset + index] = source[index];
        destination[offset + room] = 0;
        return STRUNCATE;
    }
    destination[0] = 0;
    invalid_parameter();
}

template <class Unit>
errno_t copy_n_s(Unit* const destination, const size_t size, const Unit* const source, const size_t count) noexcept {
    if (destination == nullptr && size == 0 && count == 0) return 0;
    if (destination == nullptr || size == 0) invalid_parameter();
    if (count == 0) {
        destination[0] = 0;
        return 0;
    }
    if (source == nullptr) {
        destination[0] = 0;
        invalid_parameter();
    }
    const errno_t status = copy_counted_s(destination, size, 0, source, count);
    return status;
}

template <class Unit>
errno_t append_n_s(Unit* const destination, const size_t size, const Unit* const source, const size_t count) noexcept {
    if (destination == nullptr && size == 0 && count == 0) return 0;
    if (destination == nullptr || size == 0) invalid_parameter();
    const size_t present = bounded_length(destination, size);
    if (present == size) {
        destination[0] = 0;
        invalid_parameter();
    }
    if (count == 0) return 0;
    if (source == nullptr) {
        destination[0] = 0;
        invalid_parameter();
    }
    const errno_t status = copy_counted_s(destination, size, present, source, count);
    return status;
}

template <class Unit>
errno_t append_s(Unit* const destination, const size_t size, const Unit* const source) noexcept {
    if (destination == nullptr || size == 0) invalid_parameter();
    if (source == nullptr) {
        destination[0] = 0;
        invalid_parameter();
    }
    const size_t present = bounded_length(destination, size);
    if (present == size) {
        destination[0] = 0;
        invalid_parameter();
    }
    const size_t length = length_of(source);
    if (present + length >= size) {
        destination[0] = 0;
        invalid_parameter();
    }
    static_cast<void>(copy(destination + present, source));
    return 0;
}

errno_t copy_memory_s(void* const destination, const size_t size, const void* const source, const size_t count,
                      const bool overlapping) noexcept {
    if (count == 0) return 0;
    if (destination == nullptr) invalid_parameter();
    if (source == nullptr || size < count) {
        if (!overlapping) static_cast<void>(memset(destination, 0, size));
        invalid_parameter();
    }
    if (overlapping) {
        static_cast<void>(memmove(destination, source, count));
    } else {
        static_cast<void>(memcpy(destination, source, count));
    }
    return 0;
}

}  // namespace

char* hand_out(const char* const text, const size_t at_least) noexcept {
    char* const result = handed_copy(text, at_least);
    return result;
}

wchar_t* hand_out(const wchar_t* const text, const size_t at_least) noexcept {
    wchar_t* const result = handed_copy(text, at_least);
    return result;
}

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

namespace stxlib::windows_libc {

namespace {

// The most wchar_t a byte count can hold.
constexpr size_t largest_wide_count = static_cast<size_t>(-1) / sizeof(wchar_t);

}  // namespace

}  // namespace stxlib::windows_libc

extern "C" {

size_t __cdecl strlen(const char* const text) {
    const size_t length = libc::length_of(text);
    return length;
}

size_t __cdecl strnlen(const char* const text, const size_t maximum) {
    const size_t length = libc::bounded_length(text, maximum);
    return length;
}

char* __cdecl strcpy(char* const destination, const char* const source) {
    char* const result = libc::copy(destination, source);
    return result;
}

char* __cdecl strncpy(char* const destination, const char* const source, const size_t count) {
    char* const result = libc::copy_padded(destination, source, count);
    return result;
}

char* __cdecl strcat(char* const destination, const char* const source) {
    char* const result = libc::append(destination, source);
    return result;
}

char* __cdecl strncat(char* const destination, const char* const source, const size_t count) {
    char* const result = libc::append_bounded(destination, source, count);
    return result;
}

int __cdecl strcmp(const char* const left, const char* const right) {
    const int result = libc::compare(left, right, static_cast<size_t>(-1));
    return result;
}

int __cdecl strncmp(const char* const left, const char* const right, const size_t count) {
    const int result = libc::compare(left, right, count);
    return result;
}

size_t __cdecl strcspn(const char* const text, const char* const reject) {
    const size_t result = libc::span(text, reject, false);
    return result;
}

size_t __cdecl strspn(const char* const text, const char* const accept) {
    const size_t result = libc::span(text, accept, true);
    return result;
}

char* __cdecl strpbrk(const char* const text, const char* const accept) {
    const size_t index = libc::span(text, accept, false);
    char* const result = text[index] == '\0' ? nullptr : const_cast<char*>(text + index);
    return result;
}

char* __cdecl strtok_s(char* const text, const char* const delimiters, char** const context) {
    if (delimiters == nullptr || context == nullptr || (text == nullptr && *context == nullptr)) {
        libc::invalid_parameter();
    }
    char* const token = libc::tokenize(text, delimiters, context);
    return token;
}

char* __cdecl strtok(char* const text, const char* const delimiters) {
    constinit thread_local char* context = nullptr;
    char* const token = libc::tokenize(text, delimiters, &context);
    return token;
}

errno_t __cdecl strcpy_s(char* const destination, const rsize_t size, const char* const source) {
    const errno_t status = libc::copy_s(destination, size, source);
    return status;
}

errno_t __cdecl strncpy_s(char* const destination, const rsize_t size, const char* const source, const rsize_t count) {
    const errno_t status = libc::copy_n_s(destination, size, source, count);
    return status;
}

errno_t __cdecl strcat_s(char* const destination, const rsize_t size, const char* const source) {
    const errno_t status = libc::append_s(destination, size, source);
    return status;
}

errno_t __cdecl strncat_s(char* const destination, const rsize_t size, const char* const source, const rsize_t count) {
    const errno_t status = libc::append_n_s(destination, size, source, count);
    return status;
}

errno_t __cdecl memcpy_s(void* const destination, const rsize_t size, const void* const source, const rsize_t count) {
    const errno_t status = libc::copy_memory_s(destination, size, source, count, false);
    return status;
}

errno_t __cdecl memmove_s(void* const destination, const rsize_t size, const void* const source, const rsize_t count) {
    const errno_t status = libc::copy_memory_s(destination, size, source, count, true);
    return status;
}

char* __cdecl _strdup(const char* const text) {
    char* const result = libc::hand_out(text, 0);
    return result;
}

int __cdecl _stricmp(const char* const left, const char* const right) {
    if (left == nullptr || right == nullptr) libc::invalid_parameter();
    const int result = libc::compare_folded(left, right, static_cast<size_t>(-1));
    return result;
}

int __cdecl _strnicmp(const char* const left, const char* const right, const size_t count) {
    if (count != 0 && (left == nullptr || right == nullptr)) libc::invalid_parameter();
    const int result = libc::compare_folded(left, right, count);
    return result;
}

void* __cdecl _memccpy(void* const destination, const void* const source, const int character, const size_t count) {
    unsigned char* const to = static_cast<unsigned char*>(destination);
    const unsigned char* const from = static_cast<const unsigned char*>(source);
    const unsigned char stop = static_cast<unsigned char>(character);
    for (size_t index = 0; index < count; ++index) {
        to[index] = from[index];
        if (from[index] == stop) return to + index + 1;
    }
    return nullptr;
}

int __cdecl _memicmp(const void* const left, const void* const right, const size_t count) {
    const unsigned char* const a = static_cast<const unsigned char*>(left);
    const unsigned char* const b = static_cast<const unsigned char*>(right);
    for (size_t index = 0; index < count; ++index) {
        const unsigned x = libc::lower(a[index]);
        const unsigned y = libc::lower(b[index]);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

char* __cdecl _strlwr(char* const text) {
    char* const result = libc::map_case(text, false);
    return result;
}

char* __cdecl _strupr(char* const text) {
    char* const result = libc::map_case(text, true);
    return result;
}

errno_t __cdecl _strlwr_s(char* const text, const size_t size) {
    const errno_t status = libc::map_case_s(text, size, false);
    return status;
}

errno_t __cdecl _strupr_s(char* const text, const size_t size) {
    const errno_t status = libc::map_case_s(text, size, true);
    return status;
}

size_t __cdecl wcslen(const wchar_t* const text) {
    const size_t length = libc::length_of(text);
    return length;
}

size_t __cdecl wcsnlen(const wchar_t* const text, const size_t maximum) {
    const size_t length = libc::bounded_length(text, maximum);
    return length;
}

wchar_t* __cdecl wcscpy(wchar_t* const destination, const wchar_t* const source) {
    wchar_t* const result = libc::copy(destination, source);
    return result;
}

wchar_t* __cdecl wcsncpy(wchar_t* const destination, const wchar_t* const source, const size_t count) {
    wchar_t* const result = libc::copy_padded(destination, source, count);
    return result;
}

wchar_t* __cdecl wcscat(wchar_t* const destination, const wchar_t* const source) {
    wchar_t* const result = libc::append(destination, source);
    return result;
}

wchar_t* __cdecl wcsncat(wchar_t* const destination, const wchar_t* const source, const size_t count) {
    wchar_t* const result = libc::append_bounded(destination, source, count);
    return result;
}

int __cdecl wcscmp(const wchar_t* const left, const wchar_t* const right) {
    const int result = libc::compare(left, right, static_cast<size_t>(-1));
    return result;
}

int __cdecl wcsncmp(const wchar_t* const left, const wchar_t* const right, const size_t count) {
    const int result = libc::compare(left, right, count);
    return result;
}

size_t __cdecl wcsspn(const wchar_t* const text, const wchar_t* const accept) {
    const size_t result = libc::span(text, accept, true);
    return result;
}

size_t __cdecl wcscspn(const wchar_t* const text, const wchar_t* const reject) {
    const size_t result = libc::span(text, reject, false);
    return result;
}

wchar_t* __cdecl wcspbrk(const wchar_t* const text, const wchar_t* const accept) {
    const size_t index = libc::span(text, accept, false);
    wchar_t* const result = text[index] == L'\0' ? nullptr : const_cast<wchar_t*>(text + index);
    return result;
}

wchar_t* __cdecl wcstok(wchar_t* const text, const wchar_t* const delimiters, wchar_t** const context) {
    // C's three-argument wcstok; a null context uses a per-thread one, as
    // Microsoft's runtime does for its two-argument form.
    constinit thread_local wchar_t* own_context = nullptr;
    wchar_t* const token = libc::tokenize(text, delimiters, context != nullptr ? context : &own_context);
    return token;
}

wchar_t* __cdecl wcstok_s(wchar_t* const text, const wchar_t* const delimiters, wchar_t** const context) {
    if (delimiters == nullptr || context == nullptr || (text == nullptr && *context == nullptr)) {
        libc::invalid_parameter();
    }
    wchar_t* const token = libc::tokenize(text, delimiters, context);
    return token;
}

errno_t __cdecl wcscpy_s(wchar_t* const destination, const rsize_t size, const wchar_t* const source) {
    const errno_t status = libc::copy_s(destination, size, source);
    return status;
}

errno_t __cdecl wcsncpy_s(wchar_t* const destination, const rsize_t size, const wchar_t* const source,
                          const rsize_t count) {
    const errno_t status = libc::copy_n_s(destination, size, source, count);
    return status;
}

errno_t __cdecl wcscat_s(wchar_t* const destination, const rsize_t size, const wchar_t* const source) {
    const errno_t status = libc::append_s(destination, size, source);
    return status;
}

errno_t __cdecl wcsncat_s(wchar_t* const destination, const rsize_t size, const wchar_t* const source,
                          const rsize_t count) {
    const errno_t status = libc::append_n_s(destination, size, source, count);
    return status;
}

errno_t __cdecl wmemcpy_s(wchar_t* const destination, const rsize_t size, const wchar_t* const source,
                          const rsize_t count) {
    // A capacity beyond what bytes can count is as large as any: only the
    // count must convert to bytes.
    if (count > libc::largest_wide_count) libc::invalid_parameter();
    const size_t room = (size > libc::largest_wide_count ? libc::largest_wide_count : size) * sizeof(wchar_t);
    const errno_t status = libc::copy_memory_s(destination, room, source, count * sizeof(wchar_t), false);
    return status;
}

errno_t __cdecl wmemmove_s(wchar_t* const destination, const rsize_t size, const wchar_t* const source,
                           const rsize_t count) {
    // A capacity beyond what bytes can count is as large as any: only the
    // count must convert to bytes.
    if (count > libc::largest_wide_count) libc::invalid_parameter();
    const size_t room = (size > libc::largest_wide_count ? libc::largest_wide_count : size) * sizeof(wchar_t);
    const errno_t status = libc::copy_memory_s(destination, room, source, count * sizeof(wchar_t), true);
    return status;
}

wchar_t* __cdecl _wcsdup(const wchar_t* const text) {
    wchar_t* const result = libc::hand_out(text, 0);
    return result;
}

int __cdecl _wcsicmp(const wchar_t* const left, const wchar_t* const right) {
    if (left == nullptr || right == nullptr) libc::invalid_parameter();
    const int result = libc::compare_folded(left, right, static_cast<size_t>(-1));
    return result;
}

int __cdecl _wcsnicmp(const wchar_t* const left, const wchar_t* const right, const size_t count) {
    if (count != 0 && (left == nullptr || right == nullptr)) libc::invalid_parameter();
    const int result = libc::compare_folded(left, right, count);
    return result;
}

wchar_t* __cdecl _wcslwr(wchar_t* const text) {
    wchar_t* const result = libc::map_case(text, false);
    return result;
}

wchar_t* __cdecl _wcsupr(wchar_t* const text) {
    wchar_t* const result = libc::map_case(text, true);
    return result;
}

errno_t __cdecl _wcslwr_s(wchar_t* const text, const size_t size) {
    const errno_t status = libc::map_case_s(text, size, false);
    return status;
}

errno_t __cdecl _wcsupr_s(wchar_t* const text, const size_t size) {
    const errno_t status = libc::map_case_s(text, size, true);
    return status;
}

}  // extern "C"
