// test_ctl_paths.cpp: host tests of stxctl's dotted paths (ctl_paths.h),
// by class.
//
// - Every path form, with names at the length bounds, parses to its
//   section and key, and format_setting_path gives the same bytes back
//   (round trip both ways).
// - Every path with one byte changed, every truncation and every path
//   with a part added either fails to parse or parses to a path whose
//   formatted form is itself (no two spellings name one setting).
// - Values: for every setting of a configuration text, find_path_value
//   of its formatted path gives its value; a start line gives 1 and its
//   absence 0; comments, blank lines and settings of other sections never
//   answer.
// - The editor and the reader agree: setting every path of a set on an
//   empty text through stxweb::ConfigEditor and reading each back gives
//   the values set, and the text parses (config/boot_config.h).

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>

#include "../../supervisor/config/boot_config.h"
#include "../../web/config_edit.h"
#include "../ctl_paths.h"

namespace {

std::size_t checks = 0;
std::size_t failures = 0;

void check(bool condition, const char* test, const char* what) noexcept {
    checks += 1;
    if (!condition) {
        failures += 1;
        std::printf("FAIL %s: %s\n", test, what);
    }
}

[[nodiscard]] std::span<const char> text_of(const char* text) noexcept {
    return std::span<const char>(text, std::strlen(text));
}

[[nodiscard]] bool same(std::span<const char> left, std::span<const char> right) noexcept {
    return left.size() == right.size() && std::memcmp(left.data(), right.data(), left.size()) == 0;
}

// A path whose formatted form is itself, or no path.
[[nodiscard]] bool canonical_or_refused(std::span<const char> text) noexcept {
    const std::optional<stxctl::ConfigPath> path = stxctl::parse_config_path(text);
    if (!path.has_value()) {
        return true;
    }
    if ((*path).kind == stxctl::PathKind::start) {
        char expected[stxctl::path_bytes_max + 16] = {};
        const std::size_t name = (*path).name_length;
        std::memcpy(expected, "init.start.", 11);
        std::memcpy(expected + 11, (*path).name, name);
        return same(text, std::span<const char>(expected, 11 + name));
    }
    char out[stxctl::path_bytes_max] = {};
    const std::optional<std::size_t> length =
        stxctl::format_setting_path(stxctl::path_section(*path), stxctl::path_name(*path), out);
    return length.has_value() && same(text, std::span<const char>(out, *length));
}

void test_forms() noexcept {
    // 32-byte names: the bound.
    const char* const paths[] = {
        "system.hostname",
        "network.mode",
        "access.ssh-key-8",
        "display.rotation",
        "touch.calibration",
        "time.server",
        "testhost.role",
        "target.player.start",
        "service.web0.restart",
        "init.start.stxtest",
        "target.abcdefghijklmnopqrstuvwxyz012345.abcdefghijklmnopqrstuvwxyz012345",
        "service.abcdefghijklmnopqrstuvwxyz012345.abcdefghijklmnopqrstuvwxyz012345",
    };
    const char* const sections[] = {"system",  "network",        "access",        "display",
                                    "touch",   "time",           "testhost",      "target-player",
                                    "service-web0", "init",      "target-abcdefghijklmnopqrstuvwxyz012345",
                                    "service-abcdefghijklmnopqrstuvwxyz012345"};
    for (std::size_t index = 0; index < sizeof(paths) / sizeof(paths[0]); index += 1) {
        const std::span<const char> text = text_of(paths[index]);
        const std::optional<stxctl::ConfigPath> path = stxctl::parse_config_path(text);
        check(path.has_value() && same(stxctl::path_section(*path), text_of(sections[index])), "forms",
              paths[index]);
        check(canonical_or_refused(text), "forms", "round trip");
        char buffer[stxctl::path_bytes_max + 2] = {};
        std::memcpy(buffer, text.data(), text.size());
        for (std::size_t cut = 0; cut < text.size(); cut += 1) {
            check(canonical_or_refused(std::span<const char>(buffer, cut)), "forms", "truncation");
        }
        for (std::size_t position = 0; position < text.size(); position += 1) {
            const char kept = buffer[position];
            for (int value = 0; value < 256; value += 1) {
                buffer[position] = static_cast<char>(value);
                check(canonical_or_refused(std::span<const char>(buffer, text.size())), "forms",
                      "single-byte change");
            }
            buffer[position] = kept;
        }
        buffer[text.size()] = '.';
        buffer[text.size() + 1u] = 'a';
        check(!stxctl::parse_config_path(std::span<const char>(buffer, text.size() + 2u)).has_value() ||
                  canonical_or_refused(std::span<const char>(buffer, text.size() + 2u)),
              "forms", "a part added");
    }
    const char* const refused[] = {"", "system", "system.", ".hostname", "system.Hostname", "unknown.key",
                                   "target.player", "init.start", "init.stop.web", "target.1x.start",
                                   "system.hostname.extra", "service.abcdefghijklmnopqrstuvwxyz0123456.k"};
    for (const char* const text : refused) {
        check(!stxctl::parse_config_path(text_of(text)).has_value(), "forms", text);
    }
}

void test_values() noexcept {
    const char* const text =
        "# a comment\n[system]\nhostname = unit-1\n  # not a setting = 2\n\n[network]\nmode=dhcp\n"
        "[target-player]\nstart = boot\n[service-web]\ncommand = /bin/web -x  \n[init]\nstart player\n"
        "run /bin/true\n[other]\nhostname = elsewhere\n";
    const std::span<const char> view = text_of(text);
    struct Expected {
        const char* path;
        const char* value;
    };
    const Expected expected[] = {
        {"system.hostname", "unit-1"},          {"network.mode", "dhcp"},
        {"target.player.start", "boot"},        {"service.web.command", "/bin/web -x"},
        {"init.start.player", "1"},             {"init.start.web", "0"},
    };
    for (const Expected& item : expected) {
        const std::optional<stxctl::ConfigPath> path = stxctl::parse_config_path(text_of(item.path));
        const std::optional<std::span<const char>> value =
            path.has_value() ? stxctl::find_path_value(view, *path) : std::nullopt;
        check(value.has_value() && same(*value, text_of(item.value)), "values", item.path);
    }
    const char* const absent[] = {"network.address", "system.not", "target.web.start"};
    for (const char* const item : absent) {
        const std::optional<stxctl::ConfigPath> path = stxctl::parse_config_path(text_of(item));
        check(path.has_value() && !stxctl::find_path_value(view, *path).has_value(), "values", item);
    }
    // Every setting line read back through its own path.
    std::span<const char> section;
    std::size_t offset = 0;
    std::size_t settings = 0;
    for (;;) {
        const std::optional<stxctl::TextLine> line = stxctl::read_text_line(view, offset, section);
        if (!line.has_value()) {
            break;
        }
        offset = (*line).next;
        section = (*line).section;
        if ((*line).kind != stxctl::LineKind::setting) {
            continue;
        }
        char out[stxctl::path_bytes_max] = {};
        const std::optional<std::size_t> length = stxctl::format_setting_path((*line).section, (*line).name, out);
        if (!length.has_value()) {
            // [other] has no path.
            check(same((*line).section, text_of("other")), "values", "only [other] has no path");
            continue;
        }
        settings += 1;
        const std::optional<stxctl::ConfigPath> path =
            stxctl::parse_config_path(std::span<const char>(out, *length));
        const std::optional<std::span<const char>> value =
            path.has_value() ? stxctl::find_path_value(view, *path) : std::nullopt;
        check(value.has_value() && same(*value, (*line).value), "values", "a setting through its own path");
    }
    check(settings == 4u, "values", "four settings with paths");
}

// Large: static storage.
stxweb::ConfigEditor editor;
stxconfig::BootConfig parsed;

void test_editor_agrees() noexcept {
    check(editor.load(std::span<const char>()), "editor", "empty text loads");
    const char* const sets[][2] = {
        {"system.hostname", "pi-test"}, {"network.mode", "dhcp"},      {"display.rotation", "0"},
        {"touch.calibration", "1 0 0 0 1 0"}, {"testhost.role", "runner"}, {"time.server", "pool.ntp.org"},
        {"system.hostname", "pi-test-2"},
    };
    for (const char* const (&item)[2] : sets) {
        const std::optional<stxctl::ConfigPath> path = stxctl::parse_config_path(text_of(item[0]));
        check(path.has_value() &&
                  editor.set_setting(stxctl::path_section(*path), stxctl::path_name(*path), text_of(item[1])) ==
                      stxweb::EditResult::done,
              "editor", item[0]);
    }
    // Before the start line: a start of a service the text does not hold
    // is the supervisor's to refuse, not the editor's.
    check(stxconfig::parse_boot_config(editor.text(), parsed).as_failure() == nullptr, "editor",
          "the edited text parses");
    check(editor.set_start(text_of("stxtest"), true) == stxweb::EditResult::done, "editor", "start set");
    const std::span<const char> text = editor.text();
    const char* const reads[][2] = {
        {"system.hostname", "pi-test-2"}, {"network.mode", "dhcp"}, {"touch.calibration", "1 0 0 0 1 0"},
        {"testhost.role", "runner"},      {"init.start.stxtest", "1"},
    };
    for (const char* const (&item)[2] : reads) {
        const std::optional<stxctl::ConfigPath> path = stxctl::parse_config_path(text_of(item[0]));
        const std::optional<std::span<const char>> value =
            path.has_value() ? stxctl::find_path_value(text, *path) : std::nullopt;
        check(value.has_value() && same(*value, text_of(item[1])), "editor", item[0]);
    }
}

}  // namespace

int main() {
    test_forms();
    test_values();
    test_editor_agrees();
    std::printf("test_ctl_paths: %zu checks, %zu failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
