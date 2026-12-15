#pragma once

// stx_dbus: the D-Bus wire protocol, spoken by us (target stxlib::dbus; no
// libdbus, GLib or sd-bus). Written from the D-Bus Specification 0.43
// ("Message Protocol": type signatures, marshaling, message format, valid
// names; "Authentication Protocol"; "Server Addresses"; "Message Bus
// Specification": Hello, AddMatch and RemoveMatch). This header is the
// wire: signatures and names, the marshaler (Writer), the demarshaler
// (Reader) and the message header. dbus_connection.hpp holds the
// conversation (authentication, serials, replies, signals) and the
// transport over the I/O layer.
//
// What it is:
// - Pure: no host call, no thread, no clock. Every function is noexcept;
//   failures are results or a sticky failed() state, never exceptions.
// - Every message we write is little-endian ('l'). We read both byte
//   orders.
// - Bounds: a message is at most maximum_message_bytes (ours, below the
//   specification's 128 MiB: it bounds every allocation a peer's header
//   sizes), an array at most maximum_array_bytes, a signature 255 bytes,
//   nesting 32 arrays and 32 structs (64 levels together, variants
//   included in the count we read).
// - Unix file descriptors (type 'h') are read as their index and never
//   negotiated: we do not send NEGOTIATE_UNIX_FD, so no peer sends one.
//
// Alignment. A value's alignment is counted from the start of its message.
// A Writer counts from where its vector stood when it was made; a body is
// written into a vector of its own (offset 0) and placed after the header
// at an 8-byte boundary, which keeps every alignment. A Reader is given
// the whole message and offsets into it.

#include "stxlib/result.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"
#include "stxlib/vector.hpp"
#include "stxlib/view.hpp"

