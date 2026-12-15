// test_network_guard.cpp: host tests of the guarded configuration change
// (config/network_guard.h), by class.
//
// - The record's text: every state with sequences at the bounds round
//   trips; every single-byte change and every truncation of a canonical
//   text is refused or parses to a canonical text (format of the parsed
//   record gives back the same bytes).
// - The steps, exhaustively: every stored record drawn from
//   {none} and {pending, confirmed, reverted} x {1, 2, 3}, every running
//   sequence in {0, 1, 2, 3}, and every sequence of up to 6 events, each a
//   boot (with any running sequence), a confirm, a deadline or a power cut
//   (the stored record survives, the boot's armed state does not). The
//   model carries the stored record between steps as the store would.
//   Properties:
//     1. a revert happens only for a pending change that this boot runs
//        and that was armed by this boot;
//     2. a confirmed change is never reverted: after a confirmed step no
//        later revert names its sequence;
//     3. at most one revert per pending sequence, power cuts included;
//     4. liveness: a pending change that is running, after a boot and a
//        deadline with no confirm between, is reverted (a change that loses
//        connectivity always rolls back);
//     5. a pending record whose change is not running leaves pending at the
//        boot, without a revert (nothing to roll back);
//     6. a confirm is answered confirmed exactly when it would stop a
//        revert, and refused otherwise.
// - The factory reset's text parses and keeps the user rules against a
//   factory configuration with services and targets (a factory reset is
//   checked as any write, and must never be refused).
// - The watchdog's wait bound (watchdog_plan.h): the loop never waits
//   longer than the pat interval while armed, and the interval leaves a
//   margin under the timeout.

#include <cstdint>
#include <cstdio>

#include "../boot_config.h"
#include "../network_guard.h"
#include "../user_config.h"
#include "../../watchdog_plan.h"
#include "test_support.h"

