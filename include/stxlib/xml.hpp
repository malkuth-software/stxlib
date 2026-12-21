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
// content), children linked by index and to their parent; every decoded
// name, value and text lives in one byte arena no larger than the input.
// Neither reading, querying, walking (Walk) nor destroying a document
// recurses. Each element can also record where it was written (byte
// offsets into the input), for editors that change the text in place.
//
// Two ways to hold a document, one reader (src/algorithms/xml/reader.cpp)
// behind both:
// - read() allocates: the arena once, sized to the input; the node and
//   attribute tables grow by doubling within the limits; one frame table of
//   maximum_depth entries for the read. The document owns them.
// - Storage::read() allocates nothing (docs/XML.md): every table lives in
//   one block the caller gives a Storage once, at start-up or from static
//   storage, sized by StorageLimits through storage_bytes(). A read that
//   would need more than a table holds ends with that table's named
//   failure (node_storage_exceeded, attribute_storage_exceeded,
//   arena_storage_exceeded, entity_storage_exceeded) and where in the input
//   it was reached, never with a truncated document. The document a Storage
//   lends is valid until that storage's next read or reset: it carries the
//   storage's generation, and every query on a stale one fails as a
//   requirement (Document::current() says which it is).
// The writer likewise appends to a Utf8String, or writes into a block the
// caller gives it and refuses with output_storage_exceeded when it is full.
// A build with STXLIB_XML_BOUNDED_ONLY (CMake, on by default with the
// fixed-region allocator) declares only the bounded forms: read() and the
// Utf8String writer do not exist there, so nothing allocates by accident.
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
    // Bounded forms (Storage, the bounded Writer): the storage was not set
    // up (Storage::set_up never accepted), or the writer's block is null,
    // misaligned or too small for maximum_depth frames.
    storage_not_ready = 30,
    // Storage::read: the document needs more nodes (elements and text
    // nodes together) than StorageLimits::maximum_nodes.
    node_storage_exceeded = 31,
    // Storage::read: more attributes in the document, all elements
    // together, than StorageLimits::maximum_attributes.
    attribute_storage_exceeded = 32,
    // Storage::read: more decoded names, values and text than
    // StorageLimits::maximum_arena_bytes.
    arena_storage_exceeded = 33,
    // Storage::read, lenient only: more decoded entity values than
    // StorageLimits::maximum_entity_bytes (zero refuses every entity
    // declaration).
    entity_storage_exceeded = 34,
    // The bounded Writer: the output does not fit its block.
    output_storage_exceeded = 35,
    // Storage::read: the storage's generation counter is at its maximum, so
    // no further document can be told apart from an earlier one (house
    // style, section 3: an identity is never reused).
    generation_exhausted = 36,
};

// A stable lower-case name ("unknown_entity"), for messages. A value
// outside the set yields "unknown".
struct error_name_t final {
    [[nodiscard]] TextView operator()(Error error) const noexcept;
};
inline constexpr error_name_t error_name{};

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
// queries. Fields that do not belong to the node's kind are zero. 48 bytes
// on 64-bit targets; where it was written is a side table (ElementLocation,
// one per node) that a Storage may leave out.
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
    // The element that holds it; 0 for the root (and for the root's
    // children: the root is node 0).
    u32 parent{0};
};

// One attribute: name and value in the arena. 32 bytes on 64-bit targets;
// where it was written is a side table (AttributeLocation).
struct Attribute final {
    usize name_offset{0};
    usize name_count{0};
    usize value_offset{0};
    usize value_count{0};
};

// One open element of a read: its node, its last content node (0 while
// none), where its current text run starts in the arena, and whether it
// has a child element.
struct ReaderFrame final {
    u32 node{0};
    u32 last_child{0};
    usize run_start{0};
    bool has_element_child{false};
};

