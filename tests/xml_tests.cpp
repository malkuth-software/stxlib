// Tests of stxlib::xml (include/stxlib/xml.hpp), moved with the reader and
// writer from GUI.Forms' tests/xml_tests.cpp (J8): conformance, the strict
// refusals, truncation, positions, every limit, the writer's documented
// form and refusals, the lenient mode's five relaxations and its bounds, the
// compact mixed-content writer, the recorded locations, deep trees at the
// depth ceiling, and a seeded mutation run in both modes (no crash, a
// position never past the input, every accepted document writes and reads
// back to the same document and the same bytes, and a Storage sized by
// storage_limits_for gives what read() gives: the same document with the
// same locations, or the same failure at the same place). The bounded
// forms' own tests are tests/xml_bounded_tests.cpp.

#include "stxlib/text.hpp"
#include "stxlib/xml.hpp"

#include "test_support.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace {

using stxlib::OperationResult;
using stxlib::Optional;
using stxlib::TextView;
using stxlib::u32;
using stxlib::Utf8String;
using stxlib::usize;
using stxlib::View;
using stxlib::xml::AttributeLocation;
using stxlib::xml::Document;
using stxlib::xml::ElementLocation;
using stxlib::xml::Error;
using stxlib::xml::Limits;
using stxlib::xml::NodeKind;
using stxlib::xml::NodeRef;
using stxlib::xml::ReadFailure;
using stxlib::xml::ReadMode;
using stxlib::xml::ReadResult;
using stxlib::xml::SourcePosition;
using stxlib::xml::Storage;
using stxlib::xml::StorageLimits;
using stxlib::xml::WriteOptions;
using stxlib::xml::Writer;

View<char> bytes_of(const std::string_view text) {
    const View<char> result(text.data(), text.size());
    return result;
}

std::string text_of(const TextView text) {
    std::string result(text.data(), text.count());
    return result;
}

ReadResult read_text(const std::string_view text, const Limits& limits = Limits{},
                     const ReadMode mode = ReadMode::strict) {
    ReadResult result = stxlib::xml::read(bytes_of(text), limits, mode);
    return result;
}

Error error_of(const ReadResult& result) {
    const ReadFailure* const failure = result.error();
    if (failure == nullptr) return Error::none;
    return (*failure).error;
}

SourcePosition position_of(const ReadResult& result) {
    const ReadFailure* const failure = result.error();
    if (failure == nullptr) return SourcePosition{};
    return (*failure).position;
}

void require_error(const std::string_view text, const Error expected, const char* const what,
                   const Limits& limits = Limits{}, const ReadMode mode = ReadMode::strict) {
    const ReadResult result = read_text(text, limits, mode);
    const Error got = error_of(result);
    if (got != expected) {
        std::fprintf(stderr, "%s: expected %s, got %s\n", what, text_of(stxlib::xml::error_name(expected)).c_str(),
                     text_of(stxlib::xml::error_name(got)).c_str());
    }
    CHECK(got == expected);
}

bool reads(const std::string_view text, const Limits& limits = Limits{}, const ReadMode mode = ReadMode::strict) {
    const ReadResult result = read_text(text, limits, mode);
    return result.succeeded();
}

// The element children of `element`, in order (text nodes skipped).
std::array<NodeRef, 8> element_children(const Document& document, const NodeRef element, usize& count) {
    std::array<NodeRef, 8> found{};
    count = 0;
    Optional<NodeRef> child = document.first_child(element);
    while (child.present()) {
        const NodeRef node = *child.value();
        if (document.is_element(node) && count < found.size()) {
            found[count] = node;
            ++count;
        }
        child = document.next_sibling(node);
    }
    return found;
}

// The text of a strict element: its one text node, or empty.
std::string element_text(const Document& document, const NodeRef element) {
    const Optional<NodeRef> child = document.first_child(element);
    if (child.absent()) return std::string();
    const NodeRef node = *child.value();
    if (document.is_element(node)) return std::string();
    return text_of(document.text(node));
}

std::string attribute(const Document& document, const NodeRef element, const TextView name) {
    const Optional<TextView> found = document.find_attribute(element, name);
    if (found.absent()) return "<absent>";
    return text_of(*found.value());
}

// Two documents are the same when their node sequences (document order)
// agree in kind, name or text, attributes and content count: the pre-order
// sequence with each element's content count determines the tree.
bool same_document(const Document& left, const Document& right) {
    if (left.node_count() != right.node_count()) return false;
    for (usize index = 0; index < left.node_count(); ++index) {
        const NodeRef node{static_cast<u32>(index)};
        if (left.kind(node) != right.kind(node)) return false;
        if (left.kind(node) == NodeKind::text) {
            if (!(left.text(node) == right.text(node))) return false;
            continue;
        }
        if (!(left.name(node) == right.name(node))) return false;
        if (left.child_count(node) != right.child_count(node)) return false;
        if (left.attribute_count(node) != right.attribute_count(node)) return false;
        for (usize attribute_index = 0; attribute_index < left.attribute_count(node); ++attribute_index) {
            if (!(left.attribute_name(node, attribute_index) == right.attribute_name(node, attribute_index))) {
                return false;
            }
            if (!(left.attribute_value(node, attribute_index) == right.attribute_value(node, attribute_index))) {
                return false;
            }
        }
    }
    return true;
}

// Writes `document` with Writer::copy; the error is returned and the text
// left in `text`.
Error write_document(const Document& document, const WriteOptions& options, const Limits& limits,
                     std::string& text) {
    Utf8String output;
    Writer writer(output, options, limits);
    writer.copy(document, document.root());
    const Error error = writer.finish();
    text = text_of(output.view());
    return error;
}

