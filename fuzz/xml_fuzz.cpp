// stxlib::xml under libFuzzer (moved from GUI.Forms' tests repository,
// fuzz/xml_reader_fuzz.cpp, with the reader and writer; J8). Each input is
// read in both modes. Whatever is accepted must write (the strict form for
// a strict read, the compact mixed form for a lenient one), and the written
// text must read back to the same document and write the same bytes. A
// failed read must report a position inside the input. Any broken promise
// traps.
//
// Build: STXLIB_XML_FUZZ=ON with Clang (-fsanitize=fuzzer); see
// CMakeLists.txt. With STXLIB_XML_FUZZ_STANDALONE the same entry runs from a
// main of its own over seeded bit flips, for a toolchain without libFuzzer.
// --digest prints one line per thousand inputs, `<name>.<block>` TAB the
// digest of what those inputs read and wrote (failure codes and positions,
// or the written bytes) and the input count. The optimisation divergence job
// (tools/divergence/divergence_builds.py) compares the lines across three
// builds; the inputs are fixed by the seed, so a difference is in the code.
// Run: stxlib_xml_fuzz corpus/ -max_len=65536.

#include "stxlib/text.hpp"
#include "stxlib/xml.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#if defined(STXLIB_XML_FUZZ_STANDALONE)
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#endif

