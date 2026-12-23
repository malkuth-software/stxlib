// Rules of C17 the library must keep at every input boundary:
//  - mbrtowc fed a UTF-8 text cut at every byte position (two calls), and
//    fed one byte per call, yields the same UTF-16 units as mbstowcs and
//    never returns (size_t)-3 or fails;
//  - strtol and strtoull take the prefixes C17 7.22.1.4 names (0x and 0X
//    in base 16 and 0, 0 for octal in base 0) after spaces and a sign, and
//    stop before anything else (0b is not a prefix: the parse ends at b;
//    a bare 0x is the 0 before the x);
//  - scanf's result counts assignments, not %*, %% or %n;
//  - quick_exit runs the at_quick_exit handlers and flushes no stream (a
//    child writes to a buffered file, then calls quick_exit).
// The class: a conversion that loses state between calls or reads past
// what the standard lets it take, and an ending that does more than the
// standard says.

#include "case_support.hpp"

#include <stdint.h>
#include <string.h>
#include <wchar.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace {

const char sample[] = "a \xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80\xF4\x8F\xBF\xBF z";

// Feeds `text` to mbrtowc in pieces: the first `cut` bytes, then the rest,
// or one byte per call when `cut` is 0. Returns false when a call fails,
// returns (size_t)-3, or the units differ from `wanted`.
bool walk(const char* const text, const size_t length, const size_t cut, const wchar_t* const wanted,
          const size_t wanted_units) {
    mbstate_t state{};
    wchar_t units[64] = {};
    size_t count = 0;
    size_t offset = 0;
    while (offset < length) {
        size_t piece = cut == 0 ? 1 : (offset < cut ? cut - offset : length - offset);
        while (piece > 0) {
            wchar_t unit = 0;
            const size_t taken = mbrtowc(&unit, text + offset, piece, &state);
            if (taken == static_cast<size_t>(-1) || taken == static_cast<size_t>(-3)) return false;
            if (taken == static_cast<size_t>(-2)) {
                offset = offset + piece;
                piece = 0;
                continue;
            }
            if (count == 64) return false;
            units[count] = unit;
            count = count + 1;
            const size_t used = taken == 0 ? 1 : taken;
            offset = offset + used;
            piece = piece - used;
        }
    }
    return count == wanted_units && wmemcmp(units, wanted, count) == 0 && mbsinit(&state) != 0;
}

void multibyte() {
    wchar_t wanted[64] = {};
    const size_t units = mbstowcs(wanted, sample, 64);
    const size_t length = strlen(sample);
    int wrong = units == static_cast<size_t>(-1) ? 1 : 0;
    for (size_t cut = 0; wrong == 0 && cut < length; ++cut) {
        if (!walk(sample, length, cut, wanted, units)) {
            SAYF("mbrtowc: cut at byte %d differs", static_cast<int>(cut));
            wrong = wrong + 1;
        }
    }
    SAYF("mbrtowc: %s", wrong == 0 ? "every cut gives the same units" : "differs");
}

struct Prefix {
    const char* text;
    int base;
};

void prefixes() {
    const Prefix cases[] = {
        {"0x1A", 16},  {"0X1a", 0}, {" -0x1A", 0}, {"+017", 0},   {"017", 10}, {"0b101", 0},
        {"0b101", 2},  {"-0b1", 0}, {"0x", 16},    {"0xg", 0},    {"  +", 10}, {"08", 0},
        {"0x1A", 10},  {"  42", 0},
    };
    for (const Prefix& entry : cases) {
        char* end = nullptr;
        const long value = strtol(entry.text, &end, entry.base);
        char* unsigned_end = nullptr;
        const unsigned long long unsigned_value = strtoull(entry.text, &unsigned_end, entry.base);
        SAYF("strtol(\"%s\", %d) = %ld, stops at %d; strtoull stops at %d (%s)", entry.text, entry.base, value,
             static_cast<int>(end - entry.text), static_cast<int>(unsigned_end - entry.text),
             unsigned_value == static_cast<unsigned long long>(value) ? "same value" : "other value");
    }
}

void scan_counts() {
    int first = 0;
    int second = 0;
    int consumed = 0;
    const int with_skip = sscanf("12 skipped 34", "%d %*s %d%n", &first, &second, &consumed);
    const int with_percent = sscanf("5% 6", "%d%% %d", &first, &second);
    const int with_count = sscanf("7", "%d%n", &first, &consumed);
    SAYF("sscanf counts: %d %d %d", with_skip, with_percent, with_count);
    // A conversion that assigns nothing takes no argument: what follows it
    // is stored where it belongs, and nowhere else.
    int values[4] = {-1, -1, -1, -1};
    const int stored = sscanf("5 % 6 7% 8", "%d%% %d %*d%% %d", &values[0], &values[1], &values[2]);
    SAYF("sscanf values: %d: %d %d %d %d", stored, values[0], values[1], values[2], values[3]);
}

void quick_handler() {
    _exit(5);
}

int quick_child(const char* const path) {
    FILE* const stream = fopen(path, "w");
    if (stream == nullptr) return 2;
    static_cast<void>(setvbuf(stream, nullptr, _IOFBF, 4096));
    fputs("left in the buffer", stream);
    at_quick_exit(quick_handler);
    quick_exit(0);
}

void quick_ending() {
    char program[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, program, MAX_PATH) == 0) {
        say("quick_exit: no program path");
        return;
    }
    char folder[MAX_PATH] = {};
    if (GetTempPathA(MAX_PATH, folder) == 0) {
        say("quick_exit: no temporary folder");
        return;
    }
    char path[MAX_PATH] = {};
    snprintf(path, sizeof path, "%sc_rules_%u.txt", folder, static_cast<unsigned>(GetCurrentProcessId()));
    char command[3 * MAX_PATH] = {};
    snprintf(command, sizeof command, "\"%s\" quick \"%s\"", program, path);
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessA(nullptr, command, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process) == FALSE) {
        say("quick_exit: no child");
        return;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD status = 0;
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    const bool found = GetFileAttributesExA(path, GetFileExInfoStandard, &data) != FALSE;
    DeleteFileA(path);
    SAYF("quick_exit: handler %s, file %s", status == 5 ? "ran" : "did not run",
         !found ? "missing" : (data.nFileSizeLow == 0 && data.nFileSizeHigh == 0 ? "empty" : "flushed"));
}

} // namespace

int main(const int argc, char** const argv) {
    if (argc >= 3 && strcmp(argv[1], "quick") == 0) return quick_child(argv[2]);
    multibyte();
    prefixes();
    scan_counts();
    quick_ending();
    return 0;
}
