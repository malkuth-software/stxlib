// UTF-8 and UTF-16, the two encodings the library speaks: narrow strings are
// UTF-8 everywhere (paths, the environment, the console, the multibyte
// functions), and Windows takes UTF-16. Decoding follows the Unicode
// Standard's well-formed UTF-8 table (chapter 3, table 3-7): no overlong
// forms, no surrogates, nothing above U+10FFFF.

#include "libc_internal.hpp"

#include <string.h>

namespace stxlib::windows_libc {

Decoded decode_utf8(const unsigned char* const text, const size_t available) noexcept {
    Decoded result{0, -1};
    if (available == 0) {
        result.length = 0;
        return result;
    }
    const unsigned char lead = text[0];
    int length = 0;
    char32_t point = 0;
    unsigned char low = 0x80;
    unsigned char high = 0xBF;
    if (lead < 0x80) {
        result.point = lead;
        result.length = 1;
        return result;
    }
    if (lead >= 0xC2 && lead <= 0xDF) {
        length = 2;
        point = lead & 0x1Fu;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        length = 3;
        point = lead & 0x0Fu;
        if (lead == 0xE0) low = 0xA0;
        if (lead == 0xED) high = 0x9F;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        length = 4;
        point = lead & 0x07u;
        if (lead == 0xF0) low = 0x90;
        if (lead == 0xF4) high = 0x8F;
    } else {
        return result;
    }
    for (int index = 1; index < length; ++index) {
        if (static_cast<size_t>(index) >= available) {
            result.length = 0;
            return result;
        }
        const unsigned char next = text[index];
        const unsigned char first_low = index == 1 ? low : static_cast<unsigned char>(0x80);
        const unsigned char first_high = index == 1 ? high : static_cast<unsigned char>(0xBF);
        if (next < first_low || next > first_high) return result;
        point = (point << 6) | (next & 0x3Fu);
    }
    result.point = point;
    result.length = length;
    return result;
}

int encode_utf8(const char32_t point, char* const out) noexcept {
    int length = 0;
    if (point < 0x80) {
        out[0] = static_cast<char>(point);
        length = 1;
    } else if (point < 0x800) {
        out[0] = static_cast<char>(0xC0 | (point >> 6));
        out[1] = static_cast<char>(0x80 | (point & 0x3F));
        length = 2;
    } else if (point < 0x10000) {
        out[0] = static_cast<char>(0xE0 | (point >> 12));
        out[1] = static_cast<char>(0x80 | ((point >> 6) & 0x3F));
        out[2] = static_cast<char>(0x80 | (point & 0x3F));
        length = 3;
    } else {
        out[0] = static_cast<char>(0xF0 | (point >> 18));
        out[1] = static_cast<char>(0x80 | ((point >> 12) & 0x3F));
        out[2] = static_cast<char>(0x80 | ((point >> 6) & 0x3F));
        out[3] = static_cast<char>(0x80 | (point & 0x3F));
        length = 4;
    }
    return length;
}

int encode_utf16(const char32_t point, wchar_t* const out) noexcept {
    int units = 1;
    if (point < 0x10000) {
        out[0] = static_cast<wchar_t>(point);
    } else {
        const char32_t offset = point - 0x10000;
        out[0] = static_cast<wchar_t>(0xD800 + (offset >> 10));
        out[1] = static_cast<wchar_t>(0xDC00 + (offset & 0x3FF));
        units = 2;
    }
    return units;
}

wchar_t* widen(const char* const text) noexcept {
    if (text == nullptr) {
        set_errno(EINVAL);
        return nullptr;
    }
    const size_t length = strlen(text);
    if (length >= 0x7FFFFFFF) {
        set_errno(ENOMEM);
        return nullptr;
    }
    const int bytes = static_cast<int>(length) + 1;
    const int units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, bytes, nullptr, 0);
    if (units <= 0) {
        set_errno(EILSEQ);
        return nullptr;
    }
    wchar_t* const result = static_cast<wchar_t*>(own_allocate(static_cast<size_t>(units) * sizeof(wchar_t)));
    if (result == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    static_cast<void>(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, bytes, result, units));
    return result;
}

char* narrow(const wchar_t* const text) noexcept {
    if (text == nullptr) {
        set_errno(EINVAL);
        return nullptr;
    }
    const size_t length = wcslen(text);
    if (length >= 0x7FFFFFFF) {
        set_errno(ENOMEM);
        return nullptr;
    }
    const int units = static_cast<int>(length) + 1;
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, units, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) {
        set_errno(EILSEQ);
        return nullptr;
    }
    char* const result = static_cast<char*>(own_allocate(static_cast<size_t>(bytes)));
    if (result == nullptr) {
        set_errno(ENOMEM);
        return nullptr;
    }
    static_cast<void>(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, units, result, bytes, nullptr, nullptr));
    return result;
}

WideText::WideText(const char* const text) noexcept : text_(widen(text)) {}

WideText::~WideText() {
    own_release(text_);
}

}  // namespace stxlib::windows_libc
