// stxctl: the appliance's configuration and operation from a shell, UCI
// style (ctl_paths.h): every command is complete in itself, the state is
// the supervisor's, a path names a setting, and authority is the OS user
// (root, reached over SSH with a key).
//
//   stxctl show                         every setting of the user configuration, path=value
//   stxctl get <path>                   one value (the user configuration's; absent: exit 1)
//   stxctl set [--guarded] <path>=<value>...
//                                       one new user turn with every change; --guarded: the
//                                       turn rolls back at its next boot unless confirmed
//                                       (config/network_guard.h)
//   stxctl delete <path>...             one new user turn without the settings
//   stxctl confirm                      keeps the guarded turn this boot runs
//   stxctl factory                      the factory configuration alone from the next boot
//                                       (DHCP and SSH as the factory has them)
//   stxctl reboot | poweroff            stop every service, then reboot or power off
//   stxctl status                       the supervisor's state
//   stxctl system-install               installs the signed system package staged at
//                                       /user/stx/staging/system.img into the inactive
//                                       root slot; the unit then reboots into it, and
//                                       falls back to the slot it left after three
//                                       failed boots (appliance/C2_DESIGN.md,
//                                       "System updates")
//
// A local system update: copy the package, then ask for the install, e.g.
//   scp stxlib-pi4-testhost-system.stxpkg stx-pi4:/user/stx/staging/system.img
//   ssh stx-pi4 stxctl system-install
// The package must be signed by a key in /etc/stx/keys and be newer than
// /etc/stx/version; the reply comes when the install has started.
//
// A guarded change of the network: stxctl set --guarded network.mode=static
// ..., then stxctl reboot; after the reboot, within the guard's 5 minutes,
// stxctl confirm from a new SSH session. A change that loses the unit
// never sees the confirm: it is rolled back and the unit reboots into the
// turn before it.
//
// Exit status: 0 done, 1 refused or absent, 2 usage, 3 the supervisor not
// reached. Output: values on stdout; one line "stxctl: <reason>" on stderr
// otherwise.

#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>

#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "../supervisor/config/boot_config.h"
#include "../supervisor/config/user_config.h"
#include "../supervisor/control/control_protocol.h"
#include "../web/config_edit.h"
#include "ctl_paths.h"
#include "ctl_socket.h"

