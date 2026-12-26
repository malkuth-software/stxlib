#pragma once

// The process's SIMD level: which instruction-set tier a library's kernels
// run at, chosen once per process from what the CPU and the operating system
// support. STXlib's own kernels (math.hpp) select through it, and it is
// meant for every other kernel library of the program (stx_conv, stx_skia):
// one detection, one choice, one override. Ported from stx_auxlib's
// include/stx_auxlib/simd.hpp at b6e330a; the selection now lives in
// stxlib_state, so every module of the program shares one choice.
//
// The tiers are BFFT's (bruun_simd_backend.hpp, BRUUN_LEVEL): a scalar
// reference, one 128-bit tier (SSE2 on x86-64, NEON on arm64, both the
// architecture's baseline, and wasm's SIMD128 in an Emscripten build
// compiled with it), and AVX2 with FMA at 256 bits. There is no AVX
// without AVX2, no SSE4 tier and no AVX-512 tier (owner, 2026-11-01). A
// library compiles one kernel variant per tier it offers and calls the
// selected one, so one binary runs at the best tier of each machine.
//
// Selection is fixed at the first call to selected_level() and never changes
// afterwards; a library resolves its kernel table from it once, so no call
// checks the CPU again.
//
// Every variant of a kernel gives the same bits as the scalar reference,
// or stays within the bound its design certifies; the forced levels exist so
// that tests run every variant on one machine and compare them.
//
// Beside the level, the path (Path, below) chooses between a family's two
// forms at that level: the hand-written intrinsics and the autovectorized
// portable code, which is the default. It is fixed once per process in the
// same way, and select_variant combines the two with what a family offers.

#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"

