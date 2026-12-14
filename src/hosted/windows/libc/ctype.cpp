// Character classification and case mapping (C17 7.4, 7.30; Learn for the
// _l forms) in the C locale, the library's only locale.
//
// The narrow table (__pctype_func) is Microsoft's "C" locale table as
// observed (crt/REFERENCES.md): ASCII classes only, 0 for bytes 128 to 255;
// _BLANK is set for the space alone, and isblank adds the tab as C requires.
// Wide characters below 128 use the same table. Above, classification is
// the system's Unicode character types (GetStringTypeW, CT_CTYPE1, whose
// bits are ctype.h's), as in Microsoft's runtime; iswdigit and iswxdigit stay
// ASCII, as C requires. Case mapping is ASCII only in every form, as in
// Microsoft's "C" locale.

#include "libc_internal.hpp"

#include <ctype.h>
#include <string.h>
#include <wctype.h>

namespace stxlib::windows_libc {

namespace {

constexpr unsigned short space_control = _SPACE | _CONTROL;
constexpr unsigned short upper_hex = _UPPER | _HEX;
constexpr unsigned short lower_hex = _LOWER | _HEX;
constexpr unsigned short digit_hex = _DIGIT | _HEX;

// Index 0 is EOF; index c + 1 is character c.
constexpr unsigned short narrow_table[257] = {
    0,
    // 0x00 to 0x1F
    _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL,
    _CONTROL, space_control, space_control, space_control, space_control, space_control, _CONTROL, _CONTROL,
    _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL,
    _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL, _CONTROL,
    // 0x20 to 0x3F
    _SPACE | _BLANK, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT,
    _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT,
    digit_hex, digit_hex, digit_hex, digit_hex, digit_hex, digit_hex, digit_hex, digit_hex,
    digit_hex, digit_hex, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT,
    // 0x40 to 0x5F
    _PUNCT, upper_hex, upper_hex, upper_hex, upper_hex, upper_hex, upper_hex, _UPPER,
    _UPPER, _UPPER, _UPPER, _UPPER, _UPPER, _UPPER, _UPPER, _UPPER,
    _UPPER, _UPPER, _UPPER, _UPPER, _UPPER, _UPPER, _UPPER, _UPPER,
    _UPPER, _UPPER, _UPPER, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _PUNCT,
    // 0x60 to 0x7F
    _PUNCT, lower_hex, lower_hex, lower_hex, lower_hex, lower_hex, lower_hex, _LOWER,
    _LOWER, _LOWER, _LOWER, _LOWER, _LOWER, _LOWER, _LOWER, _LOWER,
    _LOWER, _LOWER, _LOWER, _LOWER, _LOWER, _LOWER, _LOWER, _LOWER,
    _LOWER, _LOWER, _LOWER, _PUNCT, _PUNCT, _PUNCT, _PUNCT, _CONTROL,
    // 0x80 to 0xFF: zero
};

// The wide table for 0 to 255, filled once from the system.
constinit wctype_t wide_table[256] = {};
constinit INIT_ONCE wide_table_once = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK fill_wide_table(INIT_ONCE* const once, void* const parameter, void** const context) {
    static_cast<void>(once);
    static_cast<void>(parameter);
    static_cast<void>(context);
    for (unsigned index = 0; index < 128; ++index) wide_table[index] = narrow_table[index + 1];
    wchar_t characters[128];
    WORD types[128] = {};
    for (unsigned index = 0; index < 128; ++index) characters[index] = static_cast<wchar_t>(128 + index);
    if (GetStringTypeW(CT_CTYPE1, characters, 128, types) != FALSE) {
        for (unsigned index = 0; index < 128; ++index) {
            wide_table[128 + index] = static_cast<wctype_t>(types[index] & 0x01FF);
        }
    }
    return TRUE;
}

unsigned short narrow_class(const int character) noexcept {
    if (character < -1 || character > 255) return 0;
    const unsigned short bits = narrow_table[character + 1];
    return bits;
}

unsigned wide_class(const wint_t wide) noexcept {
    if (wide == WEOF) return 0;
    if (wide < 128) return narrow_table[wide + 1];
    if (wide < 256) {
        static_cast<void>(InitOnceExecuteOnce(&wide_table_once, &fill_wide_table, nullptr, nullptr));
        return wide_table[wide];
    }
    WORD type = 0;
    const wchar_t character = static_cast<wchar_t>(wide);
    if (GetStringTypeW(CT_CTYPE1, &character, 1, &type) == FALSE) return 0;
    const unsigned bits = type & 0x01FFu;
    return bits;
}

int lower_of(const int character) noexcept {
    const int result = character >= 'A' && character <= 'Z' ? character + ('a' - 'A') : character;
    return result;
}

int upper_of(const int character) noexcept {
    const int result = character >= 'a' && character <= 'z' ? character - ('a' - 'A') : character;
    return result;
}

int test(const unsigned bits, const unsigned mask) noexcept {
    const int result = static_cast<int>(bits & mask);
    return result;
}

constexpr unsigned graph_mask = _PUNCT | _ALPHA | _DIGIT;

struct NamedClass final {
    const char* name;
    wctype_t mask;
};

// C17 7.30.2.2.1's names. "blank" and "print" have no single bit here:
// they are the two values iswctype treats specially.
constexpr wctype_t blank_selector = 0x0200;
constexpr wctype_t print_selector = 0x0400;

constexpr NamedClass named_classes[] = {
    {"alnum", _ALPHA | _DIGIT}, {"alpha", _ALPHA}, {"blank", blank_selector}, {"cntrl", _CONTROL},
    {"digit", _DIGIT},          {"graph", graph_mask}, {"lower", _LOWER},     {"print", print_selector},
    {"punct", _PUNCT},          {"space", _SPACE},  {"upper", _UPPER},        {"xdigit", _HEX},
};

bool wide_is_blank(const wint_t wide) noexcept {
    const bool result = wide == L'\t' || (wide_class(wide) & _BLANK) != 0;
    return result;
}

bool wide_is_print(const wint_t wide) noexcept {
    const bool result = wide == L' ' || (wide_class(wide) & graph_mask) != 0;
    return result;
}

int wide_matches(const wint_t wide, const wctype_t type) noexcept {
    if (type == blank_selector) return wide_is_blank(wide) ? 1 : 0;
    if (type == print_selector) return wide_is_print(wide) ? 1 : 0;
    if (type == _DIGIT) return wide >= L'0' && wide <= L'9' ? 1 : 0;
    if (type == _HEX) return wide < 128 ? test(narrow_table[wide + 1], _HEX) : 0;
    const int result = test(wide_class(wide), type);
    return result;
}

}  // namespace

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

const unsigned short* __cdecl __pctype_func(void) {
    return libc::narrow_table + 1;
}

const wctype_t* __cdecl __pwctype_func(void) {
    static_cast<void>(InitOnceExecuteOnce(&libc::wide_table_once, &libc::fill_wide_table, nullptr, nullptr));
    return libc::wide_table;
}

int __cdecl isalnum(const int character) {
    return libc::test(libc::narrow_class(character), _ALPHA | _DIGIT);
}

int __cdecl isalpha(const int character) {
    return libc::test(libc::narrow_class(character), _ALPHA);
}

int __cdecl isblank(const int character) {
    const int result = character == '\t' ? _BLANK : libc::test(libc::narrow_class(character), _BLANK);
    return result;
}

int __cdecl iscntrl(const int character) {
    return libc::test(libc::narrow_class(character), _CONTROL);
}

int __cdecl isdigit(const int character) {
    return libc::test(libc::narrow_class(character), _DIGIT);
}

int __cdecl isgraph(const int character) {
    return libc::test(libc::narrow_class(character), libc::graph_mask);
}

int __cdecl islower(const int character) {
    return libc::test(libc::narrow_class(character), _LOWER);
}

int __cdecl isprint(const int character) {
    const int result = character == ' ' ? _BLANK : libc::test(libc::narrow_class(character), libc::graph_mask);
    return result;
}

int __cdecl ispunct(const int character) {
    return libc::test(libc::narrow_class(character), _PUNCT);
}

int __cdecl isspace(const int character) {
    return libc::test(libc::narrow_class(character), _SPACE);
}

int __cdecl isupper(const int character) {
    return libc::test(libc::narrow_class(character), _UPPER);
}

int __cdecl isxdigit(const int character) {
    return libc::test(libc::narrow_class(character), _HEX);
}

int __cdecl tolower(const int character) {
    return libc::lower_of(character);
}

int __cdecl toupper(const int character) {
    return libc::upper_of(character);
}

int __cdecl _isctype(const int character, const int mask) {
    return libc::test(libc::narrow_class(character), static_cast<unsigned>(mask));
}

int __cdecl _isctype_l(const int character, const int mask, const _locale_t locale) {
    static_cast<void>(locale);
    return _isctype(character, mask);
}

int __cdecl _isalnum_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return isalnum(character);
}

