// stxlib::xml: the reader (include/stxlib/xml.hpp). Moved from GUI.Forms'
// src/core/xml/xml_reader (J8) and rebuilt on the flat document.
//
// One loop over the input with an explicit stack of open elements (at
// most Limits::maximum_depth frames, reserved before the read and checked
// before each push), so it never recurses. Nodes are appended in document
// order of their starts; each element's content is linked through
// next_sibling, the frame remembering the last child so linking is
// constant time.
//
// Storage (core.hpp): the reader fills the tables it is given and never
// allocates. Every write into a table is checked against its capacity
// first; a full table is grown through `growth` (read(), allocating.cpp)
// or, with none (Storage::read), is that table's named failure at the
// current input offset. Decoded names, values and text never exceed the
// input: a reference decodes to fewer bytes than it is written in, a CR LF
// pair becomes one LF, and every other byte is copied at most once.
// End-tag names are compared, not copied. So with growth the arena is
// sized once to the input's length and never grows again, except for
// lenient entity expansion: once a DOCTYPE declares an entity, it grows by
// Limits::maximum_expansion_bytes, and the expansions together never add
// more than that. Nodes, attributes and entity text grow by doubling.
//
// Text runs. The character data of the open element accumulates at the
// arena's end from the frame's run_start: text, references and (lenient)
// CDATA sections append to it; comments and (lenient) processing
// instructions leave it as it is, so text across a comment is one run.
// A child's start tag or the element's end tag settles the run: in strict
// mode whitespace beside a child element is dropped (the arena is cut back)
// and other text there is mixed_content, while an element without child
// elements keeps its run as its one text node; in lenient mode every
// nonempty run becomes a text node in document order.

#include "algorithms/xml/characters.hpp"
#include "algorithms/xml/core.hpp"
#include "stxlib/view.hpp"
#include "stxlib/xml.hpp"

#include <new>

namespace stxlib::xml {

namespace {

using detail::DecodedCharacter;
using detail::decode_utf8;
using detail::encode_utf8;
using detail::is_name_character;
using detail::is_name_start;
using detail::is_xml_character;

// The longest predefined entity names, "quot" and "apos", have four letters;
// a longer run of letters before ';' cannot name one.
constexpr usize maximum_entity_name_bytes = 4;
// Leading zeros are legal in a character reference; this bounds the digits
// read for one so the scan stays short on hostile input.
constexpr usize maximum_reference_digits = 16;

[[nodiscard]] bool is_space_byte(const char byte) noexcept {
    const bool space = byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
    return space;
}

[[nodiscard]] char lower_ascii(const char byte) noexcept {
    if (byte >= 'A' && byte <= 'Z') {
        const char lowered = static_cast<char>(byte - 'A' + 'a');
        return lowered;
    }
    return byte;
}

// Whether bytes[0, count) equals `ascii` (lower case) ignoring ASCII case.
[[nodiscard]] bool equal_ignoring_ascii_case(const char* const bytes, const usize count,
                                             const TextView ascii) noexcept {
    if (count != ascii.count()) return false;
    const char* const expected = ascii.data();
    for (usize index = 0; index < count; ++index) {
        if (lower_ascii(bytes[index]) != expected[index]) return false;
    }
    return true;
}

// The skipping state of a lenient DOCTYPE: outside or inside its internal
// subset, and within a quoted literal, a comment or a processing
// instruction there.
enum class DoctypeState : u8 {
    outside = 0,
    outside_double_quote = 1,
    outside_single_quote = 2,
    subset = 3,
    subset_double_quote = 4,
    subset_single_quote = 5,
    subset_comment = 6,
    subset_processing_instruction = 7,
};

} // namespace

// One read of one document into the tables it is given (core.hpp). Reads
// `bytes_[0, count_)` only.
class DocumentReader final {
public:
    DocumentReader(const View<char> input, const Limits& limits, const ReadMode mode, detail::ReadTables& tables,
                   const detail::TableGrowth* const growth) noexcept
        : bytes_(input.data()), count_(input.count()), limits_(limits), mode_(mode), tables_(tables),
          growth_(growth) {}

    // True when the whole input is one document; otherwise failure() says
    // why and where.
    [[nodiscard]] bool run() noexcept {
        const bool completed = read_document();
        return completed;
    }

    [[nodiscard]] ReadFailure failure() const noexcept {
        const ReadFailure result{.error = error_, .position = position_of(error_offset_)};
        return result;
    }

    [[nodiscard]] detail::ReadCounts counts() const noexcept {
        const detail::ReadCounts result{
            .nodes = node_count_, .attributes = attribute_count_, .arena_bytes = arena_used_, .elements = element_count_, .depth = deepest_};
        return result;
    }

private:
    using Frame = detail::ReaderFrame;

    // One internal general entity a lenient DOCTYPE declared: its name in
    // the input and its decoded value in tables_.entity_text.
    struct DeclaredEntity final {
        usize name_offset;
        usize name_count;
        usize value_offset;
        usize value_count;
    };

    // Lines and columns are computed only when a diagnostic is reported, by
    // one pass over the bytes before it; a column counts the bytes that
    // start a UTF-8 sequence, which is the scalar count for the well-formed
    // prefix.
    [[nodiscard]] SourcePosition position_of(const usize offset) const noexcept {
        u32 line = 1;
        u32 column = 1;
        usize index = 0;
        while (index < offset && index < count_) {
            const u8 byte = static_cast<u8>(bytes_[index]);
            if (byte == '\n') {
                ++line;
                column = 1;
            } else if (byte == '\r') {
                ++line;
                column = 1;
                const bool pair = index + 1U < offset && bytes_[index + 1U] == '\n';
                if (pair) ++index;
            } else if ((byte & 0xC0U) != 0x80U) {
                ++column;
            }
            ++index;
        }
        const SourcePosition position{.byte_offset = offset, .line = line, .column = column};
        return position;
    }

    bool fail(const Error error, const usize offset) noexcept {
        error_ = error;
        error_offset_ = offset;
        return false;
    }

    [[nodiscard]] bool at_end() const noexcept {
        const bool end = offset_ >= count_;
        return end;
    }

    // Whether the input continues with `text` at the current offset; never
    // reads past the input.
    [[nodiscard]] bool looking_at_bytes(const char* const expected, const usize length) const noexcept {
        if (offset_ > count_ || count_ - offset_ < length) return false;
        for (usize index = 0; index < length; ++index) {
            if (bytes_[offset_ + index] != expected[index]) return false;
        }
        return true;
    }
    [[nodiscard]] bool looking_at(const TextView text) const noexcept {
        const bool matches = looking_at_bytes(text.data(), text.count());
        return matches;
    }

