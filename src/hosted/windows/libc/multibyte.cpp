// Multibyte and wide conversion (C17 7.22.7, 7.22.8, 7.28, 7.29.6, K.3.6.5,
// K.3.9.3; Learn for the Microsoft names). The multibyte encoding is UTF-8
// (MB_CUR_MAX 4) and wchar_t is UTF-16.
//
// A character outside the BMP is two wchar_t. mbrtowc gives the high
// surrogate once the first three bytes of the four are in (they decide it)
// and the low surrogate with the fourth, however the bytes are split across
// calls, so callers that advance by the returned count (libc++'s mbsnrtowcs
// and codecvt, src/support/win32/support.cpp) see two characters of positive
// length and never (size_t)-3. mbrtoc16 keeps C's form: the high surrogate
// with all four bytes, then the low one as (size_t)-3. wcrtomb takes a high
// surrogate into the state (writing nothing, returning 0) and writes the
// four bytes with the low one; a surrogate out of order is EILSEQ.
//
// A conversion reads the bytes its character needs and no more: the lead
// byte says how many, and a byte that cannot continue the sequence ends the
// read, so mbtowc(&w, "a", MB_CUR_MAX) reads one byte.
//
// mbstate_t holds the bytes of an incomplete character and a pending
// surrogate; zero is the initial state.

#include "libc_internal.hpp"

#include <string.h>
#include <uchar.h>