// One open element of a Writer.
struct WriterFrame final {
    // Its name, as written in the output (for the end tag).
    usize name_offset{0};
    usize name_count{0};
    // The start tag still takes attributes (no '>' written yet).
    bool tag_open{true};
    // Written inside an inline context: no indentation before it and no
    // newline after it.
    bool inline_self{false};
    // Its children go inline (compact, inline itself, or text came first).
    bool inline_children{false};
    bool has_text{false};
    bool has_child{false};
    // The last thing written inside it was a block child, which ended its
    // line: the end tag is indented.
    bool ends_with_block_child{false};
    u32 attribute_count{0};
    // Only an open start tag takes attributes. Its duplicate filter
    // gives way to the text count on the first text or child.
    union {
        usize attribute_bits{0};
        usize run_bytes;
    };
};

// The tables a document's queries read: the first node_count nodes, and so
// on. Mutable pointers only so that an owning document can release them;
// Document's queries never write. The location tables are null when not
// recorded (a Storage set up without locations).
struct DocumentTables final {
    Node* nodes{nullptr};
    u32 node_count{0};
    Attribute* attributes{nullptr};
    u32 attribute_count{0};
    ElementLocation* element_locations{nullptr};
    AttributeLocation* attribute_locations{nullptr};
    char* arena{nullptr};
    usize arena_count{0};
    u32 element_count{0};
    // The deepest element's depth (the root is 1); 0 for no document.
    u32 depth{0};
};

// The tables a read fills, with their capacities (entries; bytes for the
// arena and the entity text). A Storage holds one set, carved from its
// block at set-up; read() grows its own.
struct ReadTables final {
    Node* nodes{nullptr};
    u32 node_capacity{0};
    Attribute* attributes{nullptr};
    u32 attribute_capacity{0};
    // One per node and one per attribute, or null: locations not recorded.
    ElementLocation* element_locations{nullptr};
    AttributeLocation* attribute_locations{nullptr};
    char* arena{nullptr};
    usize arena_capacity{0};
    ReaderFrame* frames{nullptr};
    u32 frame_capacity{0};
    // Lenient mode: the decoded values of the DOCTYPE's entities.
    char* entity_text{nullptr};
    usize entity_capacity{0};
};

// Releases an owning document's tables (read(); null for a borrowed one).
using ReleaseTables = void (*)(DocumentTables& tables) noexcept;

// Builds documents for Storage and read() (src/algorithms/xml/).
class DocumentAccess;

} // namespace detail

class Storage;

// A read document: owning (read()) or borrowed from a Storage
// (Storage::read). Both answer the same queries. A borrowed document is
// valid while its storage lives and until the storage's next read or
// reset; after that every query below fails as a requirement, and
// current() is false. Moving a document moves its tables (or its borrow);
// the moved-from document is empty.
class Document final {
public:
    // The empty document: no root. A read gives a document with a root.
    Document() noexcept = default;
    Document(Document&& other) noexcept;
    Document& operator=(Document&& other) noexcept;
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;
    // Releases an owning document's tables; a borrowed one releases nothing.
    ~Document();

    // False for a borrowed document whose storage has read again or been
    // reset since it was lent; true otherwise (an owning or empty one).
    [[nodiscard]] bool current() const noexcept;
    // Whether the document is borrowed from a Storage.
    [[nodiscard]] bool borrowed() const noexcept { return lender_ != nullptr; }
    // Whether location() and attribute_location() may be asked: always for
    // read(), for Storage::read when its limits ask for locations.
    [[nodiscard]] bool has_locations() const noexcept;

