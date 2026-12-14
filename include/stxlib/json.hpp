#pragma once

// stxlib::json: JSON (RFC 8259) for STXlib and everything over it, beside
// stxlib::xml. A document read through the one JSON reader core
// (json_tape.hpp, whose header comment states the rules and the tape), with
// queries in STXlib's types, and a writer that appends JSON text to a
// caller's Utf8String. stx_json is the standard-typed package over this.
// Compiled into stxlib::algorithms (src/algorithms/json/).
//
// Before 2026-12-05 stx_mcp carried its own reader here (src/mcp/json.cpp);
// it, GUI.Forms' detail::read_json and the web interface's reader now all
// read through the core.
//
// A document holds the input's bytes once (an arena of the input's size, with
// each string decoded and each number's text at its own offset) and one
// 16-byte node per value and per member name, in two blocks: read()
// allocates them through STXlib's allocator and the document owns them;
// JsonReader reads into blocks the caller supplies and the document borrows
// them. Neither reading, querying, copying (JsonWriter::copy) nor
// destroying a document recurses.
//
// Identity of values: a JsonRef is an index into its own document, valid for
// that document while it lives. A ref out of range fails as a requirement.
//
// Numbers keep their text. integer() and unsigned_integer() read a number
// written without fraction or exponent, exactly, when it fits; number() is
// the correctly rounded double; whole_integer() is JSON Schema 2020-12's
// integer (a number whose value is whole: 1.0 and 1e2 count), when it fits
// i64 exactly or is a whole double within 2^53.

#include "stxlib/json_tape.hpp"
#include "stxlib/optional.hpp"
#include "stxlib/result.hpp"
#include "stxlib/text.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib {

enum class JsonKind : u8 {
    null_value = 0,
    boolean = 1,
    number = 2,
    string = 3,
    array = 4,
    object = 5,
};

// A stable lower-case name ("null", "boolean", "number", "string", "array",
// "object"), for messages; "unknown" outside the set.
struct json_kind_name_t final {
    [[nodiscard]] TextView operator()(JsonKind kind) const noexcept;
};
inline constexpr json_kind_name_t json_kind_name{};

// json_error_text as a TextView.
struct json_error_name_t final {
    [[nodiscard]] TextView operator()(JsonError error) const noexcept;
};
inline constexpr json_error_name_t json_error_name{};

// A failure as an error record, for callers that report through
// OperationStatus: limit_exceeded for a limit (input_too_large,
// number_too_long, string_too_long, depth_exceeded, value_limit_exceeded,
// member_limit_exceeded), out_of_memory, invalid_argument for the rest. The
// code is the byte offset (u32_max when it does not fit), the message the
// error's name.
struct json_failure_record_t final {
    [[nodiscard]] ErrorRecord operator()(const JsonFailure& failure) const noexcept;
};
inline constexpr json_failure_record_t json_failure_record{};

// A value in a JsonDocument: an index, typed so it is not confused with a
// count or a byte offset.
struct JsonRef final {
    u32 index{0};

    [[nodiscard]] constexpr bool operator==(const JsonRef other) const noexcept { return index == other.index; }
    [[nodiscard]] constexpr bool operator!=(const JsonRef other) const noexcept { return index != other.index; }
};

class JsonReadResult;
class JsonReader;

class JsonDocument final {
public:
    // The empty document: one null root.
    JsonDocument() noexcept;
    JsonDocument(JsonDocument&& other) noexcept;
    JsonDocument& operator=(JsonDocument&& other) noexcept;
    JsonDocument(const JsonDocument&) = delete;
    JsonDocument& operator=(const JsonDocument&) = delete;
    // Releases the blocks a document from read() owns.
    ~JsonDocument();

    // Reads `bytes` (any bytes: UTF-8 is checked) as one JSON value into
    // blocks this document then owns. `bytes` is not borrowed past the call.
    // Failures: json_tape.hpp; out_of_memory when a block is refused.
    [[nodiscard]] static JsonReadResult read(View<char> bytes, const JsonLimits& limits = JsonLimits{},
                                             const JsonOptions& options = JsonOptions{}) noexcept;
    [[nodiscard]] static JsonReadResult read(TextView text, const JsonLimits& limits = JsonLimits{},
                                             const JsonOptions& options = JsonOptions{}) noexcept;
    // read() reported through OperationResult (json_failure_record).
    [[nodiscard]] static OperationResult<JsonDocument> parse(TextView text, const JsonLimits& limits) noexcept;
    [[nodiscard]] static OperationResult<JsonDocument> parse(TextView text) noexcept;

