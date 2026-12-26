// JsonDocument's queries, JsonReader, JsonReadResult and the names
// (include/stxlib/json.hpp). No allocation: a document from read() carries
// the release of its own blocks (allocating.cpp).

#include "stxlib/json.hpp"

#include "algorithms/json/scan.hpp"
#include "stxlib/require.hpp"
#include "stxlib/simd.hpp"

#include <type_traits>

namespace stxlib {

namespace {

using detail::JsonNode;
using detail::JsonNodeKind;

constexpr Operation read_operation = "stxlib.json.read";

// The empty document's one node, a null root, and its arena.
constexpr JsonNode empty_root{0, 0, 0, JsonNodeKind::null_value, 0, 0};
constexpr char empty_arena[] = "";

// 2^53: every whole double of smaller magnitude is an exact integer.
constexpr double integer_exact_limit = 9007199254740992.0;

[[nodiscard]] JsonTape empty_tape() noexcept {
    JsonTape tape{};
    tape.nodes = &empty_root;
    tape.count = 1;
    tape.arena = empty_arena;
    return tape;
}

[[nodiscard]] JsonKind kind_of(const JsonNodeKind kind) noexcept {
    switch (kind) {
    case JsonNodeKind::null_value:
        return JsonKind::null_value;
    case JsonNodeKind::false_value:
    case JsonNodeKind::true_value:
        return JsonKind::boolean;
    case JsonNodeKind::number:
        return JsonKind::number;
    case JsonNodeKind::string:
    case JsonNodeKind::name:
        return JsonKind::string;
    case JsonNodeKind::array:
        return JsonKind::array;
    case JsonNodeKind::object:
        return JsonKind::object;
    default:
        return JsonKind::null_value;
    }
}

[[nodiscard]] TextView static_text(const char* const text) noexcept {
    usize count = 0;
    while (text[count] != '\0') count += 1;
    // json_error_text answers static ASCII.
    const TextView view = detail::TextViewAccess::adopt_validated(text, count);
    return view;
}

[[nodiscard]] bool is_limit(const JsonError error) noexcept {
    switch (error) {
    case JsonError::input_too_large:
    case JsonError::number_too_long:
    case JsonError::string_too_long:
    case JsonError::depth_exceeded:
    case JsonError::value_limit_exceeded:
    case JsonError::member_limit_exceeded:
        return true;
    default:
        return false;
    }
}

} // namespace

TextView json_kind_name_t::operator()(const JsonKind kind) const noexcept {
    switch (kind) {
    case JsonKind::null_value:
        return "null";
    case JsonKind::boolean:
        return "boolean";
    case JsonKind::number:
        return "number";
    case JsonKind::string:
        return "string";
    case JsonKind::array:
        return "array";
    case JsonKind::object:
        return "object";
    default:
        return "unknown";
    }
}

TextView json_error_name_t::operator()(const JsonError error) const noexcept {
    const TextView name = static_text(json_error_text(error));
    return name;
}

ErrorRecord json_failure_record_t::operator()(const JsonFailure& failure) const noexcept {
    const usize offset = failure.position.byte_offset;
    const u32 code = offset <= u32_max ? static_cast<u32>(offset) : u32_max;
    ErrorKind kind = ErrorKind::invalid_argument;
    if (is_limit(failure.error)) kind = ErrorKind::limit_exceeded;
    if (failure.error == JsonError::out_of_memory) kind = ErrorKind::out_of_memory;
    const ErrorRecord record =
        ErrorRecord::make(kind, read_operation, ErrorDetail{.code = code, .message = json_error_name(failure.error)});
    return record;
}

namespace {

simd::Variant selected_scan(const JsonOptions& options) noexcept {
    if (options.scan == JsonScan::scalar) return simd::Variant::scalar;
    // On targets without a vector form the scan header aliases it to
    // the fallback. Only offer distinct implementations to dispatch.
    constexpr simd::Offer offer{
        .intrinsics128 = !std::is_same_v<detail::VectorScan, detail::ScalarScan>,
        .autovectorized128 = !std::is_same_v<detail::AutovectorizedScan, detail::VectorScan>,
    };
    const simd::Variant variant = simd::select_variant(offer);
    return variant;
}

} // namespace

bool json_vector_scan_t::operator()(const JsonOptions& options) const noexcept {
    const bool vector = selected_scan(options) != simd::Variant::scalar;
    return vector;
}

JsonFailure JsonTapeReader::prepare_selected(const char* const text, const usize text_bytes, const JsonLimits& limits,
                                             const JsonOptions& options, char* const arena,
                                             const usize arena_bytes) noexcept {
    const simd::Variant variant = selected_scan(options);
    const bool vector = variant != simd::Variant::scalar;
    const JsonFailure failure = prepare(text, text_bytes, limits, options, vector, arena, arena_bytes);
    if (failure.error == JsonError::none && variant == simd::Variant::autovectorized128) {
        scan_ = Scan::autovectorized;
    }
    return failure;
}

// ---- the document -------------------------------------------------------------

JsonDocument::JsonDocument() noexcept : tape_(empty_tape()) {}

JsonDocument::JsonDocument(JsonDocument&& other) noexcept
    : tape_(other.tape_), bytes_held_(other.bytes_held_), owned_arena_(other.owned_arena_),
      owned_nodes_(other.owned_nodes_), release_(other.release_) {
    // The blocks keep their addresses, so the tape taken above stays valid;
    // the moved-from document is the empty one.
    other.owned_arena_ = nullptr;
    other.owned_nodes_ = nullptr;
    other.release_ = nullptr;
    other.forget();
}

JsonDocument& JsonDocument::operator=(JsonDocument&& other) noexcept {
    if (this == &other) return *this;
    if (release_ != nullptr) {
        release_(owned_arena_);
        release_(owned_nodes_);
    }
    tape_ = other.tape_;
    bytes_held_ = other.bytes_held_;
    owned_arena_ = other.owned_arena_;
    owned_nodes_ = other.owned_nodes_;
    release_ = other.release_;
    other.owned_arena_ = nullptr;
    other.owned_nodes_ = nullptr;
    other.release_ = nullptr;
    other.forget();
    return *this;
}

JsonDocument::~JsonDocument() {
    if (release_ != nullptr) {
        release_(owned_arena_);
        release_(owned_nodes_);
    }
}

void JsonDocument::forget() noexcept {
    tape_ = empty_tape();
    bytes_held_ = 0;
}

const JsonNode& JsonDocument::node(const JsonRef value) const noexcept {
    STXLIB_REQUIRE(value.index < tape_.count, "JsonDocument: a ref out of range");
    return tape_.nodes[value.index];
}

TextView JsonDocument::node_text(const JsonNode& held) const& noexcept {
    const bool has_text =
        held.kind == JsonNodeKind::number || held.kind == JsonNodeKind::string || held.kind == JsonNodeKind::name;
    if (!has_text || held.bytes == 0) return TextView();
    // The reader decoded and checked every string and name as UTF-8, and a
    // number's text is ASCII.
    const TextView text = detail::TextViewAccess::adopt_validated(tape_.arena + held.offset, held.bytes);
    return text;
}

View<JsonNode> JsonDocument::nodes() const& noexcept {
    const View<JsonNode> all(tape_.nodes, tape_.count);
    return all;
}

JsonKind JsonDocument::kind(const JsonRef value) const noexcept {
    const JsonKind answer = kind_of(node(value).kind);
    return answer;
}

bool JsonDocument::is(const JsonRef value, const JsonKind expected) const noexcept {
    const bool same = kind(value) == expected;
    return same;
}

Optional<bool> JsonDocument::boolean(const JsonRef value) const noexcept {
    const JsonNodeKind held = node(value).kind;
    if (held == JsonNodeKind::true_value) return Optional<bool>::of(true);
    if (held == JsonNodeKind::false_value) return Optional<bool>::of(false);
    return Optional<bool>::none();
}

Optional<i64> JsonDocument::integer(const JsonRef value) const noexcept {
    const JsonNode& held = node(value);
    if (held.kind != JsonNodeKind::number || (held.flags & detail::json_node_integral) == 0) {
        return Optional<i64>::none();
    }
    i64 read = 0;
    if (!json_read_signed(tape_.arena + held.offset, held.bytes, read)) return Optional<i64>::none();
    return Optional<i64>::of(read);
}

Optional<u64> JsonDocument::unsigned_integer(const JsonRef value) const noexcept {
    const JsonNode& held = node(value);
    if (held.kind != JsonNodeKind::number || (held.flags & detail::json_node_integral) == 0) {
        return Optional<u64>::none();
    }
    u64 read = 0;
    if (!json_read_unsigned(tape_.arena + held.offset, held.bytes, read)) return Optional<u64>::none();
    return Optional<u64>::of(read);
}

Optional<i64> JsonDocument::whole_integer(const JsonRef value) const noexcept {
    const Optional<i64> written = integer(value);
    if (written.present()) return written;
    const Optional<double> real = number(value);
    if (real.absent()) return Optional<i64>::none();
    const double held = *real.value();
    if (held < -integer_exact_limit || held > integer_exact_limit) return Optional<i64>::none();
    const i64 whole = static_cast<i64>(held);
    if (static_cast<double>(whole) != held) return Optional<i64>::none();
    return Optional<i64>::of(whole);
}

Optional<double> JsonDocument::number(const JsonRef value) const noexcept {
    const JsonNode& held = node(value);
    if (held.kind != JsonNodeKind::number) return Optional<double>::none();
    double read = 0.0;
    if (!json_read_double(tape_.arena + held.offset, held.bytes, read)) return Optional<double>::none();
    return Optional<double>::of(read);
}

Optional<TextView> JsonDocument::text(const JsonRef value) const& noexcept {
    const JsonNode& held = node(value);
    if (held.kind != JsonNodeKind::string) return Optional<TextView>::none();
    return Optional<TextView>::of(node_text(held));
}

Optional<TextView> JsonDocument::number_text(const JsonRef value) const& noexcept {
    const JsonNode& held = node(value);
    if (held.kind != JsonNodeKind::number) return Optional<TextView>::none();
    return Optional<TextView>::of(node_text(held));
}

usize JsonDocument::child_count(const JsonRef value) const noexcept {
    const JsonNode& held = node(value);
    if (held.kind != JsonNodeKind::array && held.kind != JsonNodeKind::object) return 0;
    return held.bytes;
}

Optional<JsonRef> JsonDocument::first_child(const JsonRef value) const noexcept {
    const JsonNode& held = node(value);
    if (held.bytes == 0) return Optional<JsonRef>::none();
    if (held.kind == JsonNodeKind::array) return Optional<JsonRef>::of(JsonRef{value.index + 1});
    // An object's first node is its first member's name.
    if (held.kind == JsonNodeKind::object) return Optional<JsonRef>::of(JsonRef{value.index + 2});
    return Optional<JsonRef>::none();
}

Optional<JsonRef> JsonDocument::next_sibling(const JsonRef child) const noexcept {
    const JsonNode& held = node(child);
    if (held.next == 0) return Optional<JsonRef>::none();
    return Optional<JsonRef>::of(JsonRef{held.next});
}

Optional<JsonRef> JsonDocument::element(const JsonRef array, const usize position) const noexcept {
    if (node(array).kind != JsonNodeKind::array) return Optional<JsonRef>::none();
    Optional<JsonRef> current = first_child(array);
    usize index = 0;
    while (current.present() && index < position) {
        current = next_sibling(*current.value());
        index += 1;
    }
    return current;
}

Optional<JsonRef> JsonDocument::member(const JsonRef object, const TextView name) const noexcept {
    if (node(object).kind != JsonNodeKind::object) return Optional<JsonRef>::none();
    const usize length = name.count();
    const char last = length == 0U ? '\0' : name.data()[length - 1U];
    u32 index = tape_.nodes[object.index].bytes == 0U ? 0U : object.index + 2U;
    while (index != 0U) {
        const JsonNode& key = tape_.nodes[index - 1U];
        if (key.bytes == length) {
            const char* const text = tape_.arena + key.offset;
            if ((length == 0U || text[length - 1U] == last) &&
                detail::bytes_equal(text, name.data(), length)) {
                return Optional<JsonRef>::of(JsonRef{index});
            }
        }
        index = tape_.nodes[index].next;
    }
    return Optional<JsonRef>::none();
}

bool JsonDocument::is_member(const JsonRef value) const noexcept {
    const bool member_value = (node(value).flags & detail::json_node_member) != 0;
    return member_value;
}

TextView JsonDocument::key(const JsonRef child) const& noexcept {
    if (!is_member(child)) return TextView();
    const TextView name = node_text(tape_.nodes[child.index - 1]);
    return name;
}

u32 JsonDocument::subtree_end(const JsonRef value) const noexcept {
    const JsonNode& held = node(value);
    if (held.kind == JsonNodeKind::array || held.kind == JsonNodeKind::object) return held.offset;
    return value.index + 1;
}

Optional<TextView> JsonDocument::member_text(const JsonRef object, const TextView name) const& noexcept {
    const Optional<JsonRef> found = member(object, name);
    if (found.absent()) return Optional<TextView>::none();
    const Optional<TextView> result = text(*found.value());
    return result;
}

Optional<i64> JsonDocument::member_integer(const JsonRef object, const TextView name) const noexcept {
    const Optional<JsonRef> found = member(object, name);
    if (found.absent()) return Optional<i64>::none();
    const Optional<i64> result = whole_integer(*found.value());
    return result;
}

Optional<bool> JsonDocument::member_boolean(const JsonRef object, const TextView name) const noexcept {
    const Optional<JsonRef> found = member(object, name);
    if (found.absent()) return Optional<bool>::none();
    const Optional<bool> result = boolean(*found.value());
    return result;
}

// ---- the read result ------------------------------------------------------------

JsonReadResult JsonReadResult::from_document(JsonDocument&& document) noexcept {
    JsonReadResult result{};
    result.document_ = static_cast<JsonDocument&&>(document);
    return result;
}

JsonReadResult JsonReadResult::from_failure(const JsonFailure& failure) noexcept {
    JsonReadResult result{};
    result.failure_ = failure;
    // A failure always names its error; none would read as success.
    if (result.failure_.error == JsonError::none) result.failure_.error = JsonError::internal;
    return result;
}

// ---- the reader over caller blocks --------------------------------------------------

JsonFailure JsonReader::prepare(const View<char> bytes, const JsonLimits& limits, const JsonOptions& options,
                                const MutableView<char> arena) noexcept {
    input_bytes_ = bytes.count();
    const JsonFailure failure = tape_reader_.prepare_selected(bytes.data(), bytes.count(), limits, options,
                                                              arena.data(), arena.count());
    return failure;
}

JsonFailure JsonReader::read(const MutableView<Byte> node_block, JsonDocument& document) noexcept {
    JsonTape tape{};
    const JsonFailure failure = tape_reader_.read(node_block.data(), node_block.count(), tape);
    if (failure.error != JsonError::none) return failure;
    if (tape.arena == nullptr) tape.arena = empty_arena;
    JsonDocument read_document{};
    read_document.tape_ = tape;
    read_document.bytes_held_ = input_bytes_ + tape_reader_.node_block_bytes();
    document = static_cast<JsonDocument&&>(read_document);
    return failure;
}

} // namespace stxlib