    // Whether the document has a root (every successfully read one does).
    [[nodiscard]] bool has_root() const noexcept;
    // The root element. Requirement: has_root().
    [[nodiscard]] NodeRef root() const noexcept;
    // Nodes, elements and text together; NodeRef{0} to NodeRef{count - 1}
    // walk them in document order (each element before its content).
    [[nodiscard]] usize node_count() const noexcept;
    [[nodiscard]] usize element_count() const noexcept;
    // Attributes of every element together.
    [[nodiscard]] usize total_attribute_count() const noexcept;
    // Decoded bytes of names, values and text together.
    [[nodiscard]] usize arena_bytes() const noexcept;
    // The depth of the deepest element (the root is 1), 0 for the empty
    // document: at most the read's Limits::maximum_depth. A Walk from any
    // element reports depths of at most this (DepthWalk).
    [[nodiscard]] u32 depth() const noexcept;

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
    // The element that holds `node`, or none for the root.
    [[nodiscard]] Optional<NodeRef> parent(NodeRef node) const noexcept;

    // Where an element or attribute was written. Requirement:
    // has_locations().
    [[nodiscard]] ElementLocation location(NodeRef element) const noexcept;
    [[nodiscard]] AttributeLocation attribute_location(NodeRef element, usize index) const noexcept;

private:
    friend class detail::DocumentAccess;

    Document(const detail::DocumentTables& tables, const Storage* lender, u64 generation,
             detail::ReleaseTables release) noexcept;

    // Requirement: current(). Every query passes through one of these.
    [[nodiscard]] const detail::DocumentTables& tables() const noexcept;
    [[nodiscard]] const detail::Node& node_at(NodeRef node) const noexcept;
    [[nodiscard]] const detail::Node& element_at(NodeRef element) const noexcept;
    [[nodiscard]] u32 attribute_index(NodeRef element, usize index) const noexcept;
    [[nodiscard]] TextView arena_text(usize offset, usize count) const noexcept;
    void release() noexcept;

    detail::DocumentTables tables_{};
    // The storage a borrowed document came from and its generation then;
    // null for an owning or empty document.
    const Storage* lender_{nullptr};
    u64 generation_{0};
    // Releases an owning document's tables; null when borrowed or empty.
    detail::ReleaseTables release_{nullptr};
};

// A pull walk over an element and everything below it, in document order,
// with no recursion, no storage and no copies: each next() is constant
// time (it follows the first-child, next-sibling and parent links). Every
// element gives start_element, then its content, then end_element; a text
// node gives text; after the walked element's end_element, finished, for
// ever. depth is 1 for the walked element. Borrows the document: declare
// the walk after it; a stale borrowed document fails as its queries do.
enum class WalkEvent : u8 {
    start_element = 0,
    text = 1,
    end_element = 2,
    finished = 3,
};

struct WalkStep final {
    WalkEvent event{WalkEvent::finished};
    NodeRef node{};
    u32 depth{0};
};

class Walk final {
public:
    // Requirement: `element` is an element of `document`.
    Walk(const Document& document, NodeRef element) noexcept;
    Walk(const Document&& document, NodeRef element) = delete;

    [[nodiscard]] WalkStep next() noexcept;
    // Right after a start_element: its content is passed over, and the next
    // step is its end_element. Otherwise does nothing.
    void skip_content() noexcept;

private:
    enum class Phase : u8 {
        // node_ is next to be reported.
        pending = 0,
        // node_'s start_element was reported last.
        entered = 1,
        // node_ is done (its end_element or its text was reported).
        left = 2,
        // node_'s start_element was reported and its content skipped: its
        // end_element is next.
        closing = 3,
        finished = 4,
    };

    const Document* document_;
    u32 top_;
    u32 node_;
    u32 depth_;
    Phase phase_;
};

// ---- depth-typed walks ---------------------------------------------------------
// A walk whose depths are a type bounded by Limit, for consumers that keep
// one entry per open element in fixed storage (a parent stack): a
// DepthStack<Element, Limit> is indexed only by a Depth<Limit>, which only
// a DepthWalk<Limit> mints, so no index into the stack can pass its end and
// the stack needs no bound check and no guard at the write. The bound is the
// document's: a DepthWalk refuses, once at construction, a document deeper
// than Limit (Document::depth), and a walk from any element of an admitted
// document reports depths of at most that. A consumer that reads its
// documents with Limits::maximum_depth <= Limit is never refused.