int __cdecl _isalpha_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return isalpha(character);
}

int __cdecl _isblank_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return isblank(character);
}

int __cdecl _iscntrl_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return iscntrl(character);
}

int __cdecl _isdigit_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return isdigit(character);
}

int __cdecl _isgraph_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return isgraph(character);
}

int __cdecl _islower_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return islower(character);
}

int __cdecl _isprint_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return isprint(character);
}

int __cdecl _ispunct_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return ispunct(character);
}

int __cdecl _isspace_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return isspace(character);
}

int __cdecl _isupper_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return isupper(character);
}

int __cdecl _isxdigit_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return isxdigit(character);
}

int __cdecl _tolower_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return libc::lower_of(character);
}

int __cdecl _toupper_l(const int character, const _locale_t locale) {
    static_cast<void>(locale);
    return libc::upper_of(character);
}

int __cdecl iswalnum(const wint_t wide) {
    return libc::wide_matches(wide, _ALPHA | _DIGIT);
}

int __cdecl iswalpha(const wint_t wide) {
    return libc::wide_matches(wide, _ALPHA);
}

int __cdecl iswblank(const wint_t wide) {
    return libc::wide_matches(wide, libc::blank_selector);
}

int __cdecl iswcntrl(const wint_t wide) {
    return libc::wide_matches(wide, _CONTROL);
}

