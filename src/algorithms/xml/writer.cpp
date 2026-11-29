// stxlib::xml: the writer (include/stxlib/xml.hpp). Moved from GUI.Forms'
// src/core/xml/xml_writer (J8) and made a streaming writer over a borrowed
// Utf8String, so GUI.Forms' element trees, Plan Paint's rewritten SVG and
// any other caller describe a document by calls instead of building one
// tree type first.
//
// Layout, per open element (Frame):
// - a block element is written on its own line: indented by its depth
//   (indent_spaces per level below the root), and followed by LF;
// - an inline element gets neither, so nothing is added around it. An
//   element is inline when its parent's children are inline: in the
//   compact form (allow_mixed_content with indent_spaces zero) every
//   element is, and otherwise the children of an inline element, and of an
//   element whose first content was text, are;
// - the end tag of an element whose last content was a block child is
//   indented on its own line; otherwise it follows its content directly.
// With strict content this is GUI.Forms' documented form exactly: `<a/>`,
// `<a>text</a>`, or `<a>` LF, the children one level deeper, `</a>` LF.

#include "algorithms/xml/characters.hpp"
#include "stxlib/xml.hpp"

namespace stxlib::xml {

namespace {

using detail::validate_characters;
using detail::validate_name;

// Spaces appended per call by indent().
constexpr char spaces[] = "                                                                ";
constexpr usize spaces_count = sizeof(spaces) - 1U;

[[nodiscard]] View<char> view_of(const TextView text) noexcept {
    const View<char> result(text.data(), text.count());
    return result;
}

} // namespace

Writer::Writer(Utf8String& output, const WriteOptions& options, const Limits& limits) noexcept
    : output_(output), options_(options), limits_(limits), start_count_(output.count()) {}

void Writer::fail(const Error error) noexcept {
    if (failure_ == Error::none) failure_ = error;
}

// Checks the limits and writes the declaration on the first call; false
// once a failure is kept.
bool Writer::begin() noexcept {
    if (failure_ != Error::none) return false;
    if (begun_) return true;
    begun_ = true;
    if (limits_.maximum_depth == 0U || limits_.maximum_depth > depth_ceiling) {
        fail(Error::invalid_limits);
        return false;
    }
    if (frames_.reserve(limits_.maximum_depth).failed()) {
        fail(Error::out_of_memory);
        return false;
    }
    if (options_.declaration) append("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    const bool whole = failure_ == Error::none;
    return whole;
}

void Writer::append(const TextView piece) noexcept {
    if (failure_ != Error::none) return;
    if (output_.append(piece).failed()) fail(Error::out_of_memory);
}

// Requirement: bytes[0, count) is well-formed UTF-8 (validated by the
// caller, or ASCII markup).
void Writer::append_bytes(const char* const bytes, const usize count) noexcept {
    if (count == 0U) return;
    append(stxlib::detail::TextViewAccess::adopt_validated(bytes, count));
}

TextView Writer::output_text(const usize offset, const usize count) const noexcept {
    const TextView whole = output_.view();
    const TextView result = stxlib::detail::TextViewAccess::adopt_validated(whole.data() + offset, count);
    return result;
}

// Character data escapes '>' as well as '<' and '&', so "]]>" can never
// appear, and CR as a reference, so the reader's line-end normalization
// gives it back unchanged. Attribute values also escape '"', and tab, LF
// and CR as references, which the reader's attribute-value normalization
// keeps; written literally they would read back as spaces. Requirement:
// `text` is validated UTF-8 (every escape is an ASCII byte, so the runs
// between escapes stay whole sequences).
void Writer::append_escaped(const View<char> text, const bool attribute_value) noexcept {
    const char* const bytes = text.data();
    const usize count = text.count();
    usize run_start = 0;
    for (usize index = 0; index < count; ++index) {
        const char byte = bytes[index];
        TextView escape{};
        if (byte == '&') {
            escape = "&amp;";
        } else if (byte == '<') {
            escape = "&lt;";
        } else if (byte == '>') {
            escape = "&gt;";
        } else if (byte == '\r') {
            escape = "&#13;";
        } else if (attribute_value && byte == '"') {
            escape = "&quot;";
        } else if (attribute_value && byte == '\t') {
            escape = "&#9;";
        } else if (attribute_value && byte == '\n') {
            escape = "&#10;";
        } else {
            continue;
        }
        append_bytes(bytes + run_start, index - run_start);
        append(escape);
        run_start = index + 1U;
    }
    append_bytes(bytes + run_start, count - run_start);
}

// The indentation of an element at `depth` (the root at depth 1). The
// width is checked against maximum_input_bytes before anything is
// appended, so a huge indent_spaces is input_too_large, not an allocation.
void Writer::indent(const usize depth) noexcept {
    const usize levels = depth - 1U;
    const usize width = options_.indent_spaces;
    if (levels == 0U || width == 0U) return;
    if (levels > limits_.maximum_input_bytes / width) {
        fail(Error::input_too_large);
        return;
    }
    usize remaining = levels * width;
    const usize written = output_.count() - start_count_;
    if (written > limits_.maximum_input_bytes || remaining > limits_.maximum_input_bytes - written) {
        fail(Error::input_too_large);
        return;
    }
    while (remaining > 0U && failure_ == Error::none) {
        const usize piece = remaining < spaces_count ? remaining : spaces_count;
        append_bytes(spaces, piece);
        remaining -= piece;
    }
}

void Writer::start_element(const View<char> name) noexcept {
    if (!begin()) return;
    if (root_closed_) {
        fail(Error::writer_misuse);
        return;
    }
    const usize depth = frames_.count() + 1U;
    if (depth > limits_.maximum_depth) {
        fail(Error::depth_exceeded);
        return;
    }
    if (element_count_ >= limits_.maximum_elements) {
        fail(Error::element_limit_exceeded);
        return;
    }
    ++element_count_;
    const Error name_error = validate_name(name, limits_.maximum_name_bytes);
    if (name_error != Error::none) {
        fail(name_error);
        return;
    }
    const bool compact = options_.allow_mixed_content && options_.indent_spaces == 0U;
    bool inline_self = compact;
    if (!frames_.empty()) {
        Frame& parent = frames_.last_element();
        if (parent.has_text && !options_.allow_mixed_content) {
            fail(Error::mixed_content);
            return;
        }
        if (parent.tag_open) {
            parent.tag_open = false;
            append(">");
            if (!parent.inline_children) append("\n");
        }
        parent.has_child = true;
        parent.run_bytes = 0;
        inline_self = parent.inline_children;
    }
    attribute_names_.clear();
    if (!inline_self) indent(depth);
    append("<");
    const usize name_offset = output_.count();
    append_bytes(name.data(), name.count());
    Frame frame{};
    frame.name_offset = name_offset;
    frame.name_count = name.count();
    frame.inline_self = inline_self;
    frame.inline_children = compact || inline_self;
    // Reserved to maximum_depth in begin(), and the depth is checked above.
    if (frames_.push(static_cast<Frame&&>(frame)).failed()) fail(Error::out_of_memory);
}

void Writer::attribute(const View<char> name, const View<char> value) noexcept {
    if (!begin()) return;
    if (frames_.empty() || !frames_.last_element().tag_open) {
        fail(Error::writer_misuse);
        return;
    }
    Frame& frame = frames_.last_element();
    if (frame.attribute_count >= limits_.maximum_attributes_per_element) {
        fail(Error::attribute_limit_exceeded);
        return;
    }
    const Error name_error = validate_name(name, limits_.maximum_name_bytes);
    if (name_error != Error::none) {
        fail(name_error);
        return;
    }
    if (value.count() > limits_.maximum_value_bytes) {
        fail(Error::value_too_long);
        return;
    }
    const Error value_error = validate_characters(value);
    if (value_error != Error::none) {
        fail(value_error);
        return;
    }
    const TextView wanted = stxlib::detail::TextViewAccess::adopt_validated(name.data(), name.count());
    for (const WrittenName& written : attribute_names_) {
        if (output_text(written.offset, written.count) == wanted) {
            fail(Error::duplicate_attribute);
            return;
        }
    }
    append(" ");
    const WrittenName written{.offset = output_.count(), .count = name.count()};
    append_bytes(name.data(), name.count());
    WrittenName recorded = written;
    if (attribute_names_.push(static_cast<WrittenName&&>(recorded)).failed()) fail(Error::out_of_memory);
    append("=\"");
    append_escaped(value, true);
    append("\"");
    ++frame.attribute_count;
}

void Writer::text(const View<char> characters) noexcept {
    if (!begin()) return;
    if (characters.empty()) return;
    if (frames_.empty()) {
        fail(Error::writer_misuse);
        return;
    }
    Frame& frame = frames_.last_element();
    if (frame.has_child && !options_.allow_mixed_content) {
        fail(Error::mixed_content);
        return;
    }
    if (characters.count() > limits_.maximum_value_bytes - frame.run_bytes) {
        fail(Error::value_too_long);
        return;
    }
    const Error characters_error = validate_characters(characters);
    if (characters_error != Error::none) {
        fail(characters_error);
        return;
    }
    frame.run_bytes += characters.count();
    if (frame.tag_open) {
        frame.tag_open = false;
        append(">");
        // Text first: everything inside goes inline.
        frame.inline_children = true;
    }
    append_escaped(characters, false);
    frame.has_text = true;
    frame.ends_with_block_child = false;
}

void Writer::end_element() noexcept {
    if (!begin()) return;
    if (frames_.empty()) {
        fail(Error::writer_misuse);
        return;
    }
    const usize depth = frames_.count();
    const Frame frame = frames_.take_last();
    if (frame.tag_open) {
        append("/>");
    } else {
        if (frame.ends_with_block_child) indent(depth);
        append("</");
        append(output_text(frame.name_offset, frame.name_count));
        append(">");
    }
    if (!frame.inline_self) append("\n");
    attribute_names_.clear();
    if (frames_.empty()) {
        root_closed_ = true;
        return;
    }
    Frame& parent = frames_.last_element();
    parent.ends_with_block_child = !frame.inline_self;
}

void Writer::copy(const Document& document, const NodeRef element) noexcept {
    if (!begin()) return;
    // One open element of the copy and the next of its content nodes to
    // write (0: none left; the root is never a child, so 0 is free).
    struct CopyStep final {
        u32 element{0};
        u32 next{0};
    };
    Vector<CopyStep> steps{};
    // The writer refuses depth past maximum_depth, so the steps never
    // exceed it; one reservation covers the walk.
    if (steps.reserve(limits_.maximum_depth).failed()) {
        fail(Error::out_of_memory);
        return;
    }
    NodeRef opening = element;
    bool open_next = true;
    while (failure_ == Error::none) {
        if (open_next) {
            open_next = false;
            start_element(view_of(document.name(opening)));
            const usize attributes = document.attribute_count(opening);
            for (usize index = 0; index < attributes; ++index) {
                attribute(view_of(document.attribute_name(opening, index)),
                          view_of(document.attribute_value(opening, index)));
            }
            const Optional<NodeRef> first = document.first_child(opening);
            CopyStep step{};
            step.element = opening.index;
            step.next = first.present() ? (*first.value()).index : 0U;
            if (steps.count() >= limits_.maximum_depth || steps.push(static_cast<CopyStep&&>(step)).failed()) {
                fail(Error::out_of_memory);
            }
            continue;
        }
        if (steps.empty()) return;
        CopyStep& top = steps.last_element();
        if (top.next == 0U) {
            end_element();
            steps.remove_last();
            continue;
        }
        const NodeRef child{top.next};
        const Optional<NodeRef> following = document.next_sibling(child);
        top.next = following.present() ? (*following.value()).index : 0U;
        if (document.is_element(child)) {
            opening = child;
            open_next = true;
            continue;
        }
        text(view_of(document.text(child)));
    }
}

Error Writer::finish() noexcept {
    if (failure_ != Error::none) return failure_;
    if (!root_closed_) {
        fail(Error::writer_misuse);
        return failure_;
    }
    const usize written = output_.count() - start_count_;
    if (written > limits_.maximum_input_bytes) fail(Error::input_too_large);
    return failure_;
}

} // namespace stxlib::xml
