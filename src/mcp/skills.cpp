// stx_mcp's skills (SEP-2640): bind_skill's checks, SKILL.md written from
// the structured frontmatter, and the digests (include/stxlib/mcp.hpp). The
// wire side (skills/list, skills/get, resources/directory/read and reads of
// skill files) is protocol.cpp.

#include "mcp/server_state.hpp"

#include "stxlib/hash.hpp"
#include "stxlib/require.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/text.hpp"

#include <cstring>

namespace stxlib::mcp {

namespace {

constexpr Operation bind_operation = "stxlib.mcp.server.bind";
constexpr Operation unbind_operation = "stxlib.mcp.server.unbind";

constexpr TextView skill_file_name = "SKILL.md";
constexpr TextView skill_mime_type = "text/markdown";
constexpr TextView reserved_metadata_prefix = "io.modelcontextprotocol/";
constexpr TextView digest_prefix = "sha256:";

OperationStatus refuse(const ErrorKind kind, const TextView message) noexcept {
    const OperationStatus result =
        OperationStatus::failure(ErrorRecord::make(kind, bind_operation, ErrorDetail{.message = message}));
    return result;
}

TextView slice(const TextView text STXLIB_LIFETIMEBOUND, const usize first, const usize last) noexcept {
    const TextView result = ::stxlib::detail::TextViewAccess::adopt_validated(text.data() + first, last - first);
    return result;
}

// Byte comparisons, never a slice that might cut a sequence.
bool starts_with(const TextView text, const TextView prefix) noexcept {
    if (text.count() < prefix.count()) return false;
    const bool result = prefix.empty() || std::memcmp(text.data(), prefix.data(), prefix.count()) == 0;
    return result;
}

// Whether `inner` lies inside the directory `outer`: it starts with outer
// and then '/'.
bool inside(const TextView inner, const TextView outer) noexcept {
    if (inner.count() <= outer.count() || inner.data()[outer.count()] != '/') return false;
    const bool result = starts_with(inner, outer);
    return result;
}

bool unreserved(const char byte) noexcept {
    const bool letter = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
    const bool digit = byte >= '0' && byte <= '9';
    const bool result = letter || digit || byte == '-' || byte == '.' || byte == '_' || byte == '~';
    return result;
}

enum class PathCheck : u8 {
    valid = 0,
    escapes = 1,   // absolute, or a "." or ".." segment
    malformed = 2, // empty, an empty segment, or a byte outside the unreserved set
};

// A relative path of unreserved segments: never leaves the directory it is
// relative to, and needs no escapes in a URI.
PathCheck check_path(const TextView path) noexcept {
    if (path.empty()) return PathCheck::malformed;
    if (path.data()[0] == '/') return PathCheck::escapes;
    usize start = 0;
    while (start <= path.count()) {
        usize end = start;
        while (end < path.count() && path.data()[end] != '/') end = end + 1;
        const TextView segment = slice(path, start, end);
        if (segment.empty()) return PathCheck::malformed;
        if (segment == TextView(".") || segment == TextView("..")) return PathCheck::escapes;
        for (usize index = 0; index < segment.count(); ++index) {
            if (!unreserved(segment.data()[index])) return PathCheck::malformed;
        }
        start = end + 1;
    }
    return PathCheck::valid;
}

TextView last_segment(const TextView path STXLIB_LIFETIMEBOUND) noexcept {
    usize start = path.count();
    while (start > 0 && path.data()[start - 1] != '/') start = start - 1;
    const TextView result = slice(path, start, path.count());
    return result;
}

// The Agent Skills rule: 1 to 64 of a-z, 0-9 and '-', no '-' at either end
// and no "--".
bool valid_name(const TextView name) noexcept {
    if (name.empty() || name.count() > skill_name_limit) return false;
    if (name.data()[0] == '-' || name.data()[name.count() - 1] == '-') return false;
    for (usize index = 0; index < name.count(); ++index) {
        const char byte = name.data()[index];
        const bool allowed = (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '-';
        if (!allowed) return false;
        if (byte == '-' && index > 0 && name.data()[index - 1] == '-') return false;
    }
    return true;
}

usize scalar_count(const TextView text) noexcept {
    usize result = 0;
    for (usize index = 0; index < text.count(); ++index) {
        if ((static_cast<unsigned char>(text.data()[index]) & 0xC0) != 0x80) result = result + 1;
    }
    return result;
}

struct ExtensionType final {
    TextView extension{};
    TextView mime_type{};
};

constexpr ExtensionType extension_types[] = {
    {".md", "text/markdown"},       {".txt", "text/plain"},          {".json", "application/json"},
    {".yaml", "application/yaml"},  {".yml", "application/yaml"},    {".toml", "application/toml"},
    {".xml", "application/xml"},    {".html", "text/html"},          {".css", "text/css"},
    {".csv", "text/csv"},           {".py", "text/x-python"},        {".sh", "text/x-shellscript"},
    {".svg", "image/svg+xml"},      {".png", "image/png"},
};

bool ends_with(const TextView text, const TextView suffix) noexcept {
    if (text.count() < suffix.count()) return false;
    const char* const tail = text.data() + (text.count() - suffix.count());
    const bool result = suffix.empty() || std::memcmp(tail, suffix.data(), suffix.count()) == 0;
    return result;
}

// lifetimebound: none, the type is a static table entry or a literal; the path only selects it.
TextView mime_type_of(const TextView path) noexcept {
    for (const ExtensionType& entry : extension_types) {
        if (ends_with(path, entry.extension)) return entry.mime_type;
    }
    return "application/octet-stream";
}

// Types read back as text when the bytes are UTF-8.
bool text_type(const TextView mime_type) noexcept {
    const bool result = starts_with(mime_type, "text/") || mime_type == TextView("application/json") ||
                        mime_type == TextView("application/yaml") || mime_type == TextView("application/toml") ||
                        mime_type == TextView("application/xml") || ends_with(mime_type, "+xml") ||
                        ends_with(mime_type, "+json");
    return result;
}

// `text` as a double-quoted scalar: JSON's string form, which YAML 1.2 reads
// back as the same text (JsonWriter escapes the controls, U+007F, U+2028
// and U+2029, so the scalar stays on one line).
OperationStatus append_quoted(Utf8String& out, const TextView text) noexcept {
    Utf8String quoted;
    JsonWriter writer(quoted);
    writer.string(text);
    const OperationStatus written = writer.status();
    if (written.failed()) return written;
    const OperationStatus result = out.append(quoted.view());
    return result;
}

// SKILL.md: the frontmatter from the structured fields, then the body.
OperationStatus write_skill_file(Utf8String& out, const SkillSpec& spec) noexcept {
    OperationStatus status = out.assign("---\nname: ");
    if (status.succeeded()) status = append_quoted(out, spec.frontmatter.name);
    if (status.succeeded()) status = out.append("\ndescription: ");
    if (status.succeeded()) status = append_quoted(out, spec.frontmatter.description);
    if (status.succeeded()) status = out.append("\n");
    if (status.succeeded() && !spec.frontmatter.metadata.empty()) status = out.append("metadata:\n");
    for (usize index = 0; index < spec.frontmatter.metadata.count() && status.succeeded(); ++index) {
        const SkillMetadata& member = spec.frontmatter.metadata[index];
        status = out.append("  ");
        if (status.succeeded()) status = append_quoted(out, member.key);
        if (status.succeeded()) status = out.append(": ");
        if (status.succeeded()) status = append_quoted(out, member.value);
        if (status.succeeded()) status = out.append("\n");
    }
    if (status.succeeded()) status = out.append("---\n");
    if (status.succeeded()) status = out.append(spec.body);
    return status;
}

void write_digest(Utf8String& out, const View<Byte> bytes, OperationStatus& status) noexcept {
    if (status.failed()) return;
    constexpr char digits[] = "0123456789abcdef";
    const hash::Digest digest = hash::sha256(bytes);
    char hex[2 * hash::digest_bytes]{};
    for (usize index = 0; index < hash::digest_bytes; ++index) {
        hex[2 * index] = digits[digest.bytes[index] >> 4U];
        hex[2 * index + 1] = digits[digest.bytes[index] & 15U];
    }
    status = out.assign(digest_prefix);
    if (status.succeeded()) {
        status = out.append(::stxlib::detail::TextViewAccess::adopt_validated(&hex[0], sizeof(hex)));
    }
}

// One file of the skill, its digest and size computed here, once.
OperationStatus make_file(detail::SkillFileCopy& file, const TextView root, const TextView path,
                          const TextView mime_type, const View<Byte> bytes) noexcept {
    OperationStatus status = file.path.assign(path);
    if (status.succeeded()) status = file.uri.assign(root);
    if (status.succeeded()) status = file.uri.append("/");
    if (status.succeeded()) status = file.uri.append(path);
    if (status.succeeded()) status = file.mime_type.assign(mime_type.empty() ? mime_type_of(path) : mime_type);
    if (status.succeeded()) status = file.bytes.resize(bytes.count());
    if (status.failed()) return status;
    if (!bytes.empty()) std::memcpy(file.bytes.mutable_view().data(), bytes.data(), bytes.count());
    write_digest(file.digest, bytes, status);
    const char* const characters = byte_view<const char>(bytes.data());
    file.text = text_type(file.mime_type.view()) && validate_utf8(characters, bytes.count()).succeeded();
    return status;
}

OperationStatus check_frontmatter(const SkillSpec& spec) noexcept {
    const SkillFrontmatter& frontmatter = spec.frontmatter;
    if (!valid_name(frontmatter.name)) {
        return refuse(ErrorKind::invalid_argument,
                      "a skill name is 1 to 64 of a-z, 0-9 and '-', with no '-' at either end and no \"--\"");
    }
    if (last_segment(spec.path) != frontmatter.name) {
        return refuse(ErrorKind::invalid_argument, "the skill path's last segment must equal the frontmatter's name");
    }
    const usize described = scalar_count(frontmatter.description);
    if (described == 0 || described > skill_description_limit) {
        return refuse(ErrorKind::invalid_argument, "a skill description is 1 to 1024 characters");
    }
    for (usize index = 0; index < frontmatter.metadata.count(); ++index) {
        const TextView key = frontmatter.metadata[index].key;
        if (key.empty()) return refuse(ErrorKind::invalid_argument, "a metadata key is empty");
        if (starts_with(key, reserved_metadata_prefix)) {
            return refuse(ErrorKind::invalid_argument, "metadata keys under io.modelcontextprotocol/ are reserved");
        }
        for (usize other = 0; other < index; ++other) {
            if (frontmatter.metadata[other].key == key) {
                return refuse(ErrorKind::invalid_argument, "a metadata key is given twice");
            }
        }
    }
    return OperationStatus::success();
}

// The supporting files' paths: well-formed, inside the root, each once, no
// file also another's directory, and SKILL.md left to the server.
OperationStatus check_files(const View<SkillFile> files) noexcept {
    if (files.count() + 1 > skill_file_limit) {
        return refuse(ErrorKind::limit_exceeded, "a skill has at most 512 files, SKILL.md included");
    }
    for (usize index = 0; index < files.count(); ++index) {
        const TextView path = files[index].path;
        const PathCheck checked = check_path(path);
        if (checked == PathCheck::escapes) {
            return refuse(ErrorKind::invalid_argument, "a file path escapes the skill root");
        }
        if (checked == PathCheck::malformed) {
            return refuse(ErrorKind::invalid_argument,
                          "a file path is segments of A-Z, a-z, 0-9, '-', '.', '_' and '~' separated by '/'");
        }
        if (path == skill_file_name || inside(path, skill_file_name)) {
            return refuse(ErrorKind::invalid_argument, "SKILL.md is written by the server");
        }
        for (usize other = 0; other < files.count(); ++other) {
            const TextView other_path = files[other].path;
            if (other < index && other_path == path) {
                return refuse(ErrorKind::invalid_argument, "a file path is given twice");
            }
            if (inside(other_path, path)) {
                return refuse(ErrorKind::invalid_argument, "a file path is also another file's directory");
            }
        }
    }
    return OperationStatus::success();
}

// The supporting files' positions in byte order of their paths (insertion,
// at most 511 of them).
OperationStatus sorted_order(const View<SkillFile> files, Vector<usize>& order) noexcept {
    for (usize index = 0; index < files.count(); ++index) {
        usize at = order.count();
        while (at > 0 && compare_text(files[order[at - 1]].path, files[index].path) > 0) at = at - 1;
        usize position = index;
        const OperationStatus inserted = order.insert(at, static_cast<usize&&>(position));
        if (inserted.failed()) return inserted;
    }
    return OperationStatus::success();
}

OperationStatus copy_skill(detail::SkillBinding& skill, const SkillSpec& spec) noexcept {
    OperationStatus status = skill.path.assign(spec.path);
    if (status.succeeded()) status = skill.root.assign(detail::skill_scheme);
    if (status.succeeded()) status = skill.root.append(spec.path);
    if (status.succeeded()) status = skill.uri.assign(skill.root.view());
    if (status.succeeded()) status = skill.uri.append("/");
    if (status.succeeded()) status = skill.uri.append(skill_file_name);
    if (status.succeeded()) status = skill.name.assign(spec.frontmatter.name);
    if (status.succeeded()) status = skill.description.assign(spec.frontmatter.description);
    for (usize index = 0; index < spec.frontmatter.metadata.count() && status.succeeded(); ++index) {
        detail::SkillMetadataCopy member;
        status = member.key.assign(spec.frontmatter.metadata[index].key);
        if (status.succeeded()) status = member.value.assign(spec.frontmatter.metadata[index].value);
        if (status.succeeded()) status = skill.metadata.push(static_cast<detail::SkillMetadataCopy&&>(member));
    }
    Utf8String written;
    if (status.succeeded()) status = write_skill_file(written, spec);
    if (status.failed()) return status;
    const View<Byte> written_bytes(byte_view<const Byte>(written.view().data()), written.count());
    detail::SkillFileCopy first;
    status = make_file(first, skill.root.view(), skill_file_name, skill_mime_type, written_bytes);
    if (status.succeeded()) status = skill.files.push(static_cast<detail::SkillFileCopy&&>(first));
    usize total = written.count();
    Vector<usize> order;
    if (status.succeeded()) status = sorted_order(spec.files, order);
    for (usize index = 0; index < order.count() && status.succeeded(); ++index) {
        const SkillFile& source = spec.files[order[index]];
        if (source.bytes.count() > skill_byte_limit - total) {
            return refuse(ErrorKind::limit_exceeded, "a skill has at most 16 MiB, SKILL.md included");
        }
        total = total + source.bytes.count();
        detail::SkillFileCopy file;
        status = make_file(file, skill.root.view(), source.path, source.mime_type, source.bytes);
        if (status.succeeded()) status = skill.files.push(static_cast<detail::SkillFileCopy&&>(file));
    }
    if (status.succeeded() && total > skill_byte_limit) {
        return refuse(ErrorKind::limit_exceeded, "a skill has at most 16 MiB, SKILL.md included");
    }
    return status;
}

} // namespace

OperationStatus Server::bind_skill(const SkillSpec& spec) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Server::bind_skill: an empty server");
    if (check_path(spec.path) != PathCheck::valid) {
        return refuse(ErrorKind::invalid_argument,
                      "a skill path is segments of A-Z, a-z, 0-9, '-', '.', '_' and '~' separated by '/'");
    }
    const OperationStatus frontmatter = check_frontmatter(spec);
    if (frontmatter.failed()) return frontmatter;
    const OperationStatus files = check_files(spec.files);
    if (files.failed()) return files;
    // The sizes before any copy: a skill past the limit is refused before
    // 16 MiB are copied (SKILL.md's own bytes are counted in copy_skill).
    usize given = spec.body.count();
    bool over = given > skill_byte_limit;
    for (usize index = 0; index < spec.files.count() && !over; ++index) {
        const usize bytes = spec.files[index].bytes.count();
        over = bytes > skill_byte_limit - given;
        if (!over) given = given + bytes;
    }
    if (over) return refuse(ErrorKind::limit_exceeded, "a skill has at most 16 MiB, SKILL.md included");