namespace stxlib::dbus {

inline constexpr usize maximum_message_bytes = static_cast<usize>(32) << 20;
inline constexpr usize maximum_array_bytes = static_cast<usize>(16) << 20;
inline constexpr usize maximum_signature_bytes = 255;
inline constexpr usize maximum_name_bytes = 255;
inline constexpr u32 maximum_array_depth = 32;
inline constexpr u32 maximum_struct_depth = 32;
inline constexpr u32 maximum_depth = 64;
inline constexpr u8 protocol_version = 1;
// The fixed part of every header: endianness, type, flags, version, body
// length, serial, and the header fields' array length.
inline constexpr usize header_prefix_bytes = 16;

// The type codes of the signature grammar.
namespace code {
inline constexpr char byte_value = 'y';
inline constexpr char boolean = 'b';
inline constexpr char int16 = 'n';
inline constexpr char uint16 = 'q';
inline constexpr char int32 = 'i';
inline constexpr char uint32 = 'u';
inline constexpr char int64 = 'x';
inline constexpr char uint64 = 't';
inline constexpr char real = 'd';
inline constexpr char string = 's';
inline constexpr char object_path = 'o';
inline constexpr char signature = 'g';
inline constexpr char unix_fd = 'h';
inline constexpr char array = 'a';
inline constexpr char variant = 'v';
inline constexpr char struct_begin = '(';
inline constexpr char struct_end = ')';
inline constexpr char dict_begin = '{';
inline constexpr char dict_end = '}';
} // namespace code

enum class Endian : u8 {
    little = 'l',
    big = 'B',
};

enum class MessageType : u8 {
    invalid = 0,
    method_call = 1,
    method_return = 2,
    error = 3,
    signal = 4,
};

// Header flags (a bit set).
namespace message_flag {
inline constexpr u8 no_reply_expected = 0x1U;
inline constexpr u8 no_auto_start = 0x2U;
inline constexpr u8 allow_interactive_authorization = 0x4U;
} // namespace message_flag

// The header field codes.
enum class HeaderField : u8 {
    invalid = 0,
    path = 1,
    interface = 2,
    member = 3,
    error_name = 4,
    reply_serial = 5,
    destination = 6,
    sender = 7,
    signature = 8,
    unix_fds = 9,
};

// ---- names and signatures ---------------------------------------------------

// Whether `signature` is zero or more complete types within the grammar's
// limits (length, nesting, dict entries only as array elements with a
// basic key).
struct is_valid_signature_t final {
    [[nodiscard]] bool operator()(TextView signature) const noexcept;
};
inline constexpr is_valid_signature_t is_valid_signature{};
// Whether `signature` is exactly one complete type (a variant's).
struct is_single_type_t final {
    [[nodiscard]] bool operator()(TextView signature) const noexcept;
};
inline constexpr is_single_type_t is_single_type{};
// "/" or "/" elements of [A-Za-z0-9_], none empty, no trailing "/".
struct is_valid_object_path_t final {
    [[nodiscard]] bool operator()(TextView path) const noexcept;
};
inline constexpr is_valid_object_path_t is_valid_object_path{};
// Two or more elements of [A-Za-z0-9_] separated by '.', none starting
// with a digit; at most 255 bytes. Error names have the same form.
struct is_valid_interface_name_t final {
    [[nodiscard]] bool operator()(TextView name) const noexcept;
};
inline constexpr is_valid_interface_name_t is_valid_interface_name{};
// [A-Za-z_][A-Za-z0-9_]*, at most 255 bytes.
struct is_valid_member_name_t final {
    [[nodiscard]] bool operator()(TextView name) const noexcept;
};
inline constexpr is_valid_member_name_t is_valid_member_name{};
// A unique name (":" then two or more elements of [A-Za-z0-9_-]) or a
// well-known name (as an interface name, '-' allowed); at most 255 bytes.
struct is_valid_bus_name_t final {
    [[nodiscard]] bool operator()(TextView name) const noexcept;
};
inline constexpr is_valid_bus_name_t is_valid_bus_name{};

// ---- the marshaler ----------------------------------------------------------

// Marshals values into a vector the caller owns, little-endian, checking
// each value against the signature it must have:
// - at the top level (and inside a struct opened at the top level) the
//   values are free, and the Writer records their signature (signature());
// - inside an array each element must match the element signature given
//   to begin_array, inside a variant the value must match its signature,
//   and inside a struct opened within either, the struct's fields.
// A mismatch, a container closed out of order or left with fields
// missing, text that is not valid UTF-8 or holds a NUL, an invalid object
// path or signature, nesting past the limits, a signature past 255 bytes,
// an array past maximum_array_bytes, or an allocation that fails makes the
// Writer failed: every later call does nothing, and failure() says why
// (invalid_argument, limit_exceeded or out_of_memory). The vector then
// holds a partial value the caller discards.
//
// The vector is borrowed for the Writer's life; nothing else may append to
// it meanwhile. Signatures given to begin_array and begin_variant are
// copied (into the Writer, or into the output itself), so they need only
// last for the call.
class Writer final {
public:
    explicit Writer(Vector<Byte>& out) noexcept;
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    Writer(Writer&&) = delete;
    Writer& operator=(Writer&&) = delete;
    ~Writer() = default;

    void byte_value(u8 value) noexcept;
    void boolean(bool value) noexcept;
    void int16(i16 value) noexcept;
    void uint16(u16 value) noexcept;
    void int32(i32 value) noexcept;
    void uint32(u32 value) noexcept;
    void int64(i64 value) noexcept;
    void uint64(u64 value) noexcept;
    void real(double value) noexcept;
    void string(TextView value) noexcept;
    void object_path(TextView value) noexcept;
    void signature(TextView value) noexcept;

    // `element` is one complete type, or a dict entry ("{sv}").
    void begin_array(TextView element) noexcept;
    void end_array() noexcept;
    void begin_struct() noexcept;
    void end_struct() noexcept;
    // Only as an element of an array whose element is a dict entry.
    void begin_dict_entry() noexcept;
    void end_dict_entry() noexcept;
    // `contained` is one complete type.
    void begin_variant(TextView contained) noexcept;
    void end_variant() noexcept;

