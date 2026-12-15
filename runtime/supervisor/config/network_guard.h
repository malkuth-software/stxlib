// network_guard.h: a guarded configuration change, rolled back unless it is
// confirmed (the test host's remote configuration, appliance/C2_DESIGN.md,
// "Remote operation"; the owner's rule, 2026-12-15: a change that loses
// connectivity rolls back after a timeout unless it is confirmed, as router
// firmware does).
//
// A user configuration takes effect at the next boot (user_config.h). A
// guarded write (control command config_write_guarded, stxctl commit)
// writes the turn as config_write does and then records it as pending in
// the guard store, two turn files of their own on the user partition
// (guard_paths). At each boot the supervisor reads the record and the
// sequence of the user turn the boot runs (config_merge.h's choice):
//
//   - pending P, the boot runs P: the change is armed. A confirm (control
//     command config_confirm) before guard_timeout_ms after the init
//     section records it confirmed. At the deadline, unconfirmed, the
//     record becomes reverted and the supervisor writes the turn before P
//     again (or the factory configuration alone when P was the first) as a
//     new turn, then reboots: the configuration that was reachable comes
//     back.
//   - pending P, the boot runs another turn (P was torn, refused, or a
//     failsafe boot read none): P is not running, so there is nothing to
//     roll back; the record becomes reverted.
//   - anything else: nothing.
//
// A power loss at any point leaves the old record or the new one (turn
// files), and every step is decided again from the stored record at the
// next boot, so a lost confirm or a lost revert is redone, never doubled:
// a revert is written only from a pending record, and the record leaves
// pending before the reverting turn is written.
//
// Pure code: no system call, no allocation. The host tests
// (test/test_network_guard.cpp) run every stored record against every
// event sequence up to length 6.

#ifndef STXLIB_RUNTIME_SUPERVISOR_CONFIG_NETWORK_GUARD_H
#define STXLIB_RUNTIME_SUPERVISOR_CONFIG_NETWORK_GUARD_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace stxguard {

// The guard store's two turn files, beside the user configuration's.
constexpr const char* guard_directory = "/user/stx";
constexpr const char* guard_path_0 = "/user/stx/guard.0";
constexpr const char* guard_path_1 = "/user/stx/guard.1";
// From the end of the init section to the rollback: five minutes, time for
// the NUC or the owner to reach the unit and confirm.
constexpr std::uint64_t guard_timeout_ms = 300000;
// The user configuration a factory reset and a rollback with no earlier
// turn write: a comment alone, so the factory configuration runs alone
// (config_merge.h) and its DHCP and sshd come up (stxctl factory; the
// control command config_factory).
constexpr char factory_text[] = "# stxctl factory: the factory configuration alone\n";
[[nodiscard]] constexpr std::span<const char> factory_text_view() noexcept {
    return std::span<const char>(factory_text, sizeof(factory_text) - 1u);
}
// "stx-guard 1\nstate <word>\nsequence <10 digits>\n".
constexpr std::size_t guard_record_bytes_max = 64;

enum class GuardState : std::uint8_t {
    none = 0,
    pending = 1,
    confirmed = 2,
    reverted = 3,
};
constexpr std::uint8_t guard_state_last = 3;

[[nodiscard]] const char* guard_state_name(GuardState state) noexcept;

struct GuardRecord {
    GuardState state;
    // The user configuration turn the record is about; 0 with none.
    std::uint32_t sequence;
};

[[nodiscard]] constexpr GuardRecord no_guard() noexcept { return GuardRecord{GuardState::none, 0}; }

// The record's canonical text into out; returns its length.
[[nodiscard]] std::size_t format_guard_record(const GuardRecord& record,
                                              std::span<char, guard_record_bytes_max> out) noexcept;
// The record a text holds, or nothing when it is not the canonical text of
// one (a pending, confirmed or reverted record names a sequence of 1 or
// more; none names 0).
[[nodiscard]] std::optional<GuardRecord> parse_guard_record(std::span<const char> text) noexcept;

enum class GuardEvent : std::uint8_t {
    // The init section is done; running_sequence is the user turn this
    // boot runs, 0 for none (factory configuration alone, or failsafe).
    boot = 0,
    confirm = 1,
    deadline = 2,
};

enum class GuardAction : std::uint8_t {
    none = 0,
    // Start the deadline (guard_timeout_ms from now).
    arm = 1,
    // Answer the confirm: done.
    confirmed = 2,
    // Answer the confirm: nothing pending runs (status unavailable).
    refused = 3,
    // Write the turn before the record's sequence again, then reboot.
    revert = 4,
};

struct GuardStep {
    // The record to store when write is true (before the action is
    // carried out).
    GuardRecord record;
    bool write;
    GuardAction action;
    // Whether the deadline is armed after the step.
    bool armed;
};

// One event against the stored record. armed: the deadline was armed by
// this boot's boot event (false before it).
[[nodiscard]] GuardStep guard_step(const GuardRecord& stored, std::uint32_t running_sequence, bool armed,
                                   GuardEvent event) noexcept;

}  // namespace stxguard

#endif  // STXLIB_RUNTIME_SUPERVISOR_CONFIG_NETWORK_GUARD_H
