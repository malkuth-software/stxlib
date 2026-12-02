#pragma once

// The forced-level ctests (stxlib_<suite>_<level>, ENVIRONMENT
// STX_SIMD_LEVEL=<level>).
//
// STX_SIMD_LEVEL is read in one place, src/algorithms/simd.cpp
// (level_from_environment), and only feeds selected_level(), which takes
// the wanted level when it is below the hardware's and the hardware's
// otherwise. A suite with forced levels is registered once per level and
// not also unforced (CMakeLists.txt), so every tier this machine has runs
// exactly once: the machine's own level through its forced entry, the
// lower ones forced. A forced level above this machine's would select the
// machine's level again; such a run is skipped (skip_status, the ctests'
// SKIP_RETURN_CODE), and only such a run: a skip means this machine lacks
// the tier (stxlib#16, 2026-12-02: avx2_fma skipped on x86 runners that
// have it, because a forced level equal to the machine's was skipped as a
// repeat of the unforced run). A value naming no level fails the run.

#include "stxlib/simd.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace stxlib_tests {

// SKIP_RETURN_CODE of the forced-level ctests (CMakeLists.txt).
constexpr int skip_status = 77;
// A forced level that names no level.
constexpr int unknown_level_status = 2;

// 0 when the run goes on (STX_SIMD_LEVEL unset, or a level this machine
// has); skip_status when the machine lacks the forced level;
// unknown_level_status when the value names none. Prints why it stops.
inline int forced_level_status() {
    const char* const value = std::getenv("STX_SIMD_LEVEL");
    if (value == nullptr) return 0;
    int wanted = -1;
    if (std::strcmp(value, "scalar") == 0) wanted = static_cast<int>(stxlib::simd::Level::scalar);
    if (std::strcmp(value, "vector128") == 0) wanted = static_cast<int>(stxlib::simd::Level::vector128);
    if (std::strcmp(value, "avx2_fma") == 0) wanted = static_cast<int>(stxlib::simd::Level::avx2_fma);
    if (wanted < 0) {
        std::printf("STX_SIMD_LEVEL=%s names no SIMD level\n", value);
        return unknown_level_status;
    }
    const stxlib::simd::Level hardware = stxlib::simd::hardware_level();
    if (wanted <= static_cast<int>(hardware)) return 0;
    const stxlib::TextView name = stxlib::simd::level_name(hardware);
    std::printf("STX_SIMD_LEVEL=%s: this machine lacks the tier (its level is %.*s): skipped\n", value,
                static_cast<int>(name.count()), name.data());
    return skip_status;
}

} // namespace stxlib_tests
