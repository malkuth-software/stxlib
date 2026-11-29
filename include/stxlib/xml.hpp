#pragma once

// stxlib::xml: a bounded XML reader and writer, beside STXlib's JSON and
// Markdown. Moved from GUI.Forms (src/core/xml, DK decision 43) in 1.0.7
// (STXC audit item J8); GUI.Forms' read_xml and write_xml are now thin
// adapters over this, and Plan Paint reads and rewrites SVG with it in
// place of TinyXML-2. Compiled into stxlib::algorithms.
//
// The subset. UTF-8 only (a UTF-8 byte order mark is skipped; UTF-16 and
// UTF-32 are refused); elements, attributes, character data, the five
// predefined entities (amp, lt, gt, apos, quot) and numeric character
// references; comments are read and dropped. The optional leading
// <?xml version="1.0" encoding="UTF-8" standalone="..."?> declaration is
// checked. No external entity is ever fetched, no entity is ever defined,
// and there is no namespace processing (':' is a name character, and a
// namespace declaration is an ordinary attribute).
//
// Two read modes (ReadMode), chosen explicitly by the caller:
// - strict (the default): no DTD, no processing instruction other than the
//   declaration, no CDATA section. An element holds either child elements
//   or character data, never both ("mixed content"); whitespace between
//   child elements is indentation and is dropped.
// - lenient, for documents written by other programs (SVG): the strict
//   subset plus exactly these five relaxations, each bounded:
//   1. one DOCTYPE in the prolog is read but not interpreted, except for
//      internal general entities. Its internal subset is passed over by a
//      flat state machine (quoted literals, comments and processing
//      instructions inside it are honoured); element, attribute-list and
//      notation declarations have no effect. An internal general entity
//      (<!ENTITY name "value">, as Illustrator writes for its namespace
//      URIs) is expanded where it is referenced, in text and attribute
//      values, as plain text: its value is decoded once when declared
//      (character references decoded, nothing else), and a value holding
//      '<', '%' or a reference to any named entity is entity_refused, so
//      expansion never nests. A parameter entity (<!ENTITY % ...>), an
//      external entity (SYSTEM or PUBLIC) and an unparsed one (NDATA) are
//      entity_refused; so is a declaration past declared_entity_ceiling.
//      The first declaration of a name binds; the five predefined names
//      keep their meaning. Every expansion counts against
//      Limits::maximum_expansion_bytes for the whole document
//      (expansion_limit_exceeded past it), and the expanded text still
//      counts against maximum_value_bytes per value or text node, so an
//      entity bomb cannot grow the document. The whole DOCTYPE counts
//      against maximum_value_bytes. A second DOCTYPE, or one after the
//      root element starts, is doctype_refused;
//   2. processing instructions are skipped wherever a comment may appear
//      (prolog, content, epilogue). Each counts against
//      maximum_value_bytes; the target "xml" (in any case) outside the
//      leading declaration is invalid_declaration;
//   3. CDATA sections in content are character data, joined to the text
//      beside them, line ends normalized as in text;
//   4. mixed content is kept: text beside child elements, whitespace
//      included, is a text node in document order. Each text node counts
//      against maximum_value_bytes;
//   5. the declaration's encoding label is read but not checked (TinyXML-2
//      and LunaSVG read every SVG as UTF-8 whatever it declares). The
//      bytes must still be UTF-8: a document that is not is invalid_utf8
//      at its first bad byte, whatever its label says. Version "1.1" is
//      accepted and read by the XML 1.0 rules above.
//   Everything else is as strict: the same limits, UTF-8, the same entity
//   rules, the same refusals.
//
// Bounds. Every limit is in Limits and is checked before the storage it
// guards is used. The reader never reads past its input: every look-ahead
// is checked against the input's end. Nothing recurses over the input:
// the reader keeps one frame per open element in explicit storage, at
// most maximum_depth of them (at most depth_ceiling), and the writer and
// Writer::copy do the same.
//
// The document is flat (as JsonDocument): every element and text node is a
// node in one array, in document order of its start (an element before its
// content), children linked by index; every decoded name, value and text
// lives in one byte arena no larger than the input. A document is three
// allocations whatever its shape, and neither reading, querying nor
// destroying it recurses. Each element also records where it was written
// (byte offsets into the input), for editors that change the text in place.
//
// Failure. A read returns its Document or a ReadFailure: the Error and its
// SourcePosition. Nothing throws. Allocation failure is Error::out_of_memory.

