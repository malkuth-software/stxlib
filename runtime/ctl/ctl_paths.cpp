// ctl_paths.cpp: stxctl's dotted paths (ctl_paths.h).

#include "ctl_paths.h"

namespace stxctl {

namespace {

constexpr char one_text[] = "1";
constexpr char zero_text[] = "0";

[[nodiscard]] bool same(std::span<const char> left, const char* right) noexcept {
    std::size_t index = 0;
    for (; index < left.size(); index += 1) {
        if (right[index] == '\0' || right[index] != left[index]) {
            return false;
        }
    }
    return right[index] == '\0';
}

[[nodiscard]] bool same(std::span<const char> left, std::span<const char> right) noexcept {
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

[[nodiscard]] bool starts_with(std::span<const char> text, const char* prefix) noexcept {
    std::size_t index = 0;
    for (; prefix[index] != '\0'; index += 1) {
        if (index >= text.size() || text[index] != prefix[index]) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::size_t length_of(const char* text) noexcept {
    std::size_t length = 0;
    while (text[length] != '\0') {
        length += 1;
    }
    return length;
}

[[nodiscard]] bool name_valid(std::span<const char> name) noexcept {
    if (name.empty() || name.size() > stxconfig::name_length_max || name[0] < 'a' || name[0] > 'z') {
        return false;
    }
    for (const char byte : name) {
        const bool allowed = (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '-';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_blank(char byte) noexcept { return byte == ' ' || byte == '\t'; }

// The path's parts split at '.', at most three.
struct Parts {
    std::span<const char> part[3];
    std::size_t count;
};

[[nodiscard]] std::optional<Parts> split(std::span<const char> path) noexcept {
    Parts parts{};
    std::size_t begin = 0;
    for (std::size_t index = 0; index <= path.size(); index += 1) {
        if (index == path.size() || path[index] == '.') {
            if (parts.count == 3u) {
                return std::nullopt;
            }
            parts.part[parts.count] = path.subspan(begin, index - begin);
            parts.count += 1;
            begin = index + 1u;
        }
    }
    return parts;
}

// Sections a two-part path names as they are.
constexpr const char* plain_sections[] = {"system", "network", "access", "display", "touch", "time", "testhost"};

[[nodiscard]] bool is_plain_section(std::span<const char> section) noexcept {
    for (const char* const name : plain_sections) {
        if (same(section, name)) {
            return true;
        }
    }
    return false;
}

void put(char* destination, std::size_t& length, std::span<const char> text) noexcept {
    for (const char byte : text) {
        destination[length] = byte;
        length += 1;
    }
}

}  // namespace

std::span<const char> path_section(const ConfigPath& path) noexcept {
    return std::span<const char>(path.section, path.section_length);
}

std::span<const char> path_name(const ConfigPath& path) noexcept {
    return std::span<const char>(path.name, path.name_length);
}

std::optional<ConfigPath> parse_config_path(std::span<const char> path) noexcept {
    if (path.size() > path_bytes_max) {
        return std::nullopt;
    }
    const std::optional<Parts> parts = split(path);
    if (!parts.has_value()) {
        return std::nullopt;
    }
    ConfigPath result{};
    const std::span<const char> first = (*parts).part[0];
    if ((*parts).count == 2u) {
        const std::span<const char> key = (*parts).part[1];
        if (!is_plain_section(first) || !name_valid(key)) {
            return std::nullopt;
        }
        result.kind = PathKind::setting;
        put(result.section, result.section_length, first);
        put(result.name, result.name_length, key);
        return result;
    }
    if ((*parts).count != 3u) {
        return std::nullopt;
    }
    const std::span<const char> middle = (*parts).part[1];
    const std::span<const char> last = (*parts).part[2];
    if (same(first, "init") && same(middle, "start")) {
        if (!name_valid(last)) {
            return std::nullopt;
        }
        result.kind = PathKind::start;
        put(result.section, result.section_length, std::span<const char>("init", 4));
        put(result.name, result.name_length, last);
        return result;
    }
    const char* prefix = nullptr;
    if (same(first, "target")) {
        prefix = stxconfig::target_section_prefix;
    } else if (same(first, "service")) {
        prefix = stxconfig::service_section_prefix;
    } else {
        return std::nullopt;
    }
    if (!name_valid(middle) || !name_valid(last)) {
        return std::nullopt;
    }
    result.kind = PathKind::setting;
    put(result.section, result.section_length, std::span<const char>(prefix, length_of(prefix)));
    put(result.section, result.section_length, middle);
    put(result.name, result.name_length, last);
    return result;
}

std::optional<std::size_t> format_setting_path(std::span<const char> section, std::span<const char> name,
                                               std::span<char> out) noexcept {
    if (!name_valid(name)) {
        return std::nullopt;
    }
    char buffer[path_bytes_max] = {};
    std::size_t length = 0;
    if (is_plain_section(section)) {
        put(buffer, length, section);
    } else {
        const char* prefix = nullptr;
        const char* word = nullptr;
        if (starts_with(section, stxconfig::target_section_prefix)) {
            prefix = stxconfig::target_section_prefix;
            word = "target.";
        } else if (starts_with(section, stxconfig::service_section_prefix)) {
            prefix = stxconfig::service_section_prefix;
            word = "service.";
        } else {
            return std::nullopt;
        }
        const std::span<const char> own = section.subspan(length_of(prefix));
        if (!name_valid(own)) {
            return std::nullopt;
        }
        put(buffer, length, std::span<const char>(word, length_of(word)));
        put(buffer, length, own);
    }
    buffer[length] = '.';
    length += 1;
    put(buffer, length, name);
    if (length > out.size()) {
        return std::nullopt;
    }
    for (std::size_t index = 0; index < length; index += 1) {
        out[index] = buffer[index];
    }
    // Checked against the parser: only a path that reads back is a path.
    const std::optional<ConfigPath> back = parse_config_path(std::span<const char>(buffer, length));
    if (!back.has_value() || !same(path_section(*back), section) || !same(path_name(*back), name)) {
        return std::nullopt;
    }
    return length;
}

std::optional<TextLine> read_text_line(std::span<const char> text, std::size_t offset,
                                       std::span<const char> section) noexcept {
    if (offset >= text.size()) {
        return std::nullopt;
    }
    std::size_t end = offset;
    while (end < text.size() && text[end] != '\n') {
        end += 1;
    }
    TextLine line{};
    line.kind = LineKind::other;
    line.section = section;
    line.next = end < text.size() ? end + 1u : end;
    std::size_t content_end = end;
    if (content_end > offset && text[content_end - 1u] == '\r') {
        content_end -= 1;
    }
    std::size_t first = offset;
    while (first < content_end && is_blank(text[first])) {
        first += 1;
    }
    std::size_t last = content_end;
    while (last > first && is_blank(text[last - 1u])) {
        last -= 1;
    }
    if (first == last || text[first] == '#') {
        return line;
    }
    if (text[first] == '[') {
        if (text[last - 1u] != ']' || last - first < 3u) {
            return line;
        }
        line.kind = LineKind::header;
        line.section = text.subspan(first + 1u, last - first - 2u);
        return line;
    }
    if (same(section, "init")) {
        line.kind = LineKind::init;
        line.value = text.subspan(first, last - first);
        return line;
    }
    std::size_t name_end = first;
    while (name_end < last && !is_blank(text[name_end]) && text[name_end] != '=') {
        name_end += 1;
    }
    std::size_t equals = name_end;
    while (equals < last && is_blank(text[equals])) {
        equals += 1;
    }
    if (equals >= last || text[equals] != '=') {
        return line;
    }
    std::size_t value_begin = equals + 1u;
    while (value_begin < last && is_blank(text[value_begin])) {
        value_begin += 1;
    }
    line.kind = LineKind::setting;
    line.name = text.subspan(first, name_end - first);
    line.value = text.subspan(value_begin, last - value_begin);
    return line;
}

std::optional<std::span<const char>> start_line_service(std::span<const char> words) noexcept {
    if (!starts_with(words, "start") || words.size() < 6u || !is_blank(words[5])) {
        return std::nullopt;
    }
    std::size_t begin = 5;
    while (begin < words.size() && is_blank(words[begin])) {
        begin += 1;
    }
    std::size_t end = begin;
    while (end < words.size() && !is_blank(words[end])) {
        end += 1;
    }
    if (end != words.size() || begin == end) {
        return std::nullopt;
    }
    return words.subspan(begin, end - begin);
}

std::optional<std::span<const char>> find_path_value(std::span<const char> text, const ConfigPath& path) noexcept {
    std::span<const char> section;
    std::size_t offset = 0;
    bool started = false;
    std::optional<std::span<const char>> found;
    for (;;) {
        const std::optional<TextLine> line = read_text_line(text, offset, section);
        if (!line.has_value()) {
            break;
        }
        offset = (*line).next;
        section = (*line).section;
        if (path.kind == PathKind::start) {
            if ((*line).kind == LineKind::init) {
                const std::optional<std::span<const char>> service = start_line_service((*line).value);
                started = started || (service.has_value() && same(*service, path_name(path)));
            }
        } else if ((*line).kind == LineKind::setting && same((*line).section, path_section(path)) &&
                   same((*line).name, path_name(path))) {
            // The parser refuses a repeated setting; the first is taken.
            found = found.has_value() ? found : std::optional<std::span<const char>>((*line).value);
        }
    }
    if (path.kind == PathKind::start) {
        return started ? std::span<const char>(one_text, 1) : std::span<const char>(zero_text, 1);
    }
    return found;
}

}  // namespace stxctl