    [[nodiscard]] JsonRef root() const noexcept { return JsonRef{}; }
    // Nodes held: values and member names.
    [[nodiscard]] usize node_count() const noexcept { return tape_.count; }
    // The bytes the document's blocks hold (arena and node block), for
    // memory accounting.
    [[nodiscard]] usize bytes_held() const noexcept { return bytes_held_; }

    [[nodiscard]] JsonKind kind(JsonRef value) const noexcept;
    [[nodiscard]] bool is(JsonRef value, JsonKind expected) const noexcept;

    // Each answers its value when `value` has that kind, else none.
    [[nodiscard]] Optional<bool> boolean(JsonRef value) const noexcept;
    // A number written without fraction or exponent, when it fits.
    [[nodiscard]] Optional<i64> integer(JsonRef value) const noexcept;
    [[nodiscard]] Optional<u64> unsigned_integer(JsonRef value) const noexcept;
    // JSON Schema's integer (header comment).
    [[nodiscard]] Optional<i64> whole_integer(JsonRef value) const noexcept;
    // Any number as the correctly rounded double; none when not a number or
    // when its magnitude rounds past the largest finite double.
    [[nodiscard]] Optional<double> number(JsonRef value) const noexcept;
    // A string's decoded text, borrowed from this document (valid while it
    // lives and is not moved from or assigned to).
    [[nodiscard]] Optional<TextView> text(JsonRef value) const& noexcept;
    Optional<TextView> text(JsonRef value) const&& = delete;
    // A number's source text ("1.50e3"), borrowed as text().
    [[nodiscard]] Optional<TextView> number_text(JsonRef value) const& noexcept;
    Optional<TextView> number_text(JsonRef value) const&& = delete;

    // Children of an array or object, in source order; 0 for other kinds.
    [[nodiscard]] usize child_count(JsonRef value) const noexcept;
    // The first element or member value, or none when there is none or
    // `value` is not a container.
    [[nodiscard]] Optional<JsonRef> first_child(JsonRef value) const noexcept;
    // The next child of the same container, or none after the last.
    [[nodiscard]] Optional<JsonRef> next_sibling(JsonRef child) const noexcept;
    // An array's element at `position` (counted, so linear), or none.
    [[nodiscard]] Optional<JsonRef> element(JsonRef array, usize position) const noexcept;
    // The value of the first member named `name` (compared after decoding),
    // or none (also when `object` is not an object). Linear in the members.
    [[nodiscard]] Optional<JsonRef> member(JsonRef object, TextView name) const noexcept;
    // Whether `value` is an object's member value (it has a key).
    [[nodiscard]] bool is_member(JsonRef value) const noexcept;
    // The name of an object's member value, borrowed as text(); empty for
    // any other value.
    [[nodiscard]] TextView key(JsonRef child) const& noexcept;
    TextView key(JsonRef child) const&& = delete;
    // One past the last node of `value`'s subtree: the nodes [value, end)
    // are the value and everything inside it, in document order.
    [[nodiscard]] u32 subtree_end(JsonRef value) const noexcept;

    // Convenience on member(): the member's text, whole_integer(), boolean,
    // or none when absent or of another kind.
    [[nodiscard]] Optional<TextView> member_text(JsonRef object, TextView name) const& noexcept;
    Optional<TextView> member_text(JsonRef object, TextView name) const&& = delete;
    [[nodiscard]] Optional<i64> member_integer(JsonRef object, TextView name) const noexcept;
    [[nodiscard]] Optional<bool> member_boolean(JsonRef object, TextView name) const noexcept;

