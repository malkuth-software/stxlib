#pragma once

// The reader's two byte kernels, each with a scalar reference and two
// 128-bit vector forms: VectorScan in intrinsics (SSE2 on x86-64, NEON on
// arm64, SIMD128 on wasm), and AutovectorizedScan, portable Clang vectors
// with no intrinsic that the compiler lowers to the same instructions.
// Where neither exists the vector forms are the reference. The reader is a
// template over the kernel set, chosen once per read (tape_reader.cpp), so
// the kernel is never called through a pointer and never decides its form
// inside its loop. json_scan_offer() is the forms this build has, and
// json_autovectorized_scan() says which vector form the SIMD path selects
// (simd::select_variant).
//
// skip_space finds, from `at`, the first byte that is not JSON whitespace
// (' ', '\t', '\n', '\r'), or end. Pretty-printed input is mostly runs of
// it (citm_catalog.json: 71% of its bytes).
//
// copy_run copies a string's plain run from the input to the arena and
// finds where it ends: from `read`, the first byte that is '"', '\\', below
// 0x20 or at or above 0x80. The reader handles that byte itself (the end of
// the string, an escape, a refusal, or a UTF-8 sequence to validate). The
// run's bytes go to the arena from `write`, which is never past `read`
// (escapes only shorten text), so the copy cannot overtake unread input,
// and every store stays inside [0, end) of the arena.
//
// The vector forms store whole 16-byte blocks: past the run's end they may
// write up to 15 bytes of input into the arena, inside [write, read + 16),
// which is inside the arena. Those bytes are not part of any node's text:
// the string's own decoded bytes before `write` are never touched, and
// anything after its end is written again by whatever text owns it, if any.
// Every form gives the same answer and the same node texts for every input,
// and the two vector forms write the same arena bytes; the fuzz targets read
// every input with the form a read selects and with the reference, and
// compare the tapes.

#include "stxlib/casts.hpp"
#include "stxlib/simd.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(_M_ARM64)
#include <arm_neon.h>
#elif defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

namespace stxlib::detail {

[[nodiscard]] inline bool json_space(const unsigned char byte) noexcept {
    constexpr std::uint64_t spaces = (std::uint64_t{1} << ' ') | (std::uint64_t{1} << '\t') |
                                     (std::uint64_t{1} << '\n') | (std::uint64_t{1} << '\r');
    const bool space = byte <= ' ' && ((spaces >> byte) & 1U) != 0U;
    return space;
}

[[nodiscard]] inline bool ends_plain_run(const unsigned char byte) noexcept {
    const bool ends = byte == '"' || byte == '\\' || byte < 0x20U || byte >= 0x80U;
    return ends;
}

// Where a plain run ended: the input index of its stopping byte (or end),
// and the arena index just past the run's copy.
struct CopiedRun final {
    std::size_t read{0U};
    std::size_t write{0U};
};

// The scalar reference kernel.
struct ScalarScan final {
    // Requirement: write <= read <= end; the arena holds at least `end`
    // bytes and does not overlap the input.
    [[nodiscard]] static CopiedRun copy_run(const char* const text, char* const arena, const std::size_t read,
                                            const std::size_t write, const std::size_t end) noexcept {
        CopiedRun run{read, write};
        while (run.read < end && !ends_plain_run(static_cast<unsigned char>(text[run.read]))) {
            arena[run.write] = text[run.read];
            run.read += 1U;
            run.write += 1U;
        }
        return run;
    }

