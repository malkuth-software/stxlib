// Tests of CRC-32C (include/stxlib/crc32c.hpp). Known answers from RFC 3720
// (appendix B.4: 32 zero bytes, 32 bytes of 0xFF, 32 ascending and 32
// descending bytes) and the usual check value of "123456789"; every
// available path against the portable one over every length up to 300 at
// every start offset modulo 8; extend in pieces and combine against one
// call. Known answers and comparisons, tested, not proved.

#include "stxlib/crc32c.hpp"
#include "stxlib/simd.hpp"

#include "test_support.hpp"

#include <string>

namespace {

namespace crc32c = stxlib::crc32c;
using stxlib::Byte;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using stxlib::View;

constexpr usize sample_bytes = 320;

struct Sample final {
    Byte bytes[sample_bytes]{};
};

// A fixed pseudo-random pattern (a 32-bit LCG's high bytes).
Sample sample() {
    Sample result{};
    u32 state = 0x12345678U;
    for (usize index = 0; index < sample_bytes; ++index) {
        state = state * 1664525U + 1013904223U;
        result.bytes[index] = static_cast<Byte>(state >> 24U);
    }
    return result;
}

u32 checksum_of(const std::string& text) {
    const View<Byte> bytes(reinterpret_cast<const Byte*>(text.data()), text.size());
    const u32 result = crc32c::checksum(bytes);
    return result;
}

void known_answers() {
    CHECK(checksum_of("") == 0U);
    CHECK(checksum_of("123456789") == 0xE3069283U);
    Byte block[32]{};
    CHECK(crc32c::checksum(View<Byte>(block)) == 0x8A9136AAU);
    for (Byte& value : block) value = 0xFFU;
    CHECK(crc32c::checksum(View<Byte>(block)) == 0x62A8AB43U);
    for (usize index = 0; index < 32; ++index) block[index] = static_cast<Byte>(index);
    CHECK(crc32c::checksum(View<Byte>(block)) == 0x46DD794EU);
    for (usize index = 0; index < 32; ++index) block[index] = static_cast<Byte>(31 - index);
    CHECK(crc32c::checksum(View<Byte>(block)) == 0x113FDB5CU);
}

void every_path_agrees() {
    const Sample data = sample();
    const View<Byte> all(data.bytes);
    const crc32c::Path paths[] = {crc32c::Path::portable, crc32c::Path::arm64_crc32c, crc32c::Path::x86_sse42};
    for (const crc32c::Path path : paths) {
        if (!crc32c::path_available(path)) continue;
        bool same = true;
        for (usize offset = 0; offset < 8; ++offset) {
            for (usize length = 0; offset + length <= 300; ++length) {
                const View<Byte> piece = all.from(offset).first(length);
                const u32 expected = crc32c::extend_through(crc32c::Path::portable, 0, piece);
                same = same && crc32c::extend_through(path, 0, piece) == expected;
                same = same && crc32c::extend_through(path, 0xA5A5A5A5U, piece) ==
                                   crc32c::extend_through(crc32c::Path::portable, 0xA5A5A5A5U, piece);
            }
        }
        CHECK(same);
    }
    CHECK(crc32c::path_available(crc32c::Path::portable));
    CHECK(crc32c::path_available(crc32c::selected_path()));
#if defined(__APPLE__) && defined(__aarch64__) && defined(__clang__)
    // Every Apple arm64 CPU has the instructions; with dispatch on and the
    // SIMD level above scalar, they are chosen.
    CHECK(crc32c::path_available(crc32c::Path::arm64_crc32c));
#endif
#if !defined(__aarch64__)
    CHECK(!crc32c::path_available(crc32c::Path::arm64_crc32c));
#endif
#if !defined(__x86_64__)
    CHECK(!crc32c::path_available(crc32c::Path::x86_sse42));
#endif
}

void pieces_and_combine() {
    const Sample data = sample();
    const View<Byte> all(data.bytes);
    const u32 whole = crc32c::checksum(all);
    bool extended = true;
    bool combined = true;
    for (usize split = 0; split <= sample_bytes; split += 13) {
        const View<Byte> head = all.first(split);
        const View<Byte> tail = all.from(split);
        extended = extended && crc32c::extend(crc32c::checksum(head), tail) == whole;
        combined = combined && crc32c::combine(crc32c::checksum(head), crc32c::checksum(tail), static_cast<u64>(tail.count())) == whole;
    }
    CHECK(extended);
    CHECK(combined);
    // Appending nothing changes nothing.
    CHECK(crc32c::combine(whole, 0, 0) == whole);
    CHECK(crc32c::extend(0, all) == whole);
}

void names() {
    CHECK(crc32c::path_name(crc32c::Path::portable) == stxlib::TextView("portable"));
    CHECK(crc32c::path_name(crc32c::Path::arm64_crc32c) == stxlib::TextView("arm64-crc32c"));
    CHECK(crc32c::path_name(crc32c::Path::x86_sse42) == stxlib::TextView("x86-sse42"));
}

void features() {
    const stxlib::simd::Features found = stxlib::simd::detected_features();
#if defined(__APPLE__) && defined(__aarch64__)
    CHECK(found.crc32);
#endif
#if !defined(__aarch64__) && !defined(_M_ARM64)
    CHECK(!found.crc32);
#endif
#if !defined(__x86_64__)
    CHECK(!found.sse42);
#endif
    static_cast<void>(found); // unused on hosts none of the checks above applies to
}

} // namespace

int main() {
    known_answers();
    every_path_agrees();
    pieces_and_combine();
    names();
    features();
    return stxlib_tests::finish("stxlib crc32c");
}