#include "stxlib/optional.hpp"
#include "stxlib/text.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"
#include "stxlib/vector.hpp"
#include "stxlib/view.hpp"

namespace stxlib::xml {

enum class Error : u8 {
    none = 0,
    invalid_limits = 1,
    input_too_large = 2,
    unsupported_encoding = 3,
    invalid_utf8 = 4,
    invalid_character = 5,
    unexpected_end = 6,
    syntax_error = 7,
    invalid_name = 8,
    name_too_long = 9,
    value_too_long = 10,
    depth_exceeded = 11,
    element_limit_exceeded = 12,
    attribute_limit_exceeded = 13,
    duplicate_attribute = 14,
    mismatched_end_tag = 15,
    unknown_entity = 16,
    invalid_character_reference = 17,
    doctype_refused = 18,
    processing_instruction_refused = 19,
    cdata_refused = 20,
    invalid_declaration = 21,
    invalid_comment = 22,
    missing_root_element = 23,
    content_after_root = 24,
    mixed_content = 25,
    // An allocation the read or write needed was refused.
    out_of_memory = 26,
    // Writer only: a call out of order (an attribute after content, an end
    // with no open element, a second root, finishing with elements open).
    writer_misuse = 27,
    // Lenient reader only (relaxation 1): an entity declaration it does not
    // take (parameter, external or unparsed; a value with '<', '%' or a
    // named reference; more than declared_entity_ceiling).
    entity_refused = 28,
    // Lenient reader only: entity expansions passed
    // Limits::maximum_expansion_bytes.
    expansion_limit_exceeded = 29,
};

// A stable lower-case name ("unknown_entity"), for messages. A value
// outside the set yields "unknown".
[[nodiscard]] TextView error_name(Error error) noexcept;

// Where a reader diagnostic was found. Lines and columns count from 1. A
// column counts Unicode scalar values from the start of the line (the bytes
// that start a UTF-8 sequence), not bytes; CR LF, CR and LF each end one
// line. byte_offset counts bytes from the start of the input, including any
// byte order mark.
struct SourcePosition final {
    usize byte_offset{0};
    u32 line{0};
    u32 column{0};

    [[nodiscard]] constexpr bool operator==(const SourcePosition& other) const noexcept {
        return byte_offset == other.byte_offset && line == other.line && column == other.column;
    }
    [[nodiscard]] constexpr bool operator!=(const SourcePosition& other) const noexcept {
        const bool equal = *this == other;
        return !equal;
    }
};

// Every bound the reader and the writer enforce. Each one, when exceeded,
// gives its own Error. Lengths are in bytes of UTF-8 after entity decoding.
struct Limits final {
    usize maximum_input_bytes{static_cast<usize>(4) * 1024 * 1024};
    // The root element is at depth 1. At most depth_ceiling.
    u32 maximum_depth{64};
    u32 maximum_elements{65536};
    u32 maximum_attributes_per_element{64};
    usize maximum_name_bytes{256};
    // Bounds one attribute value, one text node, one comment, and in
    // lenient mode one DOCTYPE and one processing instruction.
    usize maximum_value_bytes{static_cast<usize>(64) * 1024};
    // Lenient mode only: the bytes all entity expansions in one document
    // may add, together. The reader's arena grows by this much once a
    // DOCTYPE declares an entity, never otherwise.
    usize maximum_expansion_bytes{static_cast<usize>(64) * 1024};
};

// The most internal general entities one lenient DOCTYPE may declare; each
// reference is looked up among them.
inline constexpr u32 declared_entity_ceiling = 64;

// The largest maximum_depth accepted; a deeper limit (or zero) is refused
// with Error::invalid_limits. The reader's and the writer's frame storage
// is at most this many entries.
inline constexpr u32 depth_ceiling = 1024;

enum class ReadMode : u8 {
    strict = 0,
    lenient = 1,
};

enum class NodeKind : u8 {
    element = 0,
    text = 1,
};

// A node of a Document: an index, typed so it is not confused with a count
// or a byte offset. Valid for its own document only and while it lives;
// queries on an out-of-range ref fail as requirements.
struct NodeRef final {
    u32 index{0};