void conformance() {
    {
        const ReadResult result = read_text("<a/>");
        CHECK(result.succeeded());
        const Document& document = *result.document();
        CHECK(text_of(document.name(document.root())) == "a");
        CHECK(document.attribute_count(document.root()) == 0);
        CHECK(document.child_count(document.root()) == 0);
    }
    CHECK(reads("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<root/>"));
    CHECK(reads("<?xml version='1.0' encoding='utf-8' standalone='yes' ?><r/>"));
    CHECK(reads("\xEF\xBB\xBF<?xml version=\"1.0\"?><r/>"));
    {
        const ReadResult result = read_text("<e a=\"1\" b='two' c = \"x&amp;y\" d=\"&lt;&gt;&apos;&quot;\"/>");
        CHECK(result.succeeded());
        const Document& document = *result.document();
        const NodeRef root = document.root();
        CHECK(document.attribute_count(root) == 4);
        CHECK(text_of(document.attribute_name(root, 0)) == "a");
        CHECK(text_of(document.attribute_name(root, 3)) == "d");
        CHECK(attribute(document, root, "b") == "two");
        CHECK(attribute(document, root, "c") == "x&y");
        CHECK(attribute(document, root, "d") == "<>'\"");
        CHECK(attribute(document, root, "z") == "<absent>");
    }
    {
        const ReadResult result = read_text("<e v=\"&#65;&#x42;&#x00043;&#x1F600;&#233;\">&#x3C;b&#62;</e>");
        CHECK(result.succeeded());
        const Document& document = *result.document();
        CHECK(attribute(document, document.root(), "v") == "ABC\xF0\x9F\x98\x80\xC3\xA9");
        CHECK(element_text(document, document.root()) == "<b>");
    }
    {
        const ReadResult result = read_text("<e v=\"a\tb\nc\r\nd\rf&#10;g&#9;h\">x\r\ny\rz</e>");
        CHECK(result.succeeded());
        const Document& document = *result.document();
        CHECK(attribute(document, document.root(), "v") == "a b c d f\ng\th");
        CHECK(element_text(document, document.root()) == "x\ny\nz");
    }
    {
        const ReadResult result = read_text(
            "<root>\n  <!-- a comment -->\n  <child id=\"1\">text one</child>\n"
            "  <child id=\"2\"><leaf/></child>\n  <space>  </space>\n</root>\n<!-- trailing -->\n");
        CHECK(result.succeeded());
        const Document& document = *result.document();
        usize count = 0;
        const std::array<NodeRef, 8> children = element_children(document, document.root(), count);
        CHECK(count == 3);
        CHECK(document.child_count(document.root()) == 3); // indentation dropped
        CHECK(element_text(document, children[0]) == "text one");
        usize grandchildren = 0;
        const std::array<NodeRef, 8> leaf = element_children(document, children[1], grandchildren);
        CHECK(grandchildren == 1 && text_of(document.name(leaf[0])) == "leaf");
        CHECK(element_text(document, children[2]) == "  ");
    }
    {
        const ReadResult result = read_text("<dock:layout xmlns:dock=\"urn:x\" _a.b-c=\"1\" \xC3\xA9t\xC3\xA9=\"2\"/>");
        CHECK(result.succeeded());
        const Document& document = *result.document();
        CHECK(text_of(document.name(document.root())) == "dock:layout");
        CHECK(attribute(document, document.root(), "xmlns:dock") == "urn:x");
        CHECK(attribute(document, document.root(), "\xC3\xA9t\xC3\xA9") == "2");
    }
    {
        const ReadResult result = read_text("<e>a<!-- x -->b</e>");
        CHECK(result.succeeded() && element_text(*result.document(), (*result.document()).root()) == "ab");
    }
    CHECK(reads("<e><!----></e>"));
    CHECK(reads("<e  a=\"1\" ></e  >"));
    {
        const ReadResult result = read_text("<e>a > b ]] c</e>");
        CHECK(result.succeeded() && element_text(*result.document(), (*result.document()).root()) == "a > b ]] c");
    }
}

void malformed() {
    require_error("", Error::missing_root_element, "empty input");
    require_error("   \n", Error::missing_root_element, "whitespace only");
    require_error("<a>", Error::unexpected_end, "unclosed root");
    require_error("<a></b>", Error::mismatched_end_tag, "mismatched end tag");
    require_error("<a><b></a></b>", Error::mismatched_end_tag, "crossed tags");
    require_error("<a/><b/>", Error::content_after_root, "two roots");
    require_error("<a/>text", Error::content_after_root, "text after root");
    require_error("text<a/>", Error::syntax_error, "text before root");
    require_error("<a>x<b/></a>", Error::mixed_content, "text before a child");
    require_error("<a><b/>x</a>", Error::mixed_content, "text after a child");
    require_error("<a b=\"1\" b=\"2\"/>", Error::duplicate_attribute, "duplicate attribute");
    require_error("<a b=\"1\"c=\"2\"/>", Error::syntax_error, "attributes without space");
    require_error("<a b=1/>", Error::syntax_error, "unquoted attribute");
    require_error("<a b=\"<\"/>", Error::syntax_error, "< in attribute");
    require_error("<a b/>", Error::syntax_error, "attribute without value");
    require_error("<1a/>", Error::invalid_name, "digit cannot start a name");
    require_error("< a/>", Error::invalid_name, "space before the name");
    require_error("<a>]]></a>", Error::syntax_error, "]]> in text");
    require_error("<a>&foo;</a>", Error::unknown_entity, "unknown entity");
    require_error("<a>&nbsp;</a>", Error::unknown_entity, "HTML entity");
    require_error("<a>&amp</a>", Error::unknown_entity, "entity without semicolon");
    require_error("<a>& b</a>", Error::syntax_error, "bare ampersand");
    require_error("<a>&#0;</a>", Error::invalid_character_reference, "reference to NUL");
    require_error("<a>&#xD800;</a>", Error::invalid_character_reference, "reference to a surrogate");
    require_error("<a>&#x110000;</a>", Error::invalid_character_reference, "reference above U+10FFFF");
    require_error("<a>&#99999999999999999999;</a>", Error::invalid_character_reference, "overlong reference");
    require_error("<a>&#;</a>", Error::invalid_character_reference, "reference without digits");
    require_error("<a>&#x41</a>", Error::invalid_character_reference, "reference without semicolon");
    require_error("<a>\xC0\x80</a>", Error::invalid_utf8, "overlong NUL");
    require_error("<a>\xE0\x80\xAF</a>", Error::invalid_utf8, "overlong slash");
    require_error("<a>\xED\xA0\x80</a>", Error::invalid_utf8, "encoded surrogate");
    require_error("<a>\xF4\x90\x80\x80</a>", Error::invalid_utf8, "above U+10FFFF");
    require_error("<a>\xF5\x80\x80\x80</a>", Error::invalid_utf8, "invalid lead byte");
    require_error("<a>\x80</a>", Error::invalid_utf8, "lone continuation byte");
    require_error("<a>\xE2\x82</a>", Error::invalid_utf8, "truncated sequence");
    require_error("<a>\xE9t\xE9</a>", Error::invalid_utf8, "Latin-1 text without a byte order mark");
    require_error("<a v=\"\xFF\"/>", Error::invalid_utf8, "invalid UTF-8 in an attribute");
    require_error("<\xC3\x28/>", Error::invalid_utf8, "invalid UTF-8 in a name");
    require_error("<a>\x01</a>", Error::invalid_character, "control character");
    require_error("<a>\xEF\xBF\xBE</a>", Error::invalid_character, "U+FFFE");
    require_error(std::string_view("\xFE\xFF\x00<\x00" "a\x00/\x00>", 10), Error::unsupported_encoding, "UTF-16 BE mark");
    require_error(std::string_view("<\0a\0/\0>\0", 8), Error::unsupported_encoding, "UTF-16 LE text");
    require_error("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><a/>", Error::unsupported_encoding, "declared Latin-1");
    require_error("<?xml version=\"1.1\"?><a/>", Error::invalid_declaration, "XML 1.1");
    require_error("<?xml encoding=\"UTF-8\"?><a/>", Error::invalid_declaration, "declaration without version");
    require_error("<?xml version=\"1.0\" standalone=\"maybe\"?><a/>", Error::invalid_declaration, "bad standalone");
    require_error("<?xml version=\"1.0\"", Error::unexpected_end, "truncated declaration");
    require_error(" <?xml version=\"1.0\"?><a/>", Error::processing_instruction_refused, "declaration not at the start");
    require_error("<!DOCTYPE a [<!ENTITY e \"x\">]><a>&e;</a>", Error::doctype_refused, "DTD present");
    require_error("<!DOCTYPE a SYSTEM \"http://example.invalid/a.dtd\"><a/>", Error::doctype_refused, "external DTD");
    require_error("<a><!DOCTYPE b></a>", Error::doctype_refused, "DTD inside content");
    require_error("<?xml-stylesheet href=\"a\"?><a/>", Error::processing_instruction_refused, "PI in prolog");
    require_error("<a><?target data?></a>", Error::processing_instruction_refused, "PI in content");
    require_error("<a/><?target?>", Error::processing_instruction_refused, "PI after root");
    require_error("<a><![CDATA[x]]></a>", Error::cdata_refused, "CDATA section");
    require_error("<a><!ELEMENT a ANY></a>", Error::syntax_error, "markup declaration in content");
    require_error("<a><!-- a -- b --></a>", Error::invalid_comment, "double hyphen in comment");
    require_error("<a><!-- a ---></a>", Error::invalid_comment, "comment ending in three hyphens");
    require_error("<a><!-- open", Error::unexpected_end, "unterminated comment");
}

