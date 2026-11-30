// stxlib::xml: the writer (include/stxlib/xml.hpp). Moved from GUI.Forms'
// src/core/xml/xml_writer (J8) and made a streaming writer over a borrowed
// Utf8String, so GUI.Forms' element trees, Plan Paint's rewritten SVG and
// any other caller describe a document by calls instead of building one
// tree type first.
//
// Part of the bounded core (core.hpp): this file writes into the block a
// bounded writer was given and names no allocator call. The Utf8String
// form's appends and its frame table go through detail::WriterHost, whose
// calls live in allocating.cpp.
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
#include "stxlib/casts.hpp"
#include "stxlib/xml.hpp"

#include <new>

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

Writer::Writer(void* const memory, const usize bytes, const WriteOptions& options, const Limits& limits) noexcept
    : options_(options), limits_(limits) {
    // Invalid limits are begin()'s invalid_limits, reported first.
    if (limits.maximum_depth == 0U || limits.maximum_depth > depth_ceiling) return;
    const usize frame_bytes = writer_frame_bytes(limits.maximum_depth);
    if (memory == nullptr || address_value(memory) % storage_alignment != 0U || bytes < frame_bytes) {
        fail(Error::storage_not_ready);
        return;
    }
    // The frame table is created at the block's start, which is aligned to
    // storage_alignment (a multiple of alignof(WriterFrame)), as an array
    // of maximum_depth frames; the text follows at frame_bytes, a multiple
    // of storage_alignment, as bytes of the block written as char.
    static_assert(storage_alignment % alignof(detail::WriterFrame) == 0U, "the block is aligned for frames");
    unsigned char* const base = static_cast<unsigned char*>(memory);
    ::new (static_cast<void*>(base)) detail::WriterFrame[limits.maximum_depth]();
    frames_ = storage_as<detail::WriterFrame, storage_alignment>(base);
    frame_capacity_ = limits.maximum_depth;
    buffer_ = byte_view<char>(base + frame_bytes);
    buffer_capacity_ = bytes - frame_bytes;
}

Writer::~Writer() {
    if (host_ != nullptr && frames_ != nullptr) (*host_).release_frames(frames_);
}

void Writer::fail(const Error error) noexcept {
    if (failure_ == Error::none) failure_ = error;
}

detail::WriterFrame& Writer::top_frame() noexcept {
    detail::WriterFrame& result = frames_[frame_count_ - 1U];
    return result;
}

usize Writer::output_count() const noexcept {
    if (string_ != nullptr) return (*string_).count();
    return buffer_count_;
}

const char* Writer::output_data() const noexcept {
    if (string_ != nullptr) return (*host_).data(*string_);
    return buffer_;
}