namespace stxlib::windows_libc {

namespace {

constexpr size_t invalid = static_cast<size_t>(-1);
constexpr size_t incomplete = static_cast<size_t>(-2);
constexpr size_t pending = static_cast<size_t>(-3);
constexpr size_t truncate_count = static_cast<size_t>(-1);

// The bytes of an incomplete character, or a pending low surrogate. With
// surrogate_needs_byte the surrogate lacks its low six bits, which the
// fourth byte supplies.
struct State final {
    unsigned char count;
    unsigned char bytes[3];
    char16_t surrogate;
    unsigned char surrogate_needs_byte;
    // Padding to mbstate_t's size; always zero.
    unsigned char padding;
};
static_assert(sizeof(State) == sizeof(mbstate_t));

// The caller's state as a State whose count fits its bytes: a state no
// conversion wrote (never zeroed, or overwritten) is a bad argument and ends
// at the library's invalid-parameter fail-fast, so to_unit's copy of the
// held bytes is never longer than they are.
State load(const mbstate_t* const state) noexcept {
    State loaded{};
    memcpy(&loaded, state, sizeof(loaded));
    if (loaded.count > sizeof(loaded.bytes)) invalid_parameter();
    return loaded;
}

void store(mbstate_t* const state, const State& value) noexcept {
    memcpy(state, &value, sizeof(value));
}

enum class Surrogates { split_bytes, pending_code };

// The length of the UTF-8 sequence lead starts (1 for a byte that starts
// none: the decoder rejects it).
size_t sequence_length(const unsigned char lead) noexcept {
    if (lead >= 0xC2 && lead <= 0xDF) return 2;
    if (lead >= 0xE0 && lead <= 0xEF) return 3;
    if (lead >= 0xF0 && lead <= 0xF4) return 4;
    return 1;
}

// One character from text into units. Returns bytes consumed, 0 for the null
// character, or invalid, incomplete or pending.
size_t to_unit(char16_t* const unit, const char* text, size_t count, mbstate_t* const state,
               const Surrogates style) noexcept {
    State current = load(state);
    char16_t ignored = 0;
    char16_t* const out = unit != nullptr ? unit : &ignored;
    if (text == nullptr) {
        text = "";
        count = 1;
    }
    if (current.surrogate != 0) {
        const char16_t low = current.surrogate;
        if (current.surrogate_needs_byte != 0) {
            if (count == 0) return incomplete;
            if ((static_cast<unsigned char>(text[0]) & 0xC0) != 0x80) {
                store(state, State{});
                set_errno(EILSEQ);
                return invalid;
            }
            *out = static_cast<char16_t>(low | (static_cast<unsigned char>(text[0]) & 0x3F));
            store(state, State{});
            return 1;
        }
        *out = low;
        store(state, State{});
        return pending;
    }
    if (count == 0) return incomplete;
    unsigned char bytes[4];
    const size_t held = current.count;
    memcpy(bytes, current.bytes, held);
    const unsigned char lead = held > 0 ? bytes[0] : static_cast<unsigned char>(text[0]);
    const size_t length = sequence_length(lead);
    // In split_bytes a four-byte sequence is read to its third byte first:
    // the high surrogate goes out then, the fourth byte comes with the low.
    const bool split = style == Surrogates::split_bytes && length == 4 && held < 3;
    const size_t wanted = split ? 3 : length;
    size_t have = held;
    size_t taken = 0;
    while (have < wanted && taken < count) {
        const unsigned char byte = static_cast<unsigned char>(text[taken]);
        bytes[have] = byte;
        have = have + 1;
        taken = taken + 1;
        if (have > 1 && (byte & 0xC0) != 0x80) break;
    }
    const Decoded decoded = decode_utf8(bytes, have);
    if (decoded.length < 0) {
        store(state, State{});
        set_errno(EILSEQ);
        return invalid;
    }
    if (decoded.length == 0 && split && have == 3) {
        // A valid prefix of three bytes: the high surrogate, and the low one
        // without the six bits the fourth byte gives.
        const char32_t upper = ((static_cast<char32_t>(bytes[0]) & 0x07) << 18) |
                               ((static_cast<char32_t>(bytes[1]) & 0x3F) << 12) |
                               ((static_cast<char32_t>(bytes[2]) & 0x3F) << 6);
        const char32_t offset = upper - 0x10000;
        *out = static_cast<char16_t>(0xD800 + (offset >> 10));
        State next{};
        next.surrogate = static_cast<char16_t>(0xDC00 + (offset & 0x3C0));
        next.surrogate_needs_byte = 1;
        store(state, next);
        return taken;
    }
    if (decoded.length == 0) {
        State partial{};
        partial.count = static_cast<unsigned char>(held + taken);
        memcpy(partial.bytes, bytes, held + taken);
        store(state, partial);
        return incomplete;
    }
    taken = static_cast<size_t>(decoded.length) - held;
    if (decoded.point == 0) {
        *out = 0;
        store(state, State{});
        return 0;
    }
    if (decoded.point < 0x10000) {
        *out = static_cast<char16_t>(decoded.point);
        store(state, State{});
        return taken;
    }
    // All four bytes in one call (pending_code, or a state of three bytes
    // that mbrtoc16 left): the low surrogate follows as (size_t)-3.
    const char32_t offset = decoded.point - 0x10000;
    *out = static_cast<char16_t>(0xD800 + (offset >> 10));
    State next{};
    next.surrogate = static_cast<char16_t>(0xDC00 + (offset & 0x3FF));
    store(state, next);
    return taken;
}

// One UTF-16 unit to UTF-8 bytes (at most 4). Returns the count or invalid.
size_t from_unit(char* const text, const char16_t unit, mbstate_t* const state) noexcept {
    State current = load(state);
    char bytes[4];
    if (unit >= 0xD800 && unit <= 0xDBFF) {
        if (current.surrogate != 0) {
            store(state, State{});
            set_errno(EILSEQ);
            return invalid;
        }
        State next{};
        next.surrogate = unit;
        store(state, next);
        return 0;
    }
    int count = 0;
    if (unit >= 0xDC00 && unit <= 0xDFFF) {
        if (current.surrogate == 0) {
            set_errno(EILSEQ);
            return invalid;
        }
        const char32_t point = 0x10000 + ((static_cast<char32_t>(current.surrogate) - 0xD800) << 10) + (unit - 0xDC00);
        count = encode_utf8(point, bytes);
    } else {
        if (current.surrogate != 0) {
            store(state, State{});
            set_errno(EILSEQ);
            return invalid;
        }
        count = encode_utf8(unit, bytes);
    }
    store(state, State{});
    if (text != nullptr) memcpy(text, bytes, static_cast<size_t>(count));
    return static_cast<size_t>(count);
}

// Converts a null-terminated multibyte string, at most limit units stored
// when destination is not null. Returns units stored (not the terminator).
size_t string_to_wide(wchar_t* const destination, const char** const source, const size_t limit,
                      mbstate_t* const state) noexcept {
    const char* cursor = *source;
    size_t stored = 0;
    for (;;) {
        if (destination != nullptr && stored >= limit) break;
        // At most four bytes, and never past the terminator.
        size_t available = 0;
        while (available < 4 && cursor[available] != '\0') available = available + 1;
        if (available < 4) available = available + 1;
        char16_t unit = 0;
        const size_t used = to_unit(&unit, cursor, available, state, Surrogates::split_bytes);
        if (used == invalid) {
            if (destination != nullptr) *source = cursor;
            return invalid;
        }
        if (used == 0) {
            if (destination != nullptr) {
                destination[stored] = L'\0';
                *source = nullptr;
            }
            return stored;
        }
        if (destination != nullptr) destination[stored] = static_cast<wchar_t>(unit);
        stored = stored + 1;
        if (used != pending && used != incomplete) cursor = cursor + used;
    }
    *source = cursor;
    return stored;
}

// Converts a null-terminated wide string, at most limit bytes stored when
// destination is not null; a character that would not fit whole stops it.
size_t string_to_narrow(char* const destination, const wchar_t** const source, const size_t limit,
                        mbstate_t* const state) noexcept {
    const wchar_t* cursor = *source;
    size_t stored = 0;
    for (;;) {
        char bytes[4];
        const State before = load(state);
        const size_t count = from_unit(bytes, static_cast<char16_t>(*cursor), state);
        if (count == invalid) {
            if (destination != nullptr) *source = cursor;
            return invalid;
        }
        if (*cursor == L'\0') {
            if (destination != nullptr) {
                if (stored >= limit) {
                    store(state, before);
                    break;
                }
                destination[stored] = '\0';
                *source = nullptr;
            }
            return stored;
        }
        if (destination != nullptr) {
            if (stored + count > limit) {
                store(state, before);
                break;
            }
            memcpy(destination + stored, bytes, count);
        }
        stored = stored + count;
        cursor = cursor + 1;
    }
    *source = cursor;
    return stored;
}

// The _s conversions (Learn, "mbstowcs_s", "wcstombs_s", "mbsrtowcs_s",
// "wcsrtombs_s"): converted counts the terminator; a null destination with
// size 0 asks for the size; a result that does not fit truncates only under
// _TRUNCATE, otherwise it is an invalid parameter.
errno_t to_wide_s(size_t* const converted, wchar_t* const destination, const size_t size, const char** const source,
                  const size_t count, mbstate_t* const state) noexcept {
    if (converted != nullptr) *converted = 0;
    if (source == nullptr || *source == nullptr) invalid_parameter();
    if (destination == nullptr) {
        if (size != 0) invalid_parameter();
        const char* probe = *source;
        mbstate_t copy = *state;
        const size_t length = string_to_wide(nullptr, &probe, 0, &copy);
        if (length == invalid) return EILSEQ;
        if (converted != nullptr) *converted = length + 1;
        return 0;
    }
    if (size == 0) invalid_parameter();
    const size_t wanted = count == truncate_count || count >= size ? size - 1 : count;
    const size_t stored = string_to_wide(destination, source, wanted, state);
    if (stored == invalid) {
        destination[0] = L'\0';
        return EILSEQ;
    }
    destination[stored] = L'\0';
    if (converted != nullptr) *converted = stored + 1;
    if (*source != nullptr && **source != '\0' && wanted < count) {
        if (count == truncate_count) return STRUNCATE;
        destination[0] = L'\0';
        invalid_parameter();
    }
    return 0;
}

errno_t to_narrow_s(size_t* const converted, char* const destination, const size_t size,
                    const wchar_t** const source, const size_t count, mbstate_t* const state) noexcept {
    if (converted != nullptr) *converted = 0;
    if (source == nullptr || *source == nullptr) invalid_parameter();
    if (destination == nullptr) {
        if (size != 0) invalid_parameter();
        const wchar_t* probe = *source;
        mbstate_t copy = *state;
        const size_t length = string_to_narrow(nullptr, &probe, 0, &copy);
        if (length == invalid) return EILSEQ;
        if (converted != nullptr) *converted = length + 1;
        return 0;
    }
    if (size == 0) invalid_parameter();
    const size_t wanted = count == truncate_count || count >= size ? size - 1 : count;
    const size_t stored = string_to_narrow(destination, source, wanted, state);
    if (stored == invalid) {
        destination[0] = '\0';
        return EILSEQ;
    }
    destination[stored] = '\0';
    if (converted != nullptr) *converted = stored + 1;
    if (*source != nullptr && **source != L'\0' && wanted < count) {
        if (count == truncate_count) return STRUNCATE;
        destination[0] = '\0';
        invalid_parameter();
    }
    return 0;
}

mbstate_t* own_state(mbstate_t* const state, mbstate_t& fallback) noexcept {
    mbstate_t* const chosen = state != nullptr ? state : &fallback;
    return chosen;
}

constinit thread_local mbstate_t mbrtowc_state = {};
constinit thread_local mbstate_t mbrlen_state = {};
constinit thread_local mbstate_t wcrtomb_state = {};
constinit thread_local mbstate_t mbsrtowcs_state = {};
constinit thread_local mbstate_t wcsrtombs_state = {};
constinit thread_local mbstate_t mbrtoc16_state = {};
constinit thread_local mbstate_t mbrtoc32_state = {};
constinit thread_local mbstate_t c16rtomb_state = {};
constinit thread_local mbstate_t c32rtomb_state = {};
constinit thread_local mbstate_t mbtowc_state = {};

}  // namespace

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

int __cdecl ___mb_cur_max_func(void) {
    return 4;
}

int __cdecl ___mb_cur_max_l_func(const _locale_t locale) {
    static_cast<void>(locale);
    return 4;
}

size_t __cdecl mbrtowc(wchar_t* const wide, const char* const text, const size_t count, mbstate_t* const state) {
    mbstate_t* const used = libc::own_state(state, libc::mbrtowc_state);
    char16_t unit = 0;
    const size_t result = libc::to_unit(&unit, text, count, used, libc::Surrogates::split_bytes);
    if (wide != nullptr && text != nullptr && result != libc::invalid && result != libc::incomplete) {
        *wide = static_cast<wchar_t>(unit);
    }
    return result;
}

size_t __cdecl mbrlen(const char* const text, const size_t count, mbstate_t* const state) {
    mbstate_t* const used = libc::own_state(state, libc::mbrlen_state);
    const size_t result = mbrtowc(nullptr, text, count, used);
    return result;
}

size_t __cdecl wcrtomb(char* const text, const wchar_t wide, mbstate_t* const state) {
    mbstate_t* const used = libc::own_state(state, libc::wcrtomb_state);
    if (text == nullptr) {
        const size_t reset = libc::from_unit(nullptr, 0, used);
        return reset;
    }
    const size_t result = libc::from_unit(text, static_cast<char16_t>(wide), used);
    return result;
}

errno_t __cdecl wcrtomb_s(size_t* const written, char* const text, const size_t size, const wchar_t wide,
                          mbstate_t* const state) {
    // A destination too small for the character returns ERANGE without
    // ending the process: libc++'s wcsnrtombs offers the remaining room and
    // stops on the error.
    mbstate_t* const used = libc::own_state(state, libc::wcrtomb_state);
    char bytes[4];
    const mbstate_t before = *used;
    const size_t count = libc::from_unit(bytes, static_cast<char16_t>(wide), used);
    if (count == libc::invalid) {
        if (written != nullptr) *written = libc::invalid;
        return EILSEQ;
    }
    if (text != nullptr) {
        if (count > size) {
            *used = before;
            if (written != nullptr) *written = libc::invalid;
            return ERANGE;
        }
        memcpy(text, bytes, count);
    }
    if (written != nullptr) *written = count;
    return 0;
}

size_t __cdecl mbsrtowcs(wchar_t* const wide, const char** const text, const size_t count, mbstate_t* const state) {
    if (text == nullptr || *text == nullptr) libc::invalid_parameter();
    mbstate_t* const used = libc::own_state(state, libc::mbsrtowcs_state);
    const size_t result = libc::string_to_wide(wide, text, count, used);
    return result;
}

size_t __cdecl wcsrtombs(char* const text, const wchar_t** const wide, const size_t count, mbstate_t* const state) {
    if (wide == nullptr || *wide == nullptr) libc::invalid_parameter();
    mbstate_t* const used = libc::own_state(state, libc::wcsrtombs_state);
    const size_t result = libc::string_to_narrow(text, wide, count, used);
    return result;
}

errno_t __cdecl mbsrtowcs_s(size_t* const converted, wchar_t* const destination, const size_t size,
                            const char** const source, const size_t count, mbstate_t* const state) {
    mbstate_t* const used = libc::own_state(state, libc::mbsrtowcs_state);
    const errno_t status = libc::to_wide_s(converted, destination, size, source, count, used);
    return status;
}

errno_t __cdecl wcsrtombs_s(size_t* const converted, char* const destination, const size_t size,
                            const wchar_t** const source, const size_t count, mbstate_t* const state) {
    mbstate_t* const used = libc::own_state(state, libc::wcsrtombs_state);
    const errno_t status = libc::to_narrow_s(converted, destination, size, source, count, used);
    return status;
}

size_t __cdecl mbstowcs(wchar_t* const wide, const char* const text, const size_t count) {
    if (text == nullptr) libc::invalid_parameter();
    const char* cursor = text;
    mbstate_t state{};
    const size_t result = libc::string_to_wide(wide, &cursor, count, &state);
    return result;
}

size_t __cdecl wcstombs(char* const text, const wchar_t* const wide, const size_t count) {
    if (wide == nullptr) libc::invalid_parameter();
    const wchar_t* cursor = wide;
    mbstate_t state{};
    const size_t result = libc::string_to_narrow(text, &cursor, count, &state);
    return result;
}

errno_t __cdecl mbstowcs_s(size_t* const converted, wchar_t* const destination, const size_t size,
                           const char* const source, const size_t count) {
    const char* cursor = source;
    mbstate_t state{};
    const errno_t status = libc::to_wide_s(converted, destination, size, &cursor, count, &state);
    return status;
}

errno_t __cdecl wcstombs_s(size_t* const converted, char* const destination, const size_t size,
                           const wchar_t* const source, const size_t count) {
    const wchar_t* cursor = source;
    mbstate_t state{};
    const errno_t status = libc::to_narrow_s(converted, destination, size, &cursor, count, &state);
    return status;
}

int __cdecl mbtowc(wchar_t* const wide, const char* const text, const size_t count) {
    if (text == nullptr) {
        libc::mbtowc_state = mbstate_t{};
        return 0;
    }
    const size_t result = mbrtowc(wide, text, count, &libc::mbtowc_state);
    if (result == libc::invalid || result == libc::incomplete) {
        libc::mbtowc_state = mbstate_t{};
        libc::set_errno(EILSEQ);
        return -1;
    }
    if (result == libc::pending) return 0;
    return static_cast<int>(result);
}

int __cdecl _mbtowc_l(wchar_t* const wide, const char* const text, const size_t count, const _locale_t locale) {
    static_cast<void>(locale);
    const int result = mbtowc(wide, text, count);
    return result;
}

int __cdecl mblen(const char* const text, const size_t count) {
    const int result = mbtowc(nullptr, text, count);
    return result;
}

int __cdecl wctomb(char* const text, const wchar_t wide) {
    if (text == nullptr) return 0;
    mbstate_t state{};
    const size_t count = libc::from_unit(text, static_cast<char16_t>(wide), &state);
    if (count == libc::invalid || (wide >= 0xD800 && wide <= 0xDFFF)) {
        libc::set_errno(EILSEQ);
        return -1;
    }
    return static_cast<int>(count);
}

errno_t __cdecl wctomb_s(int* const written, char* const destination, const rsize_t size, const wchar_t character) {
    if (destination == nullptr && size != 0) libc::invalid_parameter();
    if (destination == nullptr) {
        if (written != nullptr) *written = 0;
        return 0;
    }
    char bytes[4];
    mbstate_t state{};
    const size_t count = libc::from_unit(bytes, static_cast<char16_t>(character), &state);
    if (count == libc::invalid || (character >= 0xD800 && character <= 0xDFFF)) {
        if (written != nullptr) *written = -1;
        return EILSEQ;
    }
    if (count > size) libc::invalid_parameter();
    memcpy(destination, bytes, count);
    if (written != nullptr) *written = static_cast<int>(count);
    return 0;
}

wint_t __cdecl btowc(const int character) {
    const wint_t result = character >= 0 && character < 0x80 ? static_cast<wint_t>(character) : WEOF;
    return result;
}

int __cdecl wctob(const wint_t wide) {
    const int result = wide < 0x80 ? static_cast<int>(wide) : EOF;
    return result;
}

size_t __cdecl mbrtoc16(char16_t* const unit, const char* const text, const size_t count, mbstate_t* const state) {
    mbstate_t* const used = libc::own_state(state, libc::mbrtoc16_state);
    const size_t result = libc::to_unit(text != nullptr ? unit : nullptr, text, count, used,
                                        libc::Surrogates::pending_code);
    return result;
}

size_t __cdecl mbrtoc32(char32_t* const point, const char* text, size_t count, mbstate_t* const state) {
    mbstate_t* const used = libc::own_state(state, libc::mbrtoc32_state);
    char16_t first = 0;
    const size_t result = libc::to_unit(&first, text, count, used, libc::Surrogates::pending_code);
    if (result == libc::invalid || result == libc::incomplete) return result;
    char32_t value = first;
    if (first >= 0xD800 && first <= 0xDBFF) {
        char16_t second = 0;
        static_cast<void>(libc::to_unit(&second, text, count, used, libc::Surrogates::pending_code));
        value = 0x10000 + ((static_cast<char32_t>(first) - 0xD800) << 10) + (second - 0xDC00);
    }
    if (point != nullptr && text != nullptr) *point = value;
    return result;
}

size_t __cdecl c16rtomb(char* const text, const char16_t unit, mbstate_t* const state) {
    mbstate_t* const used = libc::own_state(state, libc::c16rtomb_state);
    if (text == nullptr) {
        const size_t reset = libc::from_unit(nullptr, 0, used);
        return reset;
    }
    const size_t result = libc::from_unit(text, unit, used);
    return result;
}

size_t __cdecl c32rtomb(char* const text, const char32_t point, mbstate_t* const state) {
    mbstate_t* const used = libc::own_state(state, libc::c32rtomb_state);
    *used = mbstate_t{};
    if (text == nullptr) return 1;
    if (point > 0x10FFFF || (point >= 0xD800 && point <= 0xDFFF)) {
        libc::set_errno(EILSEQ);
        return libc::invalid;
    }
    const int count = libc::encode_utf8(point, text);
    return static_cast<size_t>(count);
}

}  // extern "C"