    // The tape itself, for walkers that read it in order.
    [[nodiscard]] View<detail::JsonNode> nodes() const& noexcept;
    View<detail::JsonNode> nodes() const&& = delete;
    // A number's, string's or name's text, borrowed as text(); empty for
    // other nodes.
    [[nodiscard]] TextView node_text(const detail::JsonNode& node) const& noexcept;
    TextView node_text(const detail::JsonNode& node) const&& = delete;

private:
    friend class JsonReader;

    [[nodiscard]] const detail::JsonNode& node(JsonRef value) const noexcept;
    void forget() noexcept;

    JsonTape tape_{};
    usize bytes_held_{0};
    // The blocks a document from read() owns, and their release (set by the
    // allocating read only, so a borrowing document names no allocator).
    void* owned_arena_{nullptr};
    void* owned_nodes_{nullptr};
    void (*release_)(void* block) noexcept {nullptr};
};

// A read's outcome: its document, or why it failed. Never both.
class JsonReadResult final {
public:
    [[nodiscard]] static JsonReadResult from_document(JsonDocument&& document) noexcept;
    [[nodiscard]] static JsonReadResult from_failure(const JsonFailure& failure) noexcept;
    JsonReadResult(JsonReadResult&&) noexcept = default;
    JsonReadResult& operator=(JsonReadResult&&) noexcept = default;
    JsonReadResult(const JsonReadResult&) = delete;
    JsonReadResult& operator=(const JsonReadResult&) = delete;
    ~JsonReadResult() = default;

    [[nodiscard]] bool succeeded() const noexcept { return failure_.error == JsonError::none; }
    // The document; null on failure. Borrowed from this result (move it out
    // to keep it).
    [[nodiscard]] const JsonDocument* document() const& noexcept { return succeeded() ? &document_ : nullptr; }
    [[nodiscard]] JsonDocument* document() & noexcept { return succeeded() ? &document_ : nullptr; }
    JsonDocument* document() && = delete;
    // The failure; null on success.
    [[nodiscard]] const JsonFailure* failure() const& noexcept { return succeeded() ? nullptr : &failure_; }
    const JsonFailure* failure() && = delete;

private:
    JsonReadResult() noexcept = default;

    JsonDocument document_{};
    JsonFailure failure_{};
};

// One read over caller blocks, kernels picked by options.scan and STXlib's
// SIMD level. A reader reads one input; its blocks must outlive the
// document it gives, which borrows them.
class JsonReader final {
public:
    JsonReader() noexcept = default;
    JsonReader(const JsonReader&) = delete;
    JsonReader& operator=(const JsonReader&) = delete;
    JsonReader(JsonReader&&) = delete;
    JsonReader& operator=(JsonReader&&) = delete;
    ~JsonReader() = default;

    // Step 1: the arena's size (the input's), then prepare. `bytes` must
    // stay valid and unchanged until read() returns (the read takes its
    // bytes from it); the arena must not overlap it.
    [[nodiscard]] static usize arena_bytes(const View<char> bytes) noexcept { return bytes.count(); }
    [[nodiscard]] JsonFailure prepare(View<char> bytes, const JsonLimits& limits, const JsonOptions& options,
                                      MutableView<char> arena) noexcept;

    // Step 2: the node block's size (a multiple of json_block_alignment);
    // then read into it. On success `document` borrows both blocks.
    [[nodiscard]] usize node_block_bytes() const noexcept { return tape_reader_.node_block_bytes(); }
    [[nodiscard]] JsonFailure read(MutableView<Byte> node_block, JsonDocument& document) noexcept;

private:
    JsonTapeReader tape_reader_{};
    usize input_bytes_{0};
};

// Whether STXlib's SIMD level gives the vector kernels for `options`.
struct json_vector_scan_t final {
    [[nodiscard]] bool operator()(const JsonOptions& options) const noexcept;
};
inline constexpr json_vector_scan_t json_vector_scan{};

// The most nesting a JsonWriter tracks: room for a reply's own levels
// around a tool schema of stx_mcp's deepest (32 schema levels, two JSON
// levels each).
inline constexpr u32 json_writer_depth_limit = 128;