// Every proper prefix of a well-formed document that ends inside its root
// element is refused, in both modes, and none of them may crash.
void truncation() {
    const std::string document =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<layout format=\"2\" name=\"caf\xC3\xA9 &amp; bar\">\n"
        "  <!-- comment -->\n"
        "  <split ratio=\"0.25\"><stack id=\"7\">&#x1F600; text</stack><empty/></split>\n"
        "</layout>\n";
    CHECK(reads(document));
    const usize root_end = document.rfind('>') + 1U;
    for (usize length = 0; length < root_end; ++length) {
        const std::string_view prefix(document.data(), length);
        CHECK(!reads(prefix));
        CHECK(!reads(prefix, Limits{}, ReadMode::lenient));
    }
    CHECK(reads(std::string_view(document.data(), root_end)));
}

void positions() {
    const ReadResult result = read_text("<a>\n  <b>\n  caf\xC3\xA9 &bad;</b></a>");
    CHECK(error_of(result) == Error::unknown_entity);
    CHECK(position_of(result).line == 3);
    CHECK(position_of(result).column == 8); // scalar values, not bytes
    CHECK(position_of(result).byte_offset == 18);
    const ReadResult crlf = read_text("<a>\r\n\r\n<b></c></a>");
    CHECK(position_of(crlf).line == 3 && position_of(crlf).column == 4);
    const ReadResult first = read_text("x");
    CHECK(position_of(first).line == 1 && position_of(first).column == 1);
    const ReadResult success = read_text("<a/>");
    CHECK(success.succeeded() && success.error() == nullptr);
}

std::string repeated(const std::string_view text, const usize count) {
    std::string result;
    for (usize index = 0; index < count; ++index) result.append(text);
    return result;
}

void limits() {
    Limits input{};
    input.maximum_input_bytes = 8;
    CHECK(reads("<abcde/>", input));
    require_error("<abcdef/>", Error::input_too_large, "input over its limit", input);

    Limits depth{};
    depth.maximum_depth = 3;
    CHECK(reads("<a><b><c/></b></a>", depth));
    require_error("<a><b><c><d/></c></b></a>", Error::depth_exceeded, "depth over its limit", depth);
    require_error(repeated("<a>", 65) + repeated("</a>", 65), Error::depth_exceeded, "default depth limit of 64");

    Limits bad_depth{};
    bad_depth.maximum_depth = 0;
    require_error("<a/>", Error::invalid_limits, "zero depth limit", bad_depth);
    bad_depth.maximum_depth = stxlib::xml::depth_ceiling + 1U;
    require_error("<a/>", Error::invalid_limits, "depth limit above the ceiling", bad_depth);

    Limits elements{};
    elements.maximum_elements = 3;
    CHECK(reads("<a><b/><c/></a>", elements));
    require_error("<a><b/><c/><d/></a>", Error::element_limit_exceeded, "elements over their limit", elements);

    Limits attributes{};
    attributes.maximum_attributes_per_element = 2;
    CHECK(reads("<a x=\"1\" y=\"2\"/>", attributes));
    require_error("<a x=\"1\" y=\"2\" z=\"3\"/>", Error::attribute_limit_exceeded, "attributes over", attributes);

    Limits names{};
    names.maximum_name_bytes = 4;
    CHECK(reads("<abcd efgh=\"\"/>", names));
    require_error("<abcde/>", Error::name_too_long, "element name over its limit", names);
    require_error("<a efghi=\"\"/>", Error::name_too_long, "attribute name over its limit", names);
    require_error("<abcd></abcde>", Error::name_too_long, "end tag name over its limit", names);

    Limits values{};
    values.maximum_value_bytes = 4;
    CHECK(reads("<a v=\"&amp;bcd\">wxyz<!--1234--></a>", values));
    require_error("<a v=\"abcde\"/>", Error::value_too_long, "attribute over its limit", values);
    require_error("<a>abcde</a>", Error::value_too_long, "text over its limit", values);
    require_error("<a>abcd&amp;</a>", Error::value_too_long, "text over its limit by a reference", values);
    require_error("<a>ab<!---->cde</a>", Error::value_too_long, "text across a comment", values);
    require_error("<a><!--12345--></a>", Error::value_too_long, "comment over its limit", values);
    require_error("<a>\xF0\x9F\x98\x80" "a</a>", Error::value_too_long, "a multi-byte character crossing", values);
}

// A writer may be handed a view of the string it appends to. The input
// must remain readable if adding markup relocates that string.
void writer_output_input() {
    Utf8String output;
    const std::string name(64, 'a');
    for (unsigned i = 0; i < 64; ++i) CHECK(!output.append_code_point(U'a').failed());
    WriteOptions options{};
    options.declaration = false;
    options.indent_spaces = 0;
    options.allow_mixed_content = true;
    Writer writer(output, options, Limits{});
    const TextView held = output.view();
    writer.start_element(View<char>(held.data(), held.count()));
    writer.end_element();
    CHECK(writer.finish() == Error::none);
    CHECK(text_of(output.view()) == name + "<" + name + "/>");
    Utf8String content;
    for (unsigned i = 0; i < 64; ++i) CHECK(!content.append_code_point(U'a').failed());
    CHECK(!content.append_code_point(U'&').failed());
    Writer words(content, options, Limits{});
    words.start_element(bytes_of("r"));
    const TextView borrowed = content.view();
    words.text(View<char>(borrowed.data(), 65));
    words.end_element();
    CHECK(words.finish() == Error::none);
    CHECK(text_of(content.view()) == name + "&<r>" + name + "&amp;</r>");
    Utf8String attributes;
    for (unsigned i = 0; i < 64; ++i) CHECK(!attributes.append_code_point(U'a').failed());
    Writer named(attributes, options, Limits{});
    named.start_element(bytes_of("r"));
    const TextView names = attributes.view();
    const View<char> repeated(names.data(), 64);
    named.attribute(repeated, repeated);
    named.end_element();
    CHECK(named.finish() == Error::none);
    CHECK(text_of(attributes.view()) == name + "<r " + name + "=\"" + name + "\"/>");


}

