// guard_system.cpp: the guarded change's store and actions
// (guard_system.h).

#include "guard_system.h"

#include <cerrno>
#include <span>

#include "../common/console_line.h"
#include "../store/turn_file_system.h"
#include "config/user_config.h"

namespace stxsupervisor {

namespace {

using stxguard::GuardAction;
using stxguard::GuardEvent;
using stxguard::GuardRecord;
using stxguard::GuardState;
using stxguard::GuardStep;
using stxruntime::LineText;

const stxstore::TurnPaths guard_paths{stxguard::guard_directory, {stxguard::guard_path_0, stxguard::guard_path_1}};
const stxstore::TurnPaths user_paths{stxconfig::user_config_directory,
                                     {stxconfig::user_config_path_0, stxconfig::user_config_path_1}};

void report_record(int console, const char* what, const GuardRecord& record) noexcept {
    LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR guard ");
    stxruntime::append_text(line, what);
    stxruntime::append_text(line, " sequence=");
    stxruntime::append_decimal(line, record.sequence);
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
}

void report_failure(int console, const char* what, int error_number) noexcept {
    LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR guard ");
    stxruntime::append_text(line, what);
    stxruntime::append_text(line, " errno=");
    stxruntime::append_decimal(line, static_cast<std::uint64_t>(static_cast<unsigned int>(error_number)));
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
}

}  // namespace

GuardRuntime::GuardRuntime() noexcept
    : stored_(stxguard::no_guard()), running_(0), armed_(false), deadline_ms_(0), guard_buffers_{}, turn_buffers_{} {}

GuardRecord GuardRuntime::load() noexcept {
    const stxstore::TurnState state =
        stxstore::read_turns(guard_paths, stxguard::guard_record_bytes_max,
                             std::span<char>(guard_buffers_[0], sizeof(guard_buffers_[0])),
                             std::span<char>(guard_buffers_[1], sizeof(guard_buffers_[1])));
    // The newest record that parses, then the older; none when neither.
    const std::optional<std::size_t> order[2] = {state.choice.newest, state.choice.older};
    for (const std::optional<std::size_t>& file : order) {
        if (!file.has_value() || !state.turns[*file].has_value()) {
            continue;
        }
        const std::optional<GuardRecord> record = stxguard::parse_guard_record((*state.turns[*file]).body);
        if (record.has_value()) {
            return *record;
        }
    }
    return stxguard::no_guard();
}

bool GuardRuntime::store(int console, const GuardRecord& record) noexcept {
    const stxstore::TurnState state =
        stxstore::read_turns(guard_paths, stxguard::guard_record_bytes_max,
                             std::span<char>(guard_buffers_[0], sizeof(guard_buffers_[0])),
                             std::span<char>(guard_buffers_[1], sizeof(guard_buffers_[1])));
    char text[stxguard::guard_record_bytes_max] = {};
    const std::size_t length =
        stxguard::format_guard_record(record, std::span<char, stxguard::guard_record_bytes_max>(text));
    const stxstore::TurnWriteOutcome outcome =
        stxstore::write_turn(guard_paths, state.choice, std::span<const char>(text, length), 0600u);
    if (outcome.as_written() == nullptr) {
        const stxstore::TurnWriteFailed* const failed = outcome.as_failed();
        report_failure(console, "write failed", failed != nullptr ? (*failed).error_number : ENOSPC);
        return false;
    }
    stored_ = record;
    return true;
}

void GuardRuntime::at_boot(int console, std::uint32_t running_sequence, std::uint64_t now_ms) noexcept {
    running_ = running_sequence;
    stored_ = load();
    const GuardStep step = stxguard::guard_step(stored_, running_, false, GuardEvent::boot);
    if (step.write) {
        (void)store(console, step.record);
    }
    armed_ = step.armed;
    deadline_ms_ = now_ms + stxguard::guard_timeout_ms;
    LineText line = stxruntime::empty_line();
    stxruntime::append_text(line, "STXSUPERVISOR guard state=");
    stxruntime::append_text(line, stxguard::guard_state_name(stored_.state));
    stxruntime::append_text(line, " sequence=");
    stxruntime::append_decimal(line, stored_.sequence);
    stxruntime::append_text(line, " running=");
    stxruntime::append_decimal(line, running_);
    stxruntime::append_text(line, armed_ ? " armed=1\n" : " armed=0\n");
    stxruntime::write_line(console, line);
}

bool GuardRuntime::before_write(int console, std::uint32_t sequence, bool guarded) noexcept {
    stored_ = load();
    if (guarded) {
        const GuardRecord record{GuardState::pending, sequence};
        if (!store(console, record)) {
            return false;
        }
        report_record(console, "pending", record);
        return true;
    }
    if (stored_.state != GuardState::pending || stored_.sequence != sequence) {
        return true;
    }
    const GuardRecord cleared{GuardState::reverted, sequence};
    if (!store(console, cleared)) {
        return false;
    }
    report_record(console, "cleared", cleared);
    return true;
}

bool GuardRuntime::confirm(int console) noexcept {
    const GuardStep step = stxguard::guard_step(stored_, running_, armed_, GuardEvent::confirm);
    if (step.action != GuardAction::confirmed) {
        LineText line = stxruntime::empty_line();
        stxruntime::append_text(line, "STXSUPERVISOR guard confirm refused\n");
        stxruntime::write_line(console, line);
        return false;
    }
    // A confirm that cannot be stored is not a confirm: the deadline stays.
    if (!store(console, step.record)) {
        return false;
    }
    armed_ = step.armed;
    report_record(console, "confirmed", step.record);
    return true;
}

std::optional<std::uint64_t> GuardRuntime::due_ms() const noexcept {
    if (!armed_) {
        return std::nullopt;
    }
    const std::optional<std::uint64_t> result = deadline_ms_;
    return result;
}

bool GuardRuntime::tick(int console, std::uint64_t now_ms) noexcept {
    if (!armed_ || now_ms < deadline_ms_) {
        return false;
    }
    const GuardStep step = stxguard::guard_step(stored_, running_, armed_, GuardEvent::deadline);
    armed_ = step.armed;
    if (step.action != GuardAction::revert) {
        return false;
    }
    // The record leaves pending first: a power loss after this line and
    // before the turn below leaves the change running with no rollback
    // pending, which the next confirm cannot change; the operator then sees
    // "reverted" with the change still in place and writes again. The other
    // order could roll back twice.
    if (!store(console, step.record)) {
        return false;
    }
    const stxstore::TurnState state =
        stxstore::read_turns(user_paths, stxconfig::config_size_max,
                             std::span<char>(turn_buffers_[0], sizeof(turn_buffers_[0])),
                             std::span<char>(turn_buffers_[1], sizeof(turn_buffers_[1])));
    // The turn before the change: the older file's, when the newest is the
    // change; otherwise (a later write overwrote it, or there is none) the
    // factory configuration alone, which always keeps DHCP and SSH.
    std::span<const char> previous = stxguard::factory_text_view();
    const char* to = "factory";
    if (state.choice.newest.has_value() && state.choice.older.has_value() &&
        state.turns[*state.choice.newest].has_value() && state.turns[*state.choice.older].has_value() &&
        (*state.turns[*state.choice.newest]).sequence == step.record.sequence) {
        previous = (*state.turns[*state.choice.older]).body;
        to = "previous";
    }
    const stxstore::TurnWriteOutcome outcome = stxstore::write_turn(user_paths, state.choice, previous, 0600u);
    const stxstore::TurnWritten* const written = outcome.as_written();
    LineText line = stxruntime::empty_line();
    if (written == nullptr) {
        stxruntime::append_text(line, "STXSUPERVISOR guard revert failed step=write-turn\n");
        stxruntime::write_line(console, line);
        return false;
    }
    stxruntime::append_text(line, "STXSUPERVISOR guard revert sequence=");
    stxruntime::append_decimal(line, step.record.sequence);
    stxruntime::append_text(line, " to=");
    stxruntime::append_text(line, to);
    stxruntime::append_text(line, " written=");
    stxruntime::append_decimal(line, (*written).sequence);
    stxruntime::append_text(line, "\n");
    stxruntime::write_line(console, line);
    return true;
}

}  // namespace stxsupervisor