    [[nodiscard]] static std::size_t skip_space(const char* const text, std::size_t at, const std::size_t end) noexcept {
        while (at < end && json_space(static_cast<unsigned char>(text[at]))) at += 1U;
        return at;
    }
};

#if defined(__SSE2__) || defined(_M_X64)

// SSE2: sixteen bytes per step.
struct VectorScan final {
    [[nodiscard]] static CopiedRun copy_run(const char* const text, char* const arena, const std::size_t read,
                                            const std::size_t write, const std::size_t end) noexcept {
        const __m128i quote = _mm_set1_epi8('"');
        const __m128i backslash = _mm_set1_epi8('\\');
        // Signed: a byte at or above 0x80 is negative, so below 0x20 too.
        const __m128i plain_floor = _mm_set1_epi8(0x20);
        CopiedRun run{read, write};
        while (end - run.read >= 16U) {
            __m128i block;
            // Unaligned 16-byte load and store (movdqu), without a pointer cast.
            std::memcpy(&block, text + run.read, sizeof(block));
            std::memcpy(arena + run.write, &block, sizeof(block));
            const __m128i stops = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(block, quote),
                                                            _mm_cmpeq_epi8(block, backslash)),
                                               _mm_cmplt_epi8(block, plain_floor));
            const u32 mask = static_cast<u32>(_mm_movemask_epi8(stops));
            if (mask != 0U) {
                const std::size_t plain = static_cast<std::size_t>(std::countr_zero(mask));
                run.read += plain;
                run.write += plain;
                return run;
            }
            run.read += 16U;
            run.write += 16U;
        }
        const CopiedRun tail = ScalarScan::copy_run(text, arena, run.read, run.write, end);
        return tail;
    }

    // The usual case, a byte that is not whitespace, costs one test.
    [[nodiscard]] static std::size_t skip_space(const char* const text, std::size_t at, const std::size_t end) noexcept {
        if (at < end && !json_space(static_cast<unsigned char>(text[at]))) return at;
        const __m128i space = _mm_set1_epi8(' ');
        const __m128i tab = _mm_set1_epi8('\t');
        const __m128i line_feed = _mm_set1_epi8('\n');
        const __m128i carriage_return = _mm_set1_epi8('\r');
        while (end - at >= 16U) {
            __m128i block;
            std::memcpy(&block, text + at, sizeof(block));
            const __m128i blank = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(block, space), _mm_cmpeq_epi8(block, tab)),
                                               _mm_or_si128(_mm_cmpeq_epi8(block, line_feed),
                                                            _mm_cmpeq_epi8(block, carriage_return)));
            const u32 other = ~static_cast<u32>(_mm_movemask_epi8(blank)) & 0xFFFFU;
            if (other != 0U) {
                const std::size_t found = at + static_cast<std::size_t>(std::countr_zero(other));
                return found;
            }
            at += 16U;
        }
        const std::size_t found = ScalarScan::skip_space(text, at, end);
        return found;
    }
};

#elif defined(__ARM_NEON) || defined(_M_ARM64)

// NEON: sixteen bytes per step, as the SSE2 form.
struct VectorScan final {
    [[nodiscard]] static CopiedRun copy_run(const char* const text, char* const arena, const std::size_t read,
                                            const std::size_t write, const std::size_t end) noexcept {
        const uint8x16_t quote = vdupq_n_u8('"');
        const uint8x16_t backslash = vdupq_n_u8('\\');
        // Signed: a byte at or above 0x80 is negative, so below 0x20 too.
        const int8x16_t plain_floor = vdupq_n_s8(0x20);
        const std::uint8_t* const from = stxlib::byte_view<const unsigned char>(text);
        std::uint8_t* const to = stxlib::byte_view<unsigned char>(arena);
        CopiedRun run{read, write};
        while (end - run.read >= 16U) {
            const uint8x16_t block = vld1q_u8(from + run.read);
            vst1q_u8(to + run.write, block);
            const uint8x16_t stops = vorrq_u8(vorrq_u8(vceqq_u8(block, quote), vceqq_u8(block, backslash)),
                                              vcltq_s8(vreinterpretq_s8_u8(block), plain_floor));
            // Four bits per byte: byte k's stop flag fills bits 4k to 4k+3.
            const uint8x8_t nibbles = vshrn_n_u16(vreinterpretq_u16_u8(stops), 4);
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(nibbles), 0);
            if (mask != 0U) {
                const std::size_t plain = static_cast<std::size_t>(std::countr_zero(mask)) / 4U;
                run.read += plain;
                run.write += plain;
                return run;
            }
            run.read += 16U;
            run.write += 16U;
        }
        const CopiedRun tail = ScalarScan::copy_run(text, arena, run.read, run.write, end);
        return tail;
    }

    // The usual case, a byte that is not whitespace, costs one test.
    [[nodiscard]] static std::size_t skip_space(const char* const text, std::size_t at, const std::size_t end) noexcept {
        if (at < end && !json_space(static_cast<unsigned char>(text[at]))) return at;
        const uint8x16_t space = vdupq_n_u8(' ');
        const uint8x16_t tab = vdupq_n_u8('\t');
        const uint8x16_t line_feed = vdupq_n_u8('\n');
        const uint8x16_t carriage_return = vdupq_n_u8('\r');
        const std::uint8_t* const from = stxlib::byte_view<const unsigned char>(text);
        while (end - at >= 16U) {
            const uint8x16_t block = vld1q_u8(from + at);
            const uint8x16_t blank = vorrq_u8(vorrq_u8(vceqq_u8(block, space), vceqq_u8(block, tab)),
                                              vorrq_u8(vceqq_u8(block, line_feed), vceqq_u8(block, carriage_return)));
            // Four bits per byte, set where the byte is not whitespace.
            const uint8x8_t nibbles = vshrn_n_u16(vreinterpretq_u16_u8(vmvnq_u8(blank)), 4);
            const std::uint64_t other = vget_lane_u64(vreinterpret_u64_u8(nibbles), 0);
            if (other != 0U) {
                const std::size_t found = at + static_cast<std::size_t>(std::countr_zero(other)) / 4U;
                return found;
            }
            at += 16U;
        }
        const std::size_t found = ScalarScan::skip_space(text, at, end);
        return found;
    }
};