// The documented form, through the streaming calls.
std::string write_sample(const WriteOptions& options, const Limits& limits, Error& error) {
    Utf8String output;
    Writer writer(output, options, limits);
    writer.start_element(bytes_of("dock_layout"));
    writer.attribute(bytes_of("format"), bytes_of("2"));
    writer.attribute(bytes_of("title"), bytes_of("a < b & \"c\" > 'd'\t\n\r"));
    writer.start_element(bytes_of("split"));
    writer.attribute(bytes_of("ratio"), bytes_of("0.25"));
    writer.start_element(bytes_of("stack"));
    writer.text(bytes_of("  text with <markup> & ]]> and\r\nline ends  "));
    writer.end_element();
    writer.start_element(bytes_of("empty"));
    writer.end_element();
    writer.end_element();
    writer.start_element(bytes_of("\xC3\xA9l\xC3\xA9ment"));
    writer.text(bytes_of("\xF0\x9F\x98\x80"));
    writer.end_element();
    writer.end_element();
    error = writer.finish();
    return text_of(output.view());
}

Error write_one(const char* const name, const char* const attribute_name, const std::string_view value,
                const std::string_view text) {
    Utf8String output;
    Writer writer(output, WriteOptions{}, Limits{});
    writer.start_element(bytes_of(name));
    if (attribute_name != nullptr) writer.attribute(bytes_of(attribute_name), bytes_of(value));
    writer.text(bytes_of(text));
    writer.end_element();
    const Error error = writer.finish();
    return error;
}

void writer() {
    Error error = Error::none;
    const std::string written = write_sample(WriteOptions{}, Limits{}, error);
    CHECK(error == Error::none);
    const std::string expected =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<dock_layout format=\"2\" title=\"a &lt; b &amp; &quot;c&quot; &gt; 'd'&#9;&#10;&#13;\">\n"
        "  <split ratio=\"0.25\">\n"
        "    <stack>  text with &lt;markup&gt; &amp; ]]&gt; and&#13;\nline ends  </stack>\n"
        "    <empty/>\n"
        "  </split>\n"
        "  <\xC3\xA9l\xC3\xA9ment>\xF0\x9F\x98\x80</\xC3\xA9l\xC3\xA9ment>\n"
        "</dock_layout>\n";
    CHECK(written == expected);

    const ReadResult reread = read_text(written);
    CHECK(reread.succeeded());
    if (reread.succeeded()) {
        std::string again;
        CHECK(write_document(*reread.document(), WriteOptions{}, Limits{}, again) == Error::none);
        CHECK(again == written);
    }

    WriteOptions bare{};
    bare.declaration = false;
    bare.indent_spaces = 0;
    const std::string unindented = write_sample(bare, Limits{}, error);
    CHECK(error == Error::none);
    CHECK(unindented.starts_with("<dock_layout") && unindented.find("\n<split") != std::string::npos);

    CHECK(write_one("1bad", nullptr, "", "") == Error::invalid_name);
    CHECK(write_one("", nullptr, "", "") == Error::invalid_name);
    CHECK(write_one("a", "x", "\xC3", "") == Error::invalid_utf8);
    CHECK(write_one("a", nullptr, "", "\x01") == Error::invalid_character);
    {
        Utf8String output;
        Writer duplicate(output, WriteOptions{}, Limits{});
        duplicate.start_element(bytes_of("a"));
        duplicate.attribute(bytes_of("x"), bytes_of("1"));
        duplicate.attribute(bytes_of("x"), bytes_of("2"));
        duplicate.end_element();
        CHECK(duplicate.finish() == Error::duplicate_attribute);
    }
    {
        Utf8String output;
        Writer mixed(output, WriteOptions{}, Limits{});
        mixed.start_element(bytes_of("a"));
        mixed.text(bytes_of("x"));
        mixed.start_element(bytes_of("b"));
        CHECK(mixed.error() == Error::mixed_content);
        Utf8String other;
        Writer after(other, WriteOptions{}, Limits{});
        after.start_element(bytes_of("a"));
        after.start_element(bytes_of("b"));
        after.end_element();
        after.text(bytes_of("x"));
        CHECK(after.error() == Error::mixed_content);
    }
    {
        Utf8String output;
        Writer misuse(output, WriteOptions{}, Limits{});
        misuse.end_element();
        CHECK(misuse.finish() == Error::writer_misuse);
        Utf8String second_output;
        Writer second(second_output, WriteOptions{}, Limits{});
        second.start_element(bytes_of("a"));
        second.end_element();
        second.start_element(bytes_of("b"));
        CHECK(second.error() == Error::writer_misuse);
        Utf8String late_output;
        Writer late(late_output, WriteOptions{}, Limits{});
        late.start_element(bytes_of("a"));
        late.text(bytes_of("t"));
        late.attribute(bytes_of("x"), bytes_of("1"));
        CHECK(late.error() == Error::writer_misuse);
        Utf8String open_output;
        Writer open(open_output, WriteOptions{}, Limits{});
        open.start_element(bytes_of("a"));
        CHECK(open.finish() == Error::writer_misuse);
    }

    Limits shallow{};
    shallow.maximum_depth = 2;
    static_cast<void>(write_sample(WriteOptions{}, shallow, error));
    CHECK(error == Error::depth_exceeded);
    Limits few{};
    few.maximum_elements = 4;
    static_cast<void>(write_sample(WriteOptions{}, few, error));
    CHECK(error == Error::element_limit_exceeded);
    Limits small{};
    small.maximum_input_bytes = 64;
    static_cast<void>(write_sample(WriteOptions{}, small, error));
    CHECK(error == Error::input_too_large);
    Limits huge_indent{};
    huge_indent.maximum_input_bytes = 1024;
    WriteOptions wide{};
    wide.indent_spaces = 4000000000U;
    static_cast<void>(write_sample(wide, huge_indent, error));
    CHECK(error == Error::input_too_large);
}