TextView Writer::output() const& noexcept {
    const usize count = output_count() - start_count_;
    if (count == 0U) return TextView();
    // Everything written is validated UTF-8 or ASCII markup, in whole pieces.
    const TextView result = stxlib::detail::TextViewAccess::adopt_validated(output_data() + start_count_, count);
    return result;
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
    // The frame table: given with the block, or allocated by the
    // Utf8String form's constructor (a refusal there is kept already).
    if (frames_ == nullptr || frame_capacity_ < limits_.maximum_depth) {
        fail(Error::storage_not_ready);
        return false;
    }
    if (options_.declaration) append("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
    const bool whole = failure_ == Error::none;
    return whole;
}

void Writer::append(const TextView piece) noexcept {
    append_bytes(piece.data(), piece.count());
}

// Requirement: bytes[0, count) is well-formed UTF-8 (validated by the
// caller, or ASCII markup). A piece goes whole or not at all: the bounded
// form checks the room first and refuses with output_storage_exceeded.
void Writer::append_bytes(const char* const bytes, const usize count) noexcept {
    if (failure_ != Error::none || count == 0U) return;
    if (string_ != nullptr) {
        if (!(*host_).append(*string_, bytes, count)) fail(Error::out_of_memory);
        return;
    }
    if (count > buffer_capacity_ - buffer_count_) {
        fail(Error::output_storage_exceeded);
        return;
    }
    char* const destination = buffer_ + buffer_count_;
    for (usize index = 0; index < count; ++index) destination[index] = bytes[index];
    buffer_count_ += count;
}

TextView Writer::output_text(const usize offset, const usize count) const noexcept {
    const TextView result = stxlib::detail::TextViewAccess::adopt_validated(output_data() + offset, count);
    return result;
}

// Whether the open start tag already has an attribute named `name`, read
// back from the output itself: since the tag's name, everything written is
// ` name="value"` pairs, and an escaped value holds no '"' (append_escaped)
// and a name no '=', so the pairs are found exactly. Linear in the tag, as
// the reader's own duplicate check is in the attributes read.
bool Writer::attribute_written(const View<char> name) const noexcept {
    const detail::WriterFrame& frame = frames_[frame_count_ - 1U];
    const char* const data = output_data();
    const usize end = output_count();
    usize position = frame.name_offset + frame.name_count;
    while (position < end) {
        // The space before the name.
        ++position;
        const usize name_start = position;
        while (position < end && data[position] != '=') ++position;
        const usize name_count = position - name_start;
        bool same = name_count == name.count();
        for (usize index = 0; same && index < name_count; ++index) {
            if (data[name_start + index] != name.data()[index]) same = false;
        }
        if (same) return true;
        // '=' and the opening quote, the value, the closing quote.
        position += 2U;
        while (position < end && data[position] != '"') ++position;
        ++position;
    }
    return false;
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
    const usize written = output_count() - start_count_;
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
    const usize depth = static_cast<usize>(frame_count_) + 1U;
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
    if (frame_count_ != 0U) {
        detail::WriterFrame& parent = top_frame();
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
    if (!inline_self) indent(depth);
    append("<");
    const usize name_offset = output_count();
    append_bytes(name.data(), name.count());
    if (failure_ != Error::none) return;
    detail::WriterFrame frame{};
    frame.name_offset = name_offset;
    frame.name_count = name.count();
    frame.inline_self = inline_self;
    frame.inline_children = compact || inline_self;
    // The table holds maximum_depth (begin()), and the depth is checked
    // above.
    ::new (static_cast<void*>(frames_ + frame_count_)) detail::WriterFrame(frame);
    ++frame_count_;
}

void Writer::attribute(const View<char> name, const View<char> value) noexcept {
    if (!begin()) return;
    if (frame_count_ == 0U || !top_frame().tag_open) {
        fail(Error::writer_misuse);
        return;
    }
    detail::WriterFrame& frame = top_frame();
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
    if (attribute_written(name)) {
        fail(Error::duplicate_attribute);
        return;
    }
    append(" ");
    append_bytes(name.data(), name.count());
    append("=\"");
    append_escaped(value, true);
    append("\"");
    ++frame.attribute_count;
}

void Writer::text(const View<char> characters) noexcept {
    if (!begin()) return;
    if (characters.empty()) return;
    if (frame_count_ == 0U) {
        fail(Error::writer_misuse);
        return;
    }
    detail::WriterFrame& frame = top_frame();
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
    if (frame_count_ == 0U) {
        fail(Error::writer_misuse);
        return;
    }
    const usize depth = frame_count_;
    const detail::WriterFrame frame = top_frame();
    --frame_count_;
    if (frame.tag_open) {
        append("/>");
    } else {
        if (frame.ends_with_block_child) indent(depth);
        append("</");
        append(output_text(frame.name_offset, frame.name_count));
        append(">");
    }
    if (!frame.inline_self) append("\n");
    if (frame_count_ == 0U) {
        root_closed_ = true;
        return;
    }
    detail::WriterFrame& parent = top_frame();
    parent.ends_with_block_child = !frame.inline_self;
}

void Writer::copy(const Document& document, const NodeRef element) noexcept {
    if (!begin()) return;
    // The walk keeps no storage, and the writer's frames are bounded by
    // maximum_depth, so a deeper document is depth_exceeded here.
    Walk walk(document, element);
    while (failure_ == Error::none) {
        const WalkStep step = walk.next();
        if (step.event == WalkEvent::finished) return;
        if (step.event == WalkEvent::start_element) {
            start_element(view_of(document.name(step.node)));
            const usize attributes = document.attribute_count(step.node);
            for (usize index = 0; index < attributes; ++index) {
                attribute(view_of(document.attribute_name(step.node, index)),
                          view_of(document.attribute_value(step.node, index)));
            }
        } else if (step.event == WalkEvent::text) {
            text(view_of(document.text(step.node)));
        } else {
            end_element();
        }
    }
}

Error Writer::finish() noexcept {
    if (failure_ != Error::none) return failure_;
    if (!root_closed_) {
        fail(Error::writer_misuse);
        return failure_;
    }
    const usize written = output_count() - start_count_;
    if (written > limits_.maximum_input_bytes) fail(Error::input_too_large);
    return failure_;
}

} // namespace stxlib::xml