#elif defined(__wasm_simd128__)

// wasm SIMD128: sixteen bytes per step, as the SSE2 form.
struct VectorScan final {
    [[nodiscard]] static CopiedRun copy_run(const char* const text, char* const arena, const std::size_t read,
                                            const std::size_t write, const std::size_t end) noexcept {
        const v128_t quote = wasm_i8x16_splat('"');
        const v128_t backslash = wasm_i8x16_splat('\\');
        // Signed: a byte at or above 0x80 is negative, so below 0x20 too.
        const v128_t plain_floor = wasm_i8x16_splat(0x20);
        CopiedRun run{read, write};
        while (end - run.read >= 16U) {
            // Unaligned 16-byte load and store (v128.load, v128.store).
            const v128_t block = wasm_v128_load(text + run.read);
            wasm_v128_store(arena + run.write, block);
            const v128_t stops = wasm_v128_or(
                wasm_v128_or(wasm_i8x16_eq(block, quote), wasm_i8x16_eq(block, backslash)),
                wasm_i8x16_lt(block, plain_floor));
            const u32 mask = static_cast<u32>(wasm_i8x16_bitmask(stops));
            if (mask != 0U) {
                const std::size_t plain = static_cast<std::size_t>(std::countr_zero(mask));
                run.read += plain;
                run.write += plain;
                return run;
            }
            run.read += 16U;
            run.write += 16U;
        }
        const CopiedRun tail = ScalarScan::copy_run(text, arena, run.read, run.write, end);
        return tail;
    }

    // The usual case, a byte that is not whitespace, costs one test.
    [[nodiscard]] static std::size_t skip_space(const char* const text, std::size_t at, const std::size_t end) noexcept {
        if (at < end && !json_space(static_cast<unsigned char>(text[at]))) return at;
        const v128_t space = wasm_i8x16_splat(' ');
        const v128_t tab = wasm_i8x16_splat('\t');
        const v128_t line_feed = wasm_i8x16_splat('\n');
        const v128_t carriage_return = wasm_i8x16_splat('\r');
        while (end - at >= 16U) {
            const v128_t block = wasm_v128_load(text + at);
            const v128_t blank = wasm_v128_or(wasm_v128_or(wasm_i8x16_eq(block, space), wasm_i8x16_eq(block, tab)),
                                              wasm_v128_or(wasm_i8x16_eq(block, line_feed),
                                                           wasm_i8x16_eq(block, carriage_return)));
            const u32 other = ~static_cast<u32>(wasm_i8x16_bitmask(blank)) & 0xFFFFU;
            if (other != 0U) {
                const std::size_t found = at + static_cast<std::size_t>(std::countr_zero(other));
                return found;
            }
            at += 16U;
        }
        const std::size_t found = ScalarScan::skip_space(text, at, end);
        return found;
    }
};

#else

// No 128-bit form on this target: the reference serves both.
using VectorScan = ScalarScan;

#endif

#if defined(__clang__) && (defined(__SSE2__) || defined(_M_X64) || defined(__ARM_NEON) || defined(_M_ARM64) ||       \
                           defined(__wasm_simd128__))