    [[nodiscard]] bool failed() const noexcept { return failed_; }
    // Why the Writer failed; meaningful only when failed().
    [[nodiscard]] ErrorKind failure() const noexcept { return failure_; }
    // No container is open and nothing failed: the values written form a
    // whole body.
    [[nodiscard]] bool complete() const noexcept { return !failed_ && depth_ == 0; }
    // The signature of the top-level values written so far. Borrowed from
    // the Writer.
    [[nodiscard]] TextView signature_written() const& noexcept;
    TextView signature_written() const&& = delete;

private:
    enum class FrameKind : u8 {
        root = 0,
        free_struct = 1,
        array = 2,
        expected_struct = 3,
        dict_entry = 4,
        variant = 5,
    };
    // Where a frame's expected signature lives: the Writer's own signature
    // (a free frame's arrays) or the output (a variant's signature, which
    // is written into it). Offsets, so the output may grow.
    enum class Source : u8 {
        none = 0,
        recorded = 1,
        output = 2,
    };
    struct Frame final {
        FrameKind kind{FrameKind::root};
        Source source{Source::none};
        usize expected{0};       // the expectation's first byte, in its source
        usize expected_count{0}; // its length
        usize position{0};       // the next expected byte, from `expected`
        usize length_offset{0};  // an array's length word, in the output
        usize content_start{0};  // an array's first element byte, in the output
        u32 arrays{0};           // arrays open at and above this frame
        u32 structs{0};          // structs open at and above this frame
    };

    void fail(ErrorKind kind) noexcept;
    void pad(usize alignment) noexcept;
    void put(const Byte* bytes, usize count) noexcept;
    void put_word(u64 value, usize bytes) noexcept;
    [[nodiscard]] char expected_at(const Frame& frame, usize index) const noexcept;
    // Checks that `type` (a code, or the first code of a container) comes
    // next in the innermost frame, and records or consumes it. For a
    // container, `extent` receives the length of its whole type in the
    // frame's expectation (1 for a basic code).
    [[nodiscard]] bool admit(char type, usize& extent) noexcept;
    [[nodiscard]] bool record(const char* text, usize count) noexcept;
    [[nodiscard]] bool push_frame(const Frame& frame) noexcept;
    void basic(char type, u64 value, usize bytes) noexcept;
    void text(char type, TextView value) noexcept;

    Vector<Byte>& out_;
    usize base_{0};
    char recorded_[maximum_signature_bytes + 1]{};
    usize recorded_count_{0};
    Frame frames_[maximum_depth + 1]{};
    u32 depth_{0};
    bool failed_{false};
    ErrorKind failure_{ErrorKind::internal_failure};
};

// ---- the demarshaler --------------------------------------------------------

// Reads values from a message against a signature, in either byte order.
// Every read checks the next type code and the bytes (bounds, alignment
// padding is not checked to be zero, as libdbus does not; booleans are 0
// or 1; strings are valid UTF-8 with their NUL and no other; object paths
// and signatures valid) and returns false on any mismatch, which also makes
// the Reader failed (sticky). A container's reader is a Reader of its own,
// over the same message: enter_array, enter_struct, enter_dict_entry and
// enter_variant fill `inner` and move this Reader past the whole container
// (checking it all). Text read is borrowed from the message.
class Reader final {
public:
    Reader() noexcept = default;
    // Values of `signature` between byte offsets start and end of
    // `message` (whose first byte is the alignment origin).
    Reader(View<Byte> message, usize start, usize end, Endian endian, TextView signature) noexcept;

    // The next type code, or 0 at the end of the signature (or of an
    // array's bytes).
    [[nodiscard]] char peek() const noexcept;
    [[nodiscard]] bool at_end() const noexcept;
    [[nodiscard]] bool failed() const noexcept { return failed_; }

    [[nodiscard]] bool byte_value(u8& value) noexcept;
    [[nodiscard]] bool boolean(bool& value) noexcept;
    [[nodiscard]] bool int16(i16& value) noexcept;
    [[nodiscard]] bool uint16(u16& value) noexcept;
    [[nodiscard]] bool int32(i32& value) noexcept;
    [[nodiscard]] bool uint32(u32& value) noexcept;
    [[nodiscard]] bool int64(i64& value) noexcept;
    [[nodiscard]] bool uint64(u64& value) noexcept;
    [[nodiscard]] bool real(double& value) noexcept;
    [[nodiscard]] bool unix_fd(u32& index) noexcept;
    [[nodiscard]] bool string(TextView& value) noexcept;
    [[nodiscard]] bool object_path(TextView& value) noexcept;
    [[nodiscard]] bool signature(TextView& value) noexcept;