// A walk depth: 1 for the walked element, at most Limit; 0 is the slot
// above it (the parent of depth 1), and the default.
template <u32 Limit>
class Depth final {
    static_assert(Limit >= 1U && Limit <= depth_ceiling, "Depth: Limit must be 1 to depth_ceiling");

public:
    constexpr Depth() noexcept = default;

    [[nodiscard]] constexpr u32 value() const noexcept { return value_; }
    // Whether this is the walked element's depth.
    [[nodiscard]] constexpr bool is_top() const noexcept { return value_ == 1U; }
    // The depth of the element that holds this one: one less, and 0 stays 0.
    [[nodiscard]] constexpr Depth parent() const noexcept {
        Depth result{};
        result.value_ = value_ == 0U ? 0U : value_ - 1U;
        return result;
    }

    [[nodiscard]] friend constexpr bool operator==(const Depth left, const Depth right) noexcept {
        return left.value_ == right.value_;
    }

private:
    template <u32>
    friend class DepthWalk;

    // Within [0, Limit]: 0 by default, otherwise a DepthWalk's step.
    u32 value_{0};
};

// One entry per depth, 0 to Limit, indexed only by Depth<Limit>: every
// index is within the array by type. Elements are default-constructed.
template <typename Element, u32 Limit>
class DepthStack final {
public:
    constexpr DepthStack() noexcept = default;

    [[nodiscard]] constexpr Element& operator[](const Depth<Limit> depth) noexcept { return slots_[depth.value()]; }
    [[nodiscard]] constexpr const Element& operator[](const Depth<Limit> depth) const noexcept {
        return slots_[depth.value()];
    }

private:
    Element slots_[Limit + 1U]{};
};

template <u32 Limit>
struct DepthStep final {
    WalkEvent event{WalkEvent::finished};
    NodeRef node{};
    Depth<Limit> depth{};
};

// Walk's steps with typed depths. A document deeper than Limit is refused:
// refused() is true and the first step is finished.
template <u32 Limit>
class DepthWalk final {
public:
    // Requirement: `element` is an element of `document`.
    DepthWalk(const Document& document, const NodeRef element) noexcept
        : walk_(document, element), refused_(document.depth() > Limit) {}
    DepthWalk(const Document&& document, NodeRef element) = delete;

    [[nodiscard]] bool refused() const noexcept { return refused_; }

