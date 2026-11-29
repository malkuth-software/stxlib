// stxlib::xml: error names, the document's queries and the read result
// (include/stxlib/xml.hpp).

#include "stxlib/require.hpp"
#include "stxlib/xml.hpp"

namespace stxlib::xml {

TextView error_name(const Error error) noexcept {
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
    }
    return "unknown";
}

// ---- the document -----------------------------------------------------------

const detail::Node& Document::node_at(const NodeRef node) const noexcept {
    STXLIB_REQUIRE(node.index < nodes_.count(), "xml::Document: node out of range");
    const detail::Node& found = nodes_[node.index];
    return found;
}

const detail::Node& Document::element_at(const NodeRef element) const noexcept {
    const detail::Node& found = node_at(element);
    STXLIB_REQUIRE(found.kind == NodeKind::element, "xml::Document: node is not an element");
    return found;
}

const detail::Attribute& Document::attribute_at(const NodeRef element, const usize index) const noexcept {
    const detail::Node& found = element_at(element);
    STXLIB_REQUIRE(index < found.attribute_count, "xml::Document: attribute index out of range");
    const detail::Attribute& attribute = attributes_[found.first_attribute + index];
    return attribute;
}

TextView Document::arena_text(const usize offset, const usize count) const noexcept {
    if (count == 0U) return TextView();
    // The reader copied only validated UTF-8 into the arena.
    const TextView result = stxlib::detail::TextViewAccess::adopt_validated(arena_.begin() + offset, count);
    return result;
}

NodeRef Document::root() const noexcept {
    STXLIB_REQUIRE(!nodes_.empty(), "xml::Document::root on an empty document");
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
    const detail::Attribute& attribute = attribute_at(element, index);
    const TextView result = arena_text(attribute.name_offset, attribute.name_count);
    return result;
}

TextView Document::attribute_value(const NodeRef element, const usize index) const& noexcept {
    const detail::Attribute& attribute = attribute_at(element, index);
    const TextView result = arena_text(attribute.value_offset, attribute.value_count);
    return result;
}

Optional<TextView> Document::find_attribute(const NodeRef element, const TextView attribute_name) const& noexcept {
    const detail::Node& found = element_at(element);
    for (u32 index = 0; index < found.attribute_count; ++index) {
        const detail::Attribute& attribute = attributes_[found.first_attribute + index];
        if (arena_text(attribute.name_offset, attribute.name_count) == attribute_name) {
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

ElementLocation Document::location(const NodeRef element) const noexcept {
    const ElementLocation result = element_at(element).location;
    return result;
}

AttributeLocation Document::attribute_location(const NodeRef element, const usize index) const noexcept {
    const AttributeLocation result = attribute_at(element, index).location;
    return result;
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

} // namespace stxlib::xml
