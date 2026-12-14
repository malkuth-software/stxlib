#pragma once

// Desktop integration (Capability::desktop_open, file_reveal and
// current_executable). Ported from stx_auxlib's
// include/stx_auxlib/desktop.hpp and src/hosted/desktop_<host>.cpp at
// b6e330a.
//
// Sealing: open_link_with_desktop accepts only http, https and mailto
// links; open_with_desktop accepts those and absolute paths; neither accepts
// control characters, so input can never become a command-line option or an
// arbitrary protocol handler. A link, through either function, may not hold
// '"', a space, '<', '>', '\\', '^', '`' or '|' (percent-encode them, as RFC
// 3986 requires): Windows passes a link into its handler's command line,
// where they could split it into further arguments. The rule holds on every
// host. Windows starts the file manager by the shared Windows directory's
// absolute explorer.exe, never by a search.
//
// A path is opened with the desktop's default handler for it, and for a
// program, a script, an application bundle, a .desktop file or a shortcut
// that handler runs it. So a target taken from content (a link in a
// document, a help page, a form) goes to open_link_with_desktop, which
// refuses every path; open_with_desktop is for paths the program itself
// made or the user chose (security audit 2026-11-15,
// A-stxlib-include-01-F8). The desktop's helper
// (open on macOS, xdg-open elsewhere on POSIX, ShellExecuteW and explorer on
// Windows) runs detached, with no shell and its output discarded; neither
// function waits for the desktop to act.
//
// Failures: invalid_argument with HostCode::invalid_value for a refused
// target or a relative path; unsupported when the desktop's helper is
// missing (a POSIX host without xdg-open) or, for current_executable, on a
// host STXlib cannot ask, or when the executable is on a UNC share (Windows:
// a Path has no UNC form); Child::start's failures otherwise; io_failure when
// ShellExecuteW refuses.

#include "stxlib/path.hpp"
#include "stxlib/result.hpp"
#include "stxlib/text_view.hpp"

namespace stxlib {

// Opens an http, https or mailto link with the desktop's default handler;
// any other target (a path included) is refused. For targets from content.
struct open_link_with_desktop_t final {
    [[nodiscard]] OperationStatus operator()(TextView link) const noexcept;
};
inline constexpr open_link_with_desktop_t open_link_with_desktop{};
// Opens a link or an absolute path with the desktop's default handler. A
// path that names a program runs it: only for paths the program made or the
// user chose, never for a target from content.
struct open_with_desktop_t final {
    [[nodiscard]] OperationStatus operator()(TextView target) const noexcept;
};
inline constexpr open_with_desktop_t open_with_desktop{};
// Shows `path` selected in the desktop's file manager (on hosts that cannot
// select it, its directory opened). `path` must be absolute; a host name
// that is not valid Unicode (path.hpp) reaches the file manager as the host
// spells it (children.hpp).
struct reveal_in_file_manager_t final {
    [[nodiscard]] OperationStatus operator()(const Path& path) const noexcept;
};
inline constexpr reveal_in_file_manager_t reveal_in_file_manager{};
// The running program's executable, as an absolute Path (its host name
// carried losslessly, path.hpp).
struct current_executable_t final {
    [[nodiscard]] OperationResult<Path> operator()() const noexcept;
};
inline constexpr current_executable_t current_executable{};

} // namespace stxlib