const char* const lenient_svg =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<?xml-stylesheet type=\"text/css\" href=\"theme.css\"?>\n"
    "<!DOCTYPE svg PUBLIC \"-//W3C//DTD SVG 1.1//EN\"\n"
    "  \"http://www.w3.org/Graphics/SVG/1.1/DTD/svg11.dtd\" [\n"
    "  <!ENTITY brand \"PlanPaint\">\n"
    "  <!-- comment with [ ] and > -->\n"
    "  <?pi in the subset?>\n"
    "]>\n"
    "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"64\" height=\"32\">\n"
    "  <style><![CDATA[ .box { fill: #208040; } a<b ]]></style>\n"
    "  <rect class=\"box\" width=\"64\" height=\"32\"/>\n"
    "  <text x=\"4\" y=\"22\">Hi <tspan>SVG</tspan>!<?inline pi?></text>\n"
    "</svg>\n"
    "<?trailing?>\n";

// Relaxation 1's entities: Illustrator's namespace entities expand, and
// nothing nests, reaches outside the document or grows past its budget.
void lenient_entities() {
    const std::string_view illustrator =
        "<?xml version=\"1.1\" encoding=\"utf-8\"?>\n"
        "<!DOCTYPE svg PUBLIC \"-//W3C//DTD SVG 1.1//EN\" \"http://www.w3.org/Graphics/SVG/1.1/DTD/svg11.dtd\" [\n"
        "\t<!ENTITY ns_svg \"http://www.w3.org/2000/svg\">\n"
        "\t<!ENTITY ns_xlink \"http://www.w3.org/1999/xlink\">\n"
        "\t<!ENTITY nbsp \"&#160;\">\n"
        "\t<!ENTITY ns_svg \"ignored: the first declaration binds\">\n"
        "]>\n"
        "<svg version=\"1.1\" xmlns=\"&ns_svg;\" xmlns:xlink=\"&ns_xlink;\"><text>a&nbsp;b &amp; &ns_svg;</text></svg>";
    const ReadResult result = read_text(illustrator, Limits{}, ReadMode::lenient);
    CHECK(result.succeeded());
    if (result.succeeded()) {
        const Document& document = *result.document();
        const NodeRef root = document.root();
        const Optional<TextView> xmlns = document.find_attribute(root, "xmlns");
        CHECK(xmlns.present() && text_of(*xmlns.value()) == "http://www.w3.org/2000/svg");
        const Optional<TextView> xlink = document.find_attribute(root, "xmlns:xlink");
        CHECK(xlink.present() && text_of(*xlink.value()) == "http://www.w3.org/1999/xlink");
        usize count = 0;
        const std::array<NodeRef, 8> children = element_children(document, root, count);
        CHECK(count == 1);
        CHECK(element_text(document, children[0]) == "a\xC2\xA0" "b & http://www.w3.org/2000/svg");
    }
    require_error("<?xml version=\"1.1\"?><a/>", Error::invalid_declaration, "strict refuses version 1.1");
    CHECK(reads("<?xml version=\"1.1\"?><a/>", Limits{}, ReadMode::lenient));
    require_error("<!DOCTYPE a [<!ENTITY e \"x\">]><a>&f;</a>", Error::unknown_entity, "undeclared entity", Limits{},
                  ReadMode::lenient);
    // Nothing nests: a value naming any entity is refused when declared, so
    // the classic bomb never starts.
    require_error("<!DOCTYPE a [<!ENTITY a \"lol\"><!ENTITY b \"&a;&a;&a;&a;&a;&a;&a;&a;&a;&a;\">"
                  "<!ENTITY c \"&b;&b;&b;&b;&b;&b;&b;&b;&b;&b;\">]><a>&c;</a>",
                  Error::entity_refused, "nested entity bomb", Limits{}, ReadMode::lenient);
    require_error("<!DOCTYPE a [<!ENTITY b \"&amp;\">]><a/>", Error::entity_refused, "predefined reference in a value",
                  Limits{}, ReadMode::lenient);
    require_error("<!DOCTYPE a [<!ENTITY % p \"x\">]><a/>", Error::entity_refused, "parameter entity", Limits{},
                  ReadMode::lenient);
    require_error("<!DOCTYPE a [<!ENTITY e SYSTEM \"file:///etc/passwd\">]><a>&e;</a>", Error::entity_refused,
                  "external entity", Limits{}, ReadMode::lenient);
    require_error("<!DOCTYPE a [<!ENTITY e \"x\" NDATA gif>]><a/>", Error::entity_refused, "unparsed entity",
                  Limits{}, ReadMode::lenient);
    require_error("<!DOCTYPE a [<!ENTITY e \"<b/>\">]><a/>", Error::entity_refused, "markup in a value", Limits{},
                  ReadMode::lenient);
    require_error("<!DOCTYPE a [<!ENTITY e \"%p;\">]><a/>", Error::entity_refused, "parameter reference in a value",
                  Limits{}, ReadMode::lenient);
    // No '<' after the open quote: one would be refused as markup before the end.
    require_error("<!DOCTYPE a [<!ENTITY e \"x>]>", Error::unexpected_end, "open entity value", Limits{},
                  ReadMode::lenient);
    std::string many = "<!DOCTYPE a [";
    for (usize index = 0; index <= stxlib::xml::declared_entity_ceiling; ++index) {
        many += "<!ENTITY e" + std::to_string(index) + " \"x\">";
    }
    many += "]><a/>";
    require_error(many, Error::entity_refused, "more entities than the ceiling", Limits{}, ReadMode::lenient);
    // The expansion budget is for the whole document, text and attributes.
    Limits budget{};
    budget.maximum_expansion_bytes = 12;
    const std::string_view six = "<!DOCTYPE a [<!ENTITY s \"abcdef\">]>";
    CHECK(reads(std::string(six) + "<a v=\"&s;\">&s;</a>", budget, ReadMode::lenient));
    require_error(std::string(six) + "<a v=\"&s;\">&s;<b>&s;</b></a>", Error::expansion_limit_exceeded,
                  "expansion over the budget", budget, ReadMode::lenient);
    // An expansion still counts against the value it lands in.
    Limits value{};
    value.maximum_value_bytes = 64;
    require_error(std::string(six) + "<a>&s;&s;&s;&s;&s;&s;&s;&s;&s;&s;&s;</a>", Error::value_too_long,
                  "expansion over one value", value, ReadMode::lenient);
    // A tab or line end in a value becomes a space inside an attribute.
    const ReadResult spaced =
        read_text("<!DOCTYPE a [<!ENTITY t \"x&#9;y\">]><a v=\"&t;\">&t;</a>", Limits{}, ReadMode::lenient);
    CHECK(spaced.succeeded());
    if (spaced.succeeded()) {
        const Document& document = *spaced.document();
        const Optional<TextView> attribute = document.find_attribute(document.root(), "v");
        CHECK(attribute.present() && text_of(*attribute.value()) == "x y");
        CHECK(element_text(document, document.root()) == "x\ty");
    }
}