    [[nodiscard]] constexpr bool operator==(const NodeRef other) const noexcept { return index == other.index; }
    [[nodiscard]] constexpr bool operator!=(const NodeRef other) const noexcept { return index != other.index; }
};

// Where an element was written, as byte offsets into the input.
struct ElementLocation final {
    // The '<' of its start tag.
    usize start_offset{0};
    // The byte after the start tag's '>' (after "/>" for an empty-element
    // tag).
    usize start_tag_end{0};
    // The '<' of its end tag; start_tag_end for an empty-element tag.
    usize end_tag_offset{0};
    // The byte after its end tag's '>'; start_tag_end for an empty-element
    // tag.
    usize end_offset{0};
    bool empty_element_tag{false};
};

// Where an attribute was written, as byte offsets into the input.
struct AttributeLocation final {
    // The first byte of its name.
    usize name_offset{0};
    // The first byte after its opening quote and the byte of its closing
    // quote: [value_offset, value_end) is the value as written, before
    // entity decoding and normalization.
    usize value_offset{0};
    usize value_end{0};
};

namespace detail {

// One node of a Document. Private to the reader and the document's
// queries. Fields that do not belong to the node's kind are zero.
struct Node final {
    NodeKind kind{NodeKind::element};
    // element: its name in the arena. text: its decoded text.
    usize text_offset{0};
    usize text_count{0};
    // element: its attributes, a run of the attribute array.
    u32 first_attribute{0};
    u32 attribute_count{0};
    // element: its content (elements and text nodes) in document order.
    // 0 is the root, never a child, so 0 means none.
    u32 first_child{0};
    u32 child_count{0};
    // The next node of the same parent; 0 for the last.
    u32 next_sibling{0};
    // element: where it was written.
    ElementLocation location{};
};

struct Attribute final {
    usize name_offset{0};
    usize name_count{0};
    usize value_offset{0};
    usize value_count{0};
    AttributeLocation location{};
};

} // namespace detail

class DocumentReader;

class Document final {
public:
    // The empty document: no root. A read gives a document with a root.
    Document() noexcept = default;
    Document(Document&&) noexcept = default;
    Document& operator=(Document&&) noexcept = default;
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;
    ~Document() = default;

    // Whether the document has a root (every successfully read one does).
    [[nodiscard]] bool has_root() const noexcept { return !nodes_.empty(); }
    // The root element. Requirement: has_root().
    [[nodiscard]] NodeRef root() const noexcept;
    // Nodes, elements and text together; NodeRef{0} to NodeRef{count - 1}
    // walk them in document order (each element before its content).
    [[nodiscard]] usize node_count() const noexcept { return nodes_.count(); }
    [[nodiscard]] usize element_count() const noexcept { return element_count_; }

    [[nodiscard]] NodeKind kind(NodeRef node) const noexcept;
    [[nodiscard]] bool is_element(NodeRef node) const noexcept;

    // An element's name, or a text node's decoded text. Borrowed from this
    // document: valid while it lives and is not moved from or assigned to.
    [[nodiscard]] TextView name(NodeRef element) const& noexcept;
    TextView name(NodeRef element) const&& = delete;
    [[nodiscard]] TextView text(NodeRef text_node) const& noexcept;
    TextView text(NodeRef text_node) const&& = delete;

    // An element's attributes, in document order. Requirement: index <
    // attribute_count(element). Borrowed as name().
    [[nodiscard]] usize attribute_count(NodeRef element) const noexcept;
    [[nodiscard]] TextView attribute_name(NodeRef element, usize index) const& noexcept;
    TextView attribute_name(NodeRef element, usize index) const&& = delete;
    [[nodiscard]] TextView attribute_value(NodeRef element, usize index) const& noexcept;
    TextView attribute_value(NodeRef element, usize index) const&& = delete;
    // The value of the attribute named `attribute_name`, or none.
    [[nodiscard]] Optional<TextView> find_attribute(NodeRef element, TextView attribute_name) const& noexcept;
    Optional<TextView> find_attribute(NodeRef element, TextView attribute_name) const&& = delete;