    // Skips XML whitespace and says whether any was skipped.
    bool skip_space() noexcept {
        const usize start = offset_;
        while (!at_end() && is_space_byte(bytes_[offset_])) ++offset_;
        const bool skipped = offset_ != start;
        return skipped;
    }

    bool expect(const char byte) noexcept {
        if (at_end()) return fail(Error::unexpected_end, offset_);
        if (bytes_[offset_] != byte) return fail(Error::syntax_error, offset_);
        ++offset_;
        return true;
    }

    [[nodiscard]] char* arena() noexcept {
        char* const result = tables_.arena;
        return result;
    }

    [[nodiscard]] usize capacity_of(const detail::Table table) const noexcept {
        switch (table) {
        case detail::Table::nodes: return tables_.node_capacity;
        case detail::Table::attributes: return tables_.attribute_capacity;
        case detail::Table::arena: return tables_.arena_capacity;
        case detail::Table::entity_text: return tables_.entity_capacity;
        }
        return 0;
    }

    // Makes room for `wanted` entries of `table`: grown when the read has
    // growth, else `refusal` at the current offset (core.hpp).
    bool ensure(const detail::Table table, const usize wanted, const Error refusal) noexcept {
        if (wanted <= capacity_of(table)) return true;
        if (growth_ == nullptr) return fail(refusal, offset_);
        const bool grown = (*growth_).grow((*growth_).context, tables_, table, wanted);
        if (!grown) return fail(Error::out_of_memory, offset_);
        return true;
    }

    // An open element; requirement: one is open.
    [[nodiscard]] Frame& top_frame() noexcept {
        Frame& result = tables_.frames[open_count_ - 1U];
        return result;
    }

    [[nodiscard]] ElementLocation* element_location(const u32 index) noexcept {
        if (tables_.element_locations == nullptr) return nullptr;
        ElementLocation* const result = tables_.element_locations + index;
        return result;
    }

    [[nodiscard]] bool lenient() const noexcept {
        const bool result = mode_ == ReadMode::lenient;
        return result;
    }

    bool read_document() noexcept {
        if (limits_.maximum_depth == 0U || limits_.maximum_depth > depth_ceiling) {
            return fail(Error::invalid_limits, 0);
        }
        // The frame table is sized before the read (to maximum_depth by
        // read(), to the storage's depth by Storage::read).
        if (limits_.maximum_depth > tables_.frame_capacity) return fail(Error::invalid_limits, 0);
        if (count_ > limits_.maximum_input_bytes) return fail(Error::input_too_large, 0);
        // With growth the arena is sized once, to the input (header
        // comment); bounded, it is what the storage holds.
        if (growth_ != nullptr && !ensure(detail::Table::arena, count_, Error::arena_storage_exceeded)) return false;
        if (!read_encoding_signature()) return false;
        if (looking_at("<?xml") && count_ > offset_ + 5U && is_space_byte(bytes_[offset_ + 5U])) {
            if (!read_declaration()) return false;
        }
        if (!read_prolog()) return false;
        if (!read_content()) return false;
        const bool epilogue = read_epilogue();
        return epilogue;
    }

    // A UTF-8 byte order mark is skipped. UTF-16 and UTF-32 marks, and the
    // zero bytes of BOM-less UTF-16 text, are refused as another encoding.
    bool read_encoding_signature() noexcept {
        if (looking_at("\xEF\xBB\xBF")) {
            offset_ = 3;
            return true;
        }
        // Not UTF-8, so compared as bytes rather than as TextView literals.
        constexpr char utf16_big_endian[2] = {static_cast<char>(0xFE), static_cast<char>(0xFF)};
        constexpr char utf16_little_endian[2] = {static_cast<char>(0xFF), static_cast<char>(0xFE)};
        const bool utf16_mark = looking_at_bytes(View<char>(utf16_big_endian).data(), 2) ||
                                looking_at_bytes(View<char>(utf16_little_endian).data(), 2);
        const bool zero_byte = count_ >= 2U && (bytes_[0] == '\0' || bytes_[1] == '\0');
        if (utf16_mark || zero_byte) return fail(Error::unsupported_encoding, 0);
        return true;
    }

    // One pseudo-attribute of the declaration: name, '=', quoted ASCII
    // value, whose position is left in value_start and value_count.
    bool read_declaration_value(const TextView name, usize& value_start, usize& value_count) noexcept {
        if (!looking_at(name)) return fail(Error::invalid_declaration, offset_);
        offset_ += name.count();
        skip_space();
        if (at_end() || bytes_[offset_] != '=') return fail(Error::invalid_declaration, offset_);
        ++offset_;
        skip_space();
        if (at_end()) return fail(Error::unexpected_end, offset_);
        const char quote = bytes_[offset_];
        if (quote != '"' && quote != '\'') return fail(Error::invalid_declaration, offset_);
        ++offset_;
        const usize start = offset_;
        while (!at_end() && bytes_[offset_] != quote) {
            const u8 byte = static_cast<u8>(bytes_[offset_]);
            if (byte < 0x21U || byte > 0x7EU) return fail(Error::invalid_declaration, offset_);
            ++offset_;
        }
        if (at_end()) return fail(Error::unexpected_end, offset_);
        value_start = start;
        value_count = offset_ - start;
        ++offset_;
        return true;
    }

    [[nodiscard]] bool value_is(const usize start, const usize count, const TextView expected) const noexcept {
        if (count != expected.count()) return false;
        const char* const wanted = expected.data();
        for (usize index = 0; index < count; ++index) {
            if (bytes_[start + index] != wanted[index]) return false;
        }
        return true;
    }