namespace {

using stxlib::u32;
using stxlib::Utf8String;
using stxlib::usize;
using stxlib::View;
using stxlib::xml::Document;
using stxlib::xml::Error;
using stxlib::xml::Limits;
using stxlib::xml::NodeKind;
using stxlib::xml::NodeRef;
using stxlib::xml::ReadMode;
using stxlib::xml::ReadResult;
using stxlib::xml::WriteOptions;
using stxlib::xml::Writer;

void require(const bool condition) {
    if (!condition) std::abort();
}

// FNV-1a over `count` bytes, from `state`: the outcome digest that the
// standalone run prints with --digest.
std::uint64_t mix_bytes(std::uint64_t state, const char* const bytes, const usize count) {
    for (usize index = 0; index < count; ++index) {
        state = (state ^ static_cast<unsigned char>(bytes[index])) * 0x100000001b3ULL;
    }
    return state;
}

// The same over the eight bytes of `word`, low byte first.
std::uint64_t mix_word(std::uint64_t state, const std::uint64_t word) {
    for (unsigned shift = 0; shift < 64U; shift += 8U) {
        state = (state ^ ((word >> shift) & 0xFFU)) * 0x100000001b3ULL;
    }
    return state;
}

constexpr std::uint64_t digest_start = 0xcbf29ce484222325ULL;

// Node by node in document order (see tests/xml_tests.cpp, same_document).
bool same_document(const Document& left, const Document& right) {
    if (left.node_count() != right.node_count()) return false;
    for (usize index = 0; index < left.node_count(); ++index) {
        const NodeRef node{static_cast<u32>(index)};
        if (left.kind(node) != right.kind(node)) return false;
        if (left.kind(node) == NodeKind::text) {
            if (left.text(node) != right.text(node)) return false;
            continue;
        }
        if (left.name(node) != right.name(node)) return false;
        if (left.child_count(node) != right.child_count(node)) return false;
        if (left.attribute_count(node) != right.attribute_count(node)) return false;
        for (usize attribute = 0; attribute < left.attribute_count(node); ++attribute) {
            if (left.attribute_name(node, attribute) != right.attribute_name(node, attribute)) return false;
            if (left.attribute_value(node, attribute) != right.attribute_value(node, attribute)) return false;
        }
    }
    return true;
}

Error write_document(const Document& document, const WriteOptions& options, const Limits& limits,
                     Utf8String& output) {
    Writer writer(output, options, limits);
    writer.copy(document, document.root());
    const Error error = writer.finish();
    return error;
}

// Checks one mode's promises and returns the digest of its outcome.
std::uint64_t check_mode(const View<char> input, const Limits& limits, const ReadMode mode) {
    const ReadResult result = stxlib::xml::read(input, limits, mode);
    if (result.failed()) {
        const stxlib::xml::ReadFailure& failure = *result.error();
        require(failure.position.byte_offset <= input.count());
        std::uint64_t digest = mix_word(digest_start, 1U);
        digest = mix_word(digest, static_cast<std::uint64_t>(failure.error));
        digest = mix_word(digest, static_cast<std::uint64_t>(failure.position.byte_offset));
        digest = mix_word(digest, static_cast<std::uint64_t>(failure.position.line));
        digest = mix_word(digest, static_cast<std::uint64_t>(failure.position.column));
        return digest;
    }
    WriteOptions options{};
    if (mode == ReadMode::lenient) {
        options.indent_spaces = 0;
        options.allow_mixed_content = true;
    }
    Utf8String written;
    require(write_document(*result.document(), options, limits, written) == Error::none);
    const View<char> written_bytes(written.view().data(), written.count());
    const ReadResult reread = stxlib::xml::read(written_bytes, limits, mode);
    require(reread.succeeded());
    require(same_document(*result.document(), *reread.document()));
    Utf8String rewritten;
    require(write_document(*reread.document(), options, limits, rewritten) == Error::none);
    require(rewritten == written);
    const std::uint64_t digest = mix_bytes(mix_word(digest_start, 2U), written.view().data(), written.count());
    return digest;
}

// Both modes of one input; the digest of both outcomes.
std::uint64_t fuzz_one(const std::uint8_t* const data, const std::size_t size) {
    Limits limits{};
    limits.maximum_input_bytes = static_cast<usize>(1) * 1024 * 1024;
    const char* const bytes = size == 0U ? nullptr : reinterpret_cast<const char*>(data);
    const View<char> input(bytes, size);
    const std::uint64_t strict = check_mode(input, limits, ReadMode::strict);
    const std::uint64_t lenient = check_mode(input, limits, ReadMode::lenient);
    const std::uint64_t digest = mix_word(mix_word(digest_start, strict), lenient);
    return digest;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static_cast<void>(fuzz_one(data, size));
    return 0;
}

#if defined(STXLIB_XML_FUZZ_STANDALONE)
namespace {

// One xorshift64 step: advances `state` and returns it.
std::uint64_t next_random(std::uint64_t& state) {
    state ^= state << 13U;
    state ^= state >> 7U;
    state ^= state << 17U;
    return state;
}

} // namespace

int main(const int argument_count, char** const arguments) {
    const bool digests = argument_count == 2 && std::strcmp(arguments[1], "--digest") == 0;
    if (argument_count > 1 && !digests) {
        std::fprintf(stderr, "usage: stxlib_xml_fuzz_standalone [--digest]\n");
        return 2;
    }
    std::uint64_t digest = digest_start;
    const std::array<std::string_view, 4> seeds{
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<dock_layout format=\"2\" application_version=\"1\">\n"
        "  <main_site>\n"
        "    <split id=\"1\" axis=\"horizontal\" ratio=\"0.25\">\n"
        "      <tool_stack id=\"2\" selected=\"0\"><panel id=\"tools.solution\"/></tool_stack>\n"
        "      <document_area id=\"3\"/>\n"
        "    </split>\n"
        "  </main_site>\n"
        "</dock_layout>\n",
        "<r a='&lt;&#65;&#x1F600;'>\n <!-- c -->\n <e>caf\xC3\xA9 &amp;</e><f/>\n</r>",
        "<?xml-stylesheet href=\"a\"?><!DOCTYPE svg [<!ENTITY e \"x\"><!-- [ ] -->]>"
        "<svg><style><![CDATA[a<b]]></style><text>Hi <tspan>there</tspan>!</text></svg>",
        "<?xml version=\"1.1\"?><!DOCTYPE svg [<!ENTITY ns \"http://e/\"><!ENTITY sp \"&#160;\">]>"
        "<svg xmlns=\"&ns;\"><t>a&sp;&ns;</t></svg>"};
    std::uint64_t state = 0x6a09e667f3bcc909ULL;
    for (usize run = 0; run < 100000; ++run) {
        const std::uint64_t run_draw = next_random(state);
        std::string input(seeds[run % seeds.size()]);
        const usize mutations = 1U + static_cast<usize>(run_draw % 8U);
        // Each mutation flips one bit of one byte.
        for (usize mutation = 0; mutation < mutations; ++mutation) {
            const std::uint64_t draw = next_random(state);
            if (input.empty()) continue;
            const usize offset = static_cast<usize>(draw % input.size());
            const char flipped_bit = static_cast<char>(1U << (draw % 8U));
            input[offset] = static_cast<char>(input[offset] ^ flipped_bit);
        }
        if (run % 5U == 0 && !input.empty()) {
            input.resize(static_cast<usize>(state % input.size()));
        } else if (run % 7U == 0) {
            input.insert(input.size() / 2U, static_cast<usize>(state % 512U), '<');
        }
        digest = mix_word(digest, fuzz_one(reinterpret_cast<const std::uint8_t*>(input.data()), input.size()));
        if (digests && run % 1000U == 999U) {
            std::printf("xml.flip.%03zu\t%016llx 1000\n", run / 1000U, static_cast<unsigned long long>(digest));
            digest = digest_start;
        }
    }
    return 0;
}
#endif