    // An element's content (child elements and text nodes) in document
    // order. In strict mode an element's content is its child elements, or
    // at most one text node.
    [[nodiscard]] usize child_count(NodeRef element) const noexcept;
    [[nodiscard]] Optional<NodeRef> first_child(NodeRef element) const noexcept;
    [[nodiscard]] Optional<NodeRef> next_sibling(NodeRef node) const noexcept;

    [[nodiscard]] ElementLocation location(NodeRef element) const noexcept;
    [[nodiscard]] AttributeLocation attribute_location(NodeRef element, usize index) const noexcept;

private:
    friend class DocumentReader;

    [[nodiscard]] const detail::Node& node_at(NodeRef node) const noexcept;
    [[nodiscard]] const detail::Node& element_at(NodeRef element) const noexcept;
    [[nodiscard]] const detail::Attribute& attribute_at(NodeRef element, usize index) const noexcept;
    [[nodiscard]] TextView arena_text(usize offset, usize count) const noexcept;

    Vector<detail::Node> nodes_{};
    Vector<detail::Attribute> attributes_{};
    Vector<char> arena_{};
    usize element_count_{0};
};

// Why a read failed and where.
struct ReadFailure final {
    Error error{Error::none};
    SourcePosition position{};
};

// The outcome of a read: its Document or its ReadFailure, never both
// (house style, section 2). A tagged union with a layout defined here,
// built only through success() and failure() and read only through
// document() and error(), as OperationResult.
class ReadResult final {
public:
    [[nodiscard]] static ReadResult success(Document read_document) noexcept;
    [[nodiscard]] static ReadResult failure(const ReadFailure& failed) noexcept;

    ReadResult(ReadResult&& other) noexcept;
    ReadResult(const ReadResult&) = delete;
    ReadResult& operator=(const ReadResult&) = delete;
    ReadResult& operator=(ReadResult&&) = delete;
    ~ReadResult();

    [[nodiscard]] bool succeeded() const noexcept { return outcome_ == Outcome::success; }
    [[nodiscard]] bool failed() const noexcept { return outcome_ == Outcome::failure; }

    // The document, or null on failure. Borrowed from this result.
    [[nodiscard]] const Document* document() const& noexcept;
    [[nodiscard]] Document* document() & noexcept;
    const Document* document() const&& = delete;
    Document* document() && = delete;
    // The failure, or null on success. Borrowed from this result.
    [[nodiscard]] const ReadFailure* error() const& noexcept;
    const ReadFailure* error() const&& = delete;

private:
    enum class Outcome : u8 {
        success = 0,
        failure = 1,
    };
    struct DocumentTag final {};
    struct FailureTag final {};
    union State {
        Document document;
        ReadFailure failure;
        State(DocumentTag, Document&& moved) noexcept : document(static_cast<Document&&>(moved)) {}
        State(FailureTag, const ReadFailure& failed) noexcept : failure(failed) {}
        // ReadResult's destructor ends the active member's lifetime.
        ~State() {}
    };

    ReadResult(DocumentTag tag, Document&& read_document) noexcept;
    ReadResult(FailureTag tag, const ReadFailure& failed) noexcept;

