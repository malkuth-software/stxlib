// guard_system.h: the guarded configuration change on the unit
// (config/network_guard.h decides; this file stores and acts).
//
// System calls: those of store/turn_file_system.h (open, read, write,
// fsync, close, mkdir) on the user partition.
//
// Console lines:
//   STXSUPERVISOR guard state=<none|pending|confirmed|reverted> sequence=<n> running=<n> armed=<0|1>
//   STXSUPERVISOR guard pending sequence=<n> | guard cleared sequence=<n>
//   STXSUPERVISOR guard confirmed sequence=<n> | guard confirm refused
//   STXSUPERVISOR guard revert sequence=<n> to=<previous|factory> written=<n> | guard revert failed step=<s>
//   STXSUPERVISOR guard write failed errno=<n>

#ifndef STXLIB_RUNTIME_SUPERVISOR_GUARD_SYSTEM_H
#define STXLIB_RUNTIME_SUPERVISOR_GUARD_SYSTEM_H

#include <cstdint>
#include <optional>

#include "../store/turn_file.h"
#include "config/network_guard.h"

namespace stxsupervisor {

// Large (two turn files of the user configuration): static storage.
class GuardRuntime {
public:
    GuardRuntime() noexcept;
    GuardRuntime(const GuardRuntime&) = delete;
    GuardRuntime& operator=(const GuardRuntime&) = delete;

    // After the init section of the boot's first supervisor start:
    // running_sequence is the user turn the boot runs (0 for none). Reads
    // the stored record and takes the boot step.
    void at_boot(int console, std::uint32_t running_sequence, std::uint64_t now_ms) noexcept;
    // Before user turn `sequence` is written (SystemControl's
    // write_user_config): guarded, the sequence is recorded pending;
    // unguarded, a pending record naming that sequence is cleared (stored
    // reverted). False when the record could not be stored: the turn must
    // then not be written.
    [[nodiscard]] bool before_write(int console, std::uint32_t sequence, bool guarded) noexcept;
    // A confirm: true when it stopped a rollback.
    [[nodiscard]] bool confirm(int console) noexcept;
    // When the rollback is due, while armed.
    [[nodiscard]] std::optional<std::uint64_t> due_ms() const noexcept;
    // At or after the deadline: the record becomes reverted, then the turn
    // before the change (or the factory configuration alone) is written as
    // a new turn. True when the supervisor must now reboot.
    [[nodiscard]] bool tick(int console, std::uint64_t now_ms) noexcept;

private:
    [[nodiscard]] bool store(int console, const stxguard::GuardRecord& record) noexcept;
    [[nodiscard]] stxguard::GuardRecord load() noexcept;

    stxguard::GuardRecord stored_;
    std::uint32_t running_;
    bool armed_;
    std::uint64_t deadline_ms_;
    char guard_buffers_[2][stxstore::turn_header_bytes_max + stxguard::guard_record_bytes_max + 1u];
    char turn_buffers_[2][stxstore::turn_file_bytes_max + 1u];
};

}  // namespace stxsupervisor

#endif  // STXLIB_RUNTIME_SUPERVISOR_GUARD_SYSTEM_H