// Appends JSON text to a Utf8String it borrows (house style, section 6: the
// caller holds the storage and sees its size). The writer checks structure:
// a key only inside an object and before each member's value, values
// separated by commas, containers closed in order. The first failure is
// kept and every later call does nothing; status() reports it:
// - invalid_argument for a structural mistake (a value where a key is due,
//   end_object inside an array, a non-finite number, finishing with an open
//   container), naming it;
// - limit_exceeded when more than json_writer_depth_limit containers are
//   open, or the text would pass the writer's byte limit;
// - out_of_memory when the string cannot grow.
// After a failure the string holds an unspecified prefix of the text.
//
// Strings are escaped per RFC 8259: '"', '\\' and the control characters
// U+0000 to U+001F (as \n, \r, \t, \b, \f or \u00XX), and U+007F, U+2028 and
// U+2029 as \u escapes, so the text never holds a line break and fits on one
// line of a newline-delimited stream.
//
// Borrows `output`: declare the writer after the string.
class JsonWriter final {
public:
    // Appends to `output` (which may already hold text: a writer begins a
    // fresh value at its end) up to `byte_limit` bytes in total.
    explicit JsonWriter(Utf8String& output, usize byte_limit = usize_max) noexcept;
    JsonWriter(const JsonWriter&) = delete;
    JsonWriter& operator=(const JsonWriter&) = delete;

    void begin_object() noexcept;
    void end_object() noexcept;
    void begin_array() noexcept;
    void end_array() noexcept;
    // The next member's name. Only directly inside an object, before a value.
    void key(TextView name) noexcept;

    void null_value() noexcept;
    void boolean(bool value) noexcept;
    void integer(i64 value) noexcept;
    void unsigned_integer(u64 value) noexcept;
    // The shortest text that reads back as `value`. A NaN or an infinity is
    // refused (JSON has neither).
    void number(double value) noexcept;
    void string(TextView value) noexcept;
    // `bytes` as one string of standard base64 (RFC 4648 section 4, with
    // padding), for MCP's image and blob content.
    void base64(View<Byte> bytes) noexcept;
    // A copy of `value` from `document`, written in source order without
    // recursion (an explicit stack bounded by json_writer_depth_limit).
    void copy(const JsonDocument& document, JsonRef value) noexcept;
    // Text that is already one JSON value, appended as it is. Requirement on
    // the caller: `json` is one valid JSON value on one line (stx_mcp uses it
    // for request ids it read and wrote itself, and copy() for number texts
    // the reader checked).
    void raw(TextView json) noexcept;

    // key() then the value, for the common member.
    void member_string(TextView name, TextView value) noexcept;
    void member_integer(TextView name, i64 value) noexcept;
    void member_boolean(TextView name, bool value) noexcept;
    void member_number(TextView name, double value) noexcept;

    // Starts over: forgets the structure written so far and any failure,
    // so the next value is a fresh top-level value. The string is not
    // touched (its owner clears it when the text is to go too).
    void reset() noexcept;

    // Whether one whole value has been written (every container closed).
    [[nodiscard]] bool complete() const noexcept;
    // Success once complete() with no failure; otherwise the first failure,
    // or invalid_argument when a container is still open.
    [[nodiscard]] OperationStatus status() const noexcept;
    [[nodiscard]] bool failed() const noexcept { return failure_.present(); }

private:
    enum class Frame : u8 {
        object_awaiting_key = 0,
        object_awaiting_value = 1,
        array = 2,
    };

    // Before a value: the comma and structural check. False when the value
    // must not be written (failure recorded).
    [[nodiscard]] bool before_value() noexcept;
    void after_value() noexcept;
    void append(TextView text) noexcept;
    void append_escaped(TextView text, usize source_offset) noexcept;
    [[nodiscard]] usize output_source_offset(const void* bytes, usize count) const noexcept;
    [[nodiscard]] const char* output_source(const void* bytes, usize source_offset) const noexcept;
    void fail(ErrorKind kind, TextView message) noexcept;

    Utf8String& output_;
    usize byte_limit_;
    Frame frames_[json_writer_depth_limit]{};
    u32 depth_{0};
    // Whether the current container (or the top level) already holds a
    // value, so the next one needs a comma (containers) or is refused (the
    // top level holds one value).
    bool has_value_[json_writer_depth_limit + 1]{};
    // The first failure; absent while none.
    Optional<ErrorRecord> failure_{};
};

} // namespace stxlib
