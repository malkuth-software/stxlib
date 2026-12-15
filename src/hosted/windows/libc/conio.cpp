// Console I/O of conio.h (Learn: "_getch, _getwch", "_getche, _getwche",
// "_kbhit", "_putch, _putwch", "_ungetch, _ungetwch", "_cputs, _cputws")
// over the console's own handles (CONIN$ and CONOUT$), whatever the standard
// handles are redirected to.
//
// A key is its UTF-16 unit; a key with no character (an arrow, a function
// key) reads as 0xE0 and then its scan code, as in Microsoft's runtime. The
// narrow functions read and write UTF-8: _getch returns a character's bytes
// one call at a time (a key with no character is the byte 0xE0 and then its
// scan code, not UTF-8), and _putch holds the bytes of a character until it is
// complete. Echo (_getche) writes the character back.

#include "libc_internal.hpp"

#include <conio.h>

namespace stxlib::windows_libc {

namespace {

constinit Lock console_lock;
constinit HANDLE console_input = nullptr;
constinit HANDLE console_output = nullptr;

// Pending input, oldest first: pushed-back units and the rest of a key.
constinit wchar_t pending_units[4] = {};
constinit int pending_unit_count = 0;
constinit unsigned char pending_bytes[4] = {};
constinit int pending_byte_count = 0;
constinit int pushed_byte = EOF;
// Whether read_unit's last 0xE0 is a key's prefix (its scan code queued
// next), not the character U+00E0.
constinit bool key_prefix = false;

// Bytes _putch holds until a character is complete.
constinit unsigned char output_bytes[4] = {};
constinit int output_byte_count = 0;
constinit wchar_t output_high = 0;

HANDLE open_console(const wchar_t* const name) noexcept {
    HANDLE const handle = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                      OPEN_EXISTING, 0, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return nullptr;
    return handle;
}

HANDLE input_handle() noexcept {
    if (console_input == nullptr) console_input = open_console(L"CONIN$");
    return console_input;
}

HANDLE output_handle() noexcept {
    if (console_output == nullptr) console_output = open_console(L"CONOUT$");
    return console_output;
}

void queue_unit(const wchar_t unit) noexcept {
    if (pending_unit_count < 4) {
        pending_units[pending_unit_count] = unit;
        pending_unit_count = pending_unit_count + 1;
    }
}

wint_t take_unit() noexcept {
    const wchar_t unit = pending_units[0];
    for (int index = 1; index < pending_unit_count; ++index) pending_units[index - 1] = pending_units[index];
    pending_unit_count = pending_unit_count - 1;
    return unit;
}

// Reads one key press; WEOF when the console cannot be read.
wint_t read_unit() noexcept {
    key_prefix = false;
    if (pending_unit_count > 0) return take_unit();
    HANDLE const input = input_handle();
    if (input == nullptr) return WEOF;
    for (;;) {
        INPUT_RECORD record{};
        DWORD read = 0;
        if (ReadConsoleInputW(input, &record, 1, &read) == FALSE || read == 0) return WEOF;
        if (record.EventType != KEY_EVENT || record.Event.KeyEvent.bKeyDown == FALSE) continue;
        const wchar_t unit = record.Event.KeyEvent.uChar.UnicodeChar;
        if (unit != 0) return unit;
        const WORD key = record.Event.KeyEvent.wVirtualKeyCode;
        // Modifier keys alone produce nothing.
        if (key == 0x10 || key == 0x11 || key == 0x12 || key == 0x14 || key == 0x90 || key == 0x91) continue;
        queue_unit(static_cast<wchar_t>(record.Event.KeyEvent.wVirtualScanCode));
        key_prefix = true;
        return 0xE0;
    }
}

bool key_waiting() noexcept {
    if (pending_unit_count > 0 || pending_byte_count > 0 || pushed_byte != EOF) return true;
    HANDLE const input = input_handle();
    if (input == nullptr) return false;
    DWORD count = 0;
    if (GetNumberOfConsoleInputEvents(input, &count) == FALSE || count == 0) return false;
    INPUT_RECORD records[32];
    DWORD read = 0;
    const DWORD wanted = count < 32 ? count : 32;
    if (PeekConsoleInputW(input, records, wanted, &read) == FALSE) return false;
    for (DWORD index = 0; index < read; ++index) {
        if (records[index].EventType == KEY_EVENT && records[index].Event.KeyEvent.bKeyDown != FALSE) return true;
    }
    return false;
}

bool write_units(const wchar_t* const units, const DWORD count) noexcept {
    HANDLE const output = output_handle();
    if (output == nullptr) return false;
    DWORD written = 0;
    const bool result = WriteConsoleW(output, units, count, &written, nullptr) != FALSE && written == count;
    return result;
}

wint_t put_unit(const wchar_t unit) noexcept {
    if (unit >= 0xD800 && unit <= 0xDBFF) {
        output_high = unit;
        return unit;
    }
    if (unit >= 0xDC00 && unit <= 0xDFFF && output_high != 0) {
        const wchar_t pair[2] = {output_high, unit};
        output_high = 0;
        if (!write_units(pair, 2)) return WEOF;
        return unit;
    }
    output_high = 0;
    if (!write_units(&unit, 1)) return WEOF;
    return unit;
}

int get_byte() noexcept {
    if (pushed_byte != EOF) {
        const int byte = pushed_byte;
        pushed_byte = EOF;
        return byte;
    }
    if (pending_byte_count == 0) {
        const wint_t unit = read_unit();
        if (unit == WEOF) return EOF;
        if (key_prefix) {
            // The prefix and the scan code go out as bytes of their own.
            const wint_t scan = read_unit();
            if (scan != WEOF) {
                pending_bytes[0] = static_cast<unsigned char>(scan);
                pending_byte_count = 1;
            }
            return 0xE0;
        }
        char32_t point = unit;
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            const wint_t low = read_unit();
            if (low >= 0xDC00 && low <= 0xDFFF) {
                point = 0x10000 + ((static_cast<char32_t>(unit) - 0xD800) << 10) + (low - 0xDC00);
            } else {
                point = replacement_character;
                if (low != WEOF) queue_unit(static_cast<wchar_t>(low));
            }
        } else if (unit >= 0xDC00 && unit <= 0xDFFF) {
            point = replacement_character;
        }
        char bytes[4];
        const int count = encode_utf8(point, bytes);
        for (int index = 0; index < count; ++index) pending_bytes[index] = static_cast<unsigned char>(bytes[index]);
        pending_byte_count = count;
    }
    const int byte = pending_bytes[0];
    for (int index = 1; index < pending_byte_count; ++index) pending_bytes[index - 1] = pending_bytes[index];
    pending_byte_count = pending_byte_count - 1;
    return byte;
}

int put_byte(const int character) noexcept {
    output_bytes[output_byte_count] = static_cast<unsigned char>(character);
    output_byte_count = output_byte_count + 1;
    const Decoded decoded = decode_utf8(output_bytes, static_cast<size_t>(output_byte_count));
    if (decoded.length == 0 && output_byte_count < 4) return character & 0xFF;
    const char32_t point = decoded.length > 0 ? decoded.point : replacement_character;
    output_byte_count = 0;
    wchar_t units[2];
    const int count = encode_utf16(point, units);
    if (!write_units(units, static_cast<DWORD>(count))) return EOF;
    return character & 0xFF;
}

int write_text(const wchar_t* const text) noexcept {
    size_t length = 0;
    while (text[length] != L'\0') length = length + 1;
    size_t done = 0;
    while (done < length) {
        const size_t chunk = length - done < 0x4000 ? length - done : 0x4000;
        if (!write_units(text + done, static_cast<DWORD>(chunk))) return -1;
        done = done + chunk;
    }
    return 0;
}

}  // namespace

}  // namespace stxlib::windows_libc

