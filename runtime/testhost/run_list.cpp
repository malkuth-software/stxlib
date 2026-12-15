// run_list.cpp: the test host's run list (run_list.h).

#include "run_list.h"

namespace stxtesthost {

namespace {

[[nodiscard]] bool equal(std::span<const char> left, const char* right) noexcept {
    std::size_t index = 0;
    for (; index < left.size(); index += 1) {
        if (right[index] == '\0' || right[index] != left[index]) {
            return false;
        }
    }
    return right[index] == '\0';
}

[[nodiscard]] bool equal(std::span<const char> left, std::span<const char> right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); index += 1) {
        if (left[index] != right[index]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool name_valid(std::span<const char> name) noexcept {
    if (name.empty() || name.size() > name_bytes_max) {
        return false;
    }
    for (const char byte : name) {
        const bool allowed = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                             (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<std::uint32_t> timeout_of(std::span<const char> text) noexcept {
    if (text.empty() || text.size() > 3u || text[0] == '0') {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    for (const char byte : text) {
        if (byte < '0' || byte > '9') {
            return std::nullopt;
        }
        value = value * 10u + static_cast<std::uint32_t>(byte - '0');
    }
    if (value > timeout_s_max) {
        return std::nullopt;
    }
    return value;
}

// Relative, no "..", no empty part, no leading "/".
[[nodiscard]] bool path_valid(std::span<const char> path) noexcept {
    if (path.empty() || path[0] == '/') {
        return false;
    }
    std::size_t begin = 0;
    for (std::size_t index = 0; index <= path.size(); index += 1) {
        if (index == path.size() || path[index] == '/') {
            const std::span<const char> part = path.subspan(begin, index - begin);
            if (part.empty() || equal(part, "..")) {
                return false;
            }
            begin = index + 1u;
        }
    }
    return true;
}

[[nodiscard]] bool environment_valid(std::span<const char> field) noexcept {
    std::size_t equals = 0;
    while (equals < field.size() && field[equals] != '=') {
        const char byte = field[equals];
        const bool allowed = (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '_';
        if (!allowed) {
            return false;
        }
        equals += 1;
    }
    return equals > 0u && equals < field.size() && field[0] >= 'A' && field[0] <= 'Z';
}

}  // namespace

const char* run_list_error_name(RunListError error) noexcept {
    switch (error) {
    case RunListError::no_magic: return "no-magic";
    case RunListError::byte_not_allowed: return "byte-not-allowed";
    case RunListError::field_empty: return "field-empty";
    case RunListError::too_many_fields: return "too-many-fields";
    case RunListError::keyword_unknown: return "keyword-unknown";
    case RunListError::environment_malformed: return "environment-malformed";
    case RunListError::name_malformed: return "name-malformed";
    case RunListError::timeout_malformed: return "timeout-malformed";
    case RunListError::path_malformed: return "path-malformed";
    case RunListError::too_many_entries: return "too-many-entries";
    case RunListError::name_repeated: return "name-repeated";
    default: break;
    }
    // Fallback: every error is named above.
    return "unknown";
}

const char* outcome_name(Outcome outcome) noexcept {
    switch (outcome) {
    case Outcome::passed: return "passed";
    case Outcome::failed: return "failed";
    case Outcome::skipped: return "skipped";
    case Outcome::timed_out: return "timeout";
    case Outcome::not_started: return "not-started";
    default: break;
    }
    // Fallback: every outcome is named above.
    return "unknown";
}

Outcome outcome_of_exit(int exit_status) noexcept {
    if (exit_status == 0) {
        return Outcome::passed;
    }
    return exit_status == 77 ? Outcome::skipped : Outcome::failed;
}

std::optional<TextSpan> next_line(std::span<const char> text, std::size_t offset) noexcept {
    if (offset >= text.size()) {
        return std::nullopt;
    }
    std::size_t end = offset;
    while (end < text.size() && text[end] != '\n') {
        end += 1;
    }
    TextSpan result{text.subspan(offset, end - offset), end < text.size() ? end + 1u : end};
    return result;
}

std::optional<RunLine> parse_run_line(std::span<const char> line, std::uint32_t line_number,
                                      RunListError& error) noexcept {
    std::span<const char> fields[fields_max + 1u];
    std::size_t count = 0;
    std::size_t begin = 0;
    for (std::size_t index = 0; index <= line.size(); index += 1) {
        if (index < line.size()) {
            const char byte = line[index];
            if (byte != '\t' && (byte < ' ' || byte > '~')) {
                error = RunListError::byte_not_allowed;
                return std::nullopt;
            }
            if (byte != '\t') {
                continue;
            }
        }
        if (index == begin) {
            error = RunListError::field_empty;
            return std::nullopt;
        }
        if (count == fields_max + 1u) {
            error = RunListError::too_many_fields;
            return std::nullopt;
        }
        fields[count] = line.subspan(begin, index - begin);
        count += 1;
        begin = index + 1u;
    }
    if (line_number == 1u) {
        if (count != 2u || !equal(fields[0], "stxtest-run") || !equal(fields[1], "1")) {
            error = RunListError::no_magic;
            return std::nullopt;
        }
        RunLine magic{};
        magic.kind = LineKind::magic;
        return magic;
    }
    RunLine result{};
    for (std::size_t index = 1; index < count; index += 1) {
        result.fields[index - 1u] = fields[index];
    }
    result.field_count = count - 1u;
    if (equal(fields[0], "env")) {
        if (count != 2u || !environment_valid(fields[1])) {
            error = RunListError::environment_malformed;
            return std::nullopt;
        }
        result.kind = LineKind::environment;
        return result;
    }
    if (!equal(fields[0], "test")) {
        error = RunListError::keyword_unknown;
        return std::nullopt;
    }
    if (count < 5u || !name_valid(fields[1])) {
        error = RunListError::name_malformed;
        return std::nullopt;
    }
    const std::optional<std::uint32_t> timeout = timeout_of(fields[2]);
    if (!timeout.has_value()) {
        error = RunListError::timeout_malformed;
        return std::nullopt;
    }
    if (!path_valid(fields[3]) || !path_valid(fields[4])) {
        error = RunListError::path_malformed;
        return std::nullopt;
    }
    result.kind = LineKind::test;
    result.timeout_s = *timeout;
    return result;
}

std::optional<RunListRefusal> check_run_list(std::span<const char> text,
                                             std::span<std::span<const char>> names) noexcept {
    std::size_t offset = 0;
    std::uint32_t number = 0;
    std::size_t tests = 0;
    std::size_t environment = 0;
    for (;;) {
        const std::optional<TextSpan> line = next_line(text, offset);
        if (!line.has_value()) {
            break;
        }
        offset = (*line).next;
        number += 1;
        RunListError error = RunListError::no_magic;
        const std::optional<RunLine> parsed = parse_run_line((*line).line, number, error);
        if (!parsed.has_value()) {
            return RunListRefusal{error, number};
        }
        if ((*parsed).kind == LineKind::environment) {
            environment += 1;
            if (environment > environment_max) {
                return RunListRefusal{RunListError::too_many_entries, number};
            }
        }
        if ((*parsed).kind != LineKind::test) {
            continue;
        }
        if (tests >= entries_max || tests >= names.size()) {
            return RunListRefusal{RunListError::too_many_entries, number};
        }
        for (std::size_t index = 0; index < tests; index += 1) {
            if (equal(names[index], (*parsed).fields[0])) {
                return RunListRefusal{RunListError::name_repeated, number};
            }
        }
        names[tests] = (*parsed).fields[0];
        tests += 1;
    }
    if (number == 0u) {
        return RunListRefusal{RunListError::no_magic, 1};
    }
    return std::nullopt;
}

}  // namespace stxtesthost
