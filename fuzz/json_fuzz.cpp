// stxlib::json's reader core under libFuzzer, in the pattern of
// xml_fuzz.cpp. Each input is read four ways: with the selected and the
// scalar kernels, each refusing and keeping repeated names. Then:
// - the two kernel sets must agree exactly: the same failure at the same
//   position, or the same tape (every node's kind, flags, links and text);
// - a refused read must name a position inside the input, and never
//   internal (the node bound held);
// - an accepted document must write (JsonWriter::copy), the text must read
//   back to the same tape, and writing that must give the same bytes;
// - every number must answer number() without fault, and an integer()
//   within 2^53 must equal its number().
// Any broken promise traps.
//
// Build: STXLIB_JSON_FUZZ=ON with Clang (-fsanitize=fuzzer); see
// CMakeLists.txt. With STXLIB_JSON_FUZZ_STANDALONE the same entry runs from
// a main of its own over seeded mutations of a small corpus (ctest
// stxlib_json_fuzz_standalone).
// Run: stxlib_json_fuzz corpus/ -max_len=65536.

#include "stxlib/json.hpp"
#include "stxlib/text.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#if defined(STXLIB_JSON_FUZZ_STANDALONE)
#include <array>
#include <string>
#include <string_view>
#endif

namespace {

using stxlib::i64;
using stxlib::JsonDocument;
using stxlib::JsonDuplicates;
using stxlib::JsonError;
using stxlib::JsonFailure;
using stxlib::JsonLimits;
using stxlib::JsonOptions;
using stxlib::JsonReadResult;
using stxlib::JsonRef;
using stxlib::JsonScan;
using stxlib::Optional;
using stxlib::u32;
using stxlib::Utf8String;
using stxlib::usize;
using stxlib::View;
using stxlib::detail::JsonNode;
using stxlib::detail::JsonNodeKind;

void require(const bool condition) {
    if (!condition) std::abort();
}

bool same_tape(const JsonDocument& left, const JsonDocument& right) {
    const View<JsonNode> left_nodes = left.nodes();
    const View<JsonNode> right_nodes = right.nodes();
    if (left_nodes.count() != right_nodes.count()) return false;
    for (usize index = 0; index < left_nodes.count(); ++index) {
        const JsonNode& a = left_nodes[index];
        const JsonNode& b = right_nodes[index];
        if (a.kind != b.kind || a.flags != b.flags || a.next != b.next) return false;
        if (left.node_text(a) != right.node_text(b)) return false;
        const bool container = a.kind == JsonNodeKind::array || a.kind == JsonNodeKind::object;
        if (container && (a.offset != b.offset || a.bytes != b.bytes)) return false;
    }
    return true;
}

bool same_outcome(const JsonReadResult& left, const JsonReadResult& right) {
    if (left.succeeded() != right.succeeded()) return false;
    if (!left.succeeded()) {
        const JsonFailure& a = *left.failure();
        const JsonFailure& b = *right.failure();
        return a.error == b.error && a.position.byte_offset == b.position.byte_offset &&
               a.position.line == b.position.line && a.position.column == b.position.column;
    }
    return same_tape(*left.document(), *right.document());
}

Utf8String written(const JsonDocument& document) {
    Utf8String text;
    stxlib::JsonWriter writer(text);
    writer.copy(document, document.root());
    require(writer.status().succeeded());
    return text;
}

void check_numbers(const JsonDocument& document) {
    const View<JsonNode> nodes = document.nodes();
    for (usize index = 0; index < nodes.count(); ++index) {
        if (nodes[index].kind != JsonNodeKind::number) continue;
        const JsonRef value{static_cast<u32>(index)};
        const Optional<double> real = document.number(value);
        const Optional<i64> whole = document.integer(value);
        if (whole.present() && *whole.value() >= -(i64{1} << 53) && *whole.value() <= (i64{1} << 53)) {
            require(real.present() && *real.value() == static_cast<double>(*whole.value()));
        }
    }
}

void check(const View<char> input, const JsonDuplicates duplicates) {
    JsonLimits limits{};
    limits.input_bytes = static_cast<usize>(1) * 1024 * 1024;
    JsonOptions selected{};
    selected.duplicates = duplicates;
    JsonOptions scalar = selected;
    scalar.scan = JsonScan::scalar;
    const JsonReadResult fast = JsonDocument::read(input, limits, selected);
    const JsonReadResult reference = JsonDocument::read(input, limits, scalar);
    require(same_outcome(fast, reference));
    if (!fast.succeeded()) {
        require((*fast.failure()).position.byte_offset <= input.count());
        require((*fast.failure()).error != JsonError::internal);
        return;
    }
    const JsonDocument& document = *fast.document();
    check_numbers(document);
    const Utf8String text = written(document);
    const View<char> again_bytes(text.view().data(), text.view().count());
    const JsonReadResult again = JsonDocument::read(again_bytes, limits, selected);
    require(again.succeeded());
    require(same_tape(document, *again.document()));
    const Utf8String rewritten = written(*again.document());
    require(rewritten.view() == text.view());
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const char* const bytes = size == 0U ? "" : reinterpret_cast<const char*>(data);
    const View<char> input(bytes, size);
    check(input, JsonDuplicates::refuse);
    check(input, JsonDuplicates::keep);
    return 0;
}

#if defined(STXLIB_JSON_FUZZ_STANDALONE)
namespace {

// One xorshift64 step: advances `state` and returns it.
std::uint64_t next_random(std::uint64_t& state) {
    state ^= state << 13U;
    state ^= state >> 7U;
    state ^= state << 17U;
    return state;
}

} // namespace

int main() {
    const std::array<std::string_view, 8> seeds{{
        "{\"a\":[1,2.5e-3,true,false,null],\"b\":{\"c\":\"d\\u00e9\\n\"}}",
        "[\"\\uD834\\uDD1E\",\"caf\xC3\xA9\",-0,1e400,123456789012345678901234567890]",
        "{\"k0\":0,\"k1\":1,\"k2\":2,\"k3\":3,\"k4\":4,\"k5\":5,\"k6\":6,\"k7\":7,\"k8\":8,\"k9\":9}",
        "[[[[[[[[[[]]]]]]]]]]",
        "\"0123456789abcdef0123456789abcdef\\\"\\\\\\/\\b\\f\\n\\r\\t\"",
        "{\"\":{\"\":{\"\":[]}}}",
        "  [ 1 , { \"x\" : [ ] } ]  ",
        "[0.1,1E+2,-1e-2,0e0,9007199254740993]",
    }};
    std::uint64_t state = 0x243F6A8885A308D3U;
    for (const std::string_view seed : seeds) {
        LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(seed.data()), seed.size());
        for (int round = 0; round < 4000; ++round) {
            std::string mutated(seed);
            const std::uint64_t edits = 1U + next_random(state) % 4U;
            for (std::uint64_t edit = 0U; edit < edits; ++edit) {
                const std::uint64_t choice = next_random(state);
                const std::size_t at = mutated.empty() ? 0U : static_cast<std::size_t>(choice % mutated.size());
                switch ((choice >> 32U) % 4U) {
                case 0U:
                    if (!mutated.empty()) mutated[at] = static_cast<char>(next_random(state) & 0xFFU);
                    break;
                case 1U:
                    if (!mutated.empty()) mutated.erase(at, 1U);
                    break;
                case 2U: {
                    const char structural[] = "[]{}\":,\\0eE.-+ \x80\xC3";
                    mutated.insert(at, 1U, structural[next_random(state) % (sizeof(structural) - 1U)]);
                    break;
                }
                default:
                    if (!mutated.empty()) mutated.insert(at, mutated.substr(at, 1U + next_random(state) % 8U));
                    break;
                }
            }
            LLVMFuzzerTestOneInput(reinterpret_cast<const std::uint8_t*>(mutated.data()), mutated.size());
        }
    }
    return 0;
}
#endif