    [[nodiscard]] DepthStep<Limit> next() noexcept {
        DepthStep<Limit> result{};
        if (refused_) return result;
        const WalkStep step = walk_.next();
        result.event = step.event;
        result.node = step.node;
        // At most document.depth(), which construction found <= Limit.
        result.depth.value_ = step.depth;
        return result;
    }
    // As Walk::skip_content.
    void skip_content() noexcept { walk_.skip_content(); }

private:
    Walk walk_;
    bool refused_;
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

// ---- bounded storage (docs/XML.md) -------------------------------------------

// What a Storage holds, each bound explicit. A read that needs more than
// one of them ends with that one's named failure.
struct StorageLimits final {
    // Elements and text nodes together. At least 1.
    u32 maximum_nodes{0};
    // Attributes of every element together.
    u32 maximum_attributes{0};
    // Decoded names, values and text together. A strict document needs at
    // most its input's length; a lenient one adds its entity expansions.
    usize maximum_arena_bytes{0};
    // Open elements; 1 to depth_ceiling. A read's Limits::maximum_depth
    // must not exceed it.
    u32 maximum_depth{0};
    // Lenient mode: decoded entity values of the DOCTYPE together. Zero
    // refuses every entity declaration (entity_storage_exceeded).
    usize maximum_entity_bytes{0};
    // Records where each element and attribute was written (Document::
    // location); 40 bytes per node and 24 per attribute more.
    bool locations{false};
};

// The alignment the block given to a Storage or a bounded Writer must have.
inline constexpr usize storage_alignment = 16;

namespace detail {

// Adds a table of `count` entries of `entry_bytes`, rounded up to
// storage_alignment, to `total`; false when not representable.
[[nodiscard]] constexpr bool add_table_bytes(usize& total, const usize count, const usize entry_bytes) noexcept {
    if (count != 0U && entry_bytes > usize_max / count) return false;
    const usize bytes = count * entry_bytes;
    if (bytes > usize_max - (storage_alignment - 1U)) return false;
    const usize rounded = (bytes + (storage_alignment - 1U)) & ~(storage_alignment - 1U);
    if (total > usize_max - rounded) return false;
    total += rounded;
    return true;
}

// a * b, or `cap` when it is larger (or not representable).
[[nodiscard]] constexpr usize capped_product(const usize a, const usize b, const usize cap) noexcept {
    if (a != 0U && b > cap / a) return cap;
    const usize product = a * b;
    return product;
}

[[nodiscard]] constexpr usize smaller_of(const usize a, const usize b) noexcept {
    if (a < b) return a;
    return b;
}

} // namespace detail

// Whether `limits` can describe a Storage: at least one node and a depth
// of 1 to depth_ceiling.
struct storage_limits_valid_t final {
    [[nodiscard]] constexpr bool operator()(const StorageLimits& limits) const noexcept {
        const bool valid = limits.maximum_nodes >= 1U && limits.maximum_depth >= 1U && limits.maximum_depth <= depth_ceiling;
        return valid;
    }
};
inline constexpr storage_limits_valid_t storage_limits_valid{};

// The bytes a Storage with `limits` needs, at storage_alignment: the node
// table, the attribute table, the location tables when asked for, the
// frame table (maximum_depth), the arena and the entity text, each rounded
// up to storage_alignment, in that order. Zero when the limits are not
// valid or the total is not representable.
struct storage_bytes_t final {
    [[nodiscard]] constexpr usize operator()(const StorageLimits& limits) const noexcept {
        if (!storage_limits_valid(limits)) return 0;
        usize total = 0;
        bool fits = detail::add_table_bytes(total, limits.maximum_nodes, sizeof(detail::Node));
        fits = fits && detail::add_table_bytes(total, limits.maximum_attributes, sizeof(detail::Attribute));
        if (limits.locations) {
            fits = fits && detail::add_table_bytes(total, limits.maximum_nodes, sizeof(ElementLocation));
            fits = fits && detail::add_table_bytes(total, limits.maximum_attributes, sizeof(AttributeLocation));
        }
        fits = fits && detail::add_table_bytes(total, limits.maximum_depth, sizeof(detail::ReaderFrame));
        fits = fits && detail::add_table_bytes(total, limits.maximum_arena_bytes, 1);
        fits = fits && detail::add_table_bytes(total, limits.maximum_entity_bytes, 1);
        if (!fits) return 0;
        return total;
    }
};
inline constexpr storage_bytes_t storage_bytes{};

// StorageLimits under which a Storage never refuses a document that read()
// accepts under `limits` and `mode` (with locations): every table at the
// most such a document can need. A node, an attribute and each byte of the
// arena come from distinct input bytes, so each is also capped by the
// input bound: nodes at most maximum_elements times 2 (strict: at most one
// text node per element) or 3 (lenient: text around every child), and at
// most maximum_input_bytes; attributes at most maximum_elements times
// maximum_attributes_per_element, and at most a quarter of the input
// (` a=""` is the shortest); the arena the input, plus
// maximum_expansion_bytes in lenient mode; the entity text the input in
// lenient mode, else zero. A caller who knows its documents better states
// smaller limits.
struct storage_limits_for_t final {
    [[nodiscard]] constexpr StorageLimits operator()(const Limits& limits, const ReadMode mode) const noexcept {
        const bool lenient = mode == ReadMode::lenient;
        const usize input = limits.maximum_input_bytes;
        const usize nodes_per_element = lenient ? 3U : 2U;
        usize nodes = detail::capped_product(limits.maximum_elements, nodes_per_element, u32_max);
        nodes = detail::smaller_of(nodes, input);
        usize attributes = detail::capped_product(limits.maximum_elements, limits.maximum_attributes_per_element, u32_max);
        attributes = detail::smaller_of(attributes, input / 4U);
        usize arena = input;
        if (lenient) {
            arena = limits.maximum_expansion_bytes > usize_max - input ? usize_max : input + limits.maximum_expansion_bytes;
        }
        StorageLimits result{};
        result.maximum_nodes = static_cast<u32>(nodes == 0U ? 1U : nodes);
        result.maximum_attributes = static_cast<u32>(attributes);
        result.maximum_arena_bytes = arena;
        result.maximum_depth = limits.maximum_depth;
        result.maximum_entity_bytes = lenient ? input : 0U;
        result.locations = true;
        return result;
    }
};
inline constexpr storage_limits_for_t storage_limits_for{};

// A block for a Storage or a bounded Writer, aligned for it, for static
// storage or a start-up object: StorageBlock<storage_bytes(limits)>.
template <usize Bytes>
struct StorageBlock final {
    static_assert(Bytes > 0U, "xml::StorageBlock: size it with storage_bytes or writer_storage_bytes");
    alignas(storage_alignment) unsigned char bytes[Bytes];
};

// Storage::set_up's answer: accepted, or refused and why. A refusal leaves
// the storage as it was.
enum class SetUp : u8 {
    accepted = 0,
    // The limits are not valid (storage_limits_valid).
    refused_invalid_limits = 1,
    // The block is null or shorter than storage_bytes(limits).
    refused_too_small = 2,
    // The block is not aligned to storage_alignment.
    refused_misaligned = 3,
    // The storage was set up already: once only.
    refused_already_set_up = 4,
};

// A stable lower-case name ("refused_too_small"), for messages.
struct set_up_name_t final {
    [[nodiscard]] TextView operator()(SetUp answer) const noexcept;
};
inline constexpr set_up_name_t set_up_name{};

// Fixed memory for reading XML: the node, attribute, location, frame,
// arena and entity tables, in one block the caller gives once and keeps
// alive while the storage lives. A read into it never allocates; a limit
// it would pass is that limit's named failure at the place in the input
// where it was reached.
//
// States: not set up (every read is storage_not_ready) and ready. Each
// read and each reset begins a new generation, which ends the documents
// lent before it, whether the read succeeds or fails; nothing is carried
// from one read to the next, so a storage is reused after a failure as
// after a success. Not copyable or movable (its documents point at it).
// Not synchronized: one thread at a time.
class Storage final {
public:
    Storage() noexcept = default;
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;
    Storage(Storage&&) = delete;
    Storage& operator=(Storage&&) = delete;
    // Releases nothing: the block is the caller's. Its documents must not
    // outlive it.
    ~Storage() = default;

