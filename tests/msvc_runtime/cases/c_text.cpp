// UTF-8 text through the C library: every plane's characters (ASCII, two-,
// three- and four-byte UTF-8, the last as a UTF-16 surrogate pair) through
// the multibyte conversions and through stdout, redirected (the runner reads
// a pipe) and, when the process has a console, to the console itself. The
// class: text broken at an encoding boundary, a surrogate pair split, or a
// byte count confused with a character count.

#include "case_support.hpp"

#include <fcntl.h>
#include <io.h>
#include <locale.h>
#include <string.h>
#include <wchar.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace {

// a, e-acute (U+00E9), Greek capital omega (U+03A9), the euro sign (U+20AC),
// a CJK ideograph (U+4E2D), the replacement character (U+FFFD), and U+1F600
// and U+10FFFF beyond the basic plane.
const char sample[] = "a \xC3\xA9 \xCE\xA9 \xE2\x82\xAC \xE4\xB8\xAD \xEF\xBF\xBD \xF0\x9F\x98\x80 \xF4\x8F\xBF\xBF";
const wchar_t sample_wide[] = L"a é Ω € 中 � \U0001F600 \U0010FFFF";

void conversions() {
    wchar_t wide[64];
    const size_t units = mbstowcs(wide, sample, 64);
    SAYF("mbstowcs: %d units, %s", static_cast<int>(units),
         units != static_cast<size_t>(-1) && wcscmp(wide, sample_wide) == 0 ? "same as the literal" : "different");
    char narrow[64];
    const size_t bytes = wcstombs(narrow, sample_wide, 64);
    SAYF("wcstombs: %d bytes, %s", static_cast<int>(bytes),
         bytes != static_cast<size_t>(-1) && strcmp(narrow, sample) == 0 ? "same as the literal" : "different");
    // A character at a time, with a state, as libc++ converts.
    mbstate_t state{};
    const char* cursor = sample;
    size_t left = strlen(sample);
    int characters = 0;
    while (left > 0) {
        wchar_t unit = 0;
        const size_t taken = mbrtowc(&unit, cursor, left, &state);
        if (taken == static_cast<size_t>(-1) || taken == static_cast<size_t>(-2)) {
            SAYF("mbrtowc stopped at byte %d", static_cast<int>(cursor - sample));
            break;
        }
        if (taken != static_cast<size_t>(-3)) {
            cursor = cursor + taken;
            left = left - taken;
        }
        characters = characters + 1;
    }
    SAYF("mbrtowc: walked %s", left == 0 ? "every byte" : "part");
    static_cast<void>(characters);
}

void console() {
    HANDLE const output = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                      OPEN_EXISTING, 0, nullptr);
    if (output == INVALID_HANDLE_VALUE) {
        say("console: none");
        return;
    }
    CONSOLE_SCREEN_BUFFER_INFO before{};
    GetConsoleScreenBufferInfo(output, &before);
    const UINT code_page = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);
    // Through a descriptor on the console, as stdout is when nothing redirects it. Only the basic
    // plane's single-width characters are read back: the console's cells for wide and supplementary
    // characters differ between console hosts.
    const int descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(output), _O_WRONLY);
    FILE* const stream = descriptor < 0 ? nullptr : _fdopen(descriptor, "w");
    if (stream == nullptr) {
        say("console: no stream");
        SetConsoleOutputCP(code_page);
        return;
    }
    const char written[] = "\xC3\xA9\xCE\xA9\xE2\x82\xAC";
    fputs("\r", stream);
    fputs(written, stream);
    fflush(stream);
    wchar_t cells[4] = {};
    DWORD read = 0;
    COORD start = before.dwCursorPosition;
    start.X = 0;
    ReadConsoleOutputCharacterW(output, cells, 3, start, &read);
    fputs("\r   \r", stream);
    fflush(stream);
    SetConsoleOutputCP(code_page);
    SAYF("console: %s", read == 3 && cells[0] == 0x00E9 && cells[1] == 0x03A9 && cells[2] == 0x20AC ? "read back" : "different");
    fclose(stream);
}

} // namespace

int main() {
    // Microsoft's library reads UTF-8 only in a UTF-8 locale; STXlib's always does.
    setlocale(LC_ALL, ".UTF-8");
    conversions();
    // stdout is the runner's pipe: the bytes arrive unchanged, through each output call.
    printf("printf: %s\n", sample);
    fputs("fputs: ", stdout);
    fputs(sample, stdout);
    fputc('\n', stdout);
    fwrite("fwrite: ", 1, 8, stdout);
    fwrite(sample, 1, strlen(sample), stdout);
    fputc('\n', stdout);
    fflush(stdout);
    console();
    return 0;
}
