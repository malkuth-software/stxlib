// Locales (C17 7.11; Learn, "setlocale", "_create_locale", "localeconv",
// "_configthreadlocale") and collation (C17 7.24.4.3, 7.24.4.5, 7.29.4.4).
//
// The library has one locale: C's, with UTF-8 as its multibyte encoding. It
// answers to "C", "POSIX", "" (the user's default, which is this one) and
// any name whose code page is UTF-8 (".UTF-8", "en_US.UTF-8", ".utf8"), and
// is named "C". A name it cannot be is refused (null), as for a locale that
// does not exist. _create_locale returns one shared object that
// _free_locale leaves alone; libc++'s std::locale("") is therefore C's.
// Collation is code-unit order, as in the C locale.

#include "libc_internal.hpp"

#include <limits.h>
#include <locale.h>
#include <string.h>

struct stxlib_locale {
    // Padding: the one shared locale object holds no state.
    int padding;
};

namespace stxlib::windows_libc {

namespace {

constinit stxlib_locale only_locale{0};
constinit char locale_name[] = "C";
constinit wchar_t wide_locale_name[] = L"C";
constinit thread_local int thread_locale_mode = _DISABLE_PER_THREAD_LOCALE;

constinit char decimal_point[] = ".";
constinit char empty_text[] = "";
constinit wchar_t wide_decimal_point[] = L".";
constinit wchar_t wide_empty_text[] = L"";

constinit lconv c_conventions = {
    decimal_point,   empty_text,      empty_text,      empty_text,      empty_text,      empty_text,
    empty_text,      empty_text,      empty_text,      empty_text,      CHAR_MAX,        CHAR_MAX,
    CHAR_MAX,        CHAR_MAX,        CHAR_MAX,        CHAR_MAX,        CHAR_MAX,        CHAR_MAX,
    wide_decimal_point, wide_empty_text, wide_empty_text, wide_empty_text, wide_empty_text, wide_empty_text,
    wide_empty_text, wide_empty_text,
};

bool ends_with_utf8(const char* const name) noexcept {
    const char* const dot = strrchr(name, '.');
    if (dot == nullptr) return false;
    const bool result = _stricmp(dot + 1, "UTF-8") == 0 || _stricmp(dot + 1, "UTF8") == 0;
    return result;
}

bool known(const char* const name) noexcept {
    const bool result = name[0] == '\0' || strcmp(name, "C") == 0 || strcmp(name, "POSIX") == 0 || ends_with_utf8(name);
    return result;
}

bool valid_category(const int category) noexcept {
    const bool result = category >= LC_MIN && category <= LC_MAX;
    return result;
}

}  // namespace

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

char* __cdecl setlocale(const int category, const char* const locale) {
    if (!libc::valid_category(category)) {
        libc::set_errno(EINVAL);
        return nullptr;
    }
    if (locale != nullptr && !libc::known(locale)) return nullptr;
    return libc::locale_name;
}

wchar_t* __cdecl _wsetlocale(const int category, const wchar_t* const locale) {
    if (locale == nullptr) {
        if (setlocale(category, nullptr) == nullptr) return nullptr;
        return libc::wide_locale_name;
    }
    char* const narrow = libc::narrow(locale);
    if (narrow == nullptr) return nullptr;
    const char* const result = setlocale(category, narrow);
    libc::own_release(narrow);
    if (result == nullptr) return nullptr;
    return libc::wide_locale_name;
}

lconv* __cdecl localeconv(void) {
    return &libc::c_conventions;
}

_locale_t __cdecl _create_locale(const int category, const char* const locale) {
    if (!libc::valid_category(category) || locale == nullptr || !libc::known(locale)) return nullptr;
    return &libc::only_locale;
}

_locale_t __cdecl _wcreate_locale(const int category, const wchar_t* const locale) {
    if (locale == nullptr) return nullptr;
    char* const narrow = libc::narrow(locale);
    if (narrow == nullptr) return nullptr;
    const _locale_t result = _create_locale(category, narrow);
    libc::own_release(narrow);
    return result;
}

void __cdecl _free_locale(const _locale_t locale) {
    static_cast<void>(locale);
}

_locale_t __cdecl _get_current_locale(void) {
    return &libc::only_locale;
}

int __cdecl _configthreadlocale(const int mode) {
    const int previous = libc::thread_locale_mode;
    if (mode == _ENABLE_PER_THREAD_LOCALE || mode == _DISABLE_PER_THREAD_LOCALE) {
        libc::thread_locale_mode = mode;
    } else if (mode != 0 && mode != -1) {
        libc::set_errno(EINVAL);
        return -1;
    }
    return previous;
}

int __cdecl strcoll(const char* const left, const char* const right) {
    const int result = strcmp(left, right);
    return result;
}

int __cdecl _strcoll_l(const char* const left, const char* const right, const _locale_t locale) {
    static_cast<void>(locale);
    const int result = strcmp(left, right);
    return result;
}

size_t __cdecl strxfrm(char* const destination, const char* const source, const size_t count) {
    const size_t length = strlen(source);
    if (destination != nullptr && length < count) memcpy(destination, source, length + 1);
    return length;
}

size_t __cdecl _strxfrm_l(char* const destination, const char* const source, const size_t count,
                          const _locale_t locale) {
    static_cast<void>(locale);
    const size_t length = strxfrm(destination, source, count);
    return length;
}

int __cdecl wcscoll(const wchar_t* const left, const wchar_t* const right) {
    const int result = wcscmp(left, right);
    return result;
}

int __cdecl _wcscoll_l(const wchar_t* const left, const wchar_t* const right, const _locale_t locale) {
    static_cast<void>(locale);
    const int result = wcscmp(left, right);
    return result;
}

size_t __cdecl wcsxfrm(wchar_t* const destination, const wchar_t* const source, const size_t count) {
    const size_t length = wcslen(source);
    if (destination != nullptr && length < count) memcpy(destination, source, (length + 1) * sizeof(wchar_t));
    return length;
}

size_t __cdecl _wcsxfrm_l(wchar_t* const destination, const wchar_t* const source, const size_t count,
                          const _locale_t locale) {
    static_cast<void>(locale);
    const size_t length = wcsxfrm(destination, source, count);
    return length;
}

}  // extern "C"