    // Takes `memory` (`bytes` long, aligned to storage_alignment, at least
    // storage_bytes(limits)) for the tables `limits` describe, and creates
    // the typed arrays in it. Each read constructs just its live entries.
    // Unused capacity is left untouched. A refusal writes nothing.
    // Once only. Keep the input separate from this workspace.
    [[nodiscard]] SetUp set_up(void* memory, usize bytes, const StorageLimits& limits) noexcept;

    [[nodiscard]] bool ready() const noexcept { return ready_; }
    // The limits set up (zero before).
    [[nodiscard]] const StorageLimits& limits() const noexcept { return limits_; }
    // Increases with every read and reset; a lent document keeps the one it
    // was read in.
    [[nodiscard]] u64 generation() const noexcept { return generation_; }

    // Reads one document into the storage, as read() would under the same
    // limits and mode, except that the tables are the storage's: the
    // document is borrowed from it (valid until the next read or reset).
    // Before any input is read: storage_not_ready when not set up,
    // invalid_limits when limits.maximum_depth is invalid or more than the
    // storage's maximum_depth, generation_exhausted at the last generation.
    // `utf8` is not borrowed past the call.
    [[nodiscard]] ReadResult read(View<char> utf8, const Limits& limits, ReadMode mode) noexcept;
    // Ends the documents lent so far (a new generation) without reading.
    void reset() noexcept;

private:
    detail::ReadTables tables_{};
    StorageLimits limits_{};
    u64 generation_{0};
    bool ready_{false};
};

#if !defined(STXLIB_XML_BOUNDED_ONLY)
// Reads one document from `utf8` (bytes, checked here: an ill-formed
// sequence is invalid_utf8 at its offset). The whole input is checked
// before a result is returned; on any error the result holds the error and
// where it was found, and nothing else is produced. The document owns
// copies of everything it holds; `utf8` is not borrowed past the call.
// Storage: the arena is sized once to the input's length; nodes and
// attributes grow within the limits. Not declared in a bounded-only build
// (STXLIB_XML_BOUNDED_ONLY): use Storage::read.
struct read_t final {
    [[nodiscard]] ReadResult operator()(View<char> utf8, const Limits& limits, ReadMode mode) const noexcept;
    [[nodiscard]] ReadResult operator()(View<char> utf8) const noexcept;
};
inline constexpr read_t read{};
#endif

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

// The bytes a bounded Writer's block needs for `maximum_depth` open
// elements and `output_bytes` of text: the frame table first, rounded up
// to storage_alignment, then the output. Zero when maximum_depth is 0 or
// above depth_ceiling, or the total is not representable.
struct writer_frame_bytes_t final {
    [[nodiscard]] constexpr usize operator()(const u32 maximum_depth) const noexcept {
        if (maximum_depth == 0U || maximum_depth > depth_ceiling) return 0;
        usize total = 0;
        if (!detail::add_table_bytes(total, maximum_depth, sizeof(detail::WriterFrame))) return 0;
        return total;
    }
};
inline constexpr writer_frame_bytes_t writer_frame_bytes{};
struct writer_storage_bytes_t final {
    [[nodiscard]] constexpr usize operator()(const u32 maximum_depth, const usize output_bytes) const noexcept {
        const usize frames = writer_frame_bytes(maximum_depth);
        if (frames == 0U || output_bytes > usize_max - frames) return 0;
        const usize total = frames + output_bytes;
        return total;
    }
};
inline constexpr writer_storage_bytes_t writer_storage_bytes{};

namespace detail {

// The calls of a Writer that appends to a Utf8String
// (src/algorithms/xml/allocating.cpp); a bounded Writer has none.
struct WriterHost final {
    bool (*append)(Utf8String& output, const char* bytes, usize count) noexcept;
    const char* (*data)(const Utf8String& output) noexcept;
    void (*release_frames)(WriterFrame* frames) noexcept;
};

} // namespace detail

// Writes a document that read() accepts under the same limits (in strict
// mode, or lenient mode for mixed content). Two outputs:
// - appending to a Utf8String it borrows (house style, section 6: the
//   caller holds the storage and sees its size). Not declared in a
//   bounded-only build (STXLIB_XML_BOUNDED_ONLY);
// - into a block the caller gives it, writer_storage_bytes(maximum_depth,
//   output_bytes) long: its frames, then the text. Nothing is allocated;
//   a piece that does not fit is output_storage_exceeded, and the text is
//   then what was written before that piece. output() is the text.
// Calls describe the tree in document order: start_element, its
// attributes, its content (text and child elements), end_element.
//
// The output is deterministic: attributes in the order given, LF line
// ends, `<name/>` for an element with no content, text on its element's
// own line, and the same escaping every time ('&', '<' and '>' in text,
// with CR as &#13;; '&', '<', '>', '"', tab, LF and CR in attribute
// values), so writing what read() (or Storage::read) returned for a
// written document reproduces it byte for byte, whichever output. Names,
// values, counts and depth are validated against the limits as they are
// written; in strict mode, text beside a child element is mixed_content.
//
// The first failure is kept and every later call does nothing; finish()
// and error() report it. After a failure the output holds an unspecified
// prefix of the document.
//
// Borrows its output (the string or the block): declare the writer after
// it.
class Writer final {
public:
#if !defined(STXLIB_XML_BOUNDED_ONLY)
    // Appends to `output`. Its frame table (maximum_depth entries) is
    // allocated here, once; a refusal is out_of_memory at the first call.
    Writer(Utf8String& output, const WriteOptions& options, const Limits& limits) noexcept;
#endif
    // Writes into `memory` (`bytes` long, aligned to storage_alignment):
    // writer_frame_bytes(limits.maximum_depth) of frames, the rest text. A
    // block that is null, misaligned or smaller than the frames is
    // storage_not_ready at the first call.
    Writer(void* memory, usize bytes, const WriteOptions& options, const Limits& limits) noexcept;
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    ~Writer();

