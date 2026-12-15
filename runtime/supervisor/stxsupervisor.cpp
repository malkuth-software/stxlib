// stxsupervisor: the appliance supervisor, first form (C1, steps S1-S3, S5).
//
// It writes one marker and registers with the kernel shim (shim_client.h;
// a kernel without the shim leaves it unregistered and otherwise
// unchanged); on the boot's first start (restart count 0) it
// reads the boot configuration and runs its init section once
// (config/boot_config.h, config/init_executor.h; the init section is the
// supervisor's, not PID 1's: coordinator, 2026-11-13, option a); then it
// stays up reaping children and stops cleanly on SIGTERM, which is how
// stxinit's shutdown ends it. A restarted supervisor does not run the init
// section again: its mounts and programs belong to the boot, not to the
// supervisor's life. Services the configuration defines are held by the
// registry (config/service_registry.h): started by the init section's start
// commands, restarted by their policy, stopped on SIGTERM before the
// supervisor stops. In C2 the supervisor moves to STXlib's own runtime and
// then becomes a GUI.Forms application.
//
// Known limit of the first form: a restarted supervisor does not adopt the
// services its predecessor started. They run on (each leads its own
// session), reparented to stxinit, which reaps them; nothing restarts them.
// Adoption, or their termination by the shim, is C2 work.
//
// SIGUSR1 asks the shim to terminate userspace (owner, question 3, option 1;
// shim_client.h). It is the first form's trigger, for tests: in C2 the
// reserved chord, read by the shim below the console, starts the terminate
// and the supervisor's own interface offers it. The supervisor waits for
// the shim (about 2 s at most plus the sync), then reaps the terminated
// services and restarts them by their registration.
//
// Not yet in the first form (C2, with the contention measurements): real-
// time priority and locked memory for the supervisor (C-appliance-design.md
// section 3). Services would inherit the priority class across fork(2) and
// would need it reset before execve(2); locked memory makes fork(2) copy
// the wired pages at once. Both are measured before they are adopted.
//
// A/B root slots and the failsafe path (S4, appliance/disk/LAYOUT.md): the
// supervisor reads which slot the loader booted, takes the failsafe path
// (/etc/stx/failsafe.conf, then the reason in /user/stx/boot.log) when the
// configuration is absent, unreadable or refused or at the third restart,
// and marks the slot good once the good-boot rule holds (60 s after the
// init section, registered, services healthy, network up).
//
// Targets (C2, appliance/C2_DESIGN.md): after the init section the
// supervisor applies the device ruleset (device_rules.h), then starts the
// targets whose start policy is boot, the foreground target first; the
// targets layer (targets.h) chooses each start's program slot, moves the
// slots on exits, runs the update services and, when a system update is
// installed and armed, the supervisor asks stxinit to reboot (SIGINT to
// PID 1). Like services, targets are not adopted by a restarted
// supervisor.
//
// The control channel (C2, control_channels.h): a service whose definition
// grants control (the web interface, runtime/web/) gets a socket on its
// descriptor 3 and asks the supervisor for state and for start, stop and
// restart of services through it (control/control_protocol.h); the
// supervisor decides each request (control/control_server.h). While the
// channels' kqueue is open, the main loop waits on it instead of on
// sigtimedwait alone: the signals stay blocked, the kqueue reports their
// arrival, and they are then taken with a zero-time sigtimedwait.
//
// The user configuration (C2, K18; config/config_merge.h): on the boot's
// first start, once the factory configuration has loaded, the supervisor
// mounts the user partition, reads the user configuration's two turn
// files and runs the effective configuration: the newest turn that
// parses, keeps the user rules and merges with the factory configuration,
// then the older, then the factory configuration alone. stxnet makes the
// same choice from the same files for [system] and [network]. After the
// init section (which mounts /data) the supervisor writes the effective
// [access] keys for sshd (config/access_keys.h). Changes made on the web
// page take effect at the next boot.
//
// stxinit starts it in its own session with the console as standard input,
// output and error, and passes "--restart-count=<n>".
//
// Console lines, matched by appliance/vm/scenario.py:
//
//   STXSUPERVISOR start restart_count=<n|unknown> uptime_ns=<n> cntvct=<n> cntfrq=<n>
//   STXSUPERVISOR shim registered | absent | refused errno=<n>
//   STXSUPERVISOR boot slot=... | good ... | not-yet-good ... (boot_slots_system.h)
//   STXSUPERVISOR failsafe reason=<config-absent|config-refused|config-unreadable|restart-limit>
//   STXSUPERVISOR config path=<p> sections=<n> settings=<n> commands=<n>
//   STXSUPERVISOR config path=<p> absent | too-large | errno=<n>
//   STXSUPERVISOR config path=<p> refused line=<n> column=<n> error=<name>
//   STXSUPERVISOR config user-turn file=<0|1> sequence=<n> refused=<parse|rule|too-large|merged-parse|id-missing> code=<n> line=<n> column=<n>
//   STXSUPERVISOR config user file=<0|1> sequence=<n> | user=none | user=unavailable step=<s> errno=<n>
//   STXSUPERVISOR access keys=<n> written | access failed step=<s> errno=<n>
//   STXSUPERVISOR target-ids entries=<n> folders-removed=<n> remove-failed=<n> conflicts=<n>[ write-failed]
//     | target-ids folder-unavailable | target-ids ledger-unreadable                    (config/target_ids.h)
//   STXSUPERVISOR init line=<n> <keyword> <outcome> ... ms=<n>   (one per command)
//   STXSUPERVISOR init done commands=<n> skipped=<n> failed=<n> ms=<n>
//   STXSUPERVISOR init not-run restart_count=<n|unknown>
//   STXSUPERVISOR service <name> started | exited | ...   (system_actions.h)
//   STXSUPERVISOR devices ruleset=10 rules=<n> applied | failed ... (device_rules_system.h)
//   STXSUPERVISOR target <name> ... | system ...           (targets.h)
//   STXSUPERVISOR reboot requested=system-update
//   STXSUPERVISOR terminate done ... | failed errno=<n> | unavailable   (shim_client.h)
//   STXSUPERVISOR stop services=<stopped|left-running>
//   STXSUPERVISOR reboot services=<stopped|left-running>   (asked on the control channel)
//   STXSUPERVISOR reboot failed errno=<n>
//   STXSUPERVISOR control ...   (control_channels.h)
//   STXSUPERVISOR poweroff services=<stopped|left-running>   (asked on the control channel)
//   STXSUPERVISOR guard ...      (guard_system.h)
//   STXSUPERVISOR watchdog ...   (watchdog_system.h)
//
// Remote operation (the test host, appliance/C2_DESIGN.md, "Remote
// operation"): the hardware watchdog is opened before the init section
// (before the device ruleset hides it) and armed when the main loop starts;
// every turn of the loop pats it and no wait is longer than the pat
// interval (watchdog_plan.h). A power-off asked on the control channel
// stops the services, disarms the watchdog and powers off. A guarded
// configuration change (config/network_guard.h) is armed after the init
// section of the boot that runs it and rolled back, with a reboot, at its
// deadline unless confirmed. A restarted supervisor does not arm it again
// (the init section and the configuration's choice are the boot's).
//
// Signals stay blocked and are taken with sigwaitinfo, as in stxinit.
// SIGCHLD has a do-nothing handler so that it is not discarded while
// blocked.

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "../common/console_line.h"
#include "boot_slots.h"
#include "boot_slots_system.h"
#include "../store/turn_file.h"
#include "../store/turn_file_system.h"
#include "config/access_keys.h"
#include "config/boot_config.h"
#include "config/config_merge.h"
#include "config/init_executor.h"
#include "config/user_config.h"
#include "config/service_registry.h"
#include "config/system_actions.h"
#include "device_rules.h"
#include "device_rules_system.h"
#include "control/control_server.h"
#include "control_channels.h"
#include "guard_system.h"
#include "restart_argument.h"
#include "shim_client.h"
#include "targets.h"
#include "watchdog_plan.h"
#include "watchdog_system.h"