    [[nodiscard]] bool enter_array(Reader& elements) noexcept;
    [[nodiscard]] bool enter_struct(Reader& fields) noexcept;
    [[nodiscard]] bool enter_dict_entry(Reader& entry) noexcept;
    // `value.contained()` is the variant's signature.
    [[nodiscard]] bool enter_variant(Reader& value) noexcept;
    // Skips one complete value, checking it.
    [[nodiscard]] bool skip() noexcept;

    // The signature this Reader reads (a variant's contained type, an
    // array's element type). Borrowed from the message.
    [[nodiscard]] TextView contained() const noexcept { return signature_; }
    // The byte offset of the next value, in the message.
    [[nodiscard]] usize offset() const noexcept { return position_; }

private:
    [[nodiscard]] bool fail() noexcept;
    [[nodiscard]] bool align(usize alignment) noexcept;
    [[nodiscard]] bool expect(char type) noexcept;
    [[nodiscard]] bool fixed(char type, usize bytes, u64& value) noexcept;
    [[nodiscard]] bool word(usize bytes, u64& value) noexcept;
    [[nodiscard]] bool text(char type, TextView& value) noexcept;
    [[nodiscard]] bool skip_value(const char* type, usize available, usize& used, u32 depth) noexcept;
    void element_done() noexcept;

    View<Byte> message_{};
    usize position_{0};
    usize end_{0};
    Endian endian_{Endian::little};
    TextView signature_{};
    usize signature_position_{0};
    bool repeats_{false}; // an array's elements: the signature repeats until end_
    u32 depth_{0};
    bool failed_{false};
};

// ---- messages ---------------------------------------------------------------

// A message's header as read: text fields borrowed from the message, empty
// when absent.
struct MessageHeader final {
    Endian endian{Endian::little};
    MessageType type{MessageType::invalid};
    u8 flags{0};
    u32 serial{0};
    u32 body_bytes{0};
    TextView path{};
    TextView interface{};
    TextView member{};
    TextView error_name{};
    TextView destination{};
    TextView sender{};
    TextView signature{};
    u32 reply_serial{0}; // 0: none (serials are never 0)
    u32 unix_fds{0};
    usize body_offset{0};
};

// The whole size of the message that begins with `prefix` (at least
// header_prefix_bytes): its header, padding and body. Failures:
// invalid_argument for a prefix too short, a byte order or protocol version
// we do not read, a header or body length that does not fit; limit_exceeded
// past maximum_message_bytes.
struct message_size_t final {
    [[nodiscard]] OperationResult<usize> operator()(View<Byte> prefix) const noexcept;
};
inline constexpr message_size_t message_size{};

// Reads and checks a whole message's header: every field of its declared
// type, valid names, the fields each message type requires (a call's path
// and member, a return's reply serial, an error's name and reply serial, a
// signal's path, interface and member), serial not 0, and a body signature
// that is valid. `message` must be exactly message_size bytes.
// Failure: invalid_argument; `header` is then unspecified.
struct parse_message_t final {
    [[nodiscard]] OperationStatus operator()(View<Byte> message, MessageHeader& header) const noexcept;
};
inline constexpr parse_message_t parse_message{};

// A Reader over a parsed message's body.
struct body_reader_t final {
    [[nodiscard]] Reader operator()(View<Byte> message, const MessageHeader& header) const noexcept;
};
inline constexpr body_reader_t body_reader{};

// What a message we send carries; empty text omits the field. The body's
// signature and bytes come from a complete Writer over a vector of its own.
struct MessageFields final {
    MessageType type{MessageType::method_call};
    u8 flags{0};
    u32 serial{0};
    TextView path{};
    TextView interface{};
    TextView member{};
    TextView error_name{};
    TextView destination{};
    TextView sender{};
    u32 reply_serial{0};
};

// Appends one whole message to `out`. Validates the fields as parse_message
// would (and the signature, and body length against the limits) before
// appending anything. Failures: invalid_argument, limit_exceeded,
// out_of_memory (`out` may then hold a partial message past its old count,
// which the caller truncates back).
struct compose_message_t final {
    [[nodiscard]] OperationStatus operator()(const MessageFields& fields, TextView body_signature,
                                             View<Byte> body, Vector<Byte>& out) const noexcept;
};
inline constexpr compose_message_t compose_message{};

} // namespace stxlib::dbus