void lenient() {
    require_error(lenient_svg, Error::processing_instruction_refused, "strict refuses the SVG");
    const ReadResult result = read_text(lenient_svg, Limits{}, ReadMode::lenient);
    CHECK(result.succeeded());
    if (result.succeeded()) {
        const Document& document = *result.document();
        const NodeRef root = document.root();
        CHECK(text_of(document.name(root)) == "svg");
        // Mixed content keeps the whitespace between children as text nodes:
        // "\n  ", style, "\n  ", rect, "\n  ", text, "\n".
        CHECK(document.child_count(root) == 7);
        usize count = 0;
        const std::array<NodeRef, 8> children = element_children(document, root, count);
        CHECK(count == 3);
        CHECK(element_text(document, children[0]) == " .box { fill: #208040; } a<b ");
        // <text>: "Hi ", <tspan>, "!" in order.
        const NodeRef text_element = children[2];
        CHECK(document.child_count(text_element) == 3);
        const Optional<NodeRef> first = document.first_child(text_element);
        CHECK(first.present() && document.kind(*first.value()) == NodeKind::text &&
              text_of(document.text(*first.value())) == "Hi ");
    }
    // Internal general entities the DOCTYPE declares expand as plain text;
    // strict mode still refuses the DOCTYPE.
    require_error("<!DOCTYPE a [<!ENTITY e \"x\">]><a>&e;</a>", Error::doctype_refused, "strict DOCTYPE");
    lenient_entities();
    require_error("<!DOCTYPE a><!DOCTYPE a><a/>", Error::doctype_refused, "second DOCTYPE", Limits{},
                  ReadMode::lenient);
    require_error("<a><!DOCTYPE b></a>", Error::doctype_refused, "DOCTYPE in content", Limits{}, ReadMode::lenient);
    require_error("<a/><!DOCTYPE b>", Error::doctype_refused, "DOCTYPE after root", Limits{}, ReadMode::lenient);
    require_error("<!DOCTYPE a [ <!-- a -- b --> ]><a/>", Error::invalid_comment, "bad comment in subset", Limits{},
                  ReadMode::lenient);
    require_error("<!DOCTYPE a [ [ ]><a/>", Error::syntax_error, "nested subset", Limits{}, ReadMode::lenient);
    require_error("<!DOCTYPE a [ \"unterminated ]><a/>", Error::unexpected_end, "open literal", Limits{},
                  ReadMode::lenient);
    require_error("<!DOCTYPEa><a/>", Error::syntax_error, "DOCTYPE without space", Limits{}, ReadMode::lenient);
    require_error("<a><?XmL x?></a>", Error::invalid_declaration, "PI target xml", Limits{}, ReadMode::lenient);
    require_error("<a><?t", Error::unexpected_end, "unterminated PI", Limits{}, ReadMode::lenient);
    require_error("<a><?tx?></a>x", Error::content_after_root, "text after root", Limits{}, ReadMode::lenient);
    require_error("<a><![CDATA[x</a>", Error::unexpected_end, "unterminated CDATA", Limits{}, ReadMode::lenient);
    require_error("<a><![CDATA[\x01]]></a>", Error::invalid_character, "control in CDATA", Limits{},
                  ReadMode::lenient);
    require_error("<a>&nbsp;</a>", Error::unknown_entity, "lenient keeps the entity rules", Limits{},
                  ReadMode::lenient);
    // Relaxation 5: the encoding label is not checked, the bytes still are.
    CHECK(reads("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><a>x</a>", Limits{}, ReadMode::lenient));
    require_error("<?xml version=\"1.0\" encoding=\"ISO-8859-1\"?><a>caf\xE9</a>", Error::invalid_utf8,
                  "Latin-1 bytes under a Latin-1 label", Limits{}, ReadMode::lenient);
    CHECK(reads("<?xml version=\"1.1\" encoding=\"ISO-8859-1\"?><a/>", Limits{}, ReadMode::lenient));
    require_error("<?xml version=\"2.0\" encoding=\"ISO-8859-1\"?><a/>", Error::invalid_declaration,
                  "lenient refuses versions other than 1.0 and 1.1", Limits{}, ReadMode::lenient);
    require_error(std::string_view("\xFE\xFF\x00<\x00" "a\x00/\x00>", 10), Error::unsupported_encoding,
                  "lenient refuses a UTF-16 mark", Limits{}, ReadMode::lenient);

    Limits values{};
    values.maximum_value_bytes = 16;
    CHECK(reads("<!DOCTYPE a [ ]><a/>", values, ReadMode::lenient));
    require_error("<!DOCTYPE a [ <!ENTITY x 'yyyy'> ]><a/>", Error::value_too_long, "DOCTYPE over the limit", values,
                  ReadMode::lenient);
    require_error("<a><?target 0123456789?></a>", Error::value_too_long, "PI over the limit", values,
                  ReadMode::lenient);
    require_error("<a><![CDATA[0123456789abcdefg]]></a>", Error::value_too_long, "CDATA over the limit", values,
                  ReadMode::lenient);
    require_error("<a>01234567<![CDATA[89abcdefg]]></a>", Error::value_too_long, "text and CDATA joined", values,
                  ReadMode::lenient);
    CHECK(reads("<a>0123456789abcdef<b/>0123456789abcdef</a>", values, ReadMode::lenient));
    require_error("<a>0123456789abcdefg<b/></a>", Error::value_too_long, "one mixed run over", values,
                  ReadMode::lenient);
    Limits depth{};
    depth.maximum_depth = 2;
    require_error("<a>t<b>u<c/></b></a>", Error::depth_exceeded, "lenient depth", depth, ReadMode::lenient);
}

// Compact mixed content (allow_mixed_content with indent_spaces zero) adds
// no character: a lenient read written back is the same bytes as its
// markup, apart from what the reader normalizes.
void compact_mixed() {
    const std::string source =
        "<svg width=\"8\">\n  <text x=\"1\">Hi <tspan>there</tspan>!</text>\n  <g><rect/></g>\n</svg>";
    const ReadResult result = read_text(source, Limits{}, ReadMode::lenient);
    CHECK(result.succeeded());
    if (!result.succeeded()) return;
    WriteOptions compact{};
    compact.indent_spaces = 0;
    compact.declaration = false;
    compact.allow_mixed_content = true;
    std::string written;
    CHECK(write_document(*result.document(), compact, Limits{}, written) == Error::none);
    CHECK(written == source);
    const ReadResult reread = read_text(written, Limits{}, ReadMode::lenient);
    CHECK(reread.succeeded() && same_document(*result.document(), *reread.document()));

    // Strict writing refuses the same document.
    std::string refused;
    CHECK(write_document(*result.document(), WriteOptions{}, Limits{}, refused) == Error::mixed_content);

    // With indentation, an element whose first content is text writes
    // everything inside it inline.
    WriteOptions indented{};
    indented.declaration = false;
    indented.allow_mixed_content = true;
    Utf8String output;
    Writer writer(output, indented, Limits{});
    writer.start_element(bytes_of("p"));
    writer.start_element(bytes_of("q"));
    writer.text(bytes_of("a"));
    writer.start_element(bytes_of("b"));
    writer.start_element(bytes_of("c"));
    writer.end_element();
    writer.end_element();
    writer.end_element();
    writer.end_element();
    CHECK(writer.finish() == Error::none);
    CHECK(text_of(output.view()) == "<p>\n  <q>a<b><c/></b></q>\n</p>\n");
}

