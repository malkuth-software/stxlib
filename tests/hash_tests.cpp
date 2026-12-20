// Tests of BLAKE2s and SHA-256 (include/stxlib/hash.hpp). SHA-256: the
// NIST examples of FIPS 180-4 (SHA256.pdf: "abc" and the 448- and 896-bit
// messages; the million 'a's of the earlier test vectors) and the empty
// message, the padding boundaries (55, 56, 63, 64, 119 and 120 bytes) from
// Python's hashlib, and pieces of every size against one call. BLAKE2s: Ported from the BLAKE2s part
// of stx_auxlib's tests/precedence_tests.cpp at b6e330a with the same
// vectors: RFC 7693's "abc" and the BLAKE2 reference's keyed vectors, the
// rest from stx_auxlib's tests/reference/precedence_reference.py over
// Python's hashlib. Known answers, tested, not proved.

#include "stxlib/hash.hpp"

#include "test_support.hpp"

#include <string>

namespace {

namespace hash = stxlib::hash;
using stxlib::Byte;
using stxlib::usize;

std::string hex_of(const hash::Digest& digest) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result{};
    for (const Byte value : digest.bytes) {
        result.push_back(digits[value >> 4]);
        result.push_back(digits[value & 15U]);
    }
    return result;
}

hash::Digest digest_of(const std::string& text) {
    const stxlib::View<Byte> bytes(reinterpret_cast<const Byte*>(text.data()), text.size());
    const hash::Digest result = hash::blake2s(bytes);
    return result;
}

hash::Digest counting_digest(const unsigned first) {
    hash::Digest result{};
    for (usize index = 0; index < hash::digest_bytes; ++index) result.bytes[index] = static_cast<Byte>(first + index);
    return result;
}

void blake2s_vectors() {
    CHECK(hex_of(digest_of("")) == "69217a3079908094e11121d042354a7c1f55b6482ca1a51e1b250dfd1ed0eef9");
    CHECK(hex_of(digest_of("abc")) == "508c5e8c327c14e2e1a72ba34eeb452f37458b209ed63a294d999b4c86675982");
    CHECK(hex_of(digest_of(std::string(200, 'a'))) ==
          "2b033f9f5ba9cf20671da79e492f41545e673b562603945ffed09662fd92321a");
    const hash::Digest key = counting_digest(0);
    const stxlib::View<Byte> key_bytes(key.bytes);
    CHECK(hex_of(hash::blake2s_keyed(key_bytes, stxlib::View<Byte>())) ==
          "48a8997da407876b3d79c0d92325ad3b89cbb754d86ab71aee047ad345fd2c49");
    Byte counting[256]{};
    for (usize index = 0; index < 256; ++index) counting[index] = static_cast<Byte>(index);
    const stxlib::View<Byte> all(counting);
    CHECK(hex_of(hash::blake2s_keyed(key_bytes, all)) ==
          "5211d1aefc0025be7f85c06b3e14e0fc645ae12bd41746485ea6d8a364a2eaee");
    // Feeding in pieces gives the same digest.
    hash::Blake2s pieces{};
    for (usize index = 0; index < 256; index += 7) {
        const usize length = index + 7 <= 256 ? 7 : 256 - index;
        pieces.update(all.from(index).first(length));
    }
    CHECK(pieces.finish() == hash::blake2s(all));
    // A key longer than 32 bytes is cut to 32.
    CHECK(hash::blake2s_keyed(all.first(40), all) == hash::blake2s_keyed(all.first(32), all));
}

hash::Digest sha256_of(const std::string& text) {
    const stxlib::View<Byte> bytes(reinterpret_cast<const Byte*>(text.data()), text.size());
    const hash::Digest result = hash::sha256(bytes);
    return result;
}

void sha256_vectors() {
    CHECK(hex_of(sha256_of("")) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(hex_of(sha256_of("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(hex_of(sha256_of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK(hex_of(sha256_of("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmn"
                           "opqrsmnopqrstnopqrstu")) ==
          "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1");
    CHECK(hex_of(sha256_of(std::string(1000000, 'a'))) ==
          "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    // The padding's boundaries: the length fits the block, just fits, and
    // needs another block.
    CHECK(hex_of(sha256_of(std::string(55, 'a'))) ==
          "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318");
    CHECK(hex_of(sha256_of(std::string(56, 'a'))) ==
          "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a");
    CHECK(hex_of(sha256_of(std::string(63, 'a'))) ==
          "7d3e74a05d7db15bce4ad9ec0658ea98e3f06eeecf16b4c6fff2da457ddc2f34");
    CHECK(hex_of(sha256_of(std::string(64, 'a'))) ==
          "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");
    CHECK(hex_of(sha256_of(std::string(119, 'a'))) ==
          "31eba51c313a5c08226adf18d4a359cfdfd8d2e816b13f4af952f7ea6584dcfb");
    CHECK(hex_of(sha256_of(std::string(120, 'a'))) ==
          "2f3d335432c70b580af0e8e1b3674a7c020d683aa5f73aaaedfdc55af904c21c");
    Byte counting[256]{};
    for (usize index = 0; index < 256; ++index) counting[index] = static_cast<Byte>(index);
    const stxlib::View<Byte> all(counting);
    CHECK(hex_of(hash::sha256(all)) == "40aff2e9d2d8922e47afd4648e6967497158785fbd1da870e7110266bf944880");
    // Pieces of every size from 1 to 130 give the same digest as one call,
    // and reset starts over.
    hash::Sha256 pieces{};
    for (usize size = 1; size <= 130; ++size) {
        pieces.reset();
        for (usize index = 0; index < 256; index += size) {
            const usize length = index + size <= 256 ? size : 256 - index;
            pieces.update(all.from(index).first(length));
        }
        CHECK(pieces.finish() == hash::sha256(all));
    }
}

void erase() {
    Byte secret[5] = {1, 2, 3, 4, 5};
    hash::secure_erase(stxlib::MutableView<Byte>(secret));
    bool zero = true;
    for (const Byte value : secret) zero = zero && value == 0;
    CHECK(zero);
}

} // namespace

int main() {
    blake2s_vectors();
    sha256_vectors();
    erase();
    return stxlib_tests::finish("stxlib hash");
}
