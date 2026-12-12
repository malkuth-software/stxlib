// Tests of stxlib::xml's bounded forms (include/stxlib/xml.hpp, docs/XML.md):
// the sizing helpers, Storage's set-up refusals, every storage limit
// reached exactly and exceeded by one (with the failure's name and place),
// reuse after a failure, stale documents, located and unlocated storage,
// the pull walk, and the bounded writer (its full-buffer refusal and the
// byte-for-byte round trip through a Storage).
//
// Uses only the bounded API, so it builds and runs in a bounded-only build
// (STXLIB_XML_BOUNDED_ONLY) as in any other. That bounded reads and writes
// allocate nothing is proved on the objects, not here: the ctest
// stxlib_xml_bounded_surface (tools/object_surface/xml_bounded.toml) finds
// no allocator among the bounded core's leaves, and
// stxlib_xml_bounded_only_refuses_* show that a bounded-only consumer cannot
// name an allocating form. What this file shows at run time is the other
// half: a table exactly as large as a document needs is enough, and one
// entry less is that table's named failure, so no table ever grows.
// The equivalence with read() over a seeded mutation run is in
// xml_tests.cpp (allocating builds only).

#include "stxlib/xml.hpp"

#include "test_support.hpp"

#include <cstdio>
#include <string>
#include <string_view>