namespace {

using stxguard::GuardAction;
using stxguard::GuardEvent;
using stxguard::GuardRecord;
using stxguard::GuardState;
using stxguard::GuardStep;
using stxtest::check;

bool same_record(const GuardRecord& left, const GuardRecord& right) noexcept {
    return left.state == right.state && left.sequence == right.sequence;
}

void test_text() noexcept {
    const std::uint32_t sequences[] = {1u, 9u, 10u, 4294967295u};
    for (std::uint8_t code = 0; code <= stxguard::guard_state_last; code += 1) {
        const GuardState state = static_cast<GuardState>(code);
        for (const std::uint32_t chosen : sequences) {
            const std::uint32_t sequence = state == GuardState::none ? 0u : chosen;
            const GuardRecord record{state, sequence};
            char buffer[stxguard::guard_record_bytes_max] = {};
            const std::span<char, stxguard::guard_record_bytes_max> out(buffer);
            const std::size_t length = stxguard::format_guard_record(record, out);
            const std::span<const char> text(buffer, length);
            const std::optional<GuardRecord> parsed = stxguard::parse_guard_record(text);
            check(parsed.has_value() && same_record(*parsed, record), "guard text", "round trip");
            for (std::size_t cut = 0; cut < length; cut += 1) {
                check(!stxguard::parse_guard_record(std::span<const char>(buffer, cut)).has_value(), "guard text",
                      "truncation refused");
            }
            for (std::size_t position = 0; position < length; position += 1) {
                const char kept = buffer[position];
                for (int value = 0; value < 256; value += 1) {
                    buffer[position] = static_cast<char>(value);
                    const std::optional<GuardRecord> changed = stxguard::parse_guard_record(text);
                    if (changed.has_value()) {
                        char again[stxguard::guard_record_bytes_max] = {};
                        const std::span<char, stxguard::guard_record_bytes_max> again_out(again);
                        const std::size_t again_length = stxguard::format_guard_record(*changed, again_out);
                        bool equal = again_length == length;
                        for (std::size_t index = 0; equal && index < length; index += 1) {
                            equal = again[index] == buffer[index];
                        }
                        check(equal, "guard text", "an accepted change is canonical");
                    }
                }
                buffer[position] = kept;
            }
            if (state == GuardState::none) {
                break;
            }
        }
    }
    check(!stxguard::parse_guard_record(stxtest::text_of("stx-guard 1\nstate pending\nsequence 0\n")).has_value(),
          "guard text", "pending without a turn refused");
    check(!stxguard::parse_guard_record(stxtest::text_of("stx-guard 1\nstate none\nsequence 1\n")).has_value(),
          "guard text", "none with a turn refused");
}

// One event of a sequence: 0..3 boot with running sequence 0..3, 4
// confirm, 5 deadline, 6 a power cut.
constexpr int event_kinds = 7;
constexpr int sequence_length_max = 6;
constexpr std::uint32_t sequences_max = 3;

struct Model {
    GuardRecord stored;
    bool armed;
    bool booted;
    std::uint32_t running;
    // Reverts per sequence (index 1..3); the last confirmed sequence.
    int reverts[sequences_max + 1];
    bool confirmed[sequences_max + 1];
    // Since the last boot: whether a confirm stopped the deadline.
    bool confirmed_this_boot;
};

std::size_t sequences_checked = 0;

void run_events(const Model& start, int depth) noexcept {
    if (depth == sequence_length_max) {
        sequences_checked += 1;
        return;
    }
    for (int kind = 0; kind < event_kinds; kind += 1) {
        Model model = start;
        if (kind == 6) {
            // A power cut: the store keeps its record; the boot is gone.
            model.armed = false;
            model.booted = false;
            run_events(model, depth + 1);
            continue;
        }
        if (kind <= 3) {
            model.running = static_cast<std::uint32_t>(kind);
            model.armed = false;
            model.booted = true;
            model.confirmed_this_boot = false;
        } else if (!model.booted) {
            // Confirm and deadline come only after a boot event.
            continue;
        }
        const GuardEvent event = kind <= 3 ? GuardEvent::boot : (kind == 4 ? GuardEvent::confirm : GuardEvent::deadline);
        const GuardRecord before = model.stored;
        const bool was_armed = model.armed;
        const GuardStep step = stxguard::guard_step(model.stored, model.running, model.armed, event);
        const bool pending_running = before.state == GuardState::pending && before.sequence == model.running;
        if (step.action == GuardAction::revert) {
            check(pending_running && was_armed, "guard steps", "1: a revert only of an armed running change");
            check(!model.confirmed[before.sequence], "guard steps", "2: a confirmed change is never reverted");
            model.reverts[before.sequence] += 1;
            check(model.reverts[before.sequence] <= 1, "guard steps", "3: at most one revert per change");
            check(step.write && step.record.state == GuardState::reverted, "guard steps",
                  "the record leaves pending before the revert");
        }
        if (event == GuardEvent::deadline && was_armed && pending_running && !model.confirmed_this_boot) {
            check(step.action == GuardAction::revert, "guard steps", "4: an unconfirmed running change rolls back");
        }
        if (event == GuardEvent::boot && before.state == GuardState::pending && !pending_running) {
            check(step.write && step.record.state == GuardState::reverted && step.action == GuardAction::none,
                  "guard steps", "5: a change not running leaves pending without a revert");
        }
        if (event == GuardEvent::confirm) {
            const bool would_stop = was_armed && pending_running;
            check(step.action == (would_stop ? GuardAction::confirmed : GuardAction::refused), "guard steps",
                  "6: a confirm is answered by whether it stops a revert");
            if (would_stop) {
                model.confirmed[before.sequence] = true;
                model.confirmed_this_boot = true;
            }
        }
        if (step.write) {
            model.stored = step.record;
        }
        model.armed = step.armed;
        run_events(model, depth + 1);
    }
}

void test_steps() noexcept {
    for (std::uint8_t code = 0; code <= stxguard::guard_state_last; code += 1) {
        const GuardState state = static_cast<GuardState>(code);
        for (std::uint32_t sequence = 1; sequence <= sequences_max; sequence += 1) {
            Model model{};
            model.stored = GuardRecord{state, state == GuardState::none ? 0u : sequence};
            if (state == GuardState::confirmed) {
                model.confirmed[sequence] = true;
            }
            if (state == GuardState::reverted) {
                model.reverts[sequence] = 1;
            }
            run_events(model, 0);
            if (state == GuardState::none) {
                break;
            }
        }
    }
    std::printf("guard steps: %zu event sequences\n", sequences_checked);
}

// Large: static storage.
stxconfig::BootConfig factory_config;
stxconfig::BootConfig user_config;

void test_factory_text() noexcept {
    const char* const factory =
        "[system]\nhostname = stxlib-pi4\n\n[service-stxnet]\ncommand = /sbin/stxnet\n\n"
        "[service-sshd]\ncommand = /usr/sbin/sshd -D\n";
    check(stxconfig::parse_boot_config(stxtest::text_of(factory), factory_config).as_failure() == nullptr,
          "factory text", "factory configuration parses");
    check(stxconfig::parse_boot_config(stxguard::factory_text_view(), user_config).as_failure() == nullptr,
          "factory text", "the reset text parses");
    check(!stxconfig::check_user_config(user_config, factory_config).has_value(), "factory text",
          "the reset text keeps the user rules");
    check(user_config.service_count() == 0u, "factory text", "the reset text adds no service");
}

void test_watchdog_bound() noexcept {
    const std::uint64_t waits[] = {0u, 1u, stxwatchdog::pat_interval_ms - 1u, stxwatchdog::pat_interval_ms,
                                   stxwatchdog::pat_interval_ms + 1u, 3600000u};
    for (const std::uint64_t wait : waits) {
        const std::uint64_t armed = stxwatchdog::bounded_wait_ms(wait, true);
        const std::uint64_t idle = stxwatchdog::bounded_wait_ms(wait, false);
        check(armed <= stxwatchdog::pat_interval_ms && armed <= wait, "watchdog", "armed waits are bounded");
        check(idle == wait, "watchdog", "an unarmed wait is unchanged");
    }
    // Three missed pats still leave the unit up; a stall longer than the
    // timeout resets it.
    check(stxwatchdog::pat_interval_ms * 3u < stxwatchdog::timeout_ms, "watchdog", "margin under the timeout");
}

}  // namespace

int main() {
    test_text();
    test_steps();
    test_factory_text();
    test_watchdog_bound();
    return stxtest::finish("test_network_guard");
}
