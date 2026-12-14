// CRC-32C (include/stxlib/crc32c.hpp): slicing-by-8 in portable code, the
// ARMv8 CRC32C instructions and SSE4.2's crc32, and the choice between them.
// New for the STXC audit, item J7 (2026-11-28).
//
// The hardware paths are compiled with a target attribute on their own
// functions only, as variant.hpp does for the avx2_fma math, so no
// command-line flag reaches shared code; they run only after the feature
// was detected (STXLIB_CRC32C_DISPATCH on) or when the build's target
// guarantees it (off). Both read eight bytes at a time, composed from the
// bytes in little-endian order (each instruction's order, whatever the
// host's), and finish the tail one byte at a time.

#include "stxlib/crc32c.hpp"

#include "stxlib/require.hpp"
#include "stxlib/simd.hpp"

#include <atomic>

// The hardware paths use Clang's builtins, so other compilers get the
// portable path only.
#if defined(__clang__) && defined(__aarch64__) && (defined(STXLIB_CRC32C_DISPATCH) || defined(__ARM_FEATURE_CRC32))
#define STXLIB_CRC32C_ARM64_COMPILED 1
#endif
#if defined(__clang__) && defined(__x86_64__) && (defined(STXLIB_CRC32C_DISPATCH) || defined(__SSE4_2__))
#define STXLIB_CRC32C_X86_COMPILED 1
#endif