void locations() {
    const std::string source = "<r>\n  <e a=\"x&amp;y\" b='2'/>\n  <f>t</f>\n</r>";
    const ReadResult result = read_text(source);
    CHECK(result.succeeded());
    if (!result.succeeded()) return;
    const Document& document = *result.document();
    const ElementLocation root = document.location(document.root());
    CHECK(root.start_offset == 0 && root.start_tag_end == 3);
    CHECK(root.end_tag_offset == source.size() - 4U && root.end_offset == source.size());
    CHECK(!root.empty_element_tag);
    usize count = 0;
    const std::array<NodeRef, 8> children = element_children(document, document.root(), count);
    CHECK(count == 2);
    const ElementLocation empty = document.location(children[0]);
    CHECK(empty.empty_element_tag && empty.start_offset == source.find("<e"));
    CHECK(empty.start_tag_end == source.find("/>") + 2U);
    CHECK(empty.end_tag_offset == empty.start_tag_end && empty.end_offset == empty.start_tag_end);
    const AttributeLocation first = document.attribute_location(children[0], 0);
    CHECK(first.name_offset == source.find("a=\""));
    CHECK(source.substr(first.value_offset, first.value_end - first.value_offset) == "x&amp;y");
    const AttributeLocation second = document.attribute_location(children[0], 1);
    CHECK(source.substr(second.value_offset, second.value_end - second.value_offset) == "2");
    const ElementLocation text_element = document.location(children[1]);
    CHECK(source.substr(text_element.start_offset, text_element.end_offset - text_element.start_offset) == "<f>t</f>");
    CHECK(source.substr(text_element.end_tag_offset, 4) == "</f>");
    // Document order: each element before its content.
    CHECK(document.node_count() == 4 && document.element_count() == 3);
    CHECK(document.kind(NodeRef{3}) == NodeKind::text);
}

// A chain at the depth ceiling writes and reads back; one level more is
// refused by the writer.
void deep_trees() {
    Limits limits{};
    limits.maximum_depth = stxlib::xml::depth_ceiling;
    Utf8String output;
    Writer writer(output, WriteOptions{}, limits);
    for (u32 level = 0; level < stxlib::xml::depth_ceiling; ++level) writer.start_element(bytes_of("level"));
    for (u32 level = 0; level < stxlib::xml::depth_ceiling; ++level) writer.end_element();
    CHECK(writer.finish() == Error::none);
    const std::string written = text_of(output.view());
    const ReadResult reread = read_text(written, limits);
    CHECK(reread.succeeded());
    if (reread.succeeded()) {
        std::string again;
        CHECK(write_document(*reread.document(), WriteOptions{}, limits, again) == Error::none);
        CHECK(again == written);
    }
    Utf8String refused_output;
    Writer refused(refused_output, WriteOptions{}, limits);
    for (u32 level = 0; level <= stxlib::xml::depth_ceiling; ++level) refused.start_element(bytes_of("level"));
    CHECK(refused.error() == Error::depth_exceeded);
}

// Document::depth and DepthWalk over every tree shape of up to 6 elements
// written as nested and sibling runs (the class: a walk depth past the
// document's depth, or a DepthWalk admitting a document deeper than its
// Limit). Each shape is a word over {open, close}: every balanced word of up
// to 12 letters under one root. The document's depth must be the deepest
// open run, every Walk step's depth at most it, DepthWalk<depth> must give
// Walk's steps exactly, and DepthWalk<depth - 1> must refuse.
void depth_types() {
    usize shapes = 0;
    for (u32 word = 0; word < (1U << 10U); ++word) {
        for (u32 letters = 0; letters <= 10U; letters += 2U) {
            std::string text = "<r>";
            u32 open = 1;
            u32 deepest = 1;
            bool balanced = true;
            for (u32 letter = 0; letter < letters; ++letter) {
                if (((word >> letter) & 1U) != 0U) {
                    text += "<a>";
                    open = open + 1U;
                    if (open > deepest) deepest = open;
                } else {
                    if (open == 1U) {
                        balanced = false;
                        break;
                    }
                    text += "</a>";
                    open = open - 1U;
                }
            }
            if (!balanced || open != 1U) continue;
            text += "</r>";
            const ReadResult read = read_text(text);
            CHECK(read.succeeded());
            if (!read.succeeded()) continue;
            const stxlib::xml::Document& document = *read.document();
            CHECK(document.depth() == deepest);
            stxlib::xml::Walk walk(document, document.root());
            stxlib::xml::DepthWalk<stxlib::xml::depth_ceiling> typed(document, document.root());
            CHECK(!typed.refused());
            stxlib::xml::WalkStep step = walk.next();
            stxlib::xml::DepthStep<stxlib::xml::depth_ceiling> typed_step = typed.next();
            while (step.event != stxlib::xml::WalkEvent::finished) {
                CHECK(step.depth <= document.depth());
                CHECK(typed_step.event == step.event && typed_step.node.index == step.node.index);
                CHECK(typed_step.depth.value() == step.depth);
                step = walk.next();
                typed_step = typed.next();
            }
            CHECK(typed_step.event == stxlib::xml::WalkEvent::finished);
            if (deepest > 1U && deepest <= 6U) {
                stxlib::xml::DepthWalk<5> shallow(document, document.root());
                CHECK(shallow.refused() == (deepest > 5U));
                if (shallow.refused()) CHECK(shallow.next().event == stxlib::xml::WalkEvent::finished);
            }
            shapes = shapes + 1U;
        }
    }
    CHECK(shapes > 100U);
    stxlib::xml::DepthStack<u32, 4> stack{};
    const stxlib::xml::Depth<4> above{};
    stack[above] = 7U;
    CHECK(stack[above.parent()] == 7U && above.parent() == above && !above.is_top());
}

// A small deterministic generator (xorshift64), so every run mutates the
// same way and a failure reproduces from its iteration number.
struct MutationRandom final {
    std::uint64_t state{0x9E3779B97F4A7C15ULL};

    std::uint64_t next() {
        state ^= state << 13U;
        state ^= state >> 7U;
        state ^= state << 17U;
        return state;
    }

    usize below(const usize bound) {
        if (bound == 0U) return 0U;
        const usize value = static_cast<usize>(next() % bound);
        return value;
    }
};

constexpr std::array<std::string_view, 26> mutation_tokens{
    "<", ">", "/", "&", "&amp;", "&#x", ";", "\"", "'", "=", " ", "<!--", "-->", "]]>", "<a>", "</a>", "\xC0",
    "\xED\xA0\x80", "\xF0\x9F\x98\x80", "<!DOCTYPE", "<![CDATA[", "<?", "?>", "[", "]", "<?xml "};