    // Opens an element (the root, or a child of the open element).
    void start_element(View<char> name) noexcept;
    // An attribute of the element just opened, before any content.
    void attribute(View<char> name, View<char> value) noexcept;
    // Character data inside the open element. Empty text writes nothing.
    void text(View<char> characters) noexcept;
    // Closes the open element.
    void end_element() noexcept;
    // Writes `element` of `document` and everything below it, as the calls
    // above would, by a Walk (no recursion, no storage).
    void copy(const Document& document, NodeRef element) noexcept;

    // Success once the root has been closed and the text fits
    // maximum_input_bytes; otherwise the first failure (writer_misuse while
    // an element is open or none was written; input_too_large when the
    // text written by this writer is longer than maximum_input_bytes).
    [[nodiscard]] Error finish() noexcept;
    [[nodiscard]] Error error() const noexcept { return failure_; }
    // The text this writer has written (for the Utf8String form, what it
    // appended). Borrowed from the output: valid until the next call or
    // until the output changes.
    [[nodiscard]] TextView output() const& noexcept;
    TextView output() const&& = delete;

private:
    [[nodiscard]] bool begin() noexcept;
    void fail(Error error) noexcept;
    void append(TextView piece) noexcept;
    void append_bytes(const char* bytes, usize count) noexcept;
    void append_escaped(View<char> text, bool attribute_value, usize source_offset) noexcept;
    [[nodiscard]] usize output_source_offset(View<char> input) const noexcept;
    [[nodiscard]] const char* output_source(View<char> input, usize offset) const noexcept;
    void indent(usize depth) noexcept;
    [[nodiscard]] usize output_count() const noexcept;
    [[nodiscard]] const char* output_data() const noexcept;
    [[nodiscard]] TextView output_text(usize offset, usize count) const noexcept;
    [[nodiscard]] bool attribute_written(View<char> name) const noexcept;
    [[nodiscard]] detail::WriterFrame& top_frame() noexcept;

    // The Utf8String form: the string and its calls; both null when bounded.
    Utf8String* string_{nullptr};
    const detail::WriterHost* host_{nullptr};
    // The bounded form: the text part of the block and how much is written.
    char* buffer_{nullptr};
    usize buffer_capacity_{0};
    usize buffer_count_{0};
    // The open elements: at most frame_capacity_ (maximum_depth) of them.
    detail::WriterFrame* frames_{nullptr};
    u32 frame_count_{0};
    u32 frame_capacity_{0};
    WriteOptions options_;
    Limits limits_;
    // The output's length when the writer began (0 when bounded).
    usize start_count_{0};
    u32 element_count_{0};
    bool begun_{false};
    bool root_closed_{false};
    Error failure_{Error::none};
};

} // namespace stxlib::xml