    bool read_declaration() noexcept {
        offset_ += 5;
        skip_space();
        usize start = 0;
        usize count = 0;
        if (!read_declaration_value("version", start, count)) return false;
        // Lenient relaxation 5 (xml.hpp): "1.1" is read by the 1.0 rules.
        const bool version_known =
            value_is(start, count, "1.0") || (lenient() && value_is(start, count, "1.1"));
        if (!version_known) return fail(Error::invalid_declaration, offset_);
        bool spaced = skip_space();
        if (spaced && looking_at("encoding")) {
            const usize encoding_offset = offset_;
            if (!read_declaration_value("encoding", start, count)) return false;
            // Lenient relaxation 5 (xml.hpp): the label is not checked, and
            // the bytes are validated as UTF-8 regardless.
            if (!lenient() && !equal_ignoring_ascii_case(bytes_ + start, count, "utf-8")) {
                return fail(Error::unsupported_encoding, encoding_offset);
            }
            spaced = skip_space();
        }
        if (spaced && looking_at("standalone")) {
            if (!read_declaration_value("standalone", start, count)) return false;
            if (!value_is(start, count, "yes") && !value_is(start, count, "no")) {
                return fail(Error::invalid_declaration, offset_);
            }
            skip_space();
        }
        if (!looking_at("?>")) {
            if (at_end()) return fail(Error::unexpected_end, offset_);
            return fail(Error::invalid_declaration, offset_);
        }
        offset_ += 2;
        return true;
    }

    // Lenient only: skips one DOCTYPE at "<!DOCTYPE" (header comment,
    // relaxation 1). Every character is checked; nothing is kept.
    bool skip_doctype() noexcept {
        const usize start = offset_;
        offset_ += 9;
        if (at_end()) return fail(Error::unexpected_end, offset_);
        if (!skip_space()) return fail(Error::syntax_error, offset_);
        DoctypeState state = DoctypeState::outside;
        while (!at_end()) {
            if (offset_ - start > limits_.maximum_value_bytes) return fail(Error::value_too_long, start);
            const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset_);
            if (decoded.length == 0U) return fail(Error::invalid_utf8, offset_);
            if (!is_xml_character(decoded.scalar)) return fail(Error::invalid_character, offset_);
            const char byte = bytes_[offset_];
            usize step = decoded.length;
            switch (state) {
            case DoctypeState::outside:
                if (byte == '>') {
                    ++offset_;
                    const bool ready = make_room_for_expansions();
                    return ready;
                }
                if (byte == '<') return fail(Error::syntax_error, offset_);
                if (byte == '"') state = DoctypeState::outside_double_quote;
                if (byte == '\'') state = DoctypeState::outside_single_quote;
                if (byte == '[') state = DoctypeState::subset;
                break;
            case DoctypeState::outside_double_quote:
                if (byte == '"') state = DoctypeState::outside;
                break;
            case DoctypeState::outside_single_quote:
                if (byte == '\'') state = DoctypeState::outside;
                break;
            case DoctypeState::subset:
                if (looking_at("<!ENTITY")) {
                    if (!read_entity_declaration()) return false;
                    // Checked against the DOCTYPE's bound at the loop's top.
                    continue;
                }
                if (looking_at("<!--")) {
                    state = DoctypeState::subset_comment;
                    step = 4;
                } else if (looking_at("<?")) {
                    state = DoctypeState::subset_processing_instruction;
                    step = 2;
                } else if (byte == '"') {
                    state = DoctypeState::subset_double_quote;
                } else if (byte == '\'') {
                    state = DoctypeState::subset_single_quote;
                } else if (byte == ']') {
                    state = DoctypeState::outside;
                } else if (byte == '[') {
                    return fail(Error::syntax_error, offset_);
                }
                break;
            case DoctypeState::subset_double_quote:
                if (byte == '"') state = DoctypeState::subset;
                break;
            case DoctypeState::subset_single_quote:
                if (byte == '\'') state = DoctypeState::subset;
                break;
            case DoctypeState::subset_comment:
                if (looking_at("-->")) {
                    state = DoctypeState::subset;
                    step = 3;
                } else if (looking_at("--")) {
                    return fail(Error::invalid_comment, offset_);
                }
                break;
            case DoctypeState::subset_processing_instruction:
                if (looking_at("?>")) {
                    state = DoctypeState::subset;
                    step = 2;
                }
                break;
            default:
                // Every state is named above; an unknown one ends the skip.
                return fail(Error::syntax_error, offset_);
            }
            offset_ += step;
        }
        return fail(Error::unexpected_end, offset_);
    }

    // Once the DOCTYPE has declared an entity, the arena grows by the
    // document's expansion budget (header comment). Bounded, the arena is
    // what it is: each expansion is checked as it is appended.
    bool make_room_for_expansions() noexcept {
        if (entity_count_ == 0U || growth_ == nullptr) return true;
        const usize budget = limits_.maximum_expansion_bytes;
        if (budget > usize_max - count_) return fail(Error::invalid_limits, 0);
        const bool room = ensure(detail::Table::arena, count_ + budget, Error::arena_storage_exceeded);
        return room;
    }

    // Appends one byte of a declared entity's decoded value.
    bool push_entity_byte(const char byte) noexcept {
        if (!ensure(detail::Table::entity_text, entity_used_ + 1U, Error::entity_storage_exceeded)) return false;
        tables_.entity_text[entity_used_] = byte;
        ++entity_used_;
        return true;
    }

