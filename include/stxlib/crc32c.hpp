#pragma once

// CRC-32C (Castagnoli): the library's checksum for detecting accidental
// corruption of stored data, such as a font pack read back from disk. Not a
// cryptographic hash: it finds damage, not tampering (use hash.hpp for that).
//
// The polynomial is 0x1EDC6F41, reflected 0x82F63B78, with an initial value
// and final XOR of 0xFFFFFFFF (RFC 3720, iSCSI). checksum("123456789") is
// 0xE3069283. Chosen over the IEEE CRC-32 of zlib and PNG because the two
// common processor families compute it in hardware (owner, STXC audit,
// 2026-11-28): ARMv8's CRC32C instructions and x86-64's SSE4.2 crc32. Formats
// that are defined with the IEEE CRC-32 (zlib, PNG) keep it; stx_zlib and
// stx_png carry their own.
//
// Every path gives the same bits. Which path runs is chosen once per module:
// - with STXLIB_CRC32C_DISPATCH on (the default), at the first call, from what
//   the CPU has (simd::detected_features) and the process's SIMD level: at
//   simd::Level::scalar the portable path runs even where the hardware has
//   the instruction, so STX_SIMD_LEVEL=scalar tests the portable path;
// - with it off (the high-integrity build), at build time: the hardware path
//   when the compiler's target guarantees the instruction (__ARM_FEATURE_CRC32
//   or __SSE4_2__), the portable path otherwise. Nothing is detected.
// The portable path is slicing-by-8 over eight 256-entry tables built at
// compile time.

#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::crc32c {

// The checksum of `bytes`.
struct checksum_t final {
    [[nodiscard]] u32 operator()(View<Byte> bytes) const noexcept;
};
inline constexpr checksum_t checksum{};

// The checksum of A followed by `bytes`, given `previous`, the checksum of A.
// extend(checksum(a), b) == checksum(a followed by b), and checksum(x) ==
// extend(0, x), so data can be checked in pieces.
struct extend_t final {
    [[nodiscard]] u32 operator()(u32 previous, View<Byte> bytes) const noexcept;
};
inline constexpr extend_t extend{};

// The checksum of A followed by B from the checksum of A, the checksum of B
// and B's length, without B's bytes. Costs about log2(length_b) small matrix
// products. For checksums computed in parallel over the pieces of one file.
struct combine_t final {
    [[nodiscard]] u32 operator()(u32 first, u32 second, u64 length_second) const noexcept;
};
inline constexpr combine_t combine{};

// The ways of computing it.
enum class Path : u8 {
    // Slicing-by-8 in portable code.
    portable = 0,
    // ARMv8's CRC32CB, CRC32CH, CRC32CW and CRC32CX instructions.
    arm64_crc32c = 1,
    // SSE4.2's crc32 instruction.
    x86_sse42 = 2,
};

// The path checksum and extend use in this module. Fixed at the first call.
struct selected_path_t final {
    [[nodiscard]] Path operator()() const noexcept;
};
inline constexpr selected_path_t selected_path{};

// Whether `path` can run on this machine in this build.
struct path_available_t final {
    [[nodiscard]] bool operator()(Path path) const noexcept;
};
inline constexpr path_available_t path_available{};

// extend through `path`, whatever selected_path() says, for tests that
// compare the paths. Requirement: path_available(path); an unavailable path
// stops the program through fail_fast.
struct extend_through_t final {
    [[nodiscard]] u32 operator()(Path path, u32 previous, View<Byte> bytes) const noexcept;
};
inline constexpr extend_through_t extend_through{};

// "portable", "arm64-crc32c" or "x86-sse42".
struct path_name_t final {
    [[nodiscard]] TextView operator()(Path path) const noexcept;
};
inline constexpr path_name_t path_name{};

} // namespace stxlib::crc32c