namespace {

using stxcontrol::Command;
using stxcontrol::Request;
using stxcontrol::ResponseView;
using stxcontrol::Status;

constexpr int exit_done = 0;
constexpr int exit_refused = 1;
constexpr int exit_usage = 2;
constexpr int exit_unreached = 3;

// Large: static storage.
std::uint8_t request_frame[stxcontrol::request_frame_bytes_max];
std::uint8_t response_frame[stxcontrol::response_frame_bytes_max];
stxweb::ConfigEditor editor;

[[nodiscard]] std::span<const char> text_of(const char* text) noexcept {
    return std::span<const char>(text, std::strlen(text));
}

void say(const char* reason) noexcept {
    std::fprintf(stderr, "stxctl: %s\n", reason);
}

void print_span(std::span<const char> text) noexcept {
    (void)std::fwrite(text.data(), 1, text.size(), stdout);
}

// The request's answer through stxconfd, or nothing (said on stderr).
[[nodiscard]] std::optional<ResponseView> ask(const Request& request) noexcept {
    const std::optional<std::size_t> size = stxcontrol::encode_request(request, request_frame);
    if (!size.has_value()) {
        say("request too large");
        return std::nullopt;
    }
    const int descriptor = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (descriptor < 0) {
        say("socket failed");
        return std::nullopt;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, stxctl::ctl_socket_path, std::strlen(stxctl::ctl_socket_path));
    std::optional<ResponseView> answer;
    // stxc-wait: peer the daemon's local socket: accepted from its backlog, or refused when it is not listening
    if (connect(descriptor, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        say("stxconfd not reached (is it running, and are you root?)");
    // stxc-wait: peer one request frame to the daemon, which reads it or closes the connection
    } else if (send(descriptor, request_frame, *size, MSG_NOSIGNAL) != static_cast<ssize_t>(*size)) {
        say("send failed");
    } else {
        pollfd watch{descriptor, POLLIN, 0};
        ssize_t received = -1;
        if (poll(&watch, 1, stxctl::ctl_answer_timeout_ms) == 1) {
            // stxc-wait: peer the poll just above waited at most ctl_answer_timeout_ms and saw the frame
            received = recv(descriptor, response_frame, sizeof(response_frame), 0);
        }
        if (received <= 0) {
            say("no answer");
        } else {
            const stxcontrol::ResponseOutcome outcome = stxcontrol::decode_response(
                std::span<const std::uint8_t>(response_frame, static_cast<std::size_t>(received)));
            const ResponseView* const view = outcome.as_view();
            if (view == nullptr || (*view).command != request.command) {
                say("malformed answer");
            } else {
                answer = *view;
            }
        }
    }
    (void)close(descriptor);
    return answer;
}

// A command without payload: exit status by its answer.
[[nodiscard]] int simple(Command command) noexcept {
    const std::optional<ResponseView> answer = ask(stxcontrol::request_without_name(command, 1));
    if (!answer.has_value()) {
        return exit_unreached;
    }
    if ((*answer).status != Status::ok) {
        say(stxcontrol::status_name((*answer).status));
        return exit_refused;
    }
    return exit_done;
}

// The user configuration's text into editor; nothing when loaded, else the
// exit status (said on stderr).
[[nodiscard]] std::optional<int> load_user_text() noexcept {
    const std::optional<ResponseView> answer = ask(stxcontrol::request_without_name(Command::config_read, 1));
    if (!answer.has_value()) {
        return exit_unreached;
    }
    if ((*answer).status != Status::ok) {
        say(stxcontrol::status_name((*answer).status));
        return exit_refused;
    }
    const std::optional<stxcontrol::ConfigTextView> view = stxcontrol::decode_config_text((*answer).payload);
    if (!view.has_value()) {
        say("malformed configuration text");
        return exit_refused;
    }
    const std::span<const char> text(reinterpret_cast<const char*>((*view).text.data()), (*view).text.size());
    if (!editor.load(text)) {
        say("configuration too large");
        return exit_refused;
    }
    return std::nullopt;
}

void say_refusal(std::span<const std::uint8_t> payload) noexcept {
    const std::optional<stxcontrol::ConfigRefusal> refusal = stxcontrol::decode_config_refusal(payload);
    if (!refusal.has_value()) {
        say("configuration refused");
        return;
    }
    const char* const reason =
        (*refusal).kind == stxcontrol::RefusalKind::parse
            ? stxconfig::parse_error_name(static_cast<stxconfig::ParseError>((*refusal).code))
            : stxconfig::user_rule_name(static_cast<stxconfig::UserRule>((*refusal).code));
    std::fprintf(stderr, "stxctl: refused %s line=%u column=%u\n", reason, static_cast<unsigned int>((*refusal).line),
                 static_cast<unsigned int>((*refusal).column));
}

// Writes editor's text as the next user turn.
[[nodiscard]] int write_text(bool guarded) noexcept {
    const std::span<const char> text = editor.text();
    const Request request = stxcontrol::request_with_payload(
        stxcontrol::request_without_name(guarded ? Command::config_write_guarded : Command::config_write, 1),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    const std::optional<ResponseView> answer = ask(request);
    if (!answer.has_value()) {
        return exit_unreached;
    }
    if ((*answer).status == Status::config_refused) {
        say_refusal((*answer).payload);
        return exit_refused;
    }
    if ((*answer).status != Status::ok) {
        say(stxcontrol::status_name((*answer).status));
        return exit_refused;
    }
    const std::optional<stxcontrol::ConfigWritten> written = stxcontrol::decode_config_written((*answer).payload);
    if (written.has_value()) {
        std::printf("written sequence=%u%s\n", static_cast<unsigned int>((*written).sequence),
                    guarded ? " guarded (reboot, then stxctl confirm)" : " (from the next boot)");
    }
    return exit_done;
}

[[nodiscard]] int show() noexcept {
    const std::optional<int> failed = load_user_text();
    if (failed.has_value()) {
        return *failed;
    }
    const std::span<const char> text = editor.text();
    std::span<const char> section;
    std::size_t offset = 0;
    char path[stxctl::path_bytes_max];
    for (;;) {
        const std::optional<stxctl::TextLine> line = stxctl::read_text_line(text, offset, section);
        if (!line.has_value()) {
            break;
        }
        offset = (*line).next;
        section = (*line).section;
        if ((*line).kind == stxctl::LineKind::setting) {
            const std::optional<std::size_t> length =
                stxctl::format_setting_path((*line).section, (*line).name, std::span<char>(path, sizeof(path)));
            if (length.has_value()) {
                print_span(std::span<const char>(path, *length));
                std::printf("=");
                print_span((*line).value);
                std::printf("\n");
            }
        } else if ((*line).kind == stxctl::LineKind::init) {
            const std::optional<std::span<const char>> service = stxctl::start_line_service((*line).value);
            if (service.has_value()) {
                std::printf("init.start.");
                print_span(*service);
                std::printf("=1\n");
            }
        }
    }
    return exit_done;
}

[[nodiscard]] int get(const char* path_text) noexcept {
    const std::optional<stxctl::ConfigPath> path = stxctl::parse_config_path(text_of(path_text));
    if (!path.has_value()) {
        say("not a path");
        return exit_usage;
    }
    const std::optional<int> failed = load_user_text();
    if (failed.has_value()) {
        return *failed;
    }
    const std::optional<std::span<const char>> value = stxctl::find_path_value(editor.text(), *path);
    if (!value.has_value()) {
        return exit_refused;
    }
    print_span(*value);
    std::printf("\n");
    return exit_done;
}

// set and delete: every argument from first edits the one text.
[[nodiscard]] int change(int count, char** arguments, int first, bool remove) noexcept {
    bool guarded = false;
    if (!remove && first < count && std::strcmp(arguments[first], "--guarded") == 0) {
        guarded = true;
        first += 1;
    }
    if (first >= count) {
        say("nothing to change");
        return exit_usage;
    }
    const std::optional<int> failed = load_user_text();
    if (failed.has_value()) {
        return *failed;
    }
    for (int index = first; index < count; index += 1) {
        const std::span<const char> argument = text_of(arguments[index]);
        std::size_t equals = argument.size();
        if (!remove) {
            for (std::size_t at = 0; at < argument.size(); at += 1) {
                if (argument[at] == '=') {
                    equals = at;
                    break;
                }
            }
            if (equals == argument.size()) {
                say("set takes path=value");
                return exit_usage;
            }
        }
        const std::optional<stxctl::ConfigPath> path = stxctl::parse_config_path(argument.first(equals));
        if (!path.has_value()) {
            say("not a path");
            return exit_usage;
        }
        const std::span<const char> value = remove ? std::span<const char>() : argument.subspan(equals + 1u);
        stxweb::EditResult result = stxweb::EditResult::done;
        if ((*path).kind == stxctl::PathKind::start) {
            const bool enabled = !remove && value.size() == 1u && value[0] == '1';
            if (!remove && !(value.size() == 1u && (value[0] == '0' || value[0] == '1'))) {
                say("init.start takes 0 or 1");
                return exit_usage;
            }
            result = editor.set_start(stxctl::path_name(*path), enabled);
        } else if (remove) {
            result = editor.remove_setting(stxctl::path_section(*path), stxctl::path_name(*path));
        } else {
            result = editor.set_setting(stxctl::path_section(*path), stxctl::path_name(*path), value);
        }
        if (result != stxweb::EditResult::done) {
            say(stxweb::edit_result_name(result));
            return exit_refused;
        }
    }
    return write_text(guarded);
}

[[nodiscard]] int status() noexcept {
    const std::optional<ResponseView> answer = ask(stxcontrol::request_without_name(Command::supervisor_state, 1));
    if (!answer.has_value()) {
        return exit_unreached;
    }
    const std::optional<stxcontrol::SupervisorStateRecord> record =
        stxcontrol::decode_supervisor_state((*answer).payload);
    if ((*answer).status != Status::ok || !record.has_value()) {
        say(stxcontrol::status_name((*answer).status));
        return exit_refused;
    }
    std::printf("uptime_ms=%" PRIu64 " init_done=%d failsafe_taken=%d boot_marked_good=%d services=%u\n",
                (*record).uptime_ms, (*record).init_done ? 1 : 0,
                (*record).failsafe_taken ? 1 : 0, (*record).boot_marked_good ? 1 : 0,
                static_cast<unsigned int>((*record).service_count));
    return exit_done;
}

void usage() noexcept {
    std::fputs("usage: stxctl show | get <path> | set [--guarded] <path>=<value>... | delete <path>...\n"
               "       stxctl confirm | factory | reboot | poweroff | status | system-install\n",
               stderr);
}

}  // namespace

int main(int count, char** arguments) {
    if (count < 2) {
        usage();
        return exit_usage;
    }
    const char* const command = arguments[1];
    if (std::strcmp(command, "show") == 0 && count == 2) {
        return show();
    }
    if (std::strcmp(command, "get") == 0 && count == 3) {
        return get(arguments[2]);
    }
    if (std::strcmp(command, "set") == 0) {
        return change(count, arguments, 2, false);
    }
    if (std::strcmp(command, "delete") == 0) {
        return change(count, arguments, 2, true);
    }
    if (count == 2) {
        if (std::strcmp(command, "confirm") == 0) {
            return simple(Command::config_confirm);
        }
        if (std::strcmp(command, "factory") == 0) {
            return simple(Command::config_factory);
        }
        if (std::strcmp(command, "reboot") == 0) {
            return simple(Command::reboot);
        }
        if (std::strcmp(command, "poweroff") == 0) {
            return simple(Command::poweroff);
        }
        if (std::strcmp(command, "status") == 0) {
            return status();
        }
        if (std::strcmp(command, "system-install") == 0) {
            return simple(Command::system_update);
        }
    }
    usage();
    return exit_usage;
}