namespace stxlib::crc32c {

namespace {

// The reflected Castagnoli polynomial.
constexpr u32 polynomial = 0x82F63B78U;
constexpr u32 all_ones = 0xFFFFFFFFU;
constexpr usize slice_bytes = 8;
constexpr usize table_entries = 256;
constexpr u32 byte_mask = 0xFFU;

struct Tables final {
    // Row k, column b: the CRC of byte b followed by k zero bytes.
    u32 entry[slice_bytes][table_entries]{};
};

constexpr Tables make_tables() noexcept {
    Tables tables{};
    for (usize value = 0; value < table_entries; ++value) {
        u32 crc = static_cast<u32>(value);
        for (usize bit = 0; bit < 8; ++bit) crc = (crc & 1U) != 0U ? (crc >> 1U) ^ polynomial : crc >> 1U;
        tables.entry[0][value] = crc;
    }
    for (usize slice = 1; slice < slice_bytes; ++slice) {
        for (usize value = 0; value < table_entries; ++value) {
            const u32 previous = tables.entry[slice - 1][value];
            tables.entry[slice][value] = (previous >> 8U) ^ tables.entry[0][previous & byte_mask];
        }
    }
    return tables;
}

constexpr Tables tables = make_tables();
static_assert(tables.entry[0][1] == 0xF26B8303U, "CRC-32C table: entry 1 of the reflected Castagnoli polynomial");

#if defined(STXLIB_CRC32C_ARM64_COMPILED) || defined(STXLIB_CRC32C_X86_COMPILED)
// Eight bytes as one little-endian word. Requirement: 8 bytes at `bytes`.
u64 load_eight(const Byte* bytes) noexcept {
    u64 word = 0;
    for (usize index = 0; index < slice_bytes; ++index) word |= static_cast<u64>(bytes[index]) << (8U * index);
    return word;
}
#endif

// The register form (not inverted) through the tables.
u32 portable_update(u32 crc, const Byte* bytes, usize count) noexcept {
    usize offset = 0;
    for (; offset + slice_bytes <= count; offset += slice_bytes) {
        const Byte* block = bytes + offset;
        const u32 low = crc ^ (static_cast<u32>(block[0]) | (static_cast<u32>(block[1]) << 8U) |
                               (static_cast<u32>(block[2]) << 16U) | (static_cast<u32>(block[3]) << 24U));
        crc = tables.entry[7][low & byte_mask] ^ tables.entry[6][(low >> 8U) & byte_mask] ^
              tables.entry[5][(low >> 16U) & byte_mask] ^ tables.entry[4][low >> 24U] ^ tables.entry[3][block[4]] ^
              tables.entry[2][block[5]] ^ tables.entry[1][block[6]] ^ tables.entry[0][block[7]];
    }
    for (; offset < count; ++offset) crc = (crc >> 8U) ^ tables.entry[0][(crc ^ bytes[offset]) & byte_mask];
    return crc;
}

#if defined(STXLIB_CRC32C_ARM64_COMPILED)
__attribute__((target("crc"))) u32 arm64_update(u32 crc, const Byte* bytes, usize count) noexcept {
    usize offset = 0;
    for (; offset + slice_bytes <= count; offset += slice_bytes) crc = __builtin_arm_crc32cd(crc, load_eight(bytes + offset));
    for (; offset < count; ++offset) crc = __builtin_arm_crc32cb(crc, bytes[offset]);
    return crc;
}
#endif

#if defined(STXLIB_CRC32C_X86_COMPILED)
__attribute__((target("sse4.2"))) u32 x86_update(u32 crc, const Byte* bytes, usize count) noexcept {
    usize offset = 0;
    u64 wide = crc;
    for (; offset + slice_bytes <= count; offset += slice_bytes) wide = __builtin_ia32_crc32di(wide, load_eight(bytes + offset));
    u32 narrow = static_cast<u32>(wide);
    for (; offset < count; ++offset) narrow = __builtin_ia32_crc32qi(narrow, bytes[offset]);
    return narrow;
}
#endif

bool available(const Path path) noexcept {
    switch (path) {
    case Path::portable:
        return true;
    case Path::arm64_crc32c:
#if defined(STXLIB_CRC32C_ARM64_COMPILED) && defined(STXLIB_CRC32C_DISPATCH)
        return simd::detected_features().crc32;
#elif defined(STXLIB_CRC32C_ARM64_COMPILED)
        return true; // the build's target guarantees it (__ARM_FEATURE_CRC32)
#else
        return false;
#endif
    case Path::x86_sse42:
#if defined(STXLIB_CRC32C_X86_COMPILED) && defined(STXLIB_CRC32C_DISPATCH)
        return simd::detected_features().sse42;
#elif defined(STXLIB_CRC32C_X86_COMPILED)
        return true; // the build's target guarantees it (__SSE4_2__)
#else
        return false;
#endif
    }
    return false;
}

Path choose() noexcept {
#if defined(STXLIB_CRC32C_DISPATCH)
    // The process's SIMD level says whether accelerated paths may run at
    // all: at scalar, the portable path runs (crc32c.hpp).
    if (simd::selected_level() == simd::Level::scalar) return Path::portable;
#endif
    if (available(Path::arm64_crc32c)) return Path::arm64_crc32c;
    if (available(Path::x86_sse42)) return Path::x86_sse42;
    return Path::portable;
}

// The selected path, a write-once memo outside stxlib_state (AGENTS, "Hard
// boundaries"): derived from ProcessState::simd_selection, which never
// changes once set, and from the machine's features, so every module that
// resolves it writes the same value. `unresolved` until the first call.
constexpr u8 unresolved = 0xFFU;
std::atomic<u8> memo{unresolved};

Path selected() noexcept {
    const u8 known = memo.load(std::memory_order_relaxed);
    if (known != unresolved) return static_cast<Path>(known);
    const Path chosen = choose();
    memo.store(static_cast<u8>(chosen), std::memory_order_relaxed);
    return chosen;
}

u32 update_through(const Path path, const u32 crc, const Byte* bytes, const usize count) noexcept {
    switch (path) {
    case Path::portable:
        return portable_update(crc, bytes, count);
    case Path::arm64_crc32c:
#if defined(STXLIB_CRC32C_ARM64_COMPILED)
        return arm64_update(crc, bytes, count);
#else
        break;
#endif
    case Path::x86_sse42:
#if defined(STXLIB_CRC32C_X86_COMPILED)
        return x86_update(crc, bytes, count);
#else
        break;
#endif
    }
    // Reached only for a path available() refuses, which selected() never
    // chooses and extend_through() refuses first.
    ::stxlib::detail::requirement_failed("crc32c: a path this build does not compile", __FILE__, __LINE__);
}

// combine: arithmetic modulo the polynomial, in the reflected bit order
// (zlib's crc32_combine method, with the Castagnoli polynomial).
constexpr u32 multiply_modulo(u32 left, u32 right) noexcept {
    u32 mask = 1U << 31U;
    u32 product = 0;
    for (;;) {
        if ((left & mask) != 0U) {
            product ^= right;
            if ((left & (mask - 1U)) == 0U) break;
        }
        mask >>= 1U;
        right = (right & 1U) != 0U ? (right >> 1U) ^ polynomial : right >> 1U;
    }
    return product;
}

constexpr usize power_count = 32;

struct Powers final {
    // x^(2^k) modulo the polynomial.
    u32 entry[power_count]{};
};

constexpr Powers make_powers() noexcept {
    Powers powers{};
    u32 power = 1U << 30U; // x^1
    powers.entry[0] = power;
    for (usize index = 1; index < power_count; ++index) {
        power = multiply_modulo(power, power);
        powers.entry[index] = power;
    }
    return powers;
}

constexpr Powers powers = make_powers();

// x^(n * 2^k) modulo the polynomial.
u32 power_of_x(u64 n, usize k) noexcept {
    u32 result = 1U << 31U; // x^0
    while (n != 0U) {
        if ((n & 1U) != 0U) result = multiply_modulo(powers.entry[k % power_count], result);
        n >>= 1U;
        ++k;
    }
    return result;
}

} // namespace

u32 checksum_t::operator()(const View<Byte> bytes) const noexcept {
    const u32 result = extend(0, bytes);
    return result;
}

u32 extend_t::operator()(const u32 previous, const View<Byte> bytes) const noexcept {
    const u32 result = update_through(selected(), previous ^ all_ones, bytes.data(), bytes.count()) ^ all_ones;
    return result;
}

u32 combine_t::operator()(const u32 first, const u32 second, const u64 length_second) const noexcept {
    // Appending length_second bytes multiplies the first checksum by
    // x^(8 * length_second); k = 3 makes that x^(length_second * 2^3).
    constexpr usize bits_per_byte_log2 = 3;
    const u32 result = multiply_modulo(power_of_x(length_second, bits_per_byte_log2), first) ^ second;
    return result;
}

Path selected_path_t::operator()() const noexcept {
    const Path result = selected();
    return result;
}

bool path_available_t::operator()(const Path path) const noexcept {
    const bool result = available(path);
    return result;
}

u32 extend_through_t::operator()(const Path path, const u32 previous, const View<Byte> bytes) const noexcept {
    STXLIB_REQUIRE(available(path), "crc32c::extend_through: the path is not available on this machine");
    const u32 result = update_through(path, previous ^ all_ones, bytes.data(), bytes.count()) ^ all_ones;
    return result;
}

TextView path_name_t::operator()(const Path path) const noexcept {
    switch (path) {
    case Path::portable:
        return "portable";
    case Path::arm64_crc32c:
        return "arm64-crc32c";
    case Path::x86_sse42:
        return "x86-sse42";
    }
    return "portable";
}

} // namespace stxlib::crc32c