    // An XML Name at offset_, at most maximum_name_bytes; leaves offset_
    // after it and returns its byte count (zero when none starts there).
    // `name_failed` is set when the name is too long.
    usize scan_name(bool& name_failed) noexcept {
        name_failed = false;
        const usize name_start = offset_;
        while (!at_end()) {
            const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset_);
            if (decoded.length == 0U) break;
            const bool first = offset_ == name_start;
            const bool allowed = first ? is_name_start(decoded.scalar) : is_name_character(decoded.scalar);
            if (!allowed) break;
            if (offset_ - name_start + decoded.length > limits_.maximum_name_bytes) {
                name_failed = true;
                return 0;
            }
            offset_ += decoded.length;
        }
        const usize result = offset_ - name_start;
        return result;
    }

    // The declared entity named bytes_[name_start, +name_count), or
    // entity_count_ when there is none.
    [[nodiscard]] u32 find_entity(const usize name_start, const usize name_count) const noexcept {
        for (u32 index = 0; index < entity_count_; ++index) {
            const DeclaredEntity& entity = entities_[index];
            if (entity.name_count != name_count) continue;
            bool same = true;
            for (usize byte = 0; byte < name_count; ++byte) {
                if (bytes_[entity.name_offset + byte] != bytes_[name_start + byte]) {
                    same = false;
                    break;
                }
            }
            if (same) return index;
        }
        return entity_count_;
    }

    // Lenient only: one entity declaration at "<!ENTITY" inside the
    // internal subset (xml.hpp, relaxation 1). An internal general entity
    // is recorded with its value decoded into tables_.entity_text; everything
    // else is entity_refused. Leaves offset_ after its '>'.
    bool read_entity_declaration() noexcept {
        const usize start = offset_;
        offset_ += 8;
        if (!skip_space()) {
            if (at_end()) return fail(Error::unexpected_end, offset_);
            return fail(Error::syntax_error, offset_);
        }
        if (at_end()) return fail(Error::unexpected_end, offset_);
        if (bytes_[offset_] == '%') return fail(Error::entity_refused, start);
        const usize name_start = offset_;
        bool name_failed = false;
        const usize name_count = scan_name(name_failed);
        if (name_failed) return fail(Error::name_too_long, name_start);
        if (name_count == 0U) return fail(Error::invalid_name, name_start);
        if (!skip_space()) {
            if (at_end()) return fail(Error::unexpected_end, offset_);
            return fail(Error::syntax_error, offset_);
        }
        if (at_end()) return fail(Error::unexpected_end, offset_);
        const char quote = bytes_[offset_];
        // SYSTEM or PUBLIC: an external entity, never fetched.
        if (quote != '"' && quote != '\'') return fail(Error::entity_refused, start);
        ++offset_;
        const usize value_offset = entity_used_;
        while (true) {
            if (at_end()) return fail(Error::unexpected_end, offset_);
            const char byte = bytes_[offset_];
            if (byte == quote) {
                ++offset_;
                break;
            }
            if (byte == '<' || byte == '%') return fail(Error::entity_refused, offset_);
            if (byte == '&') {
                const usize reference = offset_;
                ++offset_;
                // A named reference would nest expansions: refused.
                if (at_end() || bytes_[offset_] != '#') return fail(Error::entity_refused, reference);
                u32 scalar = 0;
                if (!parse_character_reference(reference, scalar)) return false;
                char encoded[4] = {};
                const usize written = encode_utf8(scalar, MutableView<char>(encoded).data());
                for (usize index = 0; index < written; ++index) {
                    if (!push_entity_byte(encoded[index])) return false;
                }
                continue;
            }
            const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset_);
            if (decoded.length == 0U) return fail(Error::invalid_utf8, offset_);
            if (!is_xml_character(decoded.scalar)) return fail(Error::invalid_character, offset_);
            for (usize index = 0; index < decoded.length; ++index) {
                if (!push_entity_byte(bytes_[offset_ + index])) return false;
            }
            offset_ += decoded.length;
        }
        skip_space();
        if (at_end()) return fail(Error::unexpected_end, offset_);
        // NDATA (an unparsed entity) or anything else before '>'.
        if (bytes_[offset_] != '>') return fail(Error::entity_refused, start);
        ++offset_;
        if (find_entity(name_start, name_count) != entity_count_) return true;
        if (entity_count_ == declared_entity_ceiling) return fail(Error::entity_refused, start);
        entities_[entity_count_] = DeclaredEntity{name_start, name_count, value_offset, entity_used_ - value_offset};
        ++entity_count_;
        return true;
    }

    // Lenient only: appends a declared entity's value at a reference,
    // within the document's expansion budget. In an attribute value a
    // tab, CR or LF in it becomes a space, as a literal one would.
    bool expand_entity(const u32 index, const usize reference, const bool in_attribute) noexcept {
        const DeclaredEntity& entity = entities_[index];
        if (entity.value_count > limits_.maximum_expansion_bytes - expanded_bytes_) {
            return fail(Error::expansion_limit_exceeded, reference);
        }
        expanded_bytes_ += entity.value_count;
        const char* const value = tables_.entity_text + entity.value_offset;
        for (usize byte = 0; byte < entity.value_count; ++byte) {
            const char character = value[byte];
            const bool spacing = character == '\t' || character == '\r' || character == '\n';
            if (!append_byte((in_attribute && spacing) ? ' ' : character)) return false;
        }
        return true;
    }

    // Lenient only: skips one processing instruction at "<?" (header
    // comment, relaxation 2).
    bool skip_processing_instruction() noexcept {
        const usize start = offset_;
        offset_ += 2;
        usize target_start = 0;
        usize target_count = 0;
        if (!read_name(target_start, target_count)) return false;
        if (equal_ignoring_ascii_case(bytes_ + target_start, target_count, "xml")) {
            return fail(Error::invalid_declaration, start);
        }
        if (!looking_at("?>")) {
            if (at_end()) return fail(Error::unexpected_end, offset_);
            if (!skip_space()) return fail(Error::syntax_error, offset_);
        }
        while (!at_end()) {
            if (offset_ - start > limits_.maximum_value_bytes) return fail(Error::value_too_long, start);
            if (looking_at("?>")) {
                offset_ += 2;
                return true;
            }
            const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset_);
            if (decoded.length == 0U) return fail(Error::invalid_utf8, offset_);
            if (!is_xml_character(decoded.scalar)) return fail(Error::invalid_character, offset_);
            offset_ += decoded.length;
        }
        return fail(Error::unexpected_end, offset_);
    }

    // Markup that may appear outside the root element: comments are read;
    // a DOCTYPE or a processing instruction is refused, except as lenient
    // mode admits them.
    bool read_misc_markup(bool& was_markup, const bool in_prolog) noexcept {
        was_markup = true;
        if (looking_at("<!--")) {
            const bool comment = read_comment();
            return comment;
        }
        if (looking_at("<!DOCTYPE")) {
            if (lenient() && in_prolog && !seen_doctype_) {
                seen_doctype_ = true;
                const bool skipped = skip_doctype();
                return skipped;
            }
            return fail(Error::doctype_refused, offset_);
        }
        if (looking_at("<?")) {
            if (lenient()) {
                const bool skipped = skip_processing_instruction();
                return skipped;
            }
            return fail(Error::processing_instruction_refused, offset_);
        }
        was_markup = false;
        return true;
    }

    bool read_prolog() noexcept {
        while (true) {
            skip_space();
            if (at_end()) return fail(Error::missing_root_element, offset_);
            if (bytes_[offset_] != '<') {
                const bool character = check_character_at(offset_);
                if (!character) return false;
                return fail(Error::syntax_error, offset_);
            }
            bool was_markup = false;
            if (!read_misc_markup(was_markup, true)) return false;
            if (was_markup) continue;
            if (looking_at("<!")) return fail(Error::syntax_error, offset_);
            const bool start = read_start_tag();
            return start;
        }
    }

    bool read_epilogue() noexcept {
        while (true) {
            skip_space();
            if (at_end()) return true;
            if (bytes_[offset_] == '<') {
                bool was_markup = false;
                if (!read_misc_markup(was_markup, false)) return false;
                if (was_markup) continue;
            }
            return fail(Error::content_after_root, offset_);
        }
    }

    // Reports a UTF-8 or character error at offset, if there is one.
    bool check_character_at(const usize offset) noexcept {
        const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset);
        if (decoded.length == 0U) return fail(Error::invalid_utf8, offset);
        if (!is_xml_character(decoded.scalar)) return fail(Error::invalid_character, offset);
        return true;
    }

    bool read_comment() noexcept {
        const usize start = offset_;
        offset_ += 4;
        const usize content_start = offset_;
        while (true) {
            if (at_end()) return fail(Error::unexpected_end, offset_);
            if (offset_ - content_start > limits_.maximum_value_bytes) return fail(Error::value_too_long, start);
            if (looking_at("--")) {
                if (count_ > offset_ + 2U && bytes_[offset_ + 2U] == '>') {
                    offset_ += 3;
                    return true;
                }
                if (count_ <= offset_ + 2U) return fail(Error::unexpected_end, offset_);
                return fail(Error::invalid_comment, offset_);
            }
            const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset_);
            if (decoded.length == 0U) return fail(Error::invalid_utf8, offset_);
            if (!is_xml_character(decoded.scalar)) return fail(Error::invalid_character, offset_);
            offset_ += decoded.length;
        }
    }

    // Reads a Name at the current offset; its bytes are input[start, start
    // + count).
    bool read_name(usize& name_start, usize& name_count) noexcept {
        const usize start = offset_;
        if (at_end()) return fail(Error::unexpected_end, offset_);
        bool first = true;
        while (!at_end()) {
            const u8 byte = static_cast<u8>(bytes_[offset_]);
            if (byte < 128U) {
                if (!detail::ascii_name_byte(byte, first)) { break; }
                first = false;
                ++offset_;
                if (offset_ - start > limits_.maximum_name_bytes) { return fail(Error::name_too_long, start); }
                continue;
            }
            const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset_);
            if (decoded.length == 0U) return fail(Error::invalid_utf8, offset_);
            const bool admitted = first ? is_name_start(decoded.scalar) : is_name_character(decoded.scalar);
            if (!admitted) break;
            first = false;
            offset_ += decoded.length;
            if (offset_ - start > limits_.maximum_name_bytes) return fail(Error::name_too_long, start);
        }
        if (first) {
            const bool character = check_character_at(offset_);
            if (!character) return false;
            return fail(Error::invalid_name, offset_);
        }
        name_start = start;
        name_count = offset_ - start;
        return true;
    }

    // Copies input[start, start + count) to the arena's end, room first.
    bool copy_to_arena(const usize start, const usize count) noexcept {
        if (!ensure(detail::Table::arena, arena_used_ + count, Error::arena_storage_exceeded)) return false;
        char* const destination = arena() + arena_used_;
        for (usize index = 0; index < count; ++index) destination[index] = bytes_[start + index];
        arena_used_ += count;
        return true;
    }

    bool append_bytes(const char* const bytes, const usize count) noexcept {
        if (!ensure(detail::Table::arena, arena_used_ + count, Error::arena_storage_exceeded)) return false;
        char* const destination = arena() + arena_used_;
        for (usize index = 0; index < count; ++index) destination[index] = bytes[index];
        arena_used_ += count;
        return true;
    }

    bool append_byte(const char byte) noexcept {
        const bool appended = append_bytes(&byte, 1);
        return appended;
    }

    // The character a predefined entity name stands for, or '\0' when the
    // name is not one of the five.
    [[nodiscard]] char predefined_entity(const usize name_start, const usize name_count) const noexcept {
        if (value_is(name_start, name_count, "amp")) return '&';
        if (value_is(name_start, name_count, "lt")) return '<';
        if (value_is(name_start, name_count, "gt")) return '>';
        if (value_is(name_start, name_count, "apos")) return '\'';
        if (value_is(name_start, name_count, "quot")) return '"';
        return '\0';
    }

    // Reads an entity or character reference at '&' and appends its value
    // to the arena. `in_attribute` says whether it is in an attribute value.
    bool read_reference(const bool in_attribute) noexcept {
        const usize start = offset_;
        ++offset_;
        if (at_end()) return fail(Error::unexpected_end, offset_);
        if (bytes_[offset_] == '#') {
            const bool character = read_character_reference(start);
            return character;
        }
        if (lenient()) {
            const bool named = read_lenient_reference(start, in_attribute);
            return named;
        }
        const usize name_start = offset_;
        while (!at_end() && offset_ - name_start <= maximum_entity_name_bytes) {
            const char byte = bytes_[offset_];
            const bool letter = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
            if (!letter) break;
            ++offset_;
        }
        const usize name_count = offset_ - name_start;
        if (at_end()) return fail(Error::unexpected_end, offset_);
        if (bytes_[offset_] != ';') {
            if (name_count == 0U) return fail(Error::syntax_error, start);
            return fail(Error::unknown_entity, start);
        }
        ++offset_;
        const char predefined = predefined_entity(name_start, name_count);
        if (predefined != '\0') {
            const bool appended = append_byte(predefined);
            return appended;
        }
        if (name_count == 0U) return fail(Error::syntax_error, start);
        return fail(Error::unknown_entity, start);
    }

    // Lenient only: a named reference after '&' at `start`: a predefined
    // entity, or one the DOCTYPE declared (relaxation 1), whose name may be
    // any XML Name.
    bool read_lenient_reference(const usize start, const bool in_attribute) noexcept {
        const usize name_start = offset_;
        bool name_failed = false;
        const usize name_count = scan_name(name_failed);
        if (name_failed) return fail(Error::name_too_long, name_start);
        if (at_end()) return fail(Error::unexpected_end, offset_);
        if (name_count == 0U || bytes_[offset_] != ';') {
            if (name_count == 0U) return fail(Error::syntax_error, start);
            return fail(Error::unknown_entity, start);
        }
        ++offset_;
        const char predefined = predefined_entity(name_start, name_count);
        if (predefined != '\0') {
            const bool appended = append_byte(predefined);
            return appended;
        }
        const u32 index = find_entity(name_start, name_count);
        if (index == entity_count_) return fail(Error::unknown_entity, start);
        const bool expanded = expand_entity(index, start, in_attribute);
        return expanded;
    }

    bool read_character_reference(const usize start) noexcept {
        u32 value = 0;
        if (!parse_character_reference(start, value)) return false;
        // A reference is at least four bytes ("&#9;") and its UTF-8 at most
        // four, so the arena never runs ahead of the input.
        char encoded[4] = {};
        const usize written = encode_utf8(value, MutableView<char>(encoded).data());
        const bool appended = append_bytes(View<char>(encoded).data(), written);
        return appended;
    }

    // A character reference at `start` ("&#"; offset_ at the '#'): leaves
    // offset_ after its ';' and its scalar in `value`.
    bool parse_character_reference(const usize start, u32& result) noexcept {
        ++offset_;
        u32 base = 10;
        if (!at_end() && bytes_[offset_] == 'x') {
            base = 16;
            ++offset_;
        }
        u32 value = 0;
        usize digits = 0;
        bool overflow = false;
        while (!at_end() && digits < maximum_reference_digits) {
            const char byte = bytes_[offset_];
            u32 digit = base;
            if (byte >= '0' && byte <= '9') {
                digit = static_cast<u32>(byte - '0');
            } else if (base == 16U && byte >= 'a' && byte <= 'f') {
                digit = static_cast<u32>(byte - 'a' + 10);
            } else if (base == 16U && byte >= 'A' && byte <= 'F') {
                digit = static_cast<u32>(byte - 'A' + 10);
            }
            if (digit >= base) break;
            // Anything above U+10FFFF is refused, so stop accumulating there.
            if (value > 0x10FFFFU) {
                overflow = true;
            } else {
                value = value * base + digit;
            }
            ++digits;
            ++offset_;
        }
        if (at_end()) return fail(Error::unexpected_end, offset_);
        if (digits == 0U || bytes_[offset_] != ';') return fail(Error::invalid_character_reference, start);
        ++offset_;
        if (overflow || !is_xml_character(value)) return fail(Error::invalid_character_reference, start);
        result = value;
        return true;
    }

    // Do not skip over a refusal. Stop before the first byte that could
    // exceed either budget. The scalar path then reports exactly its
    // original error (including attribute and text offset differences).
    template <char Stop>
    bool copy_plain(const usize used) noexcept {
        if (used >= limits_.maximum_value_bytes) { return false; }
        const usize room = tables_.arena_capacity - arena_used_;
        const usize value_room = limits_.maximum_value_bytes - used;
        const usize cap = room < value_room ? room : value_room;
        const usize rest = count_ - offset_;
        const usize size = detail::literal_prefix<Stop>(bytes_ + offset_, cap < rest ? cap : rest);
        if (!size) { return false; }
        std::memmove(arena() + arena_used_, bytes_ + offset_, size);
        arena_used_ += size;
        offset_ += size;
        return true;
    }

    // Reads a quoted attribute value into the arena, applying XML 1.0
    // attribute-value normalization: a literal tab, CR, LF or CR LF becomes
    // one space; the same characters written as references are kept.
    bool read_attribute_value(usize& value_offset) noexcept {
        if (at_end()) return fail(Error::unexpected_end, offset_);
        const char quote = bytes_[offset_];
        if (quote != '"' && quote != '\'') return fail(Error::syntax_error, offset_);
        const usize start = offset_;
        ++offset_;
        value_offset = arena_used_;
        while (true) {
            if (at_end()) return fail(Error::unexpected_end, offset_);
            if (arena_used_ - value_offset > limits_.maximum_value_bytes) return fail(Error::value_too_long, start);
            const char byte = bytes_[offset_];
            if (byte == quote) {
                ++offset_;
                break;
            }
            if (byte == '<') return fail(Error::syntax_error, offset_);
            if (byte == '&') {
                if (!read_reference(true)) return false;
                continue;
            }
            if (byte == '\r') {
                if (!append_byte(' ')) return false;
                ++offset_;
                if (!at_end() && bytes_[offset_] == '\n') ++offset_;
                continue;
            }
            if (byte == '\n' || byte == '\t') {
                if (!append_byte(' ')) return false;
                ++offset_;
                continue;
            }
            // Values such as x='0' are already fully classified here.
            // The terminating quote makes the one-byte run definite.
            if (static_cast<u8>(byte) >= 32U && static_cast<u8>(byte) < 128U &&
                offset_ + 1U < count_ && bytes_[offset_ + 1U] == quote) {
                if (!append_byte(byte)) { return false; }
                ++offset_;
                continue;
            }
            const usize used = arena_used_ - value_offset;
            if (quote == '"' ? copy_plain<'"'>(used) : copy_plain<'\''>(used)) { continue; }
            const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset_);
            if (decoded.length == 0U) return fail(Error::invalid_utf8, offset_);
            if (!is_xml_character(decoded.scalar)) return fail(Error::invalid_character, offset_);
            if (!copy_to_arena(offset_, decoded.length)) return false;
            offset_ += decoded.length;
        }
        if (arena_used_ - value_offset > limits_.maximum_value_bytes) return fail(Error::value_too_long, start);
        return true;
    }

    [[nodiscard]] usize run_bytes(const Frame& frame) const noexcept {
        const usize result = arena_used_ - frame.run_start;
        return result;
    }

    [[nodiscard]] bool run_is_whitespace(const Frame& frame) noexcept {
        const char* const text = arena() + frame.run_start;
        const usize count = run_bytes(frame);
        for (usize index = 0; index < count; ++index) {
            if (!is_space_byte(text[index])) return false;
        }
        return true;
    }

    // Links node `index` as the next content node of the open element
    // `frame`.
    void link_child(Frame& frame, const u32 index) noexcept {
        detail::Node& parent = tables_.nodes[frame.node];
        if (frame.last_child == 0U) {
            parent.first_child = index;
        } else {
            tables_.nodes[frame.last_child].next_sibling = index;
        }
        ++parent.child_count;
        tables_.nodes[index].parent = frame.node;
        frame.last_child = index;
    }

    // Appends a node (and its empty location); false (failure recorded) on
    // the index range or a full table.
    bool push_node(const detail::Node& fresh, u32& index) noexcept {
        const u32 count = node_count_;
        if (count >= u32_max) return fail(Error::element_limit_exceeded, offset_);
        if (!ensure(detail::Table::nodes, static_cast<usize>(count) + 1U, Error::node_storage_exceeded)) return false;
        ::new (static_cast<void*>(tables_.nodes + count)) detail::Node(fresh);
        ElementLocation* const location = element_location(count);
        if (location != nullptr) ::new (static_cast<void*>(location)) ElementLocation();
        node_count_ = count + 1U;
        index = count;
        return true;
    }

    // Settles the open element's text run (header comment, "Text runs").
    // `closing` is true at its end tag, false at a child's start tag.
    bool settle_run(Frame& frame, const usize offset, const bool closing) noexcept {
        const usize count = run_bytes(frame);
        if (count == 0U) return true;
        const bool beside_children = !closing || frame.has_element_child;
        if (!lenient() && beside_children) {
            if (!run_is_whitespace(frame)) return fail(Error::mixed_content, offset);
            arena_used_ = frame.run_start;
            return true;
        }
        detail::Node text{};
        text.kind = NodeKind::text;
        text.text_offset = frame.run_start;
        text.text_count = count;
        u32 index = 0;
        if (!push_node(text, index)) return false;
        link_child(frame, index);
        frame.run_start = arena_used_;
        return true;
    }

    // An element's end: the parent's next text run starts after it.
    void finish_element() noexcept {
        if (open_count_ != 0U) top_frame().run_start = arena_used_;
    }

    bool read_start_tag() noexcept {
        const usize start = offset_;
        ++offset_;
        usize name_start = 0;
        usize name_count = 0;
        if (!read_name(name_start, name_count)) return false;
        if (open_count_ + 1U > limits_.maximum_depth) return fail(Error::depth_exceeded, start);
        // The deepest element so far (Document::depth): checked within maximum_depth above.
        if (open_count_ + 1U > deepest_) deepest_ = open_count_ + 1U;
        if (element_count_ + 1U > limits_.maximum_elements) {
            return fail(Error::element_limit_exceeded, start);
        }
        if (open_count_ != 0U) {
            if (!settle_run(top_frame(), start, false)) return false;
        }
        ++element_count_;
        detail::Node element{};
        element.kind = NodeKind::element;
        element.text_offset = arena_used_;
        element.text_count = name_count;
        element.first_attribute = attribute_count_;
        if (!copy_to_arena(name_start, name_count)) return false;
        u32 index = 0;
        if (!push_node(element, index)) return false;
        ElementLocation* const located = element_location(index);
        if (located != nullptr) (*located).start_offset = start;
        if (open_count_ != 0U) {
            Frame& parent = top_frame();
            parent.has_element_child = true;
            link_child(parent, index);
        }
        usize attribute_bits = 0;
        while (true) {
            const bool spaced = skip_space();
            if (at_end()) return fail(Error::unexpected_end, offset_);
            const char byte = bytes_[offset_];
            if (byte == '/') {
                ++offset_;
                if (!expect('>')) return false;
                ElementLocation* const location = element_location(index);
                if (location != nullptr) {
                    (*location).start_tag_end = offset_;
                    (*location).end_tag_offset = offset_;
                    (*location).end_offset = offset_;
                    (*location).empty_element_tag = true;
                }
                finish_element();
                return true;
            }
            if (byte == '>') {
                ++offset_;
                ElementLocation* const location = element_location(index);
                if (location != nullptr) (*location).start_tag_end = offset_;
                // The frame table holds maximum_depth (checked before the
                // read), and the depth is checked above.
                const Frame pushed{.node = index, .last_child = 0, .run_start = arena_used_, .has_element_child = false};
                ::new (static_cast<void*>(tables_.frames + open_count_)) Frame(pushed);
                ++open_count_;
                return true;
            }
            if (!spaced) return fail(Error::syntax_error, offset_);
            if (!read_attribute(index, attribute_bits)) { return false; }
        }
    }

    // One attribute of element `index`, at its name.
    bool read_attribute(const u32 index, usize& attribute_bits) noexcept {
        const usize attribute_start = offset_;
        usize name_start = 0;
        usize name_count = 0;
        if (!read_name(name_start, name_count)) return false;
        const detail::Node& element = tables_.nodes[index];
        const usize bit = detail::attribute_bit(bytes_ + name_start, name_count);
        const u32 candidates = (attribute_bits & bit) != 0 ? element.attribute_count : 0U;
        attribute_bits |= bit;
        for (u32 earlier = 0; earlier < candidates; ++earlier) {
            const detail::Attribute& other = tables_.attributes[element.first_attribute + earlier];
            if (other.name_count != name_count) continue;
            const char* const other_name = arena() + other.name_offset;
            bool same = true;
            for (usize byte = 0; byte < name_count; ++byte) {
                if (other_name[byte] != bytes_[name_start + byte]) {
                    same = false;
                    break;
                }
            }
            if (same) return fail(Error::duplicate_attribute, attribute_start);
        }
        if (element.attribute_count + 1U > limits_.maximum_attributes_per_element) {
            return fail(Error::attribute_limit_exceeded, attribute_start);
        }
        if (attribute_count_ >= u32_max) return fail(Error::attribute_limit_exceeded, attribute_start);
        skip_space();
        if (!expect('=')) return false;
        skip_space();
        detail::Attribute attribute{};
        attribute.name_offset = arena_used_;
        attribute.name_count = name_count;
        if (!copy_to_arena(name_start, name_count)) return false;
        const usize value_quote = offset_;
        usize value_offset = 0;
        if (!read_attribute_value(value_offset)) return false;
        attribute.value_offset = value_offset;
        attribute.value_count = arena_used_ - value_offset;
        const u32 slot = attribute_count_;
        if (!ensure(detail::Table::attributes, static_cast<usize>(slot) + 1U, Error::attribute_storage_exceeded)) {
            return false;
        }
        ::new (static_cast<void*>(tables_.attributes + slot)) detail::Attribute(attribute);
        if (tables_.attribute_locations != nullptr) {
            const AttributeLocation location{
                .name_offset = attribute_start, .value_offset = value_quote + 1U, .value_end = offset_ - 1U};
            ::new (static_cast<void*>(tables_.attribute_locations + slot)) AttributeLocation(location);
        }
        attribute_count_ = slot + 1U;
        ++tables_.nodes[index].attribute_count;
        return true;
    }

    bool read_end_tag() noexcept {
        const usize start = offset_;
        offset_ += 2;
        usize name_start = 0;
        usize name_count = 0;
        if (!read_name(name_start, name_count)) return false;
        skip_space();
        if (!expect('>')) return false;
        Frame& current = top_frame();
        const detail::Node& element = tables_.nodes[current.node];
        const bool same_name = element.text_count == name_count && value_matches_arena(name_start, element);
        if (!same_name) return fail(Error::mismatched_end_tag, start);
        if (!settle_run(current, start, true)) return false;
        ElementLocation* const location = element_location(current.node);
        if (location != nullptr) {
            (*location).end_tag_offset = start;
            (*location).end_offset = offset_;
        }
        --open_count_;
        finish_element();
        return true;
    }

    // Whether input[start, start + element's name count) is the element's
    // name.
    [[nodiscard]] bool value_matches_arena(const usize start, const detail::Node& element) noexcept {
        const char* const name = arena() + element.text_offset;
        for (usize index = 0; index < element.text_count; ++index) {
            if (name[index] != bytes_[start + index]) return false;
        }
        return true;
    }

    // Character data, with line ends normalized to LF (XML 1.0 section
    // 2.11), appended to the open element's run.
    bool read_character_data() noexcept {
        const Frame& current = top_frame();
        while (!at_end()) {
            const char byte = bytes_[offset_];
            if (byte == '<' || byte == '&') break;
            if (copy_plain<']'>(run_bytes(current))) { continue; }
            const usize character_offset = offset_;
            if (byte == '\r') {
                if (!append_byte('\n')) return false;
                ++offset_;
                if (!at_end() && bytes_[offset_] == '\n') ++offset_;
            } else {
                if (byte == ']' && looking_at("]]>")) return fail(Error::syntax_error, offset_);
                const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset_);
                if (decoded.length == 0U) return fail(Error::invalid_utf8, offset_);
                if (!is_xml_character(decoded.scalar)) return fail(Error::invalid_character, offset_);
                if (!copy_to_arena(offset_, decoded.length)) return false;
                offset_ += decoded.length;
            }
            if (run_bytes(current) > limits_.maximum_value_bytes) return fail(Error::value_too_long, character_offset);
        }
        return true;
    }

    // Lenient only: a CDATA section at "<![CDATA[", appended to the open
    // element's run as character data (header comment, relaxation 3).
    bool read_cdata() noexcept {
        offset_ += 9;
        const Frame& current = top_frame();
        while (!at_end()) {
            if (copy_plain<']'>(run_bytes(current))) { continue; }
            if (looking_at("]]>")) {
                offset_ += 3;
                return true;
            }
            const usize character_offset = offset_;
            const char byte = bytes_[offset_];
            if (byte == '\r') {
                if (!append_byte('\n')) return false;
                ++offset_;
                if (!at_end() && bytes_[offset_] == '\n') ++offset_;
            } else {
                const DecodedCharacter decoded = decode_utf8(bytes_, count_, offset_);
                if (decoded.length == 0U) return fail(Error::invalid_utf8, offset_);
                if (!is_xml_character(decoded.scalar)) return fail(Error::invalid_character, offset_);
                if (!copy_to_arena(offset_, decoded.length)) return false;
                offset_ += decoded.length;
            }
            if (run_bytes(current) > limits_.maximum_value_bytes) return fail(Error::value_too_long, character_offset);
        }
        return fail(Error::unexpected_end, offset_);
    }

    bool read_content() noexcept {
        while (open_count_ != 0U) {
            if (at_end()) return fail(Error::unexpected_end, offset_);
            const char byte = bytes_[offset_];
            bool advanced = false;
            if (byte == '&') {
                advanced = read_reference(false);
                if (advanced && run_bytes(top_frame()) > limits_.maximum_value_bytes) {
                    return fail(Error::value_too_long, offset_);
                }
            } else if (byte != '<') {
                advanced = read_character_data();
            } else if (looking_at("</")) {
                advanced = read_end_tag();
            } else if (looking_at("<!--")) {
                advanced = read_comment();
            } else if (looking_at("<![CDATA[")) {
                if (!lenient()) return fail(Error::cdata_refused, offset_);
                advanced = read_cdata();
            } else if (looking_at("<!DOCTYPE")) {
                return fail(Error::doctype_refused, offset_);
            } else if (looking_at("<!")) {
                return fail(Error::syntax_error, offset_);
            } else if (looking_at("<?")) {
                if (!lenient()) return fail(Error::processing_instruction_refused, offset_);
                advanced = skip_processing_instruction();
            } else {
                advanced = read_start_tag();
            }
            if (!advanced) return false;
        }
        return true;
    }

    const char* bytes_;
    usize count_;
    const Limits& limits_;
    ReadMode mode_;
    detail::ReadTables& tables_;
    const detail::TableGrowth* growth_;
    usize offset_{0};
    usize arena_used_{0};
    u32 node_count_{0};
    u32 attribute_count_{0};
    u32 element_count_{0};
    // Open elements: tables_.frames[0, open_count_).
    u32 open_count_{0};
    // The most elements open at once so far: the document's depth.
    u32 deepest_{0};
    Error error_{Error::none};
    usize error_offset_{0};
    bool seen_doctype_{false};
    // Lenient entities (relaxation 1): names in the input, decoded values
    // in tables_.entity_text[0, entity_used_), and the bytes expanded so
    // far.
    // Only entries below entity_count_ exist logically. Publish each
    // complete record before increasing the count. Strict reads never
    // use this workspace, so do not clear 64 records on every read.
    DeclaredEntity entities_[declared_entity_ceiling];
    u32 entity_count_{0};
    usize entity_used_{0};
    usize expanded_bytes_{0};
};

namespace detail {

bool read_into(const View<char> utf8, const Limits& limits, const ReadMode mode, ReadTables& tables,
               const TableGrowth* const growth, ReadCounts& counts, ReadFailure& failure) noexcept {
    DocumentReader reader(utf8, limits, mode, tables, growth);
    const bool completed = reader.run();
    if (!completed) {
        failure = reader.failure();
        return false;
    }
    counts = reader.counts();
    return true;
}

DocumentTables tables_of(const ReadTables& tables, const ReadCounts& counts) noexcept {
    DocumentTables result{};
    result.nodes = tables.nodes;
    result.node_count = counts.nodes;
    result.attributes = tables.attributes;
    result.attribute_count = counts.attributes;
    result.element_locations = tables.element_locations;
    result.attribute_locations = tables.attribute_locations;
    result.arena = tables.arena;
    result.arena_count = counts.arena_bytes;
    result.element_count = counts.elements;
    result.depth = counts.depth;
    return result;
}

} // namespace detail

} // namespace stxlib::xml
