#pragma once

// The forced-level ctests (stxlib_<suite>_<level>, ENVIRONMENT
// STX_SIMD_LEVEL=<level>) and the unforced run of the same program.
//
// STX_SIMD_LEVEL is read in one place, src/algorithms/simd.cpp
// (level_from_environment), and only feeds selected_level(), which takes
// the wanted level when it is below the hardware's and the hardware's
// otherwise; an unset or unknown value selects the hardware's. A forced
// level at or above this machine's therefore selects exactly what the
// unforced run selects, and the run repeats it: same level, same code, same
// results. Such a run is skipped (skip_status, the ctests'
// SKIP_RETURN_CODE), not run twice (STXlib CI budget, 2026-11-29). Levels
// below the machine's still run, each once.

#include "stxlib/simd.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace stxlib_tests {

// SKIP_RETURN_CODE of the forced-level ctests (CMakeLists.txt).
constexpr int skip_status = 77;

// True when STX_SIMD_LEVEL is set and selects the same level as an unset
// variable would; prints why.
inline bool forced_level_repeats_unforced_run() {
    const char* const value = std::getenv("STX_SIMD_LEVEL");
    if (value == nullptr) return false;
    const stxlib::simd::Level hardware = stxlib::simd::hardware_level();
    int wanted = -1;
    if (std::strcmp(value, "scalar") == 0) wanted = static_cast<int>(stxlib::simd::Level::scalar);
    if (std::strcmp(value, "vector128") == 0) wanted = static_cast<int>(stxlib::simd::Level::vector128);
    if (std::strcmp(value, "avx2_fma") == 0) wanted = static_cast<int>(stxlib::simd::Level::avx2_fma);
    const bool result = wanted < 0 || wanted >= static_cast<int>(hardware);
    if (result) {
        const stxlib::TextView name = stxlib::simd::level_name(hardware);
        std::printf("STX_SIMD_LEVEL=%s selects this machine's level (%.*s), as the unforced run does: skipped\n", value,
                    static_cast<int>(name.count()), name.data());
    }
    return result;
}

} // namespace stxlib_tests
