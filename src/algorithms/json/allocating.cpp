// JsonDocument::read and parse (include/stxlib/json.hpp): the reader core
// over two blocks from STXlib's allocator, which the document then owns.
// The only file of stxlib::json that allocates: the arena once (the input's
// size, one byte at least) and the node block once (its size is known
// before the read, from the node bound), so a read makes two allocations
// whatever the document's shape and never grows anything.

#include "stxlib/json.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/view.hpp"

namespace stxlib {

namespace {

void release_block(void* const block) noexcept {
    if (block != nullptr) memory::release(block);
}

[[nodiscard]] JsonFailure failure_of(const JsonError error) noexcept {
    JsonFailure failure{};
    failure.error = error;
    return failure;
}

} // namespace

JsonReadResult JsonDocument::read(const View<char> bytes, const JsonLimits& limits,
                                  const JsonOptions& options) noexcept {
    JsonTapeReader reader{};
    const usize arena_bytes = bytes.empty() ? 1 : bytes.count();
    // Refused before allocating: an input over its limit asks for no arena.
    if (json_limits_valid(limits) && bytes.count() > limits.input_bytes) {
        char none[1] = {'\0'};
        const JsonFailure refused =
            reader.prepare(bytes.data(), bytes.count(), limits, options, false, MutableView<char>(none).data(), 1);
        return JsonReadResult::from_failure(refused);
    }
    char* const arena = static_cast<char*>(memory::allocate(arena_bytes, 1));
    if (arena == nullptr) return JsonReadResult::from_failure(failure_of(JsonError::out_of_memory));
    const JsonFailure prepared =
        reader.prepare(bytes.data(), bytes.count(), limits, options, json_vector_scan(options), arena, arena_bytes);
    if (prepared.error != JsonError::none) {
        release_block(arena);
        return JsonReadResult::from_failure(prepared);
    }
    const usize block_bytes = reader.node_block_bytes() == 0 ? json_block_alignment : reader.node_block_bytes();
    void* const block = memory::allocate(block_bytes, json_block_alignment);
    if (block == nullptr) {
        release_block(arena);
        return JsonReadResult::from_failure(failure_of(JsonError::out_of_memory));
    }
    JsonTape tape{};
    const JsonFailure read_failure = reader.read(block, block_bytes, tape);
    if (read_failure.error != JsonError::none) {
        release_block(block);
        release_block(arena);
        return JsonReadResult::from_failure(read_failure);
    }
    JsonDocument document{};
    document.tape_ = tape;
    document.bytes_held_ = arena_bytes + block_bytes;
    document.owned_arena_ = arena;
    document.owned_nodes_ = block;
    document.release_ = &release_block;
    return JsonReadResult::from_document(static_cast<JsonDocument&&>(document));
}

JsonReadResult JsonDocument::read(const TextView text, const JsonLimits& limits, const JsonOptions& options) noexcept {
    const View<char> bytes(text.data(), text.count());
    return read(bytes, limits, options);
}

OperationResult<JsonDocument> JsonDocument::parse(const TextView text, const JsonLimits& limits) noexcept {
    JsonReadResult result = read(text, limits, JsonOptions{});
    if (!result.succeeded()) return OperationResult<JsonDocument>::failure(json_failure_record(*result.failure()));
    JsonDocument& document = *result.document();
    return OperationResult<JsonDocument>::success(static_cast<JsonDocument&&>(document));
}

OperationResult<JsonDocument> JsonDocument::parse(const TextView text) noexcept {
    const JsonLimits limits{};
    return parse(text, limits);
}

} // namespace stxlib
