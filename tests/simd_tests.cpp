// Tests of the process's SIMD level (include/stxlib/simd.hpp). Ported from
// stx_auxlib's tests/simd_tests.cpp at b6e330a: the detected features are
// consistent, the hardware level matches them, a request made before the
// first selection lowers the level and fixes it, and a request after that
// changes nothing. Prints the detection so CI logs show which tier ran.
// The test removes STX_SIMD_LEVEL first, then makes its own request.
//
// The path (simd.hpp, Path) is the same class of selection: a request before
// the first selection fixes it and a later one changes nothing; the
// environment value is honoured and an unknown one ignored; the names; and
// variant_for's whole table, which select_variant applies to the selected
// level and path. One process fixes the path once, so the environment cases
// run as their own processes (CMakeLists.txt):
//   stxlib_simd_tests --path-environment <intrinsics|autovectorized|unknown>
// sets STX_SIMD_PATH to that name (or, for unknown, to a value that names no
// path) before the first selection and checks what is selected: the named
// path, or the build's STX_SIMD_DEFAULT_PATH.

#include "stxlib/environment.hpp"
#include "stxlib/simd.hpp"

#include "test_support.hpp"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

namespace simd = stxlib::simd;

std::string text_of(const stxlib::TextView view) {
    const std::string result(view.data(), view.count());
    return result;
}

void features_are_consistent() {
    const simd::Features features = simd::detected_features();
    CHECK(!features.avx2 || features.avx);
    CHECK(!features.fma || features.avx);
#if defined(__x86_64__)
    CHECK(features.sse2);
    CHECK(!features.neon);
#elif defined(__aarch64__)
    CHECK(features.neon);
    CHECK(!features.avx && !features.avx2 && !features.fma);
#elif defined(__wasm__)
    CHECK(!features.sse2 && !features.neon && !features.avx && !features.avx2 && !features.fma);
#if defined(__wasm_simd128__)
    CHECK(features.simd128);
    CHECK(simd::hardware_level() == simd::Level::vector128);
#else
    CHECK(!features.simd128);
    CHECK(simd::hardware_level() == simd::Level::scalar);
#endif
#endif
#if !defined(__wasm__)
    CHECK(!features.simd128);
#endif
    const simd::Level hardware = simd::hardware_level();
    const bool full = features.avx2 && features.fma;
    CHECK((hardware == simd::Level::avx2_fma) == full);
#if defined(__x86_64__) || defined(__aarch64__)
    CHECK(hardware != simd::Level::scalar);
#endif
    std::printf("simd: sse2=%d neon=%d avx=%d avx2=%d fma=%d simd128=%d hardware=%s\n", features.sse2 ? 1 : 0,
                features.neon ? 1 : 0, features.avx ? 1 : 0, features.avx2 ? 1 : 0, features.fma ? 1 : 0,
                features.simd128 ? 1 : 0, text_of(simd::level_name(hardware)).c_str());
}

void names() {
    CHECK(simd::level_name(simd::Level::scalar) == stxlib::TextView("scalar"));
    CHECK(simd::level_name(simd::Level::avx2_fma) == stxlib::TextView("avx2-fma-256"));
    const stxlib::TextView vector = simd::level_name(simd::Level::vector128);
#if defined(__wasm__)
    CHECK(vector == stxlib::TextView("wasm-simd-128"));
#else
    CHECK(vector == stxlib::TextView("sse2-128") || vector == stxlib::TextView("neon-128"));
#endif
}

void request_fixes_the_level() {
    CHECK(stxlib::remove_variable("STX_SIMD_LEVEL").succeeded());
    CHECK(simd::request_level(simd::Level::scalar));
    const simd::Level first = simd::selected_level();
    CHECK(first == simd::Level::scalar);
    CHECK(!simd::request_level(simd::Level::avx2_fma));
    CHECK(simd::selected_level() == first);
    CHECK(!simd::request_level(static_cast<simd::Level>(7)));
}

#if defined(STXLIB_SIMD_DEFAULT_INTRINSICS)
constexpr simd::Path default_path = simd::Path::intrinsics;
#else
constexpr simd::Path default_path = simd::Path::autovectorized;
#endif

void path_names() {
    CHECK(simd::path_name(simd::Path::autovectorized) == stxlib::TextView("autovectorized"));
    CHECK(simd::path_name(simd::Path::intrinsics) == stxlib::TextView("intrinsics"));
    CHECK(simd::variant_name(simd::Variant::scalar) == stxlib::TextView("scalar"));
    CHECK(simd::variant_name(simd::Variant::intrinsics128) == simd::level_name(simd::Level::vector128));
    CHECK(simd::variant_name(simd::Variant::intrinsics_avx2_fma) == stxlib::TextView("avx2-fma-256"));
    CHECK(simd::variant_name(simd::Variant::autovectorized128) == stxlib::TextView("autovec-128"));
    CHECK(simd::variant_name(simd::Variant::autovectorized_avx2_fma) == stxlib::TextView("autovec-avx2-fma-256"));
}

// One row of variant_for's table (simd.hpp).
struct VariantCase final {
    simd::Level level;
    simd::Path path;
    simd::Offer offer;
    simd::Variant expected;
};