int __cdecl iswdigit(const wint_t wide) {
    return libc::wide_matches(wide, _DIGIT);
}

int __cdecl iswgraph(const wint_t wide) {
    return libc::wide_matches(wide, libc::graph_mask);
}

int __cdecl iswlower(const wint_t wide) {
    return libc::wide_matches(wide, _LOWER);
}

int __cdecl iswprint(const wint_t wide) {
    return libc::wide_matches(wide, libc::print_selector);
}

int __cdecl iswpunct(const wint_t wide) {
    return libc::wide_matches(wide, _PUNCT);
}

int __cdecl iswspace(const wint_t wide) {
    return libc::wide_matches(wide, _SPACE);
}

int __cdecl iswupper(const wint_t wide) {
    return libc::wide_matches(wide, _UPPER);
}

int __cdecl iswxdigit(const wint_t wide) {
    return libc::wide_matches(wide, _HEX);
}

int __cdecl iswascii(const wint_t wide) {
    const int result = wide < 0x80 ? 1 : 0;
    return result;
}

int __cdecl iswctype(const wint_t wide, const wctype_t type) {
    return libc::wide_matches(wide, type);
}

wctype_t __cdecl wctype(const char* const name) {
    if (name == nullptr) return 0;
    for (const libc::NamedClass& named : libc::named_classes) {
        if (strcmp(named.name, name) == 0) return named.mask;
    }
    return 0;
}

wint_t __cdecl towlower(const wint_t wide) {
    const wint_t result = wide < 0x80 ? static_cast<wint_t>(libc::lower_of(wide)) : wide;
    return result;
}

wint_t __cdecl towupper(const wint_t wide) {
    const wint_t result = wide < 0x80 ? static_cast<wint_t>(libc::upper_of(wide)) : wide;
    return result;
}

// wctrans: 1 is "tolower", 2 is "toupper", 0 none (C17 7.30.3.2.2).
wctrans_t __cdecl wctrans(const char* const name) {
    if (name == nullptr) return 0;
    if (strcmp(name, "tolower") == 0) return 1;
    if (strcmp(name, "toupper") == 0) return 2;
    return 0;
}

wint_t __cdecl towctrans(const wint_t wide, const wctrans_t transformation) {
    if (transformation == 1) return towlower(wide);
    if (transformation == 2) return towupper(wide);
    return wide;
}

int __cdecl _iswalpha_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswalpha(wide);
}

int __cdecl _iswblank_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswblank(wide);
}

int __cdecl _iswcntrl_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswcntrl(wide);
}

int __cdecl _iswdigit_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswdigit(wide);
}

int __cdecl _iswlower_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswlower(wide);
}

int __cdecl _iswprint_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswprint(wide);
}

int __cdecl _iswpunct_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswpunct(wide);
}

int __cdecl _iswspace_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswspace(wide);
}

int __cdecl _iswupper_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswupper(wide);
}

int __cdecl _iswxdigit_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return iswxdigit(wide);
}

int __cdecl _iswctype_l(const wint_t wide, const wctype_t type, const _locale_t locale) {
    static_cast<void>(locale);
    return iswctype(wide, type);
}

wint_t __cdecl _towlower_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return towlower(wide);
}

wint_t __cdecl _towupper_l(const wint_t wide, const _locale_t locale) {
    static_cast<void>(locale);
    return towupper(wide);
}

}  // extern "C"
