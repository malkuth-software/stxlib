// The D-Bus wire (include/stxlib/dbus.hpp): signatures, names, the
// marshaler, the demarshaler and the message header, from the D-Bus
// Specification 0.43, "Message Protocol".

#include "stxlib/dbus.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/text.hpp"

namespace stxlib::dbus {

namespace {

using detail::TextViewAccess;

[[nodiscard]] bool basic_code(const char type) noexcept {
    switch (type) {
    case code::byte_value:
    case code::boolean:
    case code::int16:
    case code::uint16:
    case code::int32:
    case code::uint32:
    case code::int64:
    case code::uint64:
    case code::real:
    case code::string:
    case code::object_path:
    case code::signature:
    case code::unix_fd:
        return true;
    default:
        return false;
    }
}

// The alignment of a value whose type starts with `type`.
[[nodiscard]] usize alignment_of(const char type) noexcept {
    switch (type) {
    case code::byte_value:
    case code::signature:
    case code::variant:
        return 1;
    case code::int16:
    case code::uint16:
        return 2;
    case code::boolean:
    case code::int32:
    case code::uint32:
    case code::unix_fd:
    case code::string:
    case code::object_path:
    case code::array:
        return 4;
    case code::int64:
    case code::uint64:
    case code::real:
    case code::struct_begin:
    case code::dict_begin:
        return 8;
    default:
        return 1;
    }
}

// One complete type of `signature` from `position`, checked against the
// grammar and the nesting limits; `position` moves past it. Recurses once
// per nesting level: at most maximum_array_depth + maximum_struct_depth
// (64) levels, enforced before each step down.
// recursion-bound: maximum_depth (64 levels); a few words of stack per level.
[[nodiscard]] bool scan_type(const char* const signature, const usize count, usize& position, const u32 arrays,
                             const u32 structs) noexcept {
    if (position >= count) return false;
    const char type = signature[position];
    if (basic_code(type) || type == code::variant) {
        ++position;
        return true;
    }
    if (type == code::array) {
        if (arrays + 1U > maximum_array_depth) return false;
        ++position;
        if (position < count && signature[position] == code::dict_begin) {
            if (structs + 1U > maximum_struct_depth) return false;
            ++position;
            if (position >= count || !basic_code(signature[position])) return false;
            ++position;
            if (!scan_type(signature, count, position, arrays + 1U, structs + 1U)) return false;
            if (position >= count || signature[position] != code::dict_end) return false;
            ++position;
            return true;
        }
        const bool element = scan_type(signature, count, position, arrays + 1U, structs);
        return element;
    }
    if (type == code::struct_begin) {
        if (structs + 1U > maximum_struct_depth) return false;
        ++position;
        if (position < count && signature[position] == code::struct_end) return false;
        while (position < count && signature[position] != code::struct_end) {
            if (!scan_type(signature, count, position, arrays, structs + 1U)) return false;
        }
        if (position >= count) return false;
        ++position;
        return true;
    }
    return false;
}

// The length of the complete type at `position` of an already valid
// signature.
// An array's element: one complete type, or a dict entry ({kv}, a basic key
// and one complete value), which D-Bus admits only as an array's element and
// so is no single type of its own.
[[nodiscard]] bool array_element(const char* const type, const usize count) noexcept {
    if (count < 4U || count > maximum_signature_bytes || type[0] != code::dict_begin || !basic_code(type[1])) {
        return false;
    }
    usize position = 2;
    if (!scan_type(type, count, position, 1U, 1U)) return false;
    return position + 1U == count && type[position] == code::dict_end;
}

[[nodiscard]] usize type_length(const char* const signature, const usize count, const usize position) noexcept {
    usize end = position;
    const bool scanned = scan_type(signature, count, end, 0U, 0U);
    if (!scanned) return 0;
    return end - position;
}

[[nodiscard]] bool name_character(const char value, const bool hyphen) noexcept {
    const bool letter = (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
    const bool digit = value >= '0' && value <= '9';
    const bool result = letter || digit || value == '_' || (hyphen && value == '-');
    return result;
}

// Dot-separated elements of name characters, at least two, none empty;
// `digits_lead` allows an element to start with a digit (unique names).
[[nodiscard]] bool dotted_name(const char* const text, const usize count, const bool hyphen,
                               const bool digits_lead) noexcept {
    if (count == 0 || count > maximum_name_bytes) return false;
    usize elements = 1;
    bool element_start = true;
    for (usize index = 0; index < count; ++index) {
        const char value = text[index];
        if (value == '.') {
            if (element_start) return false;
            ++elements;
            element_start = true;
            continue;
        }
        if (!name_character(value, hyphen)) return false;
        if (element_start && !digits_lead && value >= '0' && value <= '9') return false;
        element_start = false;
    }
    if (element_start) return false;
    return elements >= 2;
}

[[nodiscard]] bool contains_nul(const char* const text, const usize count) noexcept {
    for (usize index = 0; index < count; ++index) {
        if (text[index] == 0) return true;
    }
    return false;
}

// The header fields' declared types.
[[nodiscard]] char field_type(const HeaderField field) noexcept {
    switch (field) {
    case HeaderField::path: return code::object_path;
    case HeaderField::interface:
    case HeaderField::member:
    case HeaderField::error_name:
    case HeaderField::destination:
    case HeaderField::sender:
        return code::string;
    case HeaderField::signature: return code::signature;
    case HeaderField::reply_serial:
    case HeaderField::unix_fds:
        return code::uint32;
    case HeaderField::invalid:
    default:
        return 0;
    }
}

[[nodiscard]] u32 read_u32(const Byte* const bytes, const Endian endian) noexcept {
    u32 value = 0;
    if (endian == Endian::little) {
        for (usize index = 4; index > 0; --index) value = (value << 8U) | bytes[index - 1];
        return value;
    }
    for (usize index = 0; index < 4; ++index) value = (value << 8U) | bytes[index];
    return value;
}

// A header field of text, for compose_message's table.
struct StringField final {
    HeaderField field{HeaderField::invalid};
    TextView text{};
};

[[nodiscard]] usize round_up(const usize value, const usize alignment) noexcept {
    const usize remainder = value % alignment;
    const usize rounded = remainder == 0 ? value : value + (alignment - remainder);
    return rounded;
}

} // namespace

// ---- names and signatures ---------------------------------------------------

bool is_valid_signature_t::operator()(const TextView signature) const noexcept {
    if (signature.count() > maximum_signature_bytes) return false;
    usize position = 0;
    while (position < signature.count()) {
        if (!scan_type(signature.data(), signature.count(), position, 0U, 0U)) return false;
    }
    return true;
}

bool is_single_type_t::operator()(const TextView signature) const noexcept {
    if (signature.empty() || signature.count() > maximum_signature_bytes) return false;
    usize position = 0;
    const bool scanned = scan_type(signature.data(), signature.count(), position, 0U, 0U);
    return scanned && position == signature.count();
}

bool is_valid_object_path_t::operator()(const TextView path) const noexcept {
    const char* const text = path.data();
    const usize count = path.count();
    if (count == 0 || text[0] != '/') return false;
    if (count == 1) return true;
    if (text[count - 1] == '/') return false;
    bool element_start = true;
    for (usize index = 1; index < count; ++index) {
        const char value = text[index];
        if (value == '/') {
            if (element_start) return false;
            element_start = true;
            continue;
        }
        if (!name_character(value, false)) return false;
        element_start = false;
    }
    return true;
}

bool is_valid_interface_name_t::operator()(const TextView name) const noexcept {
    const bool valid = dotted_name(name.data(), name.count(), false, false);
    return valid;
}

bool is_valid_member_name_t::operator()(const TextView name) const noexcept {
    const char* const text = name.data();
    const usize count = name.count();
    if (count == 0 || count > maximum_name_bytes) return false;
    if (text[0] >= '0' && text[0] <= '9') return false;
    for (usize index = 0; index < count; ++index) {
        if (!name_character(text[index], false)) return false;
    }
    return true;
}

bool is_valid_bus_name_t::operator()(const TextView name) const noexcept {
    const char* const text = name.data();
    const usize count = name.count();
    if (count == 0 || count > maximum_name_bytes) return false;
    if (text[0] == ':') {
        const bool unique = dotted_name(text + 1, count - 1, true, true);
        return unique;
    }
    const bool well_known = dotted_name(text, count, true, false);
    return well_known;
}

// ---- the marshaler ----------------------------------------------------------

Writer::Writer(Vector<Byte>& out) noexcept : out_(out), base_(out.count()) {
    frames_[0] = Frame{};
}

void Writer::fail(const ErrorKind kind) noexcept {
    if (failed_) return;
    failed_ = true;
    failure_ = kind;
}

void Writer::put(const Byte* const bytes, const usize count) noexcept {
    if (failed_ || count == 0) return;
    const OperationStatus appended = out_.append_copies(View<Byte>(bytes, count));
    if (appended.failed()) fail(ErrorKind::out_of_memory);
}

void Writer::pad(const usize alignment) noexcept {
    const usize used = out_.count() - base_;
    const usize padding = round_up(used, alignment) - used;
    const Byte zeros[8]{};
    put(View<Byte>(zeros).data(), padding);
}

void Writer::put_word(const u64 value, const usize bytes) noexcept {
    Byte encoded[8]{};
    for (usize index = 0; index < bytes; ++index) {
        (MutableView<Byte>(encoded))[index] = static_cast<Byte>((value >> (8U * index)) & 0xFFU);
    }
    put(View<Byte>(encoded).data(), bytes);
}

char Writer::expected_at(const Frame& frame, const usize index) const noexcept {
    const usize at = frame.expected + index;
    if (frame.source == Source::recorded) return recorded_[at];
    const char value = static_cast<char>(out_.view()[at]);
    return value;
}

bool Writer::record(const char* const text, const usize count) noexcept {
    if (recorded_count_ + count > maximum_signature_bytes) {
        fail(ErrorKind::limit_exceeded);
        return false;
    }
    for (usize index = 0; index < count; ++index) recorded_[recorded_count_ + index] = text[index];
    recorded_count_ += count;
    return true;
}

bool Writer::push_frame(const Frame& frame) noexcept {
    if (depth_ + 1U > maximum_depth || frame.arrays > maximum_array_depth || frame.structs > maximum_struct_depth) {
        fail(ErrorKind::limit_exceeded);
        return false;
    }
    ++depth_;
    frames_[depth_] = frame;
    return true;
}

bool Writer::admit(const char type, usize& extent) noexcept {
    extent = 1;
    if (failed_) return false;
    Frame& frame = frames_[depth_];
    if (frame.kind == FrameKind::root || frame.kind == FrameKind::free_struct) {
        // Free: the caller records what it writes.
        return true;
    }
    if (frame.position >= frame.expected_count) {
        fail(ErrorKind::invalid_argument);
        return false;
    }
    if (expected_at(frame, frame.position) != type) {
        fail(ErrorKind::invalid_argument);
        return false;
    }
    if (frame.kind == FrameKind::array) {
        // Each element is the whole element type; the position stays 0.
        extent = frame.expected_count;
        return true;
    }
    if (frame.kind == FrameKind::variant) {
        // The one value is the whole contained type.
        extent = frame.expected_count;
        frame.position = frame.expected_count;
        return true;
    }
    if (!basic_code(type) && type != code::variant) {
        // A container field of a struct or dict entry: its whole type. The
        // expectation is a valid signature (checked when it was made), so
        // the complete type at the position has a length.
        char window[maximum_signature_bytes + 1]{};
        const usize available = frame.expected_count - frame.position;
        for (usize index = 0; index < available; ++index) {
            (MutableView<char>(window))[index] = expected_at(frame, frame.position + index);
        }
        extent = type_length(View<char>(window).data(), available, 0);
        if (extent == 0) {
            fail(ErrorKind::internal_failure);
            return false;
        }
    }
    frame.position += extent;
    return true;
}

void Writer::basic(const char type, const u64 value, const usize bytes) noexcept {
    usize extent = 0;
    if (!admit(type, extent)) return;
    Frame& frame = frames_[depth_];
    if (frame.kind == FrameKind::root || frame.kind == FrameKind::free_struct) {
        const char recorded[1] = {type};
        if (!record(View<char>(recorded).data(), 1)) return;
    }
    pad(bytes);
    put_word(value, bytes);
}

void Writer::byte_value(const u8 value) noexcept { basic(code::byte_value, value, 1); }
void Writer::boolean(const bool value) noexcept { basic(code::boolean, value ? 1U : 0U, 4); }
void Writer::int16(const i16 value) noexcept { basic(code::int16, static_cast<u16>(value), 2); }
void Writer::uint16(const u16 value) noexcept { basic(code::uint16, value, 2); }
void Writer::int32(const i32 value) noexcept { basic(code::int32, static_cast<u32>(value), 4); }
void Writer::uint32(const u32 value) noexcept { basic(code::uint32, value, 4); }
void Writer::int64(const i64 value) noexcept { basic(code::int64, static_cast<u64>(value), 8); }
void Writer::uint64(const u64 value) noexcept { basic(code::uint64, value, 8); }
void Writer::real(const double value) noexcept {
    u64 bits = 0;
    __builtin_memcpy(&bits, &value, sizeof bits);
    basic(code::real, bits, 8);
}

void Writer::text(const char type, const TextView value) noexcept {
    if (failed_) return;
    if (contains_nul(value.data(), value.count())) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    if (type == code::object_path && !is_valid_object_path(value)) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    if (type == code::signature && !is_valid_signature(value)) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    if (value.count() > maximum_array_bytes) {
        fail(ErrorKind::limit_exceeded);
        return;
    }
    usize extent = 0;
    if (!admit(type, extent)) return;
    Frame& frame = frames_[depth_];
    if (frame.kind == FrameKind::root || frame.kind == FrameKind::free_struct) {
        const char recorded[1] = {type};
        if (!record(View<char>(recorded).data(), 1)) return;
    }
    if (type == code::signature) {
        put_word(static_cast<u64>(value.count()), 1);
    } else {
        pad(4);
        put_word(static_cast<u64>(value.count()), 4);
    }
    put(byte_view<const Byte>(value.data()), value.count());
    const Byte terminator[1] = {0};
    put(View<Byte>(terminator).data(), 1);
}

void Writer::string(const TextView value) noexcept { text(code::string, value); }
void Writer::object_path(const TextView value) noexcept { text(code::object_path, value); }
void Writer::signature(const TextView value) noexcept { text(code::signature, value); }

void Writer::begin_array(const TextView element) noexcept {
    if (failed_) return;
    if (!is_single_type(element) && !array_element(element.data(), element.count())) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    const Frame& parent = frames_[depth_];
    const usize parent_position = parent.position;
    usize extent = 0;
    if (!admit(code::array, extent)) return;
    Frame child{};
    child.kind = FrameKind::array;
    child.arrays = frames_[depth_].arrays + 1U;
    child.structs = frames_[depth_].structs;
    if (parent.kind == FrameKind::root || parent.kind == FrameKind::free_struct) {
        const char array_code[1] = {code::array};
        if (!record(View<char>(array_code).data(), 1)) return;
        child.source = Source::recorded;
        child.expected = recorded_count_;
        if (!record(element.data(), element.count())) return;
    } else {
        // The element given must be the one expected.
        if (extent != element.count() + 1U) {
            fail(ErrorKind::invalid_argument);
            return;
        }
        for (usize index = 0; index < element.count(); ++index) {
            if (expected_at(parent, parent_position + 1U + index) != element.data()[index]) {
                fail(ErrorKind::invalid_argument);
                return;
            }
        }
        child.source = parent.source;
        child.expected = parent.expected + parent_position + 1U;
    }
    child.expected_count = element.count();
    pad(4);
    child.length_offset = out_.count();
    put_word(0, 4);
    pad(alignment_of(element.data()[0]));
    child.content_start = out_.count();
    if (failed_) return;
    static_cast<void>(push_frame(child));
}

void Writer::end_array() noexcept {
    if (failed_) return;
    const Frame& frame = frames_[depth_];
    if (depth_ == 0 || frame.kind != FrameKind::array) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    const usize length = out_.count() - frame.content_start;
    if (length > maximum_array_bytes) {
        fail(ErrorKind::limit_exceeded);
        return;
    }
    MutableView<Byte> bytes = out_.mutable_view();
    for (usize index = 0; index < 4; ++index) {
        bytes[frame.length_offset + index] = static_cast<Byte>((length >> (8U * index)) & 0xFFU);
    }
    --depth_;
}

void Writer::begin_struct() noexcept {
    if (failed_) return;
    const Frame& parent = frames_[depth_];
    const usize parent_position = parent.position;
    const FrameKind parent_kind = parent.kind;
    usize extent = 0;
    if (!admit(code::struct_begin, extent)) return;
    Frame child{};
    child.arrays = frames_[depth_].arrays;
    child.structs = frames_[depth_].structs + 1U;
    if (parent_kind == FrameKind::root || parent_kind == FrameKind::free_struct) {
        const char open[1] = {code::struct_begin};
        if (!record(View<char>(open).data(), 1)) return;
        child.kind = FrameKind::free_struct;
        // Where the struct's fields start in the recorded signature: an
        // empty struct is refused at its end.
        child.expected = recorded_count_;
    } else {
        child.kind = FrameKind::expected_struct;
        child.source = frames_[depth_].source;
        child.expected = frames_[depth_].expected + parent_position + 1U;
        child.expected_count = extent - 2U;
    }
    pad(8);
    if (failed_) return;
    static_cast<void>(push_frame(child));
}

void Writer::end_struct() noexcept {
    if (failed_) return;
    const Frame& frame = frames_[depth_];
    if (depth_ == 0) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    if (frame.kind == FrameKind::free_struct) {
        if (recorded_count_ == frame.expected) {
            fail(ErrorKind::invalid_argument);
            return;
        }
        const char close[1] = {code::struct_end};
        if (!record(View<char>(close).data(), 1)) return;
        --depth_;
        return;
    }
    if (frame.kind != FrameKind::expected_struct || frame.position != frame.expected_count) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    --depth_;
}

void Writer::begin_dict_entry() noexcept {
    if (failed_) return;
    const Frame& parent = frames_[depth_];
    if (parent.kind != FrameKind::array) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    usize extent = 0;
    if (!admit(code::dict_begin, extent)) return;
    Frame child{};
    child.kind = FrameKind::dict_entry;
    child.source = parent.source;
    child.expected = parent.expected + 1U;
    child.expected_count = extent - 2U;
    child.arrays = parent.arrays;
    child.structs = parent.structs + 1U;
    pad(8);
    if (failed_) return;
    static_cast<void>(push_frame(child));
}

void Writer::end_dict_entry() noexcept {
    if (failed_) return;
    const Frame& frame = frames_[depth_];
    // The entry's whole signature was written (begin_array checked it is a key and one value).
    if (depth_ == 0 || frame.kind != FrameKind::dict_entry || frame.position != frame.expected_count) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    --depth_;
}

void Writer::begin_variant(const TextView contained) noexcept {
    if (failed_) return;
    if (!is_single_type(contained)) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    const FrameKind parent_kind = frames_[depth_].kind;
    usize extent = 0;
    if (!admit(code::variant, extent)) return;
    if (parent_kind == FrameKind::root || parent_kind == FrameKind::free_struct) {
        const char variant_code[1] = {code::variant};
        if (!record(View<char>(variant_code).data(), 1)) return;
    }
    Frame child{};
    child.kind = FrameKind::variant;
    child.source = Source::output;
    // The signature is written here: its length byte, then its characters,
    // which are the frame's expectation.
    child.expected = out_.count() + 1U;
    child.expected_count = contained.count();
    child.arrays = frames_[depth_].arrays;
    child.structs = frames_[depth_].structs;
    put_word(static_cast<u64>(contained.count()), 1);
    put(byte_view<const Byte>(contained.data()), contained.count());
    const Byte terminator[1] = {0};
    put(View<Byte>(terminator).data(), 1);
    if (failed_) return;
    static_cast<void>(push_frame(child));
}

void Writer::end_variant() noexcept {
    if (failed_) return;
    const Frame& frame = frames_[depth_];
    if (depth_ == 0 || frame.kind != FrameKind::variant || frame.position != frame.expected_count) {
        fail(ErrorKind::invalid_argument);
        return;
    }
    --depth_;
}

TextView Writer::signature_written() const& noexcept {
    const TextView result = TextViewAccess::adopt_validated_prefix(recorded_, recorded_count_);
    return result;
}

// ---- the demarshaler --------------------------------------------------------

Reader::Reader(const View<Byte> message, const usize start, const usize end, const Endian endian,
               const TextView signature) noexcept
    : message_(message), position_(start), end_(end), endian_(endian), signature_(signature) {
    if (end_ > message_.count() || position_ > end_) failed_ = true;
}

bool Reader::fail() noexcept {
    failed_ = true;
    return false;
}

char Reader::peek() const noexcept {
    if (failed_) return 0;
    if (repeats_) {
        if (position_ >= end_) return 0;
        return signature_.data()[signature_position_];
    }
    if (signature_position_ >= signature_.count()) return 0;
    return signature_.data()[signature_position_];
}

bool Reader::at_end() const noexcept {
    const bool ended = peek() == 0;
    return ended;
}

bool Reader::expect(const char type) noexcept {
    if (peek() != type) return fail();
    return true;
}

bool Reader::align(const usize alignment) noexcept {
    const usize aligned = round_up(position_, alignment);
    if (aligned > end_) return fail();
    position_ = aligned;
    return true;
}

bool Reader::word(const usize bytes, u64& value) noexcept {
    if (end_ - position_ < bytes) return fail();
    const Byte* const at = message_.data() + position_;
    value = 0;
    if (endian_ == Endian::little) {
        for (usize index = bytes; index > 0; --index) value = (value << 8U) | at[index - 1];
    } else {
        for (usize index = 0; index < bytes; ++index) value = (value << 8U) | at[index];
    }
    position_ += bytes;
    return true;
}

void Reader::element_done() noexcept {
    if (repeats_ && signature_position_ >= signature_.count()) signature_position_ = 0;
}

bool Reader::fixed(const char type, const usize bytes, u64& value) noexcept {
    if (!expect(type)) return false;
    if (!align(bytes)) return false;
    if (!word(bytes, value)) return false;
    ++signature_position_;
    element_done();
    return true;
}

bool Reader::byte_value(u8& value) noexcept {
    u64 read = 0;
    if (!fixed(code::byte_value, 1, read)) return false;
    value = static_cast<u8>(read);
    return true;
}

bool Reader::boolean(bool& value) noexcept {
    u64 read = 0;
    if (!fixed(code::boolean, 4, read)) return false;
    if (read > 1U) return fail();
    value = read == 1U;
    return true;
}

bool Reader::int16(i16& value) noexcept {
    u64 read = 0;
    if (!fixed(code::int16, 2, read)) return false;
    value = static_cast<i16>(static_cast<u16>(read));
    return true;
}

bool Reader::uint16(u16& value) noexcept {
    u64 read = 0;
    if (!fixed(code::uint16, 2, read)) return false;
    value = static_cast<u16>(read);
    return true;
}

bool Reader::int32(i32& value) noexcept {
    u64 read = 0;
    if (!fixed(code::int32, 4, read)) return false;
    value = static_cast<i32>(static_cast<u32>(read));
    return true;
}

bool Reader::uint32(u32& value) noexcept {
    u64 read = 0;
    if (!fixed(code::uint32, 4, read)) return false;
    value = static_cast<u32>(read);
    return true;
}

bool Reader::int64(i64& value) noexcept {
    u64 read = 0;
    if (!fixed(code::int64, 8, read)) return false;
    value = static_cast<i64>(read);
    return true;
}

bool Reader::uint64(u64& value) noexcept {
    u64 read = 0;
    if (!fixed(code::uint64, 8, read)) return false;
    value = read;
    return true;
}

bool Reader::real(double& value) noexcept {
    u64 read = 0;
    if (!fixed(code::real, 8, read)) return false;
    __builtin_memcpy(&value, &read, sizeof value);
    return true;
}

bool Reader::unix_fd(u32& index) noexcept {
    u64 read = 0;
    if (!fixed(code::unix_fd, 4, read)) return false;
    index = static_cast<u32>(read);
    return true;
}

bool Reader::text(const char type, TextView& value) noexcept {
    if (!expect(type)) return false;
    u64 length = 0;
    if (type == code::signature) {
        if (!word(1, length)) return false;
    } else {
        if (!align(4)) return false;
        if (!word(4, length)) return false;
    }
    if (length > maximum_array_bytes || end_ - position_ < length + 1U) return fail();
    const char* const bytes = byte_view<const char>(message_.data() + position_);
    const usize count = static_cast<usize>(length);
    if (bytes[count] != 0 || contains_nul(bytes, count)) return fail();
    const OperationResult<TextView> validated = validate_utf8(bytes, count);
    if (validated.failed()) return fail();
    const TextView read = *validated.value();
    if (type == code::object_path && !is_valid_object_path(read)) return fail();
    if (type == code::signature && !is_valid_signature(read)) return fail();
    position_ += count + 1U;
    ++signature_position_;
    element_done();
    value = read;
    return true;
}

bool Reader::string(TextView& value) noexcept { return text(code::string, value); }
bool Reader::object_path(TextView& value) noexcept { return text(code::object_path, value); }
bool Reader::signature(TextView& value) noexcept { return text(code::signature, value); }

bool Reader::enter_array(Reader& elements) noexcept {
    if (!expect(code::array)) return false;
    if (depth_ + 1U > maximum_depth) return fail();
    const char* const type = signature_.data() + signature_position_;
    const usize extent = type_length(signature_.data(), signature_.count(), signature_position_);
    if (extent < 2U) return fail();
    u64 length = 0;
    if (!align(4)) return false;
    if (!word(4, length)) return false;
    if (length > maximum_array_bytes) return fail();
    if (!align(alignment_of(type[1]))) return false;
    if (end_ - position_ < length) return fail();
    const usize start = position_;
    const usize stop = position_ + static_cast<usize>(length);
    const TextView element = TextViewAccess::adopt_validated(type + 1, extent - 1U);
    elements = Reader(message_, start, stop, endian_, element);
    elements.repeats_ = true;
    elements.depth_ = depth_ + 1U;
    // The parent checks every element now, so that a malformed array is
    // refused before any of it is used, and moves past it.
    Reader check = elements;
    while (!check.at_end()) {
        if (!check.skip()) return fail();
    }
    if (check.position_ != stop) return fail();
    position_ = stop;
    signature_position_ += extent;
    element_done();
    return true;
}

bool Reader::enter_struct(Reader& fields) noexcept {
    if (!expect(code::struct_begin)) return false;
    if (depth_ + 1U > maximum_depth) return fail();
    const char* const type = signature_.data() + signature_position_;
    const usize extent = type_length(signature_.data(), signature_.count(), signature_position_);
    if (extent < 3U) return fail();
    if (!align(8)) return false;
    fields = Reader(message_, position_, end_, endian_, TextViewAccess::adopt_validated(type + 1, extent - 2U));
    fields.depth_ = depth_ + 1U;
    usize used = 0;
    if (!skip_value(type, extent, used, depth_)) return fail();
    signature_position_ += extent;
    element_done();
    return true;
}

bool Reader::enter_dict_entry(Reader& entry) noexcept {
    if (!expect(code::dict_begin)) return false;
    if (depth_ + 1U > maximum_depth) return fail();
    const char* const type = signature_.data() + signature_position_;
    const usize extent = type_length(signature_.data(), signature_.count(), signature_position_);
    // A dict entry is only ever a whole array element: its extent comes
    // from the array's element signature.
    const usize entry_extent = extent == 0 ? signature_.count() - signature_position_ : extent;
    if (entry_extent < 4U) return fail();
    if (!align(8)) return false;
    entry = Reader(message_, position_, end_, endian_, TextViewAccess::adopt_validated(type + 1, entry_extent - 2U));
    entry.depth_ = depth_ + 1U;
    usize used = 0;
    if (!skip_value(type, entry_extent, used, depth_)) return fail();
    signature_position_ += entry_extent;
    element_done();
    return true;
}

bool Reader::enter_variant(Reader& value) noexcept {
    if (!expect(code::variant)) return false;
    if (depth_ + 1U > maximum_depth) return fail();
    u64 length = 0;
    if (!word(1, length)) return false;
    if (end_ - position_ < length + 1U) return fail();
    const char* const bytes = byte_view<const char>(message_.data() + position_);
    const usize count = static_cast<usize>(length);
    if (bytes[count] != 0) return fail();
    const OperationResult<TextView> validated = validate_utf8(bytes, count);
    if (validated.failed()) return fail();
    const TextView contained = *validated.value();
    if (!is_single_type(contained)) return fail();
    position_ += count + 1U;
    value = Reader(message_, position_, end_, endian_, contained);
    value.depth_ = depth_ + 1U;
    usize used = 0;
    if (!skip_value(contained.data(), contained.count(), used, depth_ + 1U)) return fail();
    ++signature_position_;
    element_done();
    return true;
}

// Skips one value of the complete type at `type`, which has `available`
// signature bytes from there; `used` receives the type's length.
// recursion-bound: maximum_depth (64 levels), checked at each container; a few words of stack per level.
bool Reader::skip_value(const char* const type, const usize available, usize& used, const u32 depth) noexcept {
    if (depth > maximum_depth || available == 0) return fail();
    const char first = type[0];
    u64 ignored = 0;
    switch (first) {
    case code::byte_value:
        used = 1;
        return word(1, ignored);
    case code::int16:
    case code::uint16:
        used = 1;
        return align(2) && word(2, ignored);
    case code::boolean:
        used = 1;
        if (!align(4) || !word(4, ignored)) return false;
        if (ignored > 1U) return fail();
        return true;
    case code::int32:
    case code::uint32:
    case code::unix_fd:
        used = 1;
        return align(4) && word(4, ignored);
    case code::int64:
    case code::uint64:
    case code::real:
        used = 1;
        return align(8) && word(8, ignored);
    case code::string:
    case code::object_path:
    case code::signature: {
        used = 1;
        Reader single(message_, position_, end_, endian_, TextViewAccess::adopt_validated(type, 1));
        TextView read{};
        if (!single.text(first, read)) return fail();
        position_ = single.position_;
        return true;
    }
    case code::variant: {
        used = 1;
        Reader single(message_, position_, end_, endian_, TextViewAccess::adopt_validated(type, 1));
        single.depth_ = depth;
        Reader inner{};
        if (!single.enter_variant(inner)) return fail();
        position_ = single.position_;
        return true;
    }
    case code::array: {
        const usize extent = type_length(type, available, 0);
        if (extent < 2U) return fail();
        used = extent;
        Reader single(message_, position_, end_, endian_, TextViewAccess::adopt_validated(type, extent));
        single.depth_ = depth;
        Reader elements{};
        if (!single.enter_array(elements)) return fail();
        position_ = single.position_;
        return true;
    }
    case code::struct_begin:
    case code::dict_begin: {
        if (!align(8)) return false;
        const char close = first == code::struct_begin ? code::struct_end : code::dict_end;
        usize index = 1;
        while (index < available && type[index] != close) {
            usize field = 0;
            if (!skip_value(type + index, available - index, field, depth + 1U)) return false;
            index += field;
        }
        if (index >= available) return fail();
        used = index + 1U;
        return true;
    }
    default:
        return fail();
    }
}

bool Reader::skip() noexcept {
    const char type = peek();
    if (type == 0) return fail();
    const char* const at = signature_.data() + signature_position_;
    const usize extent = type == code::dict_begin
                             ? signature_.count() - signature_position_
                             : type_length(signature_.data(), signature_.count(), signature_position_);
    if (extent == 0) return fail();
    usize used = 0;
    if (!skip_value(at, extent, used, depth_ + 1U)) return fail();
    signature_position_ += extent;
    element_done();
    return true;
}

// ---- messages ---------------------------------------------------------------

OperationResult<usize> message_size_t::operator()(const View<Byte> prefix) const noexcept {
    const Operation operation = "stxlib.dbus.message_size";
    if (prefix.count() < header_prefix_bytes) {
        return OperationResult<usize>::failure(ErrorRecord::make(ErrorKind::invalid_argument, operation));
    }
    const Byte* const bytes = prefix.data();
    const Endian endian = static_cast<Endian>(bytes[0]);
    if ((endian != Endian::little && endian != Endian::big) || bytes[3] != protocol_version) {
        return OperationResult<usize>::failure(ErrorRecord::make(ErrorKind::invalid_argument, operation));
    }
    const u64 body = read_u32(bytes + 4, endian);
    const u64 fields = read_u32(bytes + 12, endian);
    if (fields > maximum_array_bytes) {
        return OperationResult<usize>::failure(ErrorRecord::make(ErrorKind::limit_exceeded, operation));
    }
    const u64 header = round_up(static_cast<usize>(header_prefix_bytes + fields), 8);
    const u64 whole = header + body;
    if (whole > maximum_message_bytes) {
        return OperationResult<usize>::failure(ErrorRecord::make(ErrorKind::limit_exceeded, operation));
    }
    return OperationResult<usize>::success(static_cast<usize>(whole));
}

OperationStatus parse_message_t::operator()(const View<Byte> message, MessageHeader& header) const noexcept {
    const Operation operation = "stxlib.dbus.parse_message";
    const OperationStatus refused = OperationStatus::failure(ErrorRecord::make(ErrorKind::invalid_argument, operation));
    const OperationResult<usize> size = message_size(message);
    if (size.failed()) return size.status();
    if (*size.value() != message.count()) return refused;
    const Byte* const bytes = message.data();
    header = MessageHeader{};
    header.endian = static_cast<Endian>(bytes[0]);
    const u8 type = bytes[1];
    if (type < 1U || type > 4U) {
        // Unknown types must be ignored by a reader, but never reach a
        // caller: refused here, so the connection skips the message.
        return refused;
    }
    header.type = static_cast<MessageType>(type);
    header.flags = bytes[2];
    header.body_bytes = read_u32(bytes + 4, header.endian);
    header.serial = read_u32(bytes + 8, header.endian);
    if (header.serial == 0) return refused;
    const usize fields_bytes = read_u32(bytes + 12, header.endian);
    const usize fields_end = header_prefix_bytes + fields_bytes;
    header.body_offset = round_up(fields_end, 8);
    // The fields: an array of (byte, variant), from offset 12 (the array's
    // length word) to its end.
    Reader all(message, 12, fields_end, header.endian, "a(yv)");
    Reader fields{};
    if (!all.enter_array(fields)) return refused;
    bool seen[10]{};
    while (!fields.at_end()) {
        Reader field{};
        if (!fields.enter_struct(field)) return refused;
        u8 code_value = 0;
        if (!field.byte_value(code_value)) return refused;
        Reader value{};
        if (!field.enter_variant(value)) return refused;
        if (code_value == 0U) return refused;
        if (code_value > 9U) continue; // unknown fields are ignored
        if (MutableView<bool>(seen)[code_value]) return refused;
        (MutableView<bool>(seen))[code_value] = true;
        const HeaderField which = static_cast<HeaderField>(code_value);
        const char expected = field_type(which);
        if (value.contained().count() != 1U || value.contained().data()[0] != expected) return refused;
        switch (which) {
        case HeaderField::path:
            if (!value.object_path(header.path)) return refused;
            break;
        case HeaderField::interface:
            if (!value.string(header.interface) || !is_valid_interface_name(header.interface)) return refused;
            break;
        case HeaderField::member:
            if (!value.string(header.member) || !is_valid_member_name(header.member)) return refused;
            break;
        case HeaderField::error_name:
            if (!value.string(header.error_name) || !is_valid_interface_name(header.error_name)) return refused;
            break;
        case HeaderField::destination:
            if (!value.string(header.destination) || !is_valid_bus_name(header.destination)) return refused;
            break;
        case HeaderField::sender:
            if (!value.string(header.sender) || !is_valid_bus_name(header.sender)) return refused;
            break;
        case HeaderField::signature:
            if (!value.signature(header.signature)) return refused;
            break;
        case HeaderField::reply_serial:
            if (!value.uint32(header.reply_serial) || header.reply_serial == 0) return refused;
            break;
        case HeaderField::unix_fds:
            if (!value.uint32(header.unix_fds)) return refused;
            break;
        case HeaderField::invalid:
        default:
            return refused;
        }
    }
    switch (header.type) {
    case MessageType::method_call:
        if (header.path.empty() || header.member.empty()) return refused;
        break;
    case MessageType::method_return:
        if (header.reply_serial == 0) return refused;
        break;
    case MessageType::error:
        if (header.reply_serial == 0 || header.error_name.empty()) return refused;
        break;
    case MessageType::signal:
        if (header.path.empty() || header.interface.empty() || header.member.empty()) return refused;
        break;
    case MessageType::invalid:
    default:
        return refused;
    }
    if (header.body_offset + header.body_bytes != message.count()) return refused;
    if (header.body_bytes != 0 && header.signature.empty()) return refused;
    return OperationStatus::success();
}

Reader body_reader_t::operator()(const View<Byte> message, const MessageHeader& header) const noexcept {
    const Reader result(message, header.body_offset, header.body_offset + header.body_bytes, header.endian,
                        header.signature);
    return result;
}

OperationStatus compose_message_t::operator()(const MessageFields& fields, const TextView body_signature,
                                              const View<Byte> body, Vector<Byte>& out) const noexcept {
    const Operation operation = "stxlib.dbus.compose_message";
    const OperationStatus refused = OperationStatus::failure(ErrorRecord::make(ErrorKind::invalid_argument, operation));
    if (fields.serial == 0 || !is_valid_signature(body_signature)) return refused;
    if (body.count() != 0 && body_signature.empty()) return refused;
    if (!fields.path.empty() && !is_valid_object_path(fields.path)) return refused;
    if (!fields.interface.empty() && !is_valid_interface_name(fields.interface)) return refused;
    if (!fields.member.empty() && !is_valid_member_name(fields.member)) return refused;
    if (!fields.error_name.empty() && !is_valid_interface_name(fields.error_name)) return refused;
    if (!fields.destination.empty() && !is_valid_bus_name(fields.destination)) return refused;
    if (!fields.sender.empty() && !is_valid_bus_name(fields.sender)) return refused;
    switch (fields.type) {
    case MessageType::method_call:
        if (fields.path.empty() || fields.member.empty()) return refused;
        break;
    case MessageType::method_return:
        if (fields.reply_serial == 0) return refused;
        break;
    case MessageType::error:
        if (fields.reply_serial == 0 || fields.error_name.empty()) return refused;
        break;
    case MessageType::signal:
        if (fields.path.empty() || fields.interface.empty() || fields.member.empty()) return refused;
        break;
    case MessageType::invalid:
    default:
        return refused;
    }
    if (body.count() > maximum_message_bytes) {
        return OperationStatus::failure(ErrorRecord::make(ErrorKind::limit_exceeded, operation));
    }
    const usize start = out.count();
    Writer header(out);
    header.byte_value(static_cast<u8>(Endian::little));
    header.byte_value(static_cast<u8>(fields.type));
    header.byte_value(fields.flags);
    header.byte_value(protocol_version);
    header.uint32(static_cast<u32>(body.count()));
    header.uint32(fields.serial);
    header.begin_array("(yv)");
    if (!fields.path.empty()) {
        header.begin_struct();
        header.byte_value(static_cast<u8>(HeaderField::path));
        header.begin_variant("o");
        header.object_path(fields.path);
        header.end_variant();
        header.end_struct();
    }
    // The fields in code order: interface, member, error name, reply
    // serial, destination, sender.
    const StringField names[] = {{HeaderField::interface, fields.interface},
                                 {HeaderField::member, fields.member},
                                 {HeaderField::error_name, fields.error_name}};
    const StringField peers[] = {{HeaderField::destination, fields.destination},
                                 {HeaderField::sender, fields.sender}};
    for (const StringField& entry : names) {
        if (entry.text.empty()) continue;
        header.begin_struct();
        header.byte_value(static_cast<u8>(entry.field));
        header.begin_variant("s");
        header.string(entry.text);
        header.end_variant();
        header.end_struct();
    }
    if (fields.reply_serial != 0) {
        header.begin_struct();
        header.byte_value(static_cast<u8>(HeaderField::reply_serial));
        header.begin_variant("u");
        header.uint32(fields.reply_serial);
        header.end_variant();
        header.end_struct();
    }
    for (const StringField& entry : peers) {
        if (entry.text.empty()) continue;
        header.begin_struct();
        header.byte_value(static_cast<u8>(entry.field));
        header.begin_variant("s");
        header.string(entry.text);
        header.end_variant();
        header.end_struct();
    }
    if (!body_signature.empty()) {
        header.begin_struct();
        header.byte_value(static_cast<u8>(HeaderField::signature));
        header.begin_variant("g");
        header.signature(body_signature);
        header.end_variant();
        header.end_struct();
    }
    header.end_array();
    if (header.failed()) {
        out.truncate(start);
        return OperationStatus::failure(ErrorRecord::make(header.failure(), operation));
    }
    // The header ends at an 8-byte boundary, where the body starts.
    while ((out.count() - start) % 8U != 0U) {
        const OperationStatus padded = out.push_copy(Byte{0});
        if (padded.failed()) {
            out.truncate(start);
            return padded;
        }
    }
    const usize whole = out.count() - start + body.count();
    if (whole > maximum_message_bytes) {
        out.truncate(start);
        return OperationStatus::failure(ErrorRecord::make(ErrorKind::limit_exceeded, operation));
    }
    const OperationStatus appended = out.append_copies(body);
    if (appended.failed()) {
        out.truncate(start);
        return appended;
    }
    return OperationStatus::success();
}

} // namespace stxlib::dbus