// The autovectorized form: the SSE2 form's steps in Clang vectors of
// sixteen bytes. A comparison gives each lane all ones or zero; its lanes
// as bools, read as one 16-bit word, are the movemask (bit k is byte k):
// pmovmskb on x86-64, i8x16.bitmask on wasm, a masked add across lanes on
// arm64.
struct AutovectorizedScan final {
    using Bytes = unsigned char __attribute__((ext_vector_type(16)));
    using SignedBytes = signed char __attribute__((ext_vector_type(16)));
    // A comparison's result.
    using Lanes = char __attribute__((ext_vector_type(16)));
    using Flags = bool __attribute__((ext_vector_type(16)));

    [[nodiscard]] static u32 lane_mask(const Lanes lanes) noexcept {
        const Flags flags = __builtin_convertvector(lanes, Flags);
        const u32 mask = __builtin_bit_cast(std::uint16_t, flags);
        return mask;
    }

    [[nodiscard]] static CopiedRun copy_run(const char* const text, char* const arena, const std::size_t read,
                                            const std::size_t write, const std::size_t end) noexcept {
        const Bytes quote = Bytes(static_cast<unsigned char>('"'));
        const Bytes backslash = Bytes(static_cast<unsigned char>('\\'));
        // Signed: a byte at or above 0x80 is negative, so below 0x20 too.
        const SignedBytes plain_floor = SignedBytes(static_cast<signed char>(0x20));
        CopiedRun run{read, write};
        while (end - run.read >= 16U) {
            Bytes block;
            std::memcpy(&block, text + run.read, sizeof(block));
            std::memcpy(arena + run.write, &block, sizeof(block));
            const Lanes stops =
                (block == quote) | (block == backslash) | (__builtin_bit_cast(SignedBytes, block) < plain_floor);
            const u32 mask = lane_mask(stops);
            if (mask != 0U) {
                const std::size_t plain = static_cast<std::size_t>(std::countr_zero(mask));
                run.read += plain;
                run.write += plain;
                return run;
            }
            run.read += 16U;
            run.write += 16U;
        }
        const CopiedRun tail = ScalarScan::copy_run(text, arena, run.read, run.write, end);
        return tail;
    }

    // The usual case, a byte that is not whitespace, costs one test.
    [[nodiscard]] static std::size_t skip_space(const char* const text, std::size_t at, const std::size_t end) noexcept {
        if (at < end && !json_space(static_cast<unsigned char>(text[at]))) return at;
        const Bytes space = Bytes(static_cast<unsigned char>(' '));
        const Bytes tab = Bytes(static_cast<unsigned char>('\t'));
        const Bytes line_feed = Bytes(static_cast<unsigned char>('\n'));
        const Bytes carriage_return = Bytes(static_cast<unsigned char>('\r'));
        while (end - at >= 16U) {
            Bytes block;
            std::memcpy(&block, text + at, sizeof(block));
            const Lanes blank = (block == space) | (block == tab) | (block == line_feed) | (block == carriage_return);
            const u32 other = ~lane_mask(blank) & 0xFFFFU;
            if (other != 0U) {
                const std::size_t found = at + static_cast<std::size_t>(std::countr_zero(other));
                return found;
            }
            at += 16U;
        }
        const std::size_t found = ScalarScan::skip_space(text, at, end);
        return found;
    }
};

// The forms this build has, for simd::select_variant.
[[nodiscard]] constexpr simd::Offer json_scan_offer() noexcept {
    simd::Offer offer{};
    offer.intrinsics128 = true;
    offer.autovectorized128 = true;
    return offer;
}

#else

// No autovectorized form: the intrinsics form, or the reference, serves.
using AutovectorizedScan = VectorScan;

[[nodiscard]] constexpr simd::Offer json_scan_offer() noexcept {
    simd::Offer offer{};
#if defined(__SSE2__) || defined(_M_X64) || defined(__ARM_NEON) || defined(_M_ARM64) || defined(__wasm_simd128__)
    offer.intrinsics128 = true;
#endif
    return offer;
}

#endif

// Whether a reader that takes a vector form takes AutovectorizedScan (the
// default path) rather than VectorScan: simd::select_variant on this
// build's forms, fixed for the process once the level and the path are.
[[nodiscard]] inline bool json_autovectorized_scan() noexcept {
    const bool autovectorized = simd::select_variant(json_scan_offer()) == simd::Variant::autovectorized128;
    return autovectorized;
}

} // namespace stxlib::detail