namespace libc = stxlib::windows_libc;

extern "C" {

wint_t __cdecl _getwch(void) {
    libc::Hold hold(libc::console_lock);
    return libc::read_unit();
}

wint_t __cdecl _getwche(void) {
    libc::Hold hold(libc::console_lock);
    const wint_t unit = libc::read_unit();
    if (unit != WEOF && unit != 0xE0) static_cast<void>(libc::put_unit(static_cast<wchar_t>(unit)));
    return unit;
}

int __cdecl _getch(void) {
    libc::Hold hold(libc::console_lock);
    return libc::get_byte();
}

int __cdecl _getche(void) {
    libc::Hold hold(libc::console_lock);
    const int byte = libc::get_byte();
    if (byte != EOF && byte != 0xE0) static_cast<void>(libc::put_byte(byte));
    return byte;
}

int __cdecl _kbhit(void) {
    libc::Hold hold(libc::console_lock);
    return libc::key_waiting() ? 1 : 0;
}

wint_t __cdecl _putwch(const wchar_t character) {
    libc::Hold hold(libc::console_lock);
    return libc::put_unit(character);
}

int __cdecl _putch(const int character) {
    libc::Hold hold(libc::console_lock);
    return libc::put_byte(character);
}

int __cdecl _ungetch(const int character) {
    libc::Hold hold(libc::console_lock);
    if (character == EOF || libc::pushed_byte != EOF) return EOF;
    libc::pushed_byte = character & 0xFF;
    return libc::pushed_byte;
}

wint_t __cdecl _ungetwch(const wint_t character) {
    libc::Hold hold(libc::console_lock);
    if (character == WEOF || libc::pending_unit_count >= 4) return WEOF;
    for (int index = libc::pending_unit_count; index > 0; --index) {
        libc::pending_units[index] = libc::pending_units[index - 1];
    }
    libc::pending_units[0] = static_cast<wchar_t>(character);
    libc::pending_unit_count = libc::pending_unit_count + 1;
    return character;
}

int __cdecl _cputws(const wchar_t* const text) {
    if (text == nullptr) libc::invalid_parameter();
    libc::Hold hold(libc::console_lock);
    return libc::write_text(text);
}

int __cdecl _cputs(const char* const text) {
    if (text == nullptr) libc::invalid_parameter();
    const libc::WideText wide(text);
    if (wide.get() == nullptr) return -1;
    libc::Hold hold(libc::console_lock);
    return libc::write_text(wide.get());
}

}  // extern "C"
