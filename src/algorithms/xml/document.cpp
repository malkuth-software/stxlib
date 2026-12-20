// stxlib::xml: error names, the document's queries, the pull walk and the
// read result (include/stxlib/xml.hpp). Part of the bounded core
// (core.hpp): nothing here allocates; an owning document's tables are
// released through the function read() gave it.

#include "algorithms/xml/core.hpp"
#include "stxlib/require.hpp"
#include "stxlib/xml.hpp"

namespace stxlib::xml {

TextView error_name_t::operator()(const Error error) const noexcept {
    switch (error) {
    case Error::none: return "none";
    case Error::invalid_limits: return "invalid_limits";
    case Error::input_too_large: return "input_too_large";
    case Error::unsupported_encoding: return "unsupported_encoding";
    case Error::invalid_utf8: return "invalid_utf8";
    case Error::invalid_character: return "invalid_character";
    case Error::unexpected_end: return "unexpected_end";
    case Error::syntax_error: return "syntax_error";
    case Error::invalid_name: return "invalid_name";
    case Error::name_too_long: return "name_too_long";
    case Error::value_too_long: return "value_too_long";
    case Error::depth_exceeded: return "depth_exceeded";
    case Error::element_limit_exceeded: return "element_limit_exceeded";
    case Error::attribute_limit_exceeded: return "attribute_limit_exceeded";
    case Error::duplicate_attribute: return "duplicate_attribute";
    case Error::mismatched_end_tag: return "mismatched_end_tag";
    case Error::unknown_entity: return "unknown_entity";
    case Error::invalid_character_reference: return "invalid_character_reference";
    case Error::doctype_refused: return "doctype_refused";
    case Error::processing_instruction_refused: return "processing_instruction_refused";
    case Error::cdata_refused: return "cdata_refused";
    case Error::invalid_declaration: return "invalid_declaration";
    case Error::invalid_comment: return "invalid_comment";
    case Error::missing_root_element: return "missing_root_element";
    case Error::content_after_root: return "content_after_root";
    case Error::mixed_content: return "mixed_content";
    case Error::out_of_memory: return "out_of_memory";
    case Error::writer_misuse: return "writer_misuse";
    case Error::entity_refused: return "entity_refused";
    case Error::expansion_limit_exceeded: return "expansion_limit_exceeded";
    case Error::storage_not_ready: return "storage_not_ready";
    case Error::node_storage_exceeded: return "node_storage_exceeded";
    case Error::attribute_storage_exceeded: return "attribute_storage_exceeded";
    case Error::arena_storage_exceeded: return "arena_storage_exceeded";
    case Error::entity_storage_exceeded: return "entity_storage_exceeded";
    case Error::output_storage_exceeded: return "output_storage_exceeded";
    case Error::generation_exhausted: return "generation_exhausted";
    }
    return "unknown";
}

TextView set_up_name_t::operator()(const SetUp answer) const noexcept {
    switch (answer) {
    case SetUp::accepted: return "accepted";
    case SetUp::refused_invalid_limits: return "refused_invalid_limits";
    case SetUp::refused_too_small: return "refused_too_small";
    case SetUp::refused_misaligned: return "refused_misaligned";
    case SetUp::refused_already_set_up: return "refused_already_set_up";
    }
    return "unknown";
}

// ---- the document -----------------------------------------------------------

Document::Document(const detail::DocumentTables& tables, const Storage* const lender, const u64 generation,
                   const detail::ReleaseTables release) noexcept
    : tables_(tables), lender_(lender), generation_(generation), release_(release) {}

Document::Document(Document&& other) noexcept
    : tables_(other.tables_), lender_(other.lender_), generation_(other.generation_), release_(other.release_) {
    other.tables_ = detail::DocumentTables{};
    other.lender_ = nullptr;
    other.generation_ = 0;
    other.release_ = nullptr;
}

Document& Document::operator=(Document&& other) noexcept {
    if (this == &other) return *this;
    release();
    tables_ = other.tables_;
    lender_ = other.lender_;
    generation_ = other.generation_;
    release_ = other.release_;
    other.tables_ = detail::DocumentTables{};
    other.lender_ = nullptr;
    other.generation_ = 0;
    other.release_ = nullptr;
    return *this;
}

Document::~Document() { release(); }

// Leaves the document empty.
void Document::release() noexcept {
    if (release_ != nullptr) release_(tables_);
    tables_ = detail::DocumentTables{};
    lender_ = nullptr;
    generation_ = 0;
    release_ = nullptr;
}

bool Document::current() const noexcept {
    if (lender_ == nullptr) return true;
    const bool same = (*lender_).generation() == generation_;
    return same;
}

const detail::DocumentTables& Document::tables() const noexcept {
    STXLIB_REQUIRE(current(), "xml::Document: its storage has read again or been reset (a stale document)");
    return tables_;
}

bool Document::has_locations() const noexcept {
    const bool result = tables().element_locations != nullptr;
    return result;
}

bool Document::has_root() const noexcept {
    const bool result = tables().node_count != 0U;
    return result;
}

usize Document::node_count() const noexcept {
    const usize result = tables().node_count;
    return result;
}

usize Document::element_count() const noexcept {
    const usize result = tables().element_count;
    return result;
}

usize Document::total_attribute_count() const noexcept {
    const usize result = tables().attribute_count;
    return result;
}

usize Document::arena_bytes() const noexcept {
    const usize result = tables().arena_count;
    return result;
}

u32 Document::depth() const noexcept {
    const u32 result = tables().depth;
    return result;
}

const detail::Node& Document::node_at(const NodeRef node) const noexcept {
    const detail::DocumentTables& held = tables();
    STXLIB_REQUIRE(node.index < held.node_count, "xml::Document: node out of range");
    const detail::Node& found = held.nodes[node.index];
    return found;
}

const detail::Node& Document::element_at(const NodeRef element) const noexcept {
    const detail::Node& found = node_at(element);
    STXLIB_REQUIRE(found.kind == NodeKind::element, "xml::Document: node is not an element");
    return found;
}

// The attribute table's index of `element`'s attribute `index`.
u32 Document::attribute_index(const NodeRef element, const usize index) const noexcept {
    const detail::Node& found = element_at(element);
    STXLIB_REQUIRE(index < found.attribute_count, "xml::Document: attribute index out of range");
    const u32 result = found.first_attribute + static_cast<u32>(index);
    return result;
}

TextView Document::arena_text(const usize offset, const usize count) const noexcept {
    if (count == 0U) return TextView();
    // The reader copied only validated UTF-8 into the arena.
    const TextView result = stxlib::detail::TextViewAccess::adopt_validated(tables().arena + offset, count);
    return result;
}

NodeRef Document::root() const noexcept {
    STXLIB_REQUIRE(has_root(), "xml::Document::root on an empty document");
    const NodeRef result{};
    return result;
}

NodeKind Document::kind(const NodeRef node) const noexcept {
    const NodeKind result = node_at(node).kind;
    return result;
}

bool Document::is_element(const NodeRef node) const noexcept {
    const bool result = node_at(node).kind == NodeKind::element;
    return result;
}

TextView Document::name(const NodeRef element) const& noexcept {
    const detail::Node& found = element_at(element);
    const TextView result = arena_text(found.text_offset, found.text_count);
    return result;
}

TextView Document::text(const NodeRef text_node) const& noexcept {
    const detail::Node& found = node_at(text_node);
    STXLIB_REQUIRE(found.kind == NodeKind::text, "xml::Document::text: node is not text");
    const TextView result = arena_text(found.text_offset, found.text_count);
    return result;
}

usize Document::attribute_count(const NodeRef element) const noexcept {
    const usize result = element_at(element).attribute_count;
    return result;
}

TextView Document::attribute_name(const NodeRef element, const usize index) const& noexcept {
    const detail::Attribute& attribute = tables().attributes[attribute_index(element, index)];
    const TextView result = arena_text(attribute.name_offset, attribute.name_count);
    return result;
}

TextView Document::attribute_value(const NodeRef element, const usize index) const& noexcept {
    const detail::Attribute& attribute = tables().attributes[attribute_index(element, index)];
    const TextView result = arena_text(attribute.value_offset, attribute.value_count);
    return result;
}

Optional<TextView> Document::find_attribute(const NodeRef element, const TextView attribute_name) const& noexcept {
    const detail::Node& found = element_at(element);
    // element_at checked the generation and kind. No mutation or call-out
    // can intervene here. Reject different lengths and suffixes before
    // comparing whole names (common prefixes such as data-* and xmlns:*).
    const usize length = attribute_name.count();
    if (length == 0U || found.attribute_count == 0U) { return Optional<TextView>::none(); }
    const char last = attribute_name.data()[length - 1U];
    const detail::Attribute* const attributes = tables_.attributes + found.first_attribute;
    for (u32 index = 0; index < found.attribute_count; ++index) {
        const detail::Attribute& attribute = attributes[index];
        if (attribute.name_count != length) { continue; }
        const char* const name = tables_.arena + attribute.name_offset;
        if (name[length - 1U] == last && stxlib::detail::bytes_equal(name, attribute_name.data(), length)) {
            return Optional<TextView>::of(arena_text(attribute.value_offset, attribute.value_count));
        }
    }
    return Optional<TextView>::none();
}

usize Document::child_count(const NodeRef element) const noexcept {
    const usize result = element_at(element).child_count;
    return result;
}

Optional<NodeRef> Document::first_child(const NodeRef element) const noexcept {
    const detail::Node& found = element_at(element);
    if (found.first_child == 0U) return Optional<NodeRef>::none();
    return Optional<NodeRef>::of(NodeRef{found.first_child});
}

Optional<NodeRef> Document::next_sibling(const NodeRef node) const noexcept {
    const detail::Node& found = node_at(node);
    if (found.next_sibling == 0U) return Optional<NodeRef>::none();
    return Optional<NodeRef>::of(NodeRef{found.next_sibling});
}

Optional<NodeRef> Document::parent(const NodeRef node) const noexcept {
    const detail::Node& found = node_at(node);
    // The root is node 0 and the only node without a parent.
    if (node.index == 0U) return Optional<NodeRef>::none();
    return Optional<NodeRef>::of(NodeRef{found.parent});
}

ElementLocation Document::location(const NodeRef element) const noexcept {
    // Checks that it is an element of this document.
    static_cast<void>(element_at(element));
    STXLIB_REQUIRE(has_locations(), "xml::Document::location: locations were not recorded");
    const ElementLocation result = tables().element_locations[element.index];
    return result;
}

AttributeLocation Document::attribute_location(const NodeRef element, const usize index) const noexcept {
    const u32 slot = attribute_index(element, index);
    STXLIB_REQUIRE(has_locations(), "xml::Document::attribute_location: locations were not recorded");
    const AttributeLocation result = tables().attribute_locations[slot];
    return result;
}

// ---- the pull walk ----------------------------------------------------------

Walk::Walk(const Document& document, const NodeRef element) noexcept
    : document_(&document), top_(element.index), node_(element.index), depth_(1), phase_(Phase::pending) {
    STXLIB_REQUIRE(document.is_element(element), "xml::Walk: the walked node is not an element");
}

// One step per call: the phase says what was reported last about node_
// (Phase), and the links say where to go next; no stack is kept because
// every node knows its parent.
WalkStep Walk::next() noexcept {
    const Document& document = *document_;
    while (true) {
        switch (phase_) {
        case Phase::pending: {
            const NodeRef node{node_};
            if (document.is_element(node)) {
                phase_ = Phase::entered;
                const WalkStep step{.event = WalkEvent::start_element, .node = node, .depth = depth_};
                return step;
            }
            phase_ = Phase::left;
            const WalkStep step{.event = WalkEvent::text, .node = node, .depth = depth_};
            return step;
        }
        case Phase::entered: {
            const Optional<NodeRef> child = document.first_child(NodeRef{node_});
            if (child.present()) {
                node_ = (*child.value()).index;
                ++depth_;
                phase_ = Phase::pending;
                continue;
            }
            phase_ = Phase::left;
            const WalkStep step{.event = WalkEvent::end_element, .node = NodeRef{node_}, .depth = depth_};
            return step;
        }
        case Phase::left: {
            if (node_ == top_) {
                phase_ = Phase::finished;
                continue;
            }
            const Optional<NodeRef> sibling = document.next_sibling(NodeRef{node_});
            if (sibling.present()) {
                node_ = (*sibling.value()).index;
                phase_ = Phase::pending;
                continue;
            }
            const Optional<NodeRef> holder = document.parent(NodeRef{node_});
            // Below top_ every node has a parent: top_ is reached first.
            STXLIB_REQUIRE(holder.present(), "xml::Walk: a node below the walked element has no parent");
            node_ = (*holder.value()).index;
            --depth_;
            const WalkStep step{.event = WalkEvent::end_element, .node = NodeRef{node_}, .depth = depth_};
            return step;
        }
        case Phase::closing: {
            phase_ = Phase::left;
            const WalkStep step{.event = WalkEvent::end_element, .node = NodeRef{node_}, .depth = depth_};
            return step;
        }
        case Phase::finished: {
            const WalkStep step{.event = WalkEvent::finished, .node = NodeRef{top_}, .depth = 0};
            return step;
        }
        }
        // The fallback for a phase outside the set: the walk ends.
        phase_ = Phase::finished;
    }
}

void Walk::skip_content() noexcept {
    if (phase_ != Phase::entered) return;
    phase_ = Phase::closing;
}

// ---- the read result --------------------------------------------------------

ReadResult ReadResult::success(Document read_document) noexcept {
    ReadResult result(DocumentTag{}, static_cast<Document&&>(read_document));
    return result;
}

ReadResult ReadResult::failure(const ReadFailure& failed) noexcept {
    ReadResult result(FailureTag{}, failed);
    return result;
}

ReadResult::ReadResult(DocumentTag tag, Document&& read_document) noexcept
    : outcome_(Outcome::success), state_(tag, static_cast<Document&&>(read_document)) {}

ReadResult::ReadResult(FailureTag tag, const ReadFailure& failed) noexcept
    : outcome_(Outcome::failure), state_(tag, failed) {}

// Moves the active alternative, as OperationResult's move: the conditional's
// operands are both prvalues of State, so the chosen one initialises state_
// directly.
ReadResult::ReadResult(ReadResult&& other) noexcept
    : outcome_(other.outcome_),
      state_(other.outcome_ == Outcome::success ? State(DocumentTag{}, static_cast<Document&&>(other.state_.document))
                                                : State(FailureTag{}, other.state_.failure)) {}

ReadResult::~ReadResult() {
    if (outcome_ == Outcome::success) state_.document.~Document();
}

const Document* ReadResult::document() const& noexcept {
    if (outcome_ != Outcome::success) return nullptr;
    return &state_.document;
}

Document* ReadResult::document() & noexcept {
    if (outcome_ != Outcome::success) return nullptr;
    return &state_.document;
}

const ReadFailure* ReadResult::error() const& noexcept {
    if (outcome_ != Outcome::failure) return nullptr;
    return &state_.failure;
}

// ---- document access (core.hpp) ---------------------------------------------

namespace detail {

Document DocumentAccess::borrowed(const DocumentTables& tables, const Storage& lender, const u64 generation) noexcept {
    Document result(tables, &lender, generation, nullptr);
    return result;
}

Document DocumentAccess::owned(const DocumentTables& tables, const ReleaseTables release) noexcept {
    Document result(tables, nullptr, 0, release);
    return result;
}

} // namespace detail

} // namespace stxlib::xml