void variant_table() {
    using simd::Level;
    using simd::Offer;
    using simd::Path;
    using simd::Variant;
    constexpr Offer none{};
    constexpr Offer all{.intrinsics128 = true, .intrinsics_avx2_fma = true, .autovectorized128 = true,
                        .autovectorized_avx2_fma = true};
    constexpr Offer narrow{.intrinsics128 = true, .intrinsics_avx2_fma = false, .autovectorized128 = true,
                           .autovectorized_avx2_fma = false};
    constexpr Offer intrinsics_only{.intrinsics128 = true, .intrinsics_avx2_fma = true, .autovectorized128 = false,
                                    .autovectorized_avx2_fma = false};
    constexpr Offer autovectorized_only{.intrinsics128 = false, .intrinsics_avx2_fma = false,
                                        .autovectorized128 = true, .autovectorized_avx2_fma = true};
    constexpr Offer wide_intrinsics{.intrinsics128 = true, .intrinsics_avx2_fma = true, .autovectorized128 = true,
                                    .autovectorized_avx2_fma = false};
    constexpr VariantCase cases[] = {
        // Scalar has one form, whatever is offered.
        {Level::scalar, Path::autovectorized, all, Variant::scalar},
        {Level::scalar, Path::intrinsics, all, Variant::scalar},
        // Nothing offered: scalar.
        {Level::vector128, Path::autovectorized, none, Variant::scalar},
        {Level::avx2_fma, Path::intrinsics, none, Variant::scalar},
        // Each path at each level, everything offered.
        {Level::vector128, Path::autovectorized, all, Variant::autovectorized128},
        {Level::vector128, Path::intrinsics, all, Variant::intrinsics128},
        {Level::avx2_fma, Path::autovectorized, all, Variant::autovectorized_avx2_fma},
        {Level::avx2_fma, Path::intrinsics, all, Variant::intrinsics_avx2_fma},
        // The path before the width.
        {Level::avx2_fma, Path::autovectorized, narrow, Variant::autovectorized128},
        {Level::avx2_fma, Path::autovectorized, wide_intrinsics, Variant::autovectorized128},
        {Level::avx2_fma, Path::intrinsics, narrow, Variant::intrinsics128},
        // No autovectorized form: the intrinsics rule.
        {Level::vector128, Path::autovectorized, intrinsics_only, Variant::intrinsics128},
        {Level::avx2_fma, Path::autovectorized, intrinsics_only, Variant::intrinsics_avx2_fma},
        // No intrinsics: the autovectorized form at 128 bits, on either path.
        {Level::vector128, Path::intrinsics, autovectorized_only, Variant::autovectorized128},
        {Level::avx2_fma, Path::intrinsics, autovectorized_only, Variant::autovectorized128},
        {Level::avx2_fma, Path::autovectorized, autovectorized_only, Variant::autovectorized_avx2_fma},
    };
    for (const VariantCase& entry : cases) {
        CHECK(simd::variant_for(entry.level, entry.path, entry.offer) == entry.expected);
    }
}

// The selected path's variants are variant_for's at the selected level.
void select_variant_follows_the_selection() {
    constexpr simd::Offer all{.intrinsics128 = true, .intrinsics_avx2_fma = true, .autovectorized128 = true,
                              .autovectorized_avx2_fma = true};
    const simd::Variant selected = simd::select_variant(all);
    CHECK(selected == simd::variant_for(simd::selected_level(), simd::selected_path(), all));
    std::printf("simd: path=%s variant=%s\n", text_of(simd::path_name(simd::selected_path())).c_str(),
                text_of(simd::variant_name(selected)).c_str());
}

void request_fixes_the_path() {
    CHECK(stxlib::set_variable("STX_SIMD_PATH", "intrinsics").succeeded());
    // A request before the first selection replaces an earlier one and
    // outranks the environment.
    CHECK(simd::request_path(simd::Path::intrinsics));
    CHECK(simd::request_path(simd::Path::autovectorized));
    CHECK(!simd::request_path(static_cast<simd::Path>(5)));
    const simd::Path first = simd::selected_path();
    CHECK(first == simd::Path::autovectorized);
    CHECK(!simd::request_path(simd::Path::intrinsics));
    CHECK(simd::selected_path() == first);
    CHECK(stxlib::remove_variable("STX_SIMD_PATH").succeeded());
}

// --path-environment <case>: the environment's value at the first selection.
// The cases are the two names and one value that names no path.
int path_from_environment(const char* const which) {
    if (std::strcmp(which, "intrinsics") == 0) {
        CHECK(stxlib::set_variable("STX_SIMD_PATH", "intrinsics").succeeded());
        CHECK(simd::selected_path() == simd::Path::intrinsics);
    } else if (std::strcmp(which, "autovectorized") == 0) {
        CHECK(stxlib::set_variable("STX_SIMD_PATH", "autovectorized").succeeded());
        CHECK(simd::selected_path() == simd::Path::autovectorized);
    } else if (std::strcmp(which, "unknown") == 0) {
        CHECK(stxlib::set_variable("STX_SIMD_PATH", "vectorized").succeeded());
        CHECK(simd::selected_path() == default_path);
    } else {
        std::fprintf(stderr, "simd_tests: --path-environment intrinsics, autovectorized or unknown, not %s\n", which);
        return 2;
    }
    const simd::Path selected = simd::selected_path();
    const simd::Path other = selected == simd::Path::intrinsics ? simd::Path::autovectorized : simd::Path::intrinsics;
    CHECK(!simd::request_path(other));
    CHECK(simd::selected_path() == selected);
    std::printf("simd: STX_SIMD_PATH case %s selected %s\n", which, text_of(simd::path_name(selected)).c_str());
    return stxlib_tests::finish("stxlib simd path environment");
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--path-environment") == 0) {
        const int result = path_from_environment(argv[2]);
        return result;
    }
    features_are_consistent();
    names();
    request_fixes_the_level();
    path_names();
    variant_table();
    request_fixes_the_path();
    select_variant_follows_the_selection();
    return stxlib_tests::finish("stxlib simd");
}
