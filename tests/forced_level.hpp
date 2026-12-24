#pragma once

// The forced-level ctests (stxlib_<suite>_<level>), which pass the level by
// argument: `--simd-level LEVEL` (scalar, vector128 or avx2_fma).
//
// An argument reaches the program the same way on every target; the
// environment does not (under Node an Emscripten program does not see the
// host's variables, so on the web every per-level entry ran the hardware's
// level, NUC round 12, 2026-12-23). The level is asked for with
// stxlib::simd::request_level before anything selects one, and the run
// fails if the selection is not that level. A suite with forced levels is
// registered once per level and not also unforced (CMakeLists.txt), so
// every tier this machine has runs exactly once: the machine's own level
// through its forced entry, the lower ones forced. A forced level above
// this machine's is skipped (skip_status, the ctests' SKIP_RETURN_CODE),
// and only such a run: a skip means this machine lacks the tier (stxlib#16,
// 2026-12-02: avx2_fma skipped on x86 runners that have it, because a
// forced level equal to the machine's was skipped as a repeat of the
// unforced run). A value naming no level fails the run. Every run prints
// the level it ran, on a line starting "#" (a comment to
// tools/compare_bit_identity.py).
//
// STX_SIMD_LEVEL (include/stxlib/simd.hpp) stays the library's request for
// programs that are not these tests; a test does not read it.

#include "stxlib/simd.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace stxlib_tests {

// SKIP_RETURN_CODE of the forced-level ctests (CMakeLists.txt).
constexpr int skip_status = 77;
// A forced level that names no level, or that could not be selected.
constexpr int unknown_level_status = 2;

// Whether argument `index` is `--simd-level` or its value, for programs
// that read the rest positionally.
inline bool is_level_argument(const int count, char** const arguments, const int index) {
    const bool option = index >= 1 && index < count && std::strcmp(arguments[index], "--simd-level") == 0;
    const bool value = index >= 2 && index < count && std::strcmp(arguments[index - 1], "--simd-level") == 0;
    const bool result = option || value;
    return result;
}

// The number of arguments other than `--simd-level LEVEL` (the program's
// name included), for programs that tell "no arguments" from "some".
inline int arguments_besides_level(const int count, char** const arguments) {
    int result = 0;
    for (int index = 0; index < count; ++index) {
        if (!is_level_argument(count, arguments, index)) result = result + 1;
    }
    return result;
}

inline void print_level(const char* const how) {
    const stxlib::TextView name = stxlib::simd::level_name(stxlib::simd::selected_level());
    std::printf("# simd level: %.*s (%s)\n", static_cast<int>(name.count()), name.data(), how);
}

// 0 when the run goes on (no `--simd-level`, or a level this machine has,
// now selected); skip_status when the machine lacks the forced level;
// unknown_level_status when the value names none or the level could not be
// selected. Prints the level, or why it stops.
inline int forced_level_status(const int count, char** const arguments) {
    const char* value = nullptr;
    bool named = false;
    for (int index = 1; index < count; ++index) {
        if (std::strcmp(arguments[index], "--simd-level") != 0) continue;
        named = true;
        if (index + 1 < count) value = arguments[index + 1];
    }
    if (!named) {
        print_level("not forced");
        return 0;
    }
    if (value == nullptr) {
        std::printf("# --simd-level takes scalar, vector128 or avx2_fma\n");
        return unknown_level_status;
    }
    int wanted = -1;
    if (std::strcmp(value, "scalar") == 0) wanted = static_cast<int>(stxlib::simd::Level::scalar);
    if (std::strcmp(value, "vector128") == 0) wanted = static_cast<int>(stxlib::simd::Level::vector128);
    if (std::strcmp(value, "avx2_fma") == 0) wanted = static_cast<int>(stxlib::simd::Level::avx2_fma);
    if (wanted < 0) {
        std::printf("# --simd-level %s names no SIMD level\n", value);
        return unknown_level_status;
    }
    const stxlib::simd::Level hardware = stxlib::simd::hardware_level();
    if (wanted > static_cast<int>(hardware)) {
        const stxlib::TextView name = stxlib::simd::level_name(hardware);
        std::printf("# --simd-level %s: this machine lacks the tier (its level is %.*s): skipped\n", value,
                    static_cast<int>(name.count()), name.data());
        return skip_status;
    }
    const stxlib::simd::Level level = static_cast<stxlib::simd::Level>(wanted);
    const bool requested = stxlib::simd::request_level(level);
    if (!requested || stxlib::simd::selected_level() != level) {
        std::printf("# --simd-level %s: the level was selected before the request\n", value);
        return unknown_level_status;
    }
    print_level("forced");
    return 0;
}

} // namespace stxlib_tests