void mutate(std::string& input, MutationRandom& random) {
    const usize choice = random.below(6);
    const usize offset = random.below(input.size() + 1U);
    if (choice == 0U && !input.empty()) {
        const usize at = random.below(input.size());
        input[at] = static_cast<char>(input[at] ^ static_cast<char>(1U << random.below(8)));
    } else if (choice == 1U && !input.empty()) {
        const usize count = 1U + random.below(8);
        input.erase(random.below(input.size()), count);
    } else if (choice == 2U) {
        const std::string_view token = mutation_tokens[random.below(mutation_tokens.size())];
        input.insert(offset, token);
    } else if (choice == 3U && !input.empty()) {
        const usize start = random.below(input.size());
        const usize count = 1U + random.below(32);
        const std::string copied = input.substr(start, count);
        input.insert(offset, copied);
    } else if (choice == 4U) {
        input.resize(offset);
    } else {
        input.insert(offset, 1U, static_cast<char>(random.below(256)));
    }
}

// One accepted input: written (strict form, or compact for lenient) and
// read back, it is the same document and writes the same bytes.
bool round_trips(const Document& document, const ReadMode mode) {
    WriteOptions options{};
    if (mode == ReadMode::lenient) {
        options.indent_spaces = 0;
        options.allow_mixed_content = true;
    }
    std::string written;
    if (write_document(document, options, Limits{}, written) != Error::none) return false;
    const ReadResult reread = read_text(written, Limits{}, mode);
    if (!reread.succeeded()) return false;
    if (!same_document(document, *reread.document())) return false;
    std::string rewritten;
    if (write_document(*reread.document(), options, Limits{}, rewritten) != Error::none) return false;
    return rewritten == written;
}

// The limits of the bounded comparison: the mutated inputs are short.
constexpr Limits make_equivalence_limits() {
    Limits limits{};
    limits.maximum_input_bytes = 4096;
    limits.maximum_elements = 1024;
    return limits;
}
constexpr Limits equivalence_limits = make_equivalence_limits();
constexpr StorageLimits equivalence_storage_limits =
    stxlib::xml::storage_limits_for(equivalence_limits, ReadMode::lenient);
stxlib::xml::StorageBlock<stxlib::xml::storage_bytes(equivalence_storage_limits)> equivalence_block{};

// One storage for the whole run, reused read after read (and after every
// failure).
Storage& equivalence_storage() {
    static Storage storage{};
    if (!storage.ready()) {
        const stxlib::xml::SetUp answer =
            storage.set_up(equivalence_block.bytes, sizeof(equivalence_block.bytes), equivalence_storage_limits);
        CHECK(answer == stxlib::xml::SetUp::accepted);
    }
    return storage;
}

bool same_locations(const Document& left, const Document& right) {
    if (!left.has_locations() || !right.has_locations()) return false;
    for (usize index = 0; index < left.node_count(); ++index) {
        const NodeRef node{static_cast<u32>(index)};
        if (!left.is_element(node)) continue;
        const ElementLocation a = left.location(node);
        const ElementLocation b = right.location(node);
        const bool same_element = a.start_offset == b.start_offset && a.start_tag_end == b.start_tag_end &&
                                  a.end_tag_offset == b.end_tag_offset && a.end_offset == b.end_offset &&
                                  a.empty_element_tag == b.empty_element_tag;
        if (!same_element) return false;
        for (usize attribute = 0; attribute < left.attribute_count(node); ++attribute) {
            const AttributeLocation c = left.attribute_location(node, attribute);
            const AttributeLocation d = right.attribute_location(node, attribute);
            const bool same_attribute =
                c.name_offset == d.name_offset && c.value_offset == d.value_offset && c.value_end == d.value_end;
            if (!same_attribute) return false;
        }
    }
    return true;
}

// read() and Storage::read on one input: the same outcome.
bool bounded_matches(const std::string& input, const ReadMode mode) {
    const ReadResult allocating = stxlib::xml::read(bytes_of(input), equivalence_limits, mode);
    const ReadResult bounded = equivalence_storage().read(bytes_of(input), equivalence_limits, mode);
    if (allocating.succeeded() != bounded.succeeded()) return false;
    if (allocating.failed()) {
        const bool same_failure =
            error_of(allocating) == error_of(bounded) && position_of(allocating) == position_of(bounded);
        return same_failure;
    }
    const Document& left = *allocating.document();
    const Document& right = *bounded.document();
    if (left.borrowed() || !right.borrowed() || !right.current()) return false;
    if (left.element_count() != right.element_count()) return false;
    if (left.total_attribute_count() != right.total_attribute_count()) return false;
    if (left.arena_bytes() != right.arena_bytes()) return false;
    const bool same = same_document(left, right) && same_locations(left, right);
    return same;
}

void seeded_mutation() {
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
        "<r a='&lt;&#65;&#x1F600;' b=\"\t\">\n <!-- c -->\n <e>caf\xC3\xA9 &amp; t\xC3\xA9</e><f/>\n</r>",
        "\xEF\xBB\xBF<a><b><c><d><e x=\"1\" y=\"2\" z=\"3\">deep</e></d></c></b></a>",
        lenient_svg};
    MutationRandom random{};
    const usize iterations = 30000;
    usize accepted[2] = {0, 0};
    for (usize iteration = 0; iteration < iterations; ++iteration) {
        std::string input(seeds[iteration % seeds.size()]);
        const usize mutations = 1U + random.below(6);
        for (usize step = 0; step < mutations; ++step) mutate(input, random);
        const ReadMode modes[2] = {ReadMode::strict, ReadMode::lenient};
        for (usize mode_index = 0; mode_index < 2; ++mode_index) {
            if (!bounded_matches(input, modes[mode_index])) {
                std::fprintf(stderr, "iteration %zu (mode %zu) bounded read differs\n", iteration, mode_index);
                CHECK(false);
            }
            const ReadResult result = read_text(input, Limits{}, modes[mode_index]);
            if (result.failed()) {
                if (position_of(result).byte_offset > input.size()) {
                    std::fprintf(stderr, "iteration %zu reported a position past the end\n", iteration);
                    CHECK(false);
                }
                continue;
            }
            ++accepted[mode_index];
            if (!round_trips(*result.document(), modes[mode_index])) {
                std::fprintf(stderr, "iteration %zu (mode %zu) round trip differs\n", iteration, mode_index);
                CHECK(false);
            }
        }
    }
    CHECK(accepted[0] > 0 && accepted[0] < iterations);
    CHECK(accepted[1] > accepted[0]);
    std::printf("seeded mutation: %zu inputs, %zu strict and %zu lenient accepted\n", iterations, accepted[0],
                accepted[1]);
}

} // namespace

int main() {
    writer_output_input();
    conformance();
    malformed();
    truncation();
    positions();
    limits();
    writer();
    lenient();
    compact_mixed();
    locations();
    deep_trees();
    depth_types();
    seeded_mutation();
    return stxlib_tests::finish("xml");
}