namespace stxsupervisor {

using stxruntime::LineText;

extern "C" void note_signal(int signal_number) noexcept {
    (void)signal_number;
}


// ---------------------------------------------------------------------------
// The boot configuration and its init section. The storage is static: the
// file's bytes, the parsed configuration and the executor's environment
// together are about 60 KiB, too much for a stack frame, and the supervisor
// needs exactly one of each.

char config_text[stxconfig::config_size_max];
std::size_t config_text_length = 0;
// The configuration the boot runs: the factory configuration, or the
// failsafe one, or the factory merged with a user turn (config_merge.h).
stxconfig::BootConfig boot_config;
// C2: the factory configuration on its own (what config_write checks a
// new user configuration against, and what a user turn merges with), the
// user turn's own parse, the effective text, and the turn files' bytes.
stxconfig::BootConfig factory_config;
stxconfig::BootConfig user_work;
char effective_text[stxconfig::config_size_max];
char turn_text[2][stxstore::turn_file_bytes_max + 1u];
stxconfig::InitWorkspace init_workspace;
// Borrows boot_config, which is static too.
stxconfig::ServiceRegistry service_registry;
stxconfig::SystemServiceActions service_actions(STDOUT_FILENO);
// Borrows the registry, the actions and (from load) boot_config.
stxtargets::Targets targets(STDOUT_FILENO, service_registry, service_actions);
bool reboot_asked = false;
// Remote operation: the guarded change (guard_system.h) and the watchdog.
GuardRuntime guard_runtime;
stxwatchdog::Watchdog watchdog;
// The user turn this boot runs (choose_effective_config), 0 for none.
std::uint32_t running_user_sequence = 0;
// The control channels (C2). The server borrows the registry, the service
// actions and the system part, all static; the channels outlive every
// spawn (static too).
ControlChannels control_channels(STDOUT_FILENO);
SystemControl control_system;
// config_write checks a user configuration against the factory
// configuration alone (factory_config: empty on a failsafe boot), never
// against the merged one, which holds the user's own targets.
stxcontrol::ControlServer control_server(service_registry, service_actions, control_system, factory_config);
// The signals the main loop takes; the kqueue watches the same ones.
const int handled_signals[] = {SIGTERM, SIGINT, SIGHUP, SIGCHLD, SIGUSR1};

// This boot, as the loader and the supervisor's own start saw it (S4).
stxboot::BootFacts boot_facts_now{};
bool shim_registered = false;
// stxinit's count for this start, as main parsed it.
RestartCount restart_count_now;
bool init_done = false;
std::uint64_t init_done_ms = 0;
bool failsafe_taken = false;
bool boot_marked_good = false;
bool boot_not_good_reported = false;
// When the good-boot rule is next evaluated; none when it is not pending.
std::optional<std::uint64_t> good_check_due_ms;
// After the first check at 60 s, how often to look again.
constexpr std::uint64_t good_recheck_ms = 10000;

void begin_config_line(LineText& line, const char* path) noexcept {
    stxruntime::append_text(line, "STXSUPERVISOR config path=");
    stxruntime::append_text(line, path);
}

// Reads and parses a configuration into boot_config.
[[nodiscard]] stxboot::ConfigState load_config(int console, const char* path) noexcept {
    const std::span<char> buffer(config_text, sizeof(config_text));
    const stxconfig::FileOutcome file = stxconfig::read_config_file(path, buffer);
    LineText line = stxruntime::empty_line();
    begin_config_line(line, path);
    const stxconfig::FileRead* const read = file.as_read();
    if (read == nullptr) {
        const stxconfig::FileReadFailed* const failed = file.as_read_failed();
        if (file.is_absent()) {
            stxruntime::append_text(line, " absent\n");
        } else if (file.is_too_large()) {
            stxruntime::append_text(line, " too-large\n");
        } else if (failed != nullptr) {
            stxruntime::append_text(line, " errno=");
            stxruntime::append_decimal(line, static_cast<std::uint64_t>(static_cast<unsigned int>((*failed).error_number)));
            stxruntime::append_text(line, "\n");
        } else {
            // Fallback: a FileOutcome in no known state.
            stxruntime::append_text(line, " unreadable\n");
        }
        stxruntime::write_line(console, line);
        return file.is_absent() ? stxboot::ConfigState::absent : stxboot::ConfigState::unreadable;
    }
    const std::span<const char> text(config_text, (*read).size);
    config_text_length = (*read).size;
    const stxconfig::ParseOutcome parsed = stxconfig::parse_boot_config(text, boot_config);
    const stxconfig::ParseFailed* const refusal = parsed.as_failure();
    if (refusal != nullptr) {
        stxruntime::append_text(line, " refused line=");
        stxruntime::append_decimal(line, (*refusal).line);
        stxruntime::append_text(line, " column=");
        stxruntime::append_decimal(line, (*refusal).column);
        stxruntime::append_text(line, " error=");
        stxruntime::append_text(line, stxconfig::parse_error_name((*refusal).error));
        stxruntime::append_text(line, "\n");
        stxruntime::write_line(console, line);
        return stxboot::ConfigState::refused;
    }
    stxruntime::append_text(line, " sections=");
    stxruntime::append_decimal(line, boot_config.section_count());
    stxruntime::append_text(line, " settings=");
    stxruntime::append_decimal(line, boot_config.setting_count());
    stxruntime::append_text(line, " commands=");
    stxruntime::append_decimal(line, boot_config.init_command_count());
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
    return stxboot::ConfigState::loaded;
}

// Prints "STXSUPERVISOR config user=unavailable step=<s> errno=<n>".
void report_user_unavailable(int console, const char* step, int error_number) noexcept {
    LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR config user=unavailable step=");
    stxruntime::append_text(line, step);
    stxruntime::append_text(line, " errno=");
    stxruntime::append_decimal(line, static_cast<std::uint64_t>(static_cast<unsigned int>(error_number)));
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
}

// The effective configuration (config_merge.h): boot_config holds the
// factory configuration on entry and the configuration to run on return.
// Foreign calls: nmount (the user partition), open/read (the turn files);
// each failure leaves boot_config as the factory configuration, whole.
void choose_effective_config(int console) noexcept {
    const std::span<const char> factory_text(config_text, config_text_length);
    if (stxconfig::parse_boot_config(factory_text, factory_config).as_failure() != nullptr) {
        // Cannot happen (the same bytes parsed into boot_config); the
        // factory configuration then runs alone, and config_write checks
        // against an empty one.
        factory_config.clear();
        report_user_unavailable(console, "factory-parse", 0);
        return;
    }
    const int mounted = stxboot::mount_user_partition();
    if (mounted != 0) {
        report_user_unavailable(console, "mount-user", mounted);
        return;
    }
    const stxstore::TurnPaths paths{stxconfig::user_config_directory,
                                    {stxconfig::user_config_path_0, stxconfig::user_config_path_1}};
    const stxstore::TurnState turns =
        stxstore::read_turns(paths, stxconfig::config_size_max, std::span<char>(turn_text[0], sizeof(turn_text[0])),
                             std::span<char>(turn_text[1], sizeof(turn_text[1])));
    for (std::size_t file = 0; file < 2u; file += 1) {
        if (turns.errors[file] != 0) {
            report_user_unavailable(console, file == 0u ? "read-config.0" : "read-config.1", turns.errors[file]);
        }
    }
    const std::optional<stxconfig::BootChoice> chosen =
        stxconfig::choose_boot_config(factory_text, factory_config, turns.turns, turns.choice, user_work, boot_config,
                                      std::span<char>(effective_text, sizeof(effective_text)));
    if (!chosen.has_value()) {
        // Only when the factory text no longer parses: it parsed above, so
        // this is a fallback; run it alone.
        (void)stxconfig::parse_boot_config(factory_text, boot_config);
        report_user_unavailable(console, "choose", 0);
        return;
    }
    for (std::size_t index = 0; index < (*chosen).passed_over_count && index < 2u; index += 1) {
        const stxconfig::TurnTried& tried = (*chosen).passed_over[index];
        LineText line = stxruntime::empty_line();
        stxruntime::append_text(line, "STXSUPERVISOR config user-turn file=");
        stxruntime::append_decimal(line, tried.file_index);
        stxruntime::append_text(line, " sequence=");
        stxruntime::append_decimal(line, tried.sequence);
        stxruntime::append_text(line, " refused=");
        stxruntime::append_text(line, stxconfig::turn_refusal_name(tried.refusal));
        stxruntime::append_text(line, " code=");
        stxruntime::append_decimal(line, tried.code);
        stxruntime::append_text(line, " line=");
        stxruntime::append_decimal(line, tried.line);
        stxruntime::append_text(line, " column=");
        stxruntime::append_decimal(line, tried.column);
        stxruntime::append_text(line, "\n");
        stxruntime::write_line(console, line);
    }
    LineText line = stxruntime::empty_line();
    running_user_sequence = (*chosen).file_index.has_value() ? (*chosen).sequence : 0u;
    if ((*chosen).file_index.has_value()) {
        stxruntime::append_text(line, "STXSUPERVISOR config user file=");
        stxruntime::append_decimal(line, *(*chosen).file_index);
        stxruntime::append_text(line, " sequence=");
        stxruntime::append_decimal(line, (*chosen).sequence);
    } else {
        stxruntime::append_text(line, "STXSUPERVISOR config user=none");
    }
    stxruntime::append_text(line, " services=");
    stxruntime::append_decimal(line, boot_config.service_count());
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
}

// Prints "STXSUPERVISOR access failed step=<s> errno=<n>".
void report_access_failed(int console, const char* step, int error_number) noexcept {
    LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR access failed step=");
    stxruntime::append_text(line, step);
    stxruntime::append_text(line, " errno=");
    stxruntime::append_decimal(line, static_cast<std::uint64_t>(static_cast<unsigned int>(error_number)));
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
}

// The effective [access] keys into access_keys_path for sshd: a new file,
// written whole and fsynced, then renamed over the old one and the folder
// fsynced (early exits: the old file or the new one, never half of one;
// C2_DESIGN.md, "Early exits"). No keys: an empty file, so that a key
// removed on the web page stops working at the next boot.
void write_access_keys(int console) noexcept {
    static char text[stxconfig::access_keys_text_max];
    const std::optional<std::size_t> length = stxconfig::access_keys_text(boot_config, std::span<char>(text, sizeof(text)));
    if (!length.has_value()) {
        report_access_failed(console, "size", 0);
        return;
    }
    const int file = open(stxconfig::access_keys_temporary_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW,
                          0600);
    if (file < 0) {
        report_access_failed(console, "open", errno);
        return;
    }
    std::size_t written = 0;
    int interrupted = 0;
    while (written < *length && interrupted < 16) {
        const ssize_t part = write(file, &text[written], *length - written);
        if (part > 0) {
            written += static_cast<std::size_t>(part);
        } else if (part < 0 && errno == EINTR) {
            interrupted += 1;
        } else {
            break;
        }
    }
    const bool whole = written == *length && fsync(file) == 0;
    const int write_error = errno;
    (void)close(file);
    if (!whole) {
        report_access_failed(console, "write", write_error);
        return;
    }
    if (rename(stxconfig::access_keys_temporary_path, stxconfig::access_keys_path) != 0) {
        report_access_failed(console, "rename", errno);
        return;
    }
    const int folder = open("/data/ssh", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder >= 0) {
        (void)fsync(folder);
        (void)close(folder);
    }
    std::size_t keys = 0;
    for (std::size_t index = 0; index < *length; index += 1) {
        keys += text[index] == '\n' ? 1u : 0u;
    }
    LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR access keys=");
    stxruntime::append_decimal(line, keys);
    stxruntime::append_text(line, " written\n");
    stxruntime::write_line(console, line);
}

void run_init(int console) noexcept {
    const std::uint64_t started_ms = stxconfig::monotonic_milliseconds();
    stxconfig::SystemActions actions(console, service_registry, service_actions);
    const stxconfig::InitSummary summary = stxconfig::run_init_section(boot_config, actions, init_workspace);
    const std::uint64_t ended_ms = stxconfig::monotonic_milliseconds();
    LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR init done commands=");
    stxruntime::append_decimal(line, summary.commands);
    stxruntime::append_text(line, " skipped=");
    stxruntime::append_decimal(line, summary.skipped);
    stxruntime::append_text(line, " failed=");
    stxruntime::append_decimal(line, summary.failed);
    stxruntime::append_text(line, " ms=");
    stxruntime::append_decimal(line, ended_ms >= started_ms ? ended_ms - started_ms : 0);
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
}

[[nodiscard]] std::uint64_t uptime_milliseconds() noexcept {
    const stxruntime::ClockNanoseconds uptime = stxruntime::read_clock(CLOCK_UPTIME);
    return uptime.has_value() ? *uptime / stxruntime::nanoseconds_per_millisecond : 0u;
}

// The failsafe path (appliance/disk/LAYOUT.md): its own init section, then
// the reason in the boot log.
void take_failsafe(int console, stxboot::FailsafeReason reason) noexcept {
    failsafe_taken = true;
    LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR failsafe reason=");
    stxruntime::append_text(line, stxboot::failsafe_reason_name(reason));
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
    if (load_config(console, stxboot::failsafe_config_path) == stxboot::ConfigState::loaded) {
        run_init(console);
    }
    LineText event = stxruntime::empty_line();
    stxruntime::append_text(event, "failsafe-");
    stxruntime::append_text(event, stxboot::failsafe_reason_name(reason));
    // NUL-terminated for append_boot_log; the event is far shorter than a line.
    const std::size_t end = event.length < stxruntime::line_capacity_bytes ? event.length
                                                                          : stxruntime::line_capacity_bytes - 1u;
    event.bytes[end] = '\0';
    stxboot::append_boot_log(console, boot_facts_now, event.bytes, uptime_milliseconds());
}

// The init section runs on the boot's first supervisor start only; the
// failsafe path instead when the appliance cannot come up.
void boot_once(int console, const RestartCount& restart_count) noexcept {
    stxboot::ConfigState config = stxboot::ConfigState::not_read;
    if (restart_count.has_value() && *restart_count == 0u) {
        config = load_config(console, stxconfig::config_path);
    }
    const stxboot::FailsafeReason reason = stxboot::failsafe_reason(config, restart_count);
    if (reason != stxboot::FailsafeReason::none) {
        take_failsafe(console, reason);
        return;
    }
    if (!restart_count.has_value() || *restart_count != 0u) {
        LineText line = stxruntime::empty_line();
        stxruntime::append_text(line, "STXSUPERVISOR init not-run restart_count=");
        if (restart_count.has_value()) {
            stxruntime::append_decimal(line, *restart_count);
        } else {
            stxruntime::append_text(line, "unknown");
        }
        stxruntime::append_text(line, "\n");
        stxruntime::write_line(console, line);
        return;
    }
    if (config == stxboot::ConfigState::loaded) {
        choose_effective_config(console);
        service_registry.load(boot_config);
        service_actions.set_target_hooks(&targets);
        control_system.set_targets(&targets);
        run_init(console);
        // After init: the program states live on /data, which init mounts.
        // Loaded before, every state read as none and no target could run.
        targets.load(boot_config, boot_facts_now.slot, stxconfig::monotonic_milliseconds());
        write_access_keys(console);
        // Target ids (config/target_ids.h): adopt, remove deleted folders.
        control_system.boot_target_ids(boot_config, console);
        (void)stxdevices::apply_device_plan(console, stxdevices::plan_device_rules(boot_config));
        targets.start_boot_targets(stxconfig::monotonic_milliseconds());
        init_done = true;
        init_done_ms = stxconfig::monotonic_milliseconds();
        // The guarded change this boot runs, if any (config/network_guard.h):
        // armed from the end of the init section.
        control_system.set_guard(&guard_runtime, console);
        guard_runtime.at_boot(console, running_user_sequence, init_done_ms);
        if (boot_facts_now.slot.has_value()) {
            good_check_due_ms = init_done_ms + stxboot::good_boot_settle_ms;
        }
        if (boot_facts_now.fallback) {
            stxboot::append_fallback_log(console, boot_facts_now, uptime_milliseconds());
        }
    }
}

// The good-boot rule, when due (appliance/disk/LAYOUT.md).
void check_good_boot(int console, std::uint64_t now_ms) noexcept {
    if (!good_check_due_ms.has_value() || now_ms < *good_check_due_ms || boot_marked_good) {
        return;
    }
    std::array<stxboot::ServiceHealth, stxconfig::services_max> health{};
    const std::size_t count = service_registry.service_count();
    for (std::size_t index = 0; index < count && index < health.size(); index += 1) {
        const stxconfig::ServiceState& state = service_registry.state(index);
        stxboot::ServiceHealth item{};
        if (state.as_running() != nullptr) {
            item.state = stxboot::ServiceStateKind::running;
        } else if (state.as_waiting() != nullptr) {
            item.state = stxboot::ServiceStateKind::waiting;
        } else if (state.as_stopping() != nullptr) {
            item.state = stxboot::ServiceStateKind::stopping;
        } else if (state.is_stopped_by_request()) {
            // C2: a service stopped by request (from the web interface) is
            // what its operator wanted, so it does not make the boot bad
            // (C2-web.md, owner question 2, built as recommended).
            item.state = stxboot::ServiceStateKind::running;
        } else if (const std::optional<stxconfig::TargetSettings>& target = boot_config.service(index).target;
                   target.has_value() && (*target).start == stxconfig::StartPolicy::manual) {
            // A manual target runs only when asked, so its being stopped is
            // not the boot's failure: the test host's screen target is never
            // started and kept every update on trial until the fallback.
            item.state = stxboot::ServiceStateKind::running;
        } else {
            item.state = stxboot::ServiceStateKind::stopped;
        }
        item.restart_never = boot_config.service(index).restart == stxconfig::RestartPolicy::never;
        health[index] = item;
    }
    stxboot::GoodBootInputs inputs{};
    inputs.registered = shim_registered;
    inputs.init_done = init_done;
    inputs.failsafe_taken = failsafe_taken;
    inputs.services_healthy = stxboot::services_healthy(
        std::span<const stxboot::ServiceHealth>(health.data(), count < health.size() ? count : health.size()));
    inputs.network_up = stxboot::network_up();
    inputs.init_done_ms = init_done_ms;
    inputs.now_ms = now_ms;
    if (stxboot::boot_is_good(inputs)) {
        stxboot::mark_boot_good(console, boot_facts_now);
        boot_marked_good = true;
        good_check_due_ms = std::nullopt;
        return;
    }
    if (!boot_not_good_reported) {
        boot_not_good_reported = true;
        LineText line = stxruntime::empty_line();
        stxruntime::append_text(line, "STXSUPERVISOR boot not-yet-good registered=");
        stxruntime::append_text(line, inputs.registered ? "1" : "0");
        stxruntime::append_text(line, inputs.services_healthy ? " services=1" : " services=0");
        stxruntime::append_text(line, inputs.network_up ? " network=1\n" : " network=0\n");
        stxruntime::write_line(console, line);
    }
    good_check_due_ms = now_ms + good_recheck_ms;
}

// ---------------------------------------------------------------------------
// Staying up.

// Reaps every exited child and tells the registry; a child no service owns
// (an init program the executor gave up on, an orphan) is simply reaped.
void reap_children() noexcept {
    // Each successful waitpid removes one zombie; the children are finite,
    // and EINTR retries are bounded.
    int interrupted = 0;
    for (;;) {
        int status = 0;
        const pid_t child = waitpid(-1, &status, WNOHANG);
        if (child > 0) {
            const std::uint64_t now_ms = stxconfig::monotonic_milliseconds();
            if (targets.child_exited(static_cast<int>(child), status, now_ms)) {
                continue;
            }
            const bool owned = service_registry.child_exited(static_cast<int>(child), status, now_ms, service_actions);
            (void)owned;
            continue;
        }
        if (child < 0 && errno == EINTR && interrupted < 16) {
            interrupted += 1;
            continue;
        }
        return;
    }
}

[[nodiscard]] timespec timeout_of(std::uint64_t milliseconds) noexcept {
    struct timespec timeout{};
    timeout.tv_sec = static_cast<time_t>(milliseconds / 1000u);
    timeout.tv_nsec = static_cast<long>((milliseconds % 1000u) * stxruntime::nanoseconds_per_millisecond);
    return timeout;
}

// When nothing is due the loop still wakes hourly, harmlessly.
constexpr std::uint64_t idle_wait_ms = 3600000;
// Without the control queue: how often a target's open output pipe is read.
constexpr std::uint64_t log_poll_ms = 1000;
// Stopping: how often to look, and for how long at most (the registry's
// SIGTERM grace, its SIGKILL, and time to reap). Inside stxinit's own 1 s
// grace at shutdown.
constexpr std::uint64_t stop_poll_ms = 10;
constexpr std::uint64_t stop_wait_ms = stxconfig::service_stop_grace_ms + 300u;

// What follows the services' stop.
enum class StopThen : std::uint8_t {
    // SIGTERM (stxinit's shutdown): exit; the watchdog stays armed.
    exit,
    // A reboot asked on the control channel, or a guarded change rolled
    // back: sync and reboot; the watchdog stays armed, so a reboot that
    // hangs still resets.
    reboot,
    // A power-off asked on the control channel: disarm the watchdog, sync
    // and power off.
    poweroff,
};

// Stop every service, wait for them within stop_wait_ms, then as `then`
// says. A service still running then is left to stxinit's SIGKILL (exit)
// or to reboot(2), which kills what is left. If the reboot or power-off
// fails the supervisor exits, and stxinit restarts it.
[[noreturn]] void stop(const sigset_t& blocked, StopThen then) noexcept {
    const bool then_reboot = then != StopThen::exit;
    service_registry.stop_all(stxconfig::monotonic_milliseconds(), service_actions);
    const std::uint64_t polls_max = stop_wait_ms / stop_poll_ms;
    for (std::uint64_t poll = 0; poll < polls_max && !service_registry.all_stopped(); poll += 1) {
        const timespec timeout = timeout_of(stop_poll_ms);
        siginfo_t information{};
        (void)sigtimedwait(&blocked, &information, &timeout);
        reap_children();
        service_registry.tick(stxconfig::monotonic_milliseconds(), service_actions);
        watchdog.pat(STDOUT_FILENO);
    }
    LineText line = stxruntime::empty_line();
    const char* const what = then == StopThen::poweroff ? "STXSUPERVISOR poweroff services="
                             : then == StopThen::reboot ? "STXSUPERVISOR reboot services="
                                                        : "STXSUPERVISOR stop services=";
    stxruntime::append_text(line, what);
    stxruntime::append_text(line, service_registry.all_stopped() ? "stopped\n" : "left-running\n");
    stxruntime::write_line(STDOUT_FILENO, line);
    if (then_reboot) {
        // The line out of the console's queue first: the kernel's shutdown
        // messages otherwise land inside it (seen in c2_web). Not a
        // terminal: nothing to wait for.
        (void)tcdrain(STDOUT_FILENO);
        if (then == StopThen::poweroff) {
            watchdog.disarm(STDOUT_FILENO);
        }
        sync();
        (void)reboot(then == StopThen::poweroff ? RB_POWEROFF : RB_AUTOBOOT);
        const int error_number = errno;
        LineText failed = stxruntime::empty_line();
        stxruntime::append_text(failed, "STXSUPERVISOR reboot failed errno=");
        stxruntime::append_decimal(failed, static_cast<std::uint64_t>(static_cast<unsigned int>(error_number)));
        stxruntime::append_text(failed, "\n");
        stxruntime::write_line(STDOUT_FILENO, failed);
        _exit(EXIT_FAILURE);
    }
    _exit(EXIT_SUCCESS);
}

// SIGUSR1: the shim terminates userspace; the supervisor waits, then the
// caller reaps and the registry restarts services by their policy.
void terminate(const ShimRegistration& shim) noexcept {
    const ShimRegistered* const registered = shim.as_registered();
    if (registered == nullptr) {
        report_terminate_unavailable(STDOUT_FILENO);
        return;
    }
    const TerminateOutcome outcome = terminate_userspace(*registered);
    report_terminate(STDOUT_FILENO, outcome);
}

// What the control server is told about this supervisor and boot.
[[nodiscard]] stxcontrol::ControlFacts control_facts() noexcept {
    stxcontrol::ControlFacts facts{};
    facts.uptime_ms = uptime_milliseconds();
    facts.restart_count = restart_count_now;
    facts.shim_registered = shim_registered;
    facts.init_done = init_done;
    facts.failsafe_taken = failsafe_taken;
    facts.boot_marked_good = boot_marked_good;
    facts.boot = boot_facts_now;
    return facts;
}

// One signal taken from the blocked set.
void take_signal(int signal_number, const sigset_t& blocked, const ShimRegistration& shim) noexcept {
    if (signal_number == SIGTERM) {
        stop(blocked, StopThen::exit);
    }
    if (signal_number == SIGUSR1) {
        terminate(shim);
    }
    // SIGCHLD: the caller reaps. SIGINT, SIGHUP: nothing to do in the
    // first form.
}

// Takes every pending handled signal without waiting (at most one per
// signal number and round, as each is pending at most once).
void take_pending_signals(const sigset_t& blocked, const ShimRegistration& shim) noexcept {
    const timespec no_wait = timeout_of(0);
    const std::size_t rounds = sizeof(handled_signals) / sizeof(handled_signals[0]);
    for (std::size_t round = 0; round < rounds; round += 1) {
        siginfo_t information{};
        const int signal_number = sigtimedwait(&blocked, &information, &no_wait);
        if (signal_number < 0) {
            return;
        }
        take_signal(signal_number, blocked, shim);
    }
}

[[noreturn]] void run(const ShimRegistration& shim) noexcept {
    sigset_t blocked{};
    sigemptyset(&blocked);
    for (const int signal_number : handled_signals) {
        sigaddset(&blocked, signal_number);
    }
    (void)sigprocmask(SIG_BLOCK, &blocked, nullptr);
    struct sigaction on_child{};
    on_child.sa_handler = note_signal;
    sigemptyset(&on_child.sa_mask);
    on_child.sa_flags = 0;
    (void)sigaction(SIGCHLD, &on_child, nullptr);

    // Children that exited before signals were blocked (during the init
    // section) sent no SIGCHLD that is still pending: reap them now.
    reap_children();
    (void)watchdog.arm(STDOUT_FILENO);

    for (;;) {
        const std::uint64_t now_ms = stxconfig::monotonic_milliseconds();
        watchdog.pat(STDOUT_FILENO);
        if (guard_runtime.tick(STDOUT_FILENO, now_ms)) {
            stop(blocked, StopThen::reboot);
        }
        service_registry.tick(now_ms, service_actions);
        targets.tick(now_ms);
        check_good_boot(STDOUT_FILENO, now_ms);
        if (targets.reboot_requested() && !reboot_asked) {
            // stxinit reboots on SIGINT (runtime/init/stxinit.cpp); its
            // shutdown sends this supervisor SIGTERM, which stops the
            // services and targets.
            reboot_asked = true;
            LineText line = stxruntime::empty_line();
            stxruntime::append_text(line, "STXSUPERVISOR reboot requested=system-update\n");
            stxruntime::write_line(STDOUT_FILENO, line);
            (void)kill(1, SIGINT);
        }
        std::uint64_t wait_ms = idle_wait_ms;
        const std::optional<std::uint64_t> due_ms = service_registry.next_due_ms();
        if (due_ms.has_value()) {
            wait_ms = *due_ms > now_ms ? *due_ms - now_ms : 0u;
        }
        const std::optional<std::uint64_t> targets_due_ms = targets.next_due_ms();
        if (targets_due_ms.has_value()) {
            const std::uint64_t targets_wait_ms = *targets_due_ms > now_ms ? *targets_due_ms - now_ms : 0u;
            wait_ms = targets_wait_ms < wait_ms ? targets_wait_ms : wait_ms;
        }
        if (good_check_due_ms.has_value()) {
            const std::uint64_t good_wait_ms = *good_check_due_ms > now_ms ? *good_check_due_ms - now_ms : 0u;
            wait_ms = good_wait_ms < wait_ms ? good_wait_ms : wait_ms;
        }
        const std::optional<std::uint64_t> guard_due_ms = guard_runtime.due_ms();
        if (guard_due_ms.has_value()) {
            const std::uint64_t guard_wait_ms = *guard_due_ms > now_ms ? *guard_due_ms - now_ms : 0u;
            wait_ms = guard_wait_ms < wait_ms ? guard_wait_ms : wait_ms;
        }
        wait_ms = stxwatchdog::bounded_wait_ms(wait_ms, watchdog.armed());
        // The targets' output pipes (K17, target_log.h): read what waits,
        // then wake for more.
        targets.drain_logs();
        int log_descriptors[stxconfig::services_max] = {};
        const std::size_t log_count = targets.log_descriptors(std::span<int>(log_descriptors));
        if (control_channels.is_open()) {
            // C2: wait for a signal, a request, a target's output or the
            // time-out; then take the signals, reap, serve the channels and
            // drop the channels of services that no longer run.
            control_channels.watch(std::span<const int>(log_descriptors, log_count));
            control_channels.wait(wait_ms);
            take_pending_signals(blocked, shim);
            reap_children();
            targets.drain_logs();
            const stxcontrol::ControlFacts facts = control_facts();
            control_channels.serve(control_server, facts, stxconfig::monotonic_milliseconds(), service_registry);
            control_channels.sweep(service_registry);
            // A reboot asked for in this round: its response has been sent.
            if (control_system.poweroff_requested()) {
                stop(blocked, StopThen::poweroff);
            }
            if (control_system.reboot_requested()) {
                stop(blocked, StopThen::reboot);
            }
            continue;
        }
        // Without the queue nothing wakes for output: a target's pipe is
        // read at least every log_poll_ms while one is open.
        if (log_count > 0u && wait_ms > log_poll_ms) {
            wait_ms = log_poll_ms;
        }
        const timespec timeout = timeout_of(wait_ms);
        siginfo_t information{};
        const int signal_number = sigtimedwait(&blocked, &information, &timeout);
        if (signal_number > 0) {
            take_signal(signal_number, blocked, shim);
        }
        // SIGCHLD: reap. A time-out (EAGAIN) or EINTR: go round; tick does
        // what is due.
        reap_children();
    }
}

}  // namespace stxsupervisor