namespace stxlib::simd {

// Ordered: a higher level can run every lower level's code.
enum class Level : u8 {
    // Portable code only; on x86-64 that still means SSE2 scalar arithmetic.
    scalar = 0,
    // 128-bit vectors: SSE2 (x86-64), NEON (arm64) or SIMD128 (wasm).
    vector128 = 1,
    // 256-bit AVX2 with FMA3 (x86-64 only). Requires the CPU's AVX2, FMA
    // and OSXSAVE flags and the operating system's saving of the vector
    // registers (XCR0 bits 1 and 2).
    avx2_fma = 2,
};

// The CPU features the levels are made of, as detected: hardware support
// and, for AVX state, the operating system's.
struct Features final {
    bool sse2{false};
    bool neon{false};
    bool avx{false};
    bool avx2{false};
    bool fma{false};
    // wasm's 128-bit SIMD. It is a property of the build, not detected: a
    // module compiled with -msimd128 (Clang defines __wasm_simd128__) uses
    // SIMD instructions, and an engine without them refuses to compile the
    // whole module, so a module that runs at all has them.
    bool simd128{false};
    // arm64's Large System Extensions (Armv8.1 atomics: CAS, SWP, LDADD and
    // the other single-instruction read-modify-writes). Not a SIMD tier;
    // kept here so that one detection answers every "what does this CPU
    // have" question. How it is known differs by host:
    // - Linux and FreeBSD: read from the CPU's ID register ID_AA64ISAR0_EL1
    //   (Atomic, bits 23:20) by the same detection STXlib's own
    //   outline-atomics helpers use, which also choose by it. The kernel
    //   emulates that read for user space: Linux from 4.11, STXlib's floor
    //   for Linux, and FreeBSD from 12.0.
    // - Apple: true; every Apple arm64 CPU has LSE.
    // - Windows: true when the build targets Armv8.1 or later (the compiler
    //   defines __ARM_FEATURE_ATOMICS); otherwise false, which there means
    //   "not detected", not "absent". Windows' toolchains inline atomics for
    //   the build's target, so nothing in STXlib chooses by it.
    // False on every other architecture.
    bool lse{false};
    // x86-64's SSE4.2 (CPUID leaf 1, ECX bit 20), for its crc32 instruction
    // (crc32c.hpp). Not a SIMD tier. False on every other architecture.
    bool sse42{false};
    // arm64's CRC32 instructions (FEAT_CRC32, CRC32CB and the rest; crc32c.hpp).
    // Not a SIMD tier. Optional in Armv8.0, required from Armv8.1. How it is
    // known differs by host, as for lse:
    // - Linux and FreeBSD: read from ID_AA64ISAR0_EL1 (CRC32, bits 19:16),
    //   which the kernel emulates for user space;
    // - Apple: true; every Apple arm64 CPU has it;
    // - Windows and the rest: true when the build targets it (the compiler
    //   defines __ARM_FEATURE_CRC32); otherwise false, meaning "not detected".
    // False on every other architecture.
    bool crc32{false};
};

// What this CPU and operating system support (CPUID and XGETBV on x86-64;
// NEON as arm64's baseline and LSE as Features::lse says; SIMD128 as the
// wasm build was compiled). Computed on each call, except LSE on Linux and
// FreeBSD, which is read once per module and remembered (the helpers'
// memo); a pure function of the machine.
struct detected_features_t final {
    [[nodiscard]] Features operator()() const noexcept;
};
inline constexpr detected_features_t detected_features{};

// The highest level this machine can run and this build can execute.
struct hardware_level_t final {
    [[nodiscard]] Level operator()() const noexcept;
};
inline constexpr hardware_level_t hardware_level{};

// The level every library uses for the rest of the process: the hardware
// level, lowered by a request. Fixed at the first call, in any module.
//
// Requests, in order: request_level() before the first call, then the
// environment variable STX_SIMD_LEVEL (scalar, vector128 or avx2_fma) read
// at the first call through stxlib::read_variable. A request above the
// hardware level is lowered to it: a test that forces avx2_fma on an
// SSE2-only machine runs vector128, and can see that from selected_level().
// An unrecognised or unreadable value is ignored.
struct selected_level_t final {
    [[nodiscard]] Level operator()() const noexcept;
};
inline constexpr selected_level_t selected_level{};

// Asks for `level` before selection happens; a later request replaces an
// earlier one. Returns false, and changes nothing, once selected_level() has
// fixed the level (a request racing the first selection either lands before
// it and is honoured, or is refused), or for a value outside Level. A
// program-level override for tests and benchmarks; libraries never call it.
struct request_level_t final {
    [[nodiscard]] bool operator()(Level level) const noexcept;
};
inline constexpr request_level_t request_level{};

// Whether a kernel running at `level` may use the 128-bit fused multiply-add
// instructions on this machine: NEON's FMLA and FMLS (every arm64 CPU, at
// vector128 and up), or FMA3 on SSE registers (x86-64 with the CPU's FMA flag
// and the operating system's AVX state, at vector128 and up). False at
// scalar, on wasm and elsewhere. This is the dispatch of the fused 128-bit
// tier of a kernel that has one (stx_fft's PSFT; owner, 2026-11-23: "128 with
// FMA is the only tier"): such a kernel runs no wider than 128 bits whatever
// the level, since wider units throttle the CPU, and runs its exact build
// where this is false. Computed on each call (detected_features()).
struct fma128_at_t final {
    [[nodiscard]] bool operator()(Level level) const noexcept;
};
inline constexpr fma128_at_t fma128_at{};

// "scalar", "sse2-128", "neon-128", "wasm-simd-128" or "avx2-fma-256"
// (BFFT's names, with wasm's named the same way).
struct level_name_t final {
    [[nodiscard]] TextView operator()(Level level) const noexcept;
};
inline constexpr level_name_t level_name{};

// Which form of a kernel runs at the selected level. Orthogonal to Level: at
// scalar there is one form; at vector128 and avx2_fma each family offers the
// hand-written intrinsics (SSE2, NEON or wasm SIMD128; AVX2) and the
// autovectorized portable code (plain loops and plain-lane structs the
// compiler vectorizes, with no intrinsic). Every form gives the same bits,
// or stays within a bound its family documents.
enum class Path : u8 {
    // The default (CMake STX_SIMD_DEFAULT_PATH).
    autovectorized = 0,
    intrinsics = 1,
};

// The path every library uses for the rest of the process: the build's
// default (STX_SIMD_DEFAULT_PATH), replaced by a request. Fixed at the first
// call, in any module, independently of the level.
//
// Requests, in order: request_path() before the first call, then the
// environment variable STX_SIMD_PATH (autovectorized or intrinsics) read at
// the first call through stxlib::read_variable. An unrecognised or
// unreadable value is ignored. stx_skia, which does not link STXlib, reads
// the same variable for its own selection, so one override drives both.
struct selected_path_t final {
    [[nodiscard]] Path operator()() const noexcept;
};
inline constexpr selected_path_t selected_path{};

// Asks for `path` before selection happens; a later request replaces an
// earlier one. Returns false, and changes nothing, once selected_path() has
// fixed the path (a request racing the first selection either lands before
// it and is honoured, or is refused), or for a value outside Path. For tests
// and benchmarks; libraries never call it.
struct request_path_t final {
    [[nodiscard]] bool operator()(Path path) const noexcept;
};
inline constexpr request_path_t request_path{};

// "autovectorized" or "intrinsics".
struct path_name_t final {
    [[nodiscard]] TextView operator()(Path path) const noexcept;
};
inline constexpr path_name_t path_name{};

// The kernel forms one family compiled into this build.
struct Offer final {
    // SSE2, NEON or wasm SIMD128.
    bool intrinsics128{false};
    // AVX2 with FMA, x86-64 only.
    bool intrinsics_avx2_fma{false};
    // Portable code at the build's baseline.
    bool autovectorized128{false};
    // Portable code under target("avx2,fma"), x86-64 only.
    bool autovectorized_avx2_fma{false};
};

// One form of one family.
enum class Variant : u8 {
    scalar = 0,
    intrinsics128 = 1,
    intrinsics_avx2_fma = 2,
    autovectorized128 = 3,
    autovectorized_avx2_fma = 4,
};

// The form a family offering `offer` runs at `level` on `path`:
//   level scalar                  -> scalar
//   path autovectorized           -> autovectorized_avx2_fma if level is
//                                    avx2_fma and it is offered, else
//                                    autovectorized128 if offered, else as
//                                    for intrinsics
//   path intrinsics (or fallback) -> intrinsics_avx2_fma if level is
//                                    avx2_fma and it is offered, else
//                                    intrinsics128 if offered, else
//                                    autovectorized128 if offered, else
//                                    scalar
// The path is honoured before the width: at avx2_fma, a family with no
// autovectorized_avx2_fma runs autovectorized128 on the autovectorized path.
// A pure function, for tests; families call select_variant.
struct variant_for_t final {
    [[nodiscard]] Variant operator()(Level level, Path path, Offer offer) const noexcept;
};
inline constexpr variant_for_t variant_for{};

// variant_for(selected_level(), selected_path(), offer): the form a family
// runs in this process. A family resolves it once and keeps its table, so no
// call checks again.
struct select_variant_t final {
    [[nodiscard]] Variant operator()(Offer offer) const noexcept;
};
inline constexpr select_variant_t select_variant{};

// "scalar", "sse2-128", "neon-128", "wasm-simd-128", "avx2-fma-256",
// "autovec-128" or "autovec-avx2-fma-256".
struct variant_name_t final {
    [[nodiscard]] TextView operator()(Variant variant) const noexcept;
};
inline constexpr variant_name_t variant_name{};

} // namespace stxlib::simd