    Outcome outcome_;
    State state_;
};

// Reads one document from `utf8` (bytes, checked here: an ill-formed
// sequence is invalid_utf8 at its offset). The whole input is checked
// before a result is returned; on any error the result holds the error and
// where it was found, and nothing else is produced. The document owns
// copies of everything it holds; `utf8` is not borrowed past the call.
// Storage: the arena is sized once to the input's length; nodes and
// attributes grow within the limits.
[[nodiscard]] ReadResult read(View<char> utf8, const Limits& limits, ReadMode mode) noexcept;
[[nodiscard]] ReadResult read(View<char> utf8) noexcept;

struct WriteOptions final {
    // Spaces per nesting level; zero writes each element on its own line
    // without indentation (see allow_mixed_content for the compact form).
    u32 indent_spaces{2};
    // Begins the text with <?xml version="1.0" encoding="UTF-8"?> and LF.
    bool declaration{true};
    // Lets an element hold both text and child elements. With
    // indent_spaces zero the writer is compact: it adds no character
    // anywhere (no newline, no indentation), so the text and whitespace a
    // lenient read kept are written back exactly. With indentation, an
    // element whose first content is text writes everything inside it
    // inline (no added whitespace); one whose first content is a child
    // element indents its children, so text after them follows a newline.
    bool allow_mixed_content{false};
};

// Writes a document that read() accepts under the same limits (in strict
// mode, or lenient mode for mixed content), appending to a Utf8String it
// borrows (house style, section 6: the caller holds the storage and sees
// its size). Calls describe the tree in document order: start_element,
// its attributes, its content (text and child elements), end_element.
//
// The output is deterministic: attributes in the order given, LF line
// ends, `<name/>` for an element with no content, text on its element's
// own line, and the same escaping every time ('&', '<' and '>' in text,
// with CR as &#13;; '&', '<', '>', '"', tab, LF and CR in attribute
// values), so writing what read() returned for a written document
// reproduces it byte for byte. Names, values, counts and depth are
// validated against the limits as they are written; in strict mode, text
// beside a child element is mixed_content.
//
// The first failure is kept and every later call does nothing; finish()
// and error() report it. After a failure the string holds an unspecified
// prefix of the document.
//
// Borrows `output`: declare the writer after the string.
class Writer final {
public:
    Writer(Utf8String& output, const WriteOptions& options, const Limits& limits) noexcept;
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    // Opens an element (the root, or a child of the open element).
    void start_element(View<char> name) noexcept;
    // An attribute of the element just opened, before any content.
    void attribute(View<char> name, View<char> value) noexcept;
    // Character data inside the open element. Empty text writes nothing.
    void text(View<char> characters) noexcept;
    // Closes the open element.
    void end_element() noexcept;
    // Writes `element` of `document` and everything below it, as the calls
    // above would, in explicit work storage (no recursion).
    void copy(const Document& document, NodeRef element) noexcept;

    // Success once the root has been closed and the text fits
    // maximum_input_bytes; otherwise the first failure (writer_misuse while
    // an element is open or none was written; input_too_large when the
    // text written by this writer is longer than maximum_input_bytes).
    [[nodiscard]] Error finish() noexcept;
    [[nodiscard]] Error error() const noexcept { return failure_; }

private:
    // One open element.
    struct Frame final {
        // Its name, as written in the output (for the end tag).
        usize name_offset{0};
        usize name_count{0};
        // The start tag still takes attributes (no '>' written yet).
        bool tag_open{true};
        // Written inside an inline context: no indentation before it and
        // no newline after it.
        bool inline_self{false};
        // Its children go inline (compact, inline itself, or text came
        // first).
        bool inline_children{false};
        bool has_text{false};
        bool has_child{false};
        // The last thing written inside it was a block child, which ended
        // its line: the end tag is indented.
        bool ends_with_block_child{false};
        u32 attribute_count{0};
        // Bytes of the current run of text (since the last child).
        usize run_bytes{0};
    };

    // An attribute name of the open start tag, as written in the output.
    struct WrittenName final {
        usize offset{0};
        usize count{0};
    };

    [[nodiscard]] bool begin() noexcept;
    void fail(Error error) noexcept;
    void append(TextView piece) noexcept;
    void append_bytes(const char* bytes, usize count) noexcept;
    void append_escaped(View<char> text, bool attribute_value) noexcept;
    void indent(usize depth) noexcept;
    [[nodiscard]] TextView output_text(usize offset, usize count) const noexcept;

    Utf8String& output_;
    WriteOptions options_;
    Limits limits_;
    usize start_count_{0};
    Vector<Frame> frames_{};
    Vector<WrittenName> attribute_names_{};
    u32 element_count_{0};
    bool begun_{false};
    bool root_closed_{false};
    Error failure_{Error::none};
};

} // namespace stxlib::xml