namespace {

using stxlib::TextView;
using stxlib::u32;
using stxlib::usize;
using stxlib::View;
using stxlib::xml::Document;
using stxlib::xml::ElementLocation;
using stxlib::xml::Error;
using stxlib::xml::Limits;
using stxlib::xml::NodeKind;
using stxlib::xml::NodeRef;
using stxlib::xml::ReadFailure;
using stxlib::xml::ReadMode;
using stxlib::xml::ReadResult;
using stxlib::xml::SetUp;
using stxlib::xml::Storage;
using stxlib::xml::StorageLimits;
using stxlib::xml::Walk;
using stxlib::xml::WalkEvent;
using stxlib::xml::WalkStep;
using stxlib::xml::WriteOptions;
using stxlib::xml::Writer;

// One block for every storage and writer here; each test takes what it
// needs from its start.
constexpr usize block_bytes = static_cast<usize>(256) * 1024;
alignas(stxlib::xml::storage_alignment) unsigned char block[block_bytes];

View<char> bytes_of(const std::string_view text) {
    const View<char> result(text.data(), text.size());
    return result;
}

std::string text_of(const TextView text) {
    std::string result(text.data(), text.count());
    return result;
}

StorageLimits limits_of(const u32 nodes, const u32 attributes, const usize arena, const u32 depth,
                        const usize entity = 0, const bool locations = false) {
    StorageLimits result{};
    result.maximum_nodes = nodes;
    result.maximum_attributes = attributes;
    result.maximum_arena_bytes = arena;
    result.maximum_depth = depth;
    result.maximum_entity_bytes = entity;
    result.locations = locations;
    return result;
}

Limits read_limits(const u32 depth) {
    Limits result{};
    result.maximum_depth = depth;
    return result;
}

Error error_of(const ReadResult& result) {
    const ReadFailure* const failure = result.error();
    if (failure == nullptr) return Error::none;
    return (*failure).error;
}

usize offset_of(const ReadResult& result) {
    const ReadFailure* const failure = result.error();
    if (failure == nullptr) return 0;
    return (*failure).position.byte_offset;
}

// Sets `storage` up on the shared block; false (and a failed check) when
// refused.
bool set_up(Storage& storage, const StorageLimits& limits) {
    const SetUp answer = storage.set_up(block, block_bytes, limits);
    CHECK(answer == SetUp::accepted);
    return answer == SetUp::accepted;
}

// Reads `text` into a fresh storage with `limits` and returns the error
// (none on success) and where.
Error bounded_error(const std::string_view text, const StorageLimits& limits, usize& offset,
                    const ReadMode mode = ReadMode::strict) {
    Storage storage{};
    if (!set_up(storage, limits)) return Error::storage_not_ready;
    const ReadResult result = storage.read(bytes_of(text), read_limits(limits.maximum_depth), mode);
    offset = offset_of(result);
    const Error error = error_of(result);
    return error;
}

void report(const char* const what, const Error expected, const Error got) {
    if (expected == got) return;
    std::fprintf(stderr, "%s: expected %s, got %s\n", what, text_of(stxlib::xml::error_name(expected)).c_str(),
                 text_of(stxlib::xml::error_name(got)).c_str());
}

// ---- sizing ------------------------------------------------------------------

constexpr StorageLimits example_limits{.maximum_nodes = 8,
                                       .maximum_attributes = 4,
                                       .maximum_arena_bytes = 100,
                                       .maximum_depth = 3,
                                       .maximum_entity_bytes = 0,
                                       .locations = false};
// Usable in a constant expression, so a block can be sized statically.
static_assert(stxlib::xml::storage_bytes(example_limits) > 0U);
static_assert(stxlib::xml::writer_storage_bytes(4, 64) > 64U);

constexpr usize rounded(const usize bytes) {
    const usize alignment = stxlib::xml::storage_alignment;
    const usize result = (bytes + alignment - 1U) / alignment * alignment;
    return result;
}

void sizing() {
    using stxlib::xml::storage_bytes;
    using stxlib::xml::detail::Attribute;
    using stxlib::xml::detail::Node;
    using stxlib::xml::detail::ReaderFrame;
    // The tables in storage_bytes()'s order, each rounded.
    const usize expected = rounded(8U * sizeof(Node)) + rounded(4U * sizeof(Attribute)) +
                           rounded(3U * sizeof(ReaderFrame)) + rounded(100U);
    CHECK(storage_bytes(example_limits) == expected);
    StorageLimits located = example_limits;
    located.locations = true;
    const usize with_locations = expected + rounded(8U * sizeof(ElementLocation)) +
                                 rounded(4U * sizeof(stxlib::xml::AttributeLocation));
    CHECK(storage_bytes(located) == with_locations);
    // Invalid limits and totals past usize are zero.
    CHECK(storage_bytes(limits_of(0, 0, 10, 1)) == 0U);
    CHECK(storage_bytes(limits_of(1, 0, 10, 0)) == 0U);
    CHECK(storage_bytes(limits_of(1, 0, 10, stxlib::xml::depth_ceiling + 1U)) == 0U);
    CHECK(storage_bytes(limits_of(1, 0, 10, stxlib::xml::depth_ceiling)) > 0U);
    CHECK(storage_bytes(limits_of(stxlib::u32_max, stxlib::u32_max, stxlib::usize_max, 1)) == 0U);
    CHECK(stxlib::xml::writer_storage_bytes(0, 10) == 0U);
    CHECK(stxlib::xml::writer_storage_bytes(stxlib::xml::depth_ceiling + 1U, 10) == 0U);
    CHECK(stxlib::xml::writer_storage_bytes(2, stxlib::usize_max) == 0U);
    CHECK(stxlib::xml::writer_storage_bytes(2, 10) == stxlib::xml::writer_frame_bytes(2) + 10U);
    // storage_limits_for: the documented bounds.
    Limits limits{};
    limits.maximum_input_bytes = 1000;
    limits.maximum_elements = 100;
    limits.maximum_attributes_per_element = 8;
    limits.maximum_depth = 7;
    limits.maximum_expansion_bytes = 50;
    const StorageLimits strict = stxlib::xml::storage_limits_for(limits, ReadMode::strict);
    CHECK(strict.maximum_nodes == 200U && strict.maximum_attributes == 250U);
    CHECK(strict.maximum_arena_bytes == 1000U && strict.maximum_depth == 7U);
    CHECK(strict.maximum_entity_bytes == 0U && strict.locations);
    const StorageLimits lenient = stxlib::xml::storage_limits_for(limits, ReadMode::lenient);
    CHECK(lenient.maximum_nodes == 300U && lenient.maximum_arena_bytes == 1050U);
    CHECK(lenient.maximum_entity_bytes == 1000U);
    CHECK(stxlib::xml::storage_bytes(lenient) > 0U);
}

// ---- set-up -----------------------------------------------------------------

void set_up_refusals() {
    const StorageLimits limits = limits_of(4, 2, 64, 4);
    const usize needed = stxlib::xml::storage_bytes(limits);
    {
        Storage storage{};
        CHECK(storage.set_up(block, block_bytes, limits_of(0, 0, 64, 4)) == SetUp::refused_invalid_limits);
        CHECK(storage.set_up(nullptr, block_bytes, limits) == SetUp::refused_too_small);
        CHECK(storage.set_up(block, needed - 1U, limits) == SetUp::refused_too_small);
        CHECK(storage.set_up(block + 1, needed + 1U, limits) == SetUp::refused_misaligned);
        CHECK(!storage.ready());
        // A refusal leaves it as it was: not set up, so a read is refused.
        const ReadResult early = storage.read(bytes_of("<a/>"), read_limits(4), ReadMode::strict);
        CHECK(error_of(early) == Error::storage_not_ready && offset_of(early) == 0U);
        CHECK(storage.set_up(block, needed, limits) == SetUp::accepted);
        CHECK(storage.ready() && storage.limits().maximum_nodes == 4U);
        CHECK(storage.set_up(block, needed, limits) == SetUp::refused_already_set_up);
    }
    CHECK(text_of(stxlib::xml::set_up_name(SetUp::refused_misaligned)) == "refused_misaligned");
    CHECK(text_of(stxlib::xml::error_name(Error::node_storage_exceeded)) == "node_storage_exceeded");
    CHECK(text_of(stxlib::xml::error_name(Error::generation_exhausted)) == "generation_exhausted");
    {
        // A read deeper than the storage's frame table is refused up front.
        Storage storage{};
        if (!set_up(storage, limits)) return;
        const ReadResult deeper = storage.read(bytes_of("<a/>"), read_limits(5), ReadMode::strict);
        CHECK(error_of(deeper) == Error::invalid_limits && offset_of(deeper) == 0U);
        const ReadResult zero = storage.read(bytes_of("<a/>"), read_limits(0), ReadMode::strict);
        CHECK(error_of(zero) == Error::invalid_limits);
    }
}

// ---- every limit, exactly and one past -------------------------------------

void node_limit() {
    // Three nodes: a, b, b.
    const std::string_view text = "<a><b/><b/></a>";
    usize offset = 0;
    CHECK(bounded_error(text, limits_of(3, 0, 64, 4), offset) == Error::none);
    // The second <b>'s node is refused just after its name.
    CHECK(bounded_error(text, limits_of(2, 0, 64, 4), offset) == Error::node_storage_exceeded);
    CHECK(offset == 9U);
    // A text node counts: a and its text.
    CHECK(bounded_error("<a>x</a>", limits_of(2, 0, 64, 4), offset) == Error::none);
    // The text node is made when its element ends, after "</a>".
    CHECK(bounded_error("<a>x</a>", limits_of(1, 0, 64, 4), offset) == Error::node_storage_exceeded);
    CHECK(offset == 8U);
}

void attribute_limit() {
    const std::string_view text = "<a x=\"1\" y=\"2\"/>";
    usize offset = 0;
    CHECK(bounded_error(text, limits_of(1, 2, 64, 4), offset) == Error::none);
    // y is refused once its value has been read.
    CHECK(bounded_error(text, limits_of(1, 1, 64, 4), offset) == Error::attribute_storage_exceeded);
    CHECK(offset == 14U);
    // Attributes count across elements.
    CHECK(bounded_error("<a x=\"1\"><b y=\"2\"/></a>", limits_of(2, 1, 64, 4), offset) ==
          Error::attribute_storage_exceeded);
    CHECK(bounded_error("<a x=\"1\"><b y=\"2\"/></a>", limits_of(2, 2, 64, 4), offset) == Error::none);
    // Zero attributes is a valid storage for documents without any.
    CHECK(bounded_error("<a/>", limits_of(1, 0, 64, 4), offset) == Error::none);
}

void arena_limit() {
    // "ab" and "cd": four bytes.
    const std::string_view text = "<ab>cd</ab>";
    usize offset = 0;
    CHECK(bounded_error(text, limits_of(2, 0, 4, 4), offset) == Error::none);
    // The 'd' is the fourth byte.
    CHECK(bounded_error(text, limits_of(2, 0, 3, 4), offset) == Error::arena_storage_exceeded);
    CHECK(offset == 5U);
    // Decoded, not written, bytes count: &amp; is one byte.
    CHECK(bounded_error("<a>&amp;</a>", limits_of(2, 0, 2, 4), offset) == Error::none);
    CHECK(bounded_error("<a>&amp;</a>", limits_of(2, 0, 1, 4), offset) == Error::arena_storage_exceeded);
    // Strict indentation is cut back, but it passes through the arena first.
    CHECK(bounded_error("<a>\n <b/></a>", limits_of(2, 0, 4, 4), offset) == Error::none);
    CHECK(bounded_error("<a>\n <b/></a>", limits_of(2, 0, 2, 4), offset) == Error::arena_storage_exceeded);
}

void depth_limit() {
    usize offset = 0;
    CHECK(bounded_error("<a><b/></a>", limits_of(4, 0, 64, 2), offset) == Error::none);
    CHECK(bounded_error("<a><b><c/></b></a>", limits_of(4, 0, 64, 2), offset) == Error::depth_exceeded);
    CHECK(offset == 6U);
    CHECK(bounded_error("<a><b><c/></b></a>", limits_of(4, 0, 64, 3), offset) == Error::none);
}

void entity_limit() {
    // One entity of three decoded bytes.
    const std::string_view text = "<!DOCTYPE r [<!ENTITY e \"xyz\">]><r>&e;</r>";
    usize offset = 0;
    CHECK(bounded_error(text, limits_of(2, 0, 64, 4, 3), offset, ReadMode::lenient) == Error::none);
    CHECK(bounded_error(text, limits_of(2, 0, 64, 4, 2), offset, ReadMode::lenient) ==
          Error::entity_storage_exceeded);
    // The 'z', the third byte of the value.
    CHECK(offset == 27U);
    CHECK(bounded_error(text, limits_of(2, 0, 64, 4, 0), offset, ReadMode::lenient) ==
          Error::entity_storage_exceeded);
    // Expansions go to the arena: r, then xyz.
    CHECK(bounded_error(text, limits_of(2, 0, 4, 4, 3), offset, ReadMode::lenient) == Error::none);
    CHECK(bounded_error(text, limits_of(2, 0, 3, 4, 3), offset, ReadMode::lenient) ==
          Error::arena_storage_exceeded);
}

// A storage sized by storage_limits_for holds what read() would accept.
void limits_for() {
    Limits limits{};
    limits.maximum_input_bytes = 512;
    limits.maximum_elements = 32;
    limits.maximum_attributes_per_element = 4;
    limits.maximum_depth = 8;
    const StorageLimits sized = stxlib::xml::storage_limits_for(limits, ReadMode::strict);
    CHECK(stxlib::xml::storage_bytes(sized) <= block_bytes);
    Storage storage{};
    if (!set_up(storage, sized)) return;
    const std::string_view text = "<r a=\"1\" b=\"2\"><e x=\"&lt;\">t</e><f/><g><h>deep</h></g></r>";
    const ReadResult result = storage.read(bytes_of(text), limits, ReadMode::strict);
    CHECK(result.succeeded());
    if (!result.succeeded()) return;
    const Document& document = *result.document();
    CHECK(document.borrowed() && document.current() && document.has_locations());
    // r, e, its text, f, g, h, its text.
    CHECK(document.element_count() == 5U && document.node_count() == 7U);
    CHECK(document.total_attribute_count() == 3U);
}

// ---- reuse, generations, stale documents ------------------------------------

void reuse_and_generations() {
    Storage storage{};
    if (!set_up(storage, limits_of(3, 1, 32, 4))) return;
    CHECK(storage.generation() == 0U);
    const ReadResult first = storage.read(bytes_of("<a k=\"v\">t</a>"), read_limits(4), ReadMode::strict);
    CHECK(first.succeeded() && storage.generation() == 1U);
    if (!first.succeeded()) return;
    const Document& first_document = *first.document();
    CHECK(first_document.current());
    CHECK(text_of(first_document.name(first_document.root())) == "a");
    CHECK(text_of(first_document.attribute_value(first_document.root(), 0)) == "v");

    // A failed read (four nodes) ends the earlier document too.
    const ReadResult failed = storage.read(bytes_of("<a><b/><c/><d/></a>"), read_limits(4), ReadMode::strict);
    CHECK(error_of(failed) == Error::node_storage_exceeded);
    CHECK(!first_document.current());
    CHECK(storage.generation() == 2U);

    // The storage is reused after the failure as after a success.
    const ReadResult second = storage.read(bytes_of("<x><y/></x>"), read_limits(4), ReadMode::strict);
    CHECK(second.succeeded());
    if (!second.succeeded()) return;
    const Document& second_document = *second.document();
    CHECK(second_document.current() && second_document.node_count() == 2U);
    CHECK(text_of(second_document.name(NodeRef{1})) == "y");

    // A moved document keeps its borrow; the moved-from one is empty.
    ReadResult third = storage.read(bytes_of("<m/>"), read_limits(4), ReadMode::strict);
    CHECK(!second_document.current());
    Document* const third_document = third.document();
    CHECK(third_document != nullptr);
    if (third_document == nullptr) return;
    Document moved(static_cast<Document&&>(*third_document));
    CHECK(moved.current() && moved.borrowed() && text_of(moved.name(moved.root())) == "m");
    CHECK(!(*third_document).borrowed() && (*third_document).current() && !(*third_document).has_root());

    // reset() ends it without a read.
    storage.reset();
    CHECK(!moved.current());
    CHECK(storage.generation() == 5U);
    // tests/death_tests.cpp (xml_stale_document): a query on a stale
    // document fails as a requirement.
}

void located_and_unlocated() {
    const std::string_view text = "<r>\n  <e a=\"x\"/>\n</r>";
    {
        Storage storage{};
        if (!set_up(storage, limits_of(2, 1, 32, 4, 0, true))) return;
        const ReadResult result = storage.read(bytes_of(text), read_limits(4), ReadMode::strict);
        CHECK(result.succeeded());
        if (!result.succeeded()) return;
        const Document& document = *result.document();
        CHECK(document.has_locations());
        const ElementLocation element = document.location(NodeRef{1});
        CHECK(element.start_offset == 6U && element.empty_element_tag && element.end_offset == 16U);
        const stxlib::xml::AttributeLocation attribute = document.attribute_location(NodeRef{1}, 0);
        CHECK(attribute.name_offset == 9U && attribute.value_offset == 12U && attribute.value_end == 13U);
        const ElementLocation root = document.location(document.root());
        CHECK(root.start_offset == 0U && root.end_offset == text.size());
    }
    {
        Storage storage{};
        if (!set_up(storage, limits_of(2, 1, 32, 4, 0, false))) return;
        const ReadResult result = storage.read(bytes_of(text), read_limits(4), ReadMode::strict);
        CHECK(result.succeeded());
        if (!result.succeeded()) return;
        CHECK(!(*result.document()).has_locations());
    }
}

// ---- the pull walk ------------------------------------------------------------

void walk() {
    Storage storage{};
    if (!set_up(storage, limits_of(8, 0, 32, 4))) return;
    const ReadResult result = storage.read(bytes_of("<a><b>t</b><c/></a>"), read_limits(4), ReadMode::strict);
    CHECK(result.succeeded());
    if (!result.succeeded()) return;
    const Document& document = *result.document();
    // Nodes: 0 a, 1 b, 2 t, 3 c.
    struct Expected final {
        WalkEvent event;
        u32 node;
        u32 depth;
    };
    const Expected whole[] = {
        {WalkEvent::start_element, 0, 1}, {WalkEvent::start_element, 1, 2}, {WalkEvent::text, 2, 3},
        {WalkEvent::end_element, 1, 2},   {WalkEvent::start_element, 3, 2}, {WalkEvent::end_element, 3, 2},
        {WalkEvent::end_element, 0, 1},   {WalkEvent::finished, 0, 0},      {WalkEvent::finished, 0, 0}};
    Walk full(document, document.root());
    for (const Expected& expected : whole) {
        const WalkStep step = full.next();
        CHECK(step.event == expected.event && step.node.index == expected.node && step.depth == expected.depth);
    }
    // A subtree stops at its own end, not at its sibling.
    Walk subtree(document, NodeRef{1});
    CHECK(subtree.next().event == WalkEvent::start_element);
    CHECK(subtree.next().event == WalkEvent::text);
    const WalkStep subtree_end = subtree.next();
    CHECK(subtree_end.event == WalkEvent::end_element && subtree_end.node.index == 1U);
    CHECK(subtree.next().event == WalkEvent::finished);
    // skip_content: b's text is passed over.
    Walk skipping(document, document.root());
    CHECK(skipping.next().event == WalkEvent::start_element);
    const WalkStep b_start = skipping.next();
    CHECK(b_start.event == WalkEvent::start_element && b_start.node.index == 1U);
    skipping.skip_content();
    const WalkStep b_end = skipping.next();
    CHECK(b_end.event == WalkEvent::end_element && b_end.node.index == 1U && b_end.depth == 2U);
    CHECK(skipping.next().node.index == 3U);
    // Parents.
    CHECK(!document.parent(document.root()).present());
    const stxlib::Optional<NodeRef> parent_of_text = document.parent(NodeRef{2});
    const stxlib::Optional<NodeRef> parent_of_b = document.parent(NodeRef{3});
    CHECK(parent_of_text.present() && (*parent_of_text.value()).index == 1U);
    CHECK(parent_of_b.present() && (*parent_of_b.value()).index == 0U);
    CHECK(document.kind(NodeRef{2}) == NodeKind::text);
}

// ---- the bounded writer -----------------------------------------------------------

// Writes a fixed sample (escapes in attributes and text, a CR, nesting, an
// empty element) into `memory`; returns the writer's finish().
Error write_sample(void* const memory, const usize bytes, std::string& text) {
    Writer writer(memory, bytes, WriteOptions{}, read_limits(8));
    writer.start_element(bytes_of("root"));
    writer.attribute(bytes_of("a"), bytes_of("x&y \"q\"\t\n"));
    writer.attribute(bytes_of("b"), bytes_of("2"));
    writer.start_element(bytes_of("item"));
    writer.text(bytes_of("1 < 2 & 3 > 2\r"));
    writer.end_element();
    writer.start_element(bytes_of("empty"));
    writer.end_element();
    writer.end_element();
    const Error error = writer.finish();
    text = text_of(writer.output());
    return error;
}

// Exercise every alignment of the eight-byte literal scan, including
// the tails. At a limit the old refusal order matters: storage fails on
// the byte that does not fit, while an attribute length names its quote.
void literal_boundaries() {
    for (usize size = 0; size <= 33; ++size) {
        const std::string prefix(size, 'x');
        const std::string attribute = "<a b='" + prefix + "y'/>";
        const std::string content = "<a>" + prefix + "y</a>";
        for (unsigned char& byte : block) { byte = 0xA5U; }
        Storage storage{};
        CHECK(storage.set_up(block, block_bytes, limits_of(4, 2, size + 2, 2, 0, true)) == SetUp::accepted);
        Limits limits = read_limits(2);
        limits.maximum_value_bytes = size;
        const ReadResult short_arena = storage.read(bytes_of(attribute), limits, ReadMode::strict);
        const ReadFailure* const arena_error = short_arena.error();
        CHECK(arena_error && (*arena_error).error == Error::arena_storage_exceeded &&
              (*arena_error).position.byte_offset == 6U + size);
        const ReadResult short_text = storage.read(bytes_of(content), limits, ReadMode::strict);
        const ReadFailure* const text_error = short_text.error();
        CHECK(text_error && (*text_error).error == Error::value_too_long &&
              (*text_error).position.byte_offset == 3U + size);
        const ReadResult complete = storage.read(bytes_of("<a b='" + prefix + "'/>"), limits, ReadMode::strict);
        CHECK(complete.succeeded());
        if (complete.succeeded()) {
            const Document& document = *complete.document();
            CHECK(text_of(document.attribute_value(document.root(), 0)) == prefix);
            CHECK(document.child_count(document.root()) == 0);
        }
    }
}

// These names have identical filter bits. Only the full comparison may
// reject a duplicate, and only among this element's own attributes.
void colliding_attributes() {
    Storage storage{};
    CHECK(storage.set_up(block, block_bytes / 2U, limits_of(8, 8, 256, 4)) == SetUp::accepted);
    const Limits limits = read_limits(4);
    const ReadResult good = storage.read(bytes_of("<a abcba='1' axcba='2'><b abcba='3'/></a>"),
                                         limits, ReadMode::strict);
    CHECK(good.succeeded());
    if (!good.succeeded()) { return; }
    const Document& document = *good.document();
    const stxlib::Optional<TextView> second = document.find_attribute(document.root(), "axcba");
    CHECK(second.present() && *second.value() == "2");
    const ReadResult bad = storage.read(bytes_of("<a abcba='1' axcba='2' abcba='3'/>"), limits, ReadMode::strict);
    CHECK(bad.error() && (*bad.error()).error == Error::duplicate_attribute);
    CHECK(!document.current());
    Writer writer(block + block_bytes / 2U, block_bytes / 2U, WriteOptions{}, limits);
    writer.start_element(bytes_of("a"));
    writer.attribute(bytes_of("abcba"), bytes_of("1"));
    writer.attribute(bytes_of("axcba"), bytes_of("2"));
    CHECK(writer.error() == Error::none);
    writer.attribute(bytes_of("abcba"), bytes_of("3"));
    CHECK(writer.error() == Error::duplicate_attribute);
}

void bounded_writer() {
    std::string sample;
    CHECK(write_sample(block, block_bytes, sample) == Error::none);
    const std::string expected = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                 "<root a=\"x&amp;y &quot;q&quot;&#9;&#10;\" b=\"2\">\n"
                                 "  <item>1 &lt; 2 &amp; 3 &gt; 2&#13;</item>\n"
                                 "  <empty/>\n"
                                 "</root>\n";
    CHECK(sample == expected);
    // Exactly the room the text needs is enough; one byte less is refused.
    const usize exact = stxlib::xml::writer_storage_bytes(8, expected.size());
    std::string fitted;
    CHECK(write_sample(block, exact, fitted) == Error::none);
    CHECK(fitted == expected);
    std::string short_text;
    const Error refused = write_sample(block, exact - 1U, short_text);
    report("output exact - 1", Error::output_storage_exceeded, refused);
    CHECK(refused == Error::output_storage_exceeded);
    // Whole pieces only: what was written is a prefix, never a cut piece.
    CHECK(short_text.size() < expected.size() && expected.compare(0, short_text.size(), short_text) == 0);

    // The block: misaligned, too small for the frames, or null.
    std::string unused;
    CHECK(write_sample(block + 1, exact, unused) == Error::storage_not_ready);
    CHECK(write_sample(block, stxlib::xml::writer_frame_bytes(8) - 1U, unused) == Error::storage_not_ready);
    CHECK(write_sample(nullptr, exact, unused) == Error::storage_not_ready);
    // Invalid limits are reported before the block.
    Writer invalid(nullptr, 0, WriteOptions{}, read_limits(0));
    invalid.start_element(bytes_of("a"));
    CHECK(invalid.finish() == Error::invalid_limits);

    // Duplicate attributes are found in the output itself.
    Writer duplicate(block, block_bytes, WriteOptions{}, read_limits(4));
    duplicate.start_element(bytes_of("a"));
    duplicate.attribute(bytes_of("ab"), bytes_of("1"));
    duplicate.attribute(bytes_of("a"), bytes_of("a=\"b"));
    duplicate.attribute(bytes_of("b"), bytes_of("2"));
    CHECK(duplicate.error() == Error::none);
    duplicate.attribute(bytes_of("a"), bytes_of("3"));
    CHECK(duplicate.error() == Error::duplicate_attribute);
}

// Read through a Storage and copied through a bounded writer, a written
// document comes back byte for byte: the strict indented form and the
// lenient compact form.
void bounded_round_trip() {
    // Half the block for the storage, half for the writer.
    const usize half = block_bytes / 2U;
    unsigned char* const writer_block = block + half;
    std::string written;
    CHECK(write_sample(writer_block, half, written) == Error::none);
    {
        Storage storage{};
        const StorageLimits limits = limits_of(16, 8, 256, 8, 0, true);
        CHECK(stxlib::xml::storage_bytes(limits) <= half);
        if (storage.set_up(block, half, limits) != SetUp::accepted) {
            CHECK(false);
            return;
        }
        const ReadResult result = storage.read(bytes_of(written), read_limits(8), ReadMode::strict);
        CHECK(result.succeeded());
        if (!result.succeeded()) return;
        const Document& document = *result.document();
        Writer copier(writer_block, half, WriteOptions{}, read_limits(8));
        copier.copy(document, document.root());
        CHECK(copier.finish() == Error::none);
        CHECK(text_of(copier.output()) == written);
    }
    {
        // Lenient, mixed content, compact.
        const std::string_view mixed = "<p>a <b>bold</b> and <i>it</i>.</p>";
        Storage storage{};
        if (storage.set_up(block, half, limits_of(16, 0, 64, 4)) != SetUp::accepted) {
            CHECK(false);
            return;
        }
        const ReadResult result = storage.read(bytes_of(mixed), read_limits(4), ReadMode::lenient);
        CHECK(result.succeeded());
        if (!result.succeeded()) return;
        WriteOptions compact{};
        compact.indent_spaces = 0;
        compact.declaration = false;
        compact.allow_mixed_content = true;
        Writer copier(writer_block, half, compact, read_limits(4));
        copier.copy(*result.document(), (*result.document()).root());
        CHECK(copier.finish() == Error::none);
        CHECK(text_of(copier.output()) == mixed);
    }
}

} // namespace

int main() {
    sizing();
    set_up_refusals();
    node_limit();
    attribute_limit();
    arena_limit();
    depth_limit();
    entity_limit();
    limits_for();
    reuse_and_generations();
    located_and_unlocated();
    walk();
    literal_boundaries();
    colliding_attributes();
    bounded_writer();
    bounded_round_trip();
    return stxlib_tests::finish("xml_bounded");
}