    OperationResult<Shared<detail::SkillBinding>> made = Shared<detail::SkillBinding>::make();
    if (made.failed()) return made.status();
    Shared<detail::SkillBinding> skill =
        static_cast<OperationResult<Shared<detail::SkillBinding>>&&>(made).take_value();
    const OperationStatus copied = copy_skill(*skill, spec);
    if (copied.failed()) return copied;
    {
        ScopedLock lock((*state_).mutex);
        Vector<Shared<detail::SkillBinding>>& list = (*state_).skills;
        usize at = list.count();
        for (usize index = 0; index < list.count(); ++index) {
            const TextView bound = (*list[index]).path.view();
            if (bound == spec.path) {
                return OperationStatus::failure(ErrorRecord::make(
                    ErrorKind::already_exists, bind_operation, ErrorDetail{.message = "the skill is bound already"}));
            }
            if (inside(spec.path, bound) || inside(bound, spec.path)) {
                return OperationStatus::failure(ErrorRecord::make(
                    ErrorKind::already_exists, bind_operation,
                    ErrorDetail{.message = "a skill inside or around another one (skills do not nest here)"}));
            }
            if (at == list.count() && compare_text(bound, spec.path) > 0) at = index;
        }
        const OperationStatus inserted = list.insert(at, static_cast<Shared<detail::SkillBinding>&&>(skill));
        if (inserted.failed()) return inserted;
    }
    detail::broadcast_list_changed(*state_, detail::ListKind::resources);
    return OperationStatus::success();
}

OperationStatus Server::unbind_skill(const TextView path) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Server::unbind_skill: an empty server");
    Shared<detail::SkillBinding> removed;
    bool found = false;
    {
        ScopedLock lock((*state_).mutex);
        Vector<Shared<detail::SkillBinding>>& list = (*state_).skills;
        for (usize index = 0; index < list.count() && !found; ++index) {
            if ((*list[index]).path.view() != path) continue;
            removed = static_cast<Shared<detail::SkillBinding>&&>(list[index]);
            // Later skills move down one place: the list stays in order.
            for (usize next = index + 1; next < list.count(); ++next) {
                list[next - 1] = static_cast<Shared<detail::SkillBinding>&&>(list[next]);
            }
            list.remove_last();
            found = true;
        }
    }
    if (!found) {
        return OperationStatus::failure(ErrorRecord::make(ErrorKind::not_found, unbind_operation,
                                                          ErrorDetail{.message = "no such skill is bound"}));
    }
    detail::broadcast_list_changed(*state_, detail::ListKind::resources);
    return OperationStatus::success();
}

} // namespace stxlib::mcp
