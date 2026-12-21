// BLAKE2s-256 and SHA-256 (include/stxlib/hash.hpp). SHA-256 after FIPS
// 180-4 sections 4.1.2, 4.2.2, 5.1.1, 5.3.3 and 6.2, written for STXlib.
// BLAKE2s after RFC 7693 sections 2 and 3:
// ten rounds of the G function over a 16-word block, little-endian words,
// parameter block for a 32-byte digest, no salt or personalization. Ported
// from stx_auxlib's src/hash.cpp at b6e330a: the same computation over
// STXlib's types (C arrays in place of std::array, Byte in place of
// std::byte).

#include "stxlib/hash.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/view.hpp"

#include "core/checked.hpp"

#include <bit>
#include <cstring>

namespace stxlib::hash {

namespace {

constexpr u32 initial[8] = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                            0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};

constexpr u8 sigma[10][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
    {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
    {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
    {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
    {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
};

u32 load_little(const Byte* const bytes) noexcept {
    const u32 result = static_cast<u32>(bytes[0]) | static_cast<u32>(bytes[1]) << 8 |
                       static_cast<u32>(bytes[2]) << 16 | static_cast<u32>(bytes[3]) << 24;
    return result;
}

// RFC 7693 section 3.1; BLAKE2s is defined modulo 2^32.
STXLIB_MODULAR void mix(u32 (&v)[16], const usize a, const usize b, const usize c, const usize d, const u32 x,
                        const u32 y) noexcept {
    v[a] = v[a] + v[b] + x;
    v[d] = std::rotr(v[d] ^ v[a], 16);
    v[c] = v[c] + v[d];
    v[b] = std::rotr(v[b] ^ v[c], 12);
    v[a] = v[a] + v[b] + y;
    v[d] = std::rotr(v[d] ^ v[a], 8);
    v[c] = v[c] + v[d];
    v[b] = std::rotr(v[b] ^ v[c], 7);
}

// FIPS 180-4 section 4.2.2: the first 32 bits of the fractional parts of
// the cube roots of the first 64 primes.
constexpr u32 sha256_constants[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};

// Section 5.3.3: the initial hash value (the same words as BLAKE2s's).
constexpr u32 sha256_initial[8] = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                   0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};

u32 load_big(const Byte* const bytes) noexcept {
    const u32 result = static_cast<u32>(bytes[0]) << 24 | static_cast<u32>(bytes[1]) << 16 |
                       static_cast<u32>(bytes[2]) << 8 | static_cast<u32>(bytes[3]);
    return result;
}

// Section 6.2.2, one block: the schedule (4.1.2's sigma functions), then 64
// rounds (Ch, Maj, the Sigma functions); SHA-256 is defined modulo 2^32.
STXLIB_MODULAR void sha256_block(u32 (&state)[8], const Byte* const block) noexcept {
    u32 schedule[64]{};
    for (usize word = 0; word < 16; ++word) schedule[word] = load_big(block + 4 * word);
    for (usize word = 16; word < 64; ++word) {
        const u32 early = schedule[word - 15];
        const u32 late = schedule[word - 2];
        const u32 sigma0 = std::rotr(early, 7) ^ std::rotr(early, 18) ^ (early >> 3);
        const u32 sigma1 = std::rotr(late, 17) ^ std::rotr(late, 19) ^ (late >> 10);
        schedule[word] = sigma1 + schedule[word - 7] + sigma0 + schedule[word - 16];
    }
    u32 a = state[0];
    u32 b = state[1];
    u32 c = state[2];
    u32 d = state[3];
    u32 e = state[4];
    u32 f = state[5];
    u32 g = state[6];
    u32 h = state[7];
    for (usize round = 0; round < 64; ++round) {
        const u32 big_sigma1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
        const u32 choose = (e & f) ^ (~e & g);
        const u32 first = h + big_sigma1 + choose + sha256_constants[round] + schedule[round];
        const u32 big_sigma0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
        const u32 majority = (a & b) ^ (a & c) ^ (b & c);
        const u32 second = big_sigma0 + majority;
        h = g;
        g = f;
        f = e;
        e = d + first;
        d = c;
        c = b;
        b = a;
        a = first + second;
    }
    state[0] = state[0] + a;
    state[1] = state[1] + b;
    state[2] = state[2] + c;
    state[3] = state[3] + d;
    state[4] = state[4] + e;
    state[5] = state[5] + f;
    state[6] = state[6] + g;
    state[7] = state[7] + h;
    volatile u32* const schedule_words = MutableView<u32>(schedule).data();
    for (usize word = 0; word < 64; ++word) schedule_words[word] = 0;
}

} // namespace

// Every byte is compared, whatever differs first, so a keyed digest (a MAC)
// checked with == does not leak by its timing how many leading bytes of a
// forged tag are right (audit 2026-11-15, A-stxlib-algorithms-01-F3).
bool Digest::operator==(const Digest& other) const noexcept {
    u32 difference = 0;
    for (usize index = 0; index < digest_bytes; ++index) {
        difference |= static_cast<u32>(bytes[index] ^ other.bytes[index]);
    }
    const bool result = difference == 0;
    return result;
}

bool Digest::operator!=(const Digest& other) const noexcept {
    const bool equal = *this == other;
    return !equal;
}

Blake2s::Blake2s() noexcept { reset(); }

Blake2s::Blake2s(const View<Byte> key) noexcept {
    key_length_ = key.count() < maximum_key_bytes ? key.count() : maximum_key_bytes;
    if (key_length_ > 0) std::memcpy(MutableView<Byte>(key_).data(), key.data(), key_length_);
    reset();
}

Blake2s::~Blake2s() {
    secure_erase(MutableView<Byte>(key_));
    secure_erase(MutableView<Byte>(buffer_));
    secure_erase(MutableView<Byte>(stxlib::byte_view<Byte>(&state_[0]), sizeof(state_)));
}

// Parameter block word 0: digest length 32, key length, fanout 1, depth 1.
// A keyed hash starts with the key padded to one block (RFC 7693 3.3).
void Blake2s::reset() noexcept {
    for (usize word = 0; word < 8; ++word) state_[word] = initial[word];
    state_[0] ^= 0x01010000U ^ (static_cast<u32>(key_length_) << 8) ^ 32U;
    std::memset(MutableView<Byte>(buffer_).data(), 0, sizeof(buffer_));
    buffered_ = 0;
    counted_ = 0;
    if (key_length_ > 0) {
        std::memcpy(MutableView<Byte>(buffer_).data(), View<Byte>(key_).data(), key_length_);
        buffered_ = sizeof(buffer_);
    }
}

// Compresses buffer_, counting `buffered_` more bytes. The counter cannot
// wrap: a 64-bit byte count would need 16 EiB of input.
void Blake2s::compress(const bool last) noexcept {
    counted_ += buffered_;
    u32 message[16]{};
    for (usize word = 0; word < 16; ++word) message[word] = load_little(View<Byte>(buffer_).data() + 4 * word);
    u32 v[16]{};
    for (usize word = 0; word < 8; ++word) {
        v[word] = state_[word];
        v[word + 8] = initial[word];
    }
    v[12] ^= static_cast<u32>(counted_);
    v[13] ^= static_cast<u32>(counted_ >> 32);
    if (last) v[14] = ~v[14];
    for (const u8 (&order)[16] : sigma) {
        mix(v, 0, 4, 8, 12, message[order[0]], message[order[1]]);
        mix(v, 1, 5, 9, 13, message[order[2]], message[order[3]]);
        mix(v, 2, 6, 10, 14, message[order[4]], message[order[5]]);
        mix(v, 3, 7, 11, 15, message[order[6]], message[order[7]]);
        mix(v, 0, 5, 10, 15, message[order[8]], message[order[9]]);
        mix(v, 1, 6, 11, 12, message[order[10]], message[order[11]]);
        mix(v, 2, 7, 8, 13, message[order[12]], message[order[13]]);
        mix(v, 3, 4, 9, 14, message[order[14]], message[order[15]]);
    }
    for (usize word = 0; word < 8; ++word) state_[word] ^= v[word] ^ v[word + 8];
    // The block and the working state hold the hashed bytes (a precedence
    // seed, a key): erased so they do not outlive the call in the dead frame
    // (audit 2026-11-15, A-stxlib-algorithms-01-F2). Word stores through
    // volatile, as secure_erase does for bytes: 32 stores a block.
    volatile u32* const message_words = MutableView<u32>(message).data();
    volatile u32* const state_words = MutableView<u32>(v).data();
    for (usize word = 0; word < 16; ++word) {
        message_words[word] = 0;
        state_words[word] = 0;
    }
}

// A full buffer is compressed only when more input follows, since the last
// block is compressed by finish with the final flag.
void Blake2s::update(const View<Byte> input) noexcept {
    usize offset = 0;
    while (offset < input.count()) {
        if (buffered_ == sizeof(buffer_)) {
            compress(false);
            buffered_ = 0;
        }
        const usize room = sizeof(buffer_) - buffered_;
        const usize left = input.count() - offset;
        const usize taken = left < room ? left : room;
        std::memcpy(MutableView<Byte>(buffer_).data() + buffered_, input.data() + offset, taken);
        buffered_ += taken;
        offset += taken;
    }
}

Digest Blake2s::finish() noexcept {
    std::memset(MutableView<Byte>(buffer_).data() + buffered_, 0, sizeof(buffer_) - buffered_);
    compress(true);
    Digest result{};
    for (usize word = 0; word < 8; ++word) {
        for (usize byte = 0; byte < 4; ++byte) {
            result.bytes[4 * word + byte] = static_cast<Byte>((state_[word] >> (8 * byte)) & 0xffU);
        }
    }
    secure_erase(MutableView<Byte>(buffer_));
    return result;
}

Digest blake2s_t::operator()(const View<Byte> input) const noexcept {
    Blake2s hasher{};
    hasher.update(input);
    const Digest result = hasher.finish();
    return result;
}

Digest blake2s_keyed_t::operator()(const View<Byte> key, const View<Byte> input) const noexcept {
    Blake2s hasher(key);
    hasher.update(input);
    const Digest result = hasher.finish();
    return result;
}

Sha256::Sha256() noexcept { reset(); }

Sha256::~Sha256() {
    secure_erase(MutableView<Byte>(buffer_));
    secure_erase(MutableView<Byte>(stxlib::byte_view<Byte>(&state_[0]), sizeof(state_)));
}

void Sha256::reset() noexcept {
    for (usize word = 0; word < 8; ++word) state_[word] = sha256_initial[word];
    std::memset(MutableView<Byte>(buffer_).data(), 0, sizeof(buffer_));
    buffered_ = 0;
    counted_ = 0;
}

void Sha256::compress() noexcept {
    sha256_block(state_, View<Byte>(buffer_).data());
    buffered_ = 0;
}

// Unlike BLAKE2s, a full block is compressed at once: SHA-256's padding
// always follows the message, so the last block is never a full one.
void Sha256::update(const View<Byte> input) noexcept {
    counted_ += static_cast<u64>(input.count());
    usize offset = 0;
    while (offset < input.count()) {
        const usize room = sizeof(buffer_) - buffered_;
        const usize left = input.count() - offset;
        const usize taken = left < room ? left : room;
        std::memcpy(MutableView<Byte>(buffer_).data() + buffered_, input.data() + offset, taken);
        buffered_ += taken;
        offset += taken;
        if (buffered_ == sizeof(buffer_)) compress();
    }
}

// Section 5.1.1: a 1 bit, zeros to 448 bits modulo 512, then the length in
// bits as a 64-bit big-endian integer.
Digest Sha256::finish() noexcept {
    const u64 bits = counted_ << 3U;
    Byte* const buffer = MutableView<Byte>(buffer_).data();
    buffer[buffered_] = static_cast<Byte>(0x80U);
    buffered_ += 1;
    if (buffered_ > 56) {
        std::memset(buffer + buffered_, 0, sizeof(buffer_) - buffered_);
        compress();
    }
    std::memset(buffer + buffered_, 0, 56 - buffered_);
    for (usize byte = 0; byte < 8; ++byte) buffer[56 + byte] = static_cast<Byte>((bits >> (56 - 8 * byte)) & 0xffU);
    compress();
    Digest result{};
    for (usize word = 0; word < 8; ++word) {
        for (usize byte = 0; byte < 4; ++byte) {
            result.bytes[4 * word + byte] = static_cast<Byte>((state_[word] >> (24 - 8 * byte)) & 0xffU);
        }
    }
    secure_erase(MutableView<Byte>(buffer_));
    return result;
}

Digest sha256_t::operator()(const View<Byte> input) const noexcept {
    Sha256 hasher{};
    hasher.update(input);
    const Digest result = hasher.finish();
    return result;
}

void secure_erase_t::operator()(const MutableView<Byte> bytes) const noexcept {
    volatile Byte* const target = bytes.data();
    for (usize index = 0; index < bytes.count(); ++index) target[index] = 0;
}

} // namespace stxlib::hash