int main(int argument_count, char** argument_vector) {
    const stxruntime::GenericTimer timer = stxruntime::read_generic_timer();
    const stxruntime::ClockNanoseconds uptime = stxruntime::read_clock(CLOCK_UPTIME);

    const char* argument = argument_count >= 2 ? argument_vector[1] : nullptr;
    const stxsupervisor::RestartCount restart_count = stxsupervisor::parse_restart_count(argument);
    stxsupervisor::restart_count_now = restart_count;

    stxruntime::LineText marker = stxruntime::empty_line();
    stxruntime::append_text(marker, "STXSUPERVISOR start restart_count=");
    if (restart_count.has_value()) {
        stxruntime::append_decimal(marker, *restart_count);
    } else {
        stxruntime::append_text(marker, "unknown");
    }
    stxruntime::append_boot_readings(marker, uptime, timer);
    stxruntime::append_text(marker, "\n");
    stxruntime::write_line(STDOUT_FILENO, marker);

    // SIGUSR1 (terminate) stays pending until run() takes it; the programs
    // and services the supervisor starts unblock every signal before
    // execve (system_actions.cpp).
    sigset_t terminate_request{};
    sigemptyset(&terminate_request);
    sigaddset(&terminate_request, SIGUSR1);
    (void)sigprocmask(SIG_BLOCK, &terminate_request, nullptr);

    const stxsupervisor::ShimRegistration shim = stxsupervisor::register_with_shim();
    stxsupervisor::report_registration(STDOUT_FILENO, shim);
    stxsupervisor::shim_registered = shim.as_registered() != nullptr;
    stxsupervisor::boot_facts_now = stxboot::read_boot_facts(STDOUT_FILENO);

    // The control channels' kqueue exists before the init section, whose
    // start commands spawn the services that get channels. Without it the
    // supervisor runs as before, granting none.
    const std::span<const int> control_signals(stxsupervisor::handled_signals,
                                               sizeof(stxsupervisor::handled_signals) / sizeof(int));
    // Before the init section: the device ruleset it ends with hides
    // /dev/fido from every later open (watchdog_system.h).
    (void)stxsupervisor::watchdog.open(STDOUT_FILENO);
    if (stxsupervisor::control_channels.open(control_signals)) {
        stxsupervisor::service_actions.set_channel_grants(&stxsupervisor::control_channels);
    }

    // The init section runs before run() blocks signals: the executor waits
    // for each program itself (SIGCHLD keeps its default, which discards the
    // signal but not the child's status). A shutdown during the init section
    // ends the supervisor by SIGTERM's default action, without its stop
    // line; stxinit's shutdown goes on regardless.
    stxsupervisor::boot_once(STDOUT_FILENO, restart_count);
    stxsupervisor::run(shim);
}
