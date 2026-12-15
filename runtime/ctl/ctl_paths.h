// ctl_paths.h: stxctl's dotted paths on the user configuration's text
// (the owner's rule, 2026-12-15: the appliance fully configurable remotely,
// UCI style: stateless commands, program-owned state, dotted paths,
// OS-user authority; appliance/C2_DESIGN.md, "Remote operation").
//
// A path names one setting of the configuration's format
// (config/boot_config.h) or one start line of [init]:
//
//   system.<key>            [system] <key>          (hostname, ...)
//   network.<key>           [network] <key>         (mode, interface, address, gateway, dns)
//   access.<key>            [access] <key>          (ssh-key-1 .. ssh-key-8)
//   display.<key>           [display] <key>         (read by the test host's programs)
//   touch.<key>             [touch] <key>           (calibration; idem)
//   time.<key>              [time] <key>            (idem)
//   testhost.<key>          [testhost] <key>        (the test-host role; idem)
//   target.<name>.<key>     [target-<name>] <key>
//   service.<name>.<key>    [service-<name>] <key>  (a user service)
//   init.start.<name>       "start <name>" in [init] (value 1 or 0)
//
// The text is the state; stxctl keeps none (the supervisor owns it, and
// checks every text whole before it writes it). Pure code: no system call,
// no allocation.

#ifndef STXLIB_RUNTIME_CTL_CTL_PATHS_H
#define STXLIB_RUNTIME_CTL_CTL_PATHS_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "../supervisor/config/boot_config.h"

namespace stxctl {

// "target-" or "service-" and a name: the longest section a path names.
constexpr std::size_t section_bytes_max = 8u + stxconfig::name_length_max;
// The longest path: "service." name "." key.
constexpr std::size_t path_bytes_max = 8u + stxconfig::name_length_max + 1u + stxconfig::name_length_max;

enum class PathKind : std::uint8_t {
    setting,
    start,
};

struct ConfigPath {
    PathKind kind;
    // setting: the section; start: "init".
    char section[section_bytes_max];
    std::size_t section_length;
    // setting: the key; start: the service's name.
    char name[stxconfig::name_length_max];
    std::size_t name_length;
};

[[nodiscard]] std::span<const char> path_section(const ConfigPath& path) noexcept;
[[nodiscard]] std::span<const char> path_name(const ConfigPath& path) noexcept;

// The path's meaning, or nothing when it is none of the forms above (or a
// name is not [a-z][a-z0-9-]*, at most name_length_max bytes).
[[nodiscard]] std::optional<ConfigPath> parse_config_path(std::span<const char> path) noexcept;

// The path of section's setting name (the inverse of parse_config_path),
// into out; nothing when no path names it (a section of another form) or
// out is too small.
[[nodiscard]] std::optional<std::size_t> format_setting_path(std::span<const char> section,
                                                              std::span<const char> name,
                                                              std::span<char> out) noexcept;

// One line of a configuration text, as the format reads it.
enum class LineKind : std::uint8_t {
    header,
    setting,
    // A line of [init]: its words in value.
    init,
    // Blank or a comment, or a line the format would refuse.
    other,
};

struct TextLine {
    LineKind kind;
    // header: its name; setting and init: the section it is in (empty
    // before any header).
    std::span<const char> section;
    // setting: its name.
    std::span<const char> name;
    // setting: the value, blanks at either end dropped; init: the words.
    std::span<const char> value;
    // The offset of the next line.
    std::size_t next;
};

// The line at offset (0 for the first), in the section the line before
// left (section: the last header's name). Nothing at the text's end.
[[nodiscard]] std::optional<TextLine> read_text_line(std::span<const char> text, std::size_t offset,
                                                     std::span<const char> section) noexcept;

// The path's value in text: the setting's value, or "1"/"0" for a start
// path. Nothing for a setting that is absent.
[[nodiscard]] std::optional<std::span<const char>> find_path_value(std::span<const char> text,
                                                                   const ConfigPath& path) noexcept;

// "start <name>" for an init line's words, else nothing: the service's
// name.
[[nodiscard]] std::optional<std::span<const char>> start_line_service(std::span<const char> words) noexcept;

}  // namespace stxctl

#endif  // STXLIB_RUNTIME_CTL_CTL_PATHS_H
