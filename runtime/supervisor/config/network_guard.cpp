// network_guard.cpp: the guarded change's record and its steps
// (network_guard.h). Pure code.

#include "network_guard.h"

namespace stxguard {

namespace {

constexpr const char* header_line = "stx-guard 1\n";

void put_text(std::span<char, guard_record_bytes_max> out, std::size_t& at, const char* text) noexcept {
    for (std::size_t index = 0; text[index] != '\0' && at < out.size(); index += 1) {
        out[at] = text[index];
        at += 1;
    }
}

void put_decimal(std::span<char, guard_record_bytes_max> out, std::size_t& at, std::uint32_t value) noexcept {
    char digits[10] = {};
    std::size_t count = 0;
    do {
        digits[count] = static_cast<char>('0' + value % 10u);
        value /= 10u;
        count += 1;
    } while (value != 0u && count < sizeof(digits));
    while (count > 0u && at < out.size()) {
        count -= 1;
        out[at] = digits[count];
        at += 1;
    }
}

// Whether text at at starts with word; at moves past it when it does.
[[nodiscard]] bool take(std::span<const char> text, std::size_t& at, const char* word) noexcept {
    std::size_t index = 0;
    while (word[index] != '\0') {
        if (at + index >= text.size() || text[at + index] != word[index]) {
            return false;
        }
        index += 1;
    }
    at += index;
    return true;
}

// A canonical decimal (no leading zero, at most 10 digits, within 32 bits)
// ending at a line feed, which is taken too.
[[nodiscard]] std::optional<std::uint32_t> take_decimal_line(std::span<const char> text, std::size_t& at) noexcept {
    const std::size_t start = at;
    std::uint64_t value = 0;
    while (at < text.size() && text[at] >= '0' && text[at] <= '9' && at - start < 10u) {
        value = value * 10u + static_cast<std::uint64_t>(text[at] - '0');
        at += 1;
    }
    const std::size_t digits = at - start;
    if (digits == 0u || (digits > 1u && text[start] == '0') || value > 0xffffffffu) {
        return std::nullopt;
    }
    if (at >= text.size() || text[at] != '\n') {
        return std::nullopt;
    }
    at += 1;
    const std::optional<std::uint32_t> result = static_cast<std::uint32_t>(value);
    return result;
}

}  // namespace

const char* guard_state_name(GuardState state) noexcept {
    switch (state) {
    case GuardState::none: return "none";
    case GuardState::pending: return "pending";
    case GuardState::confirmed: return "confirmed";
    case GuardState::reverted: return "reverted";
    default: break;
    }
    // Fallback: a value outside the enumeration.
    return "unknown";
}

std::size_t format_guard_record(const GuardRecord& record, std::span<char, guard_record_bytes_max> out) noexcept {
    std::size_t at = 0;
    put_text(out, at, header_line);
    put_text(out, at, "state ");
    put_text(out, at, guard_state_name(record.state));
    put_text(out, at, "\nsequence ");
    put_decimal(out, at, record.sequence);
    put_text(out, at, "\n");
    return at;
}

std::optional<GuardRecord> parse_guard_record(std::span<const char> text) noexcept {
    std::size_t at = 0;
    if (!take(text, at, header_line) || !take(text, at, "state ")) {
        return std::nullopt;
    }
    std::optional<GuardState> state;
    for (std::uint8_t code = 0; code <= guard_state_last && !state.has_value(); code += 1) {
        const GuardState candidate = static_cast<GuardState>(code);
        std::size_t probe = at;
        if (take(text, probe, guard_state_name(candidate)) && take(text, probe, "\nsequence ")) {
            state = candidate;
            at = probe;
        }
    }
    if (!state.has_value()) {
        return std::nullopt;
    }
    const std::optional<std::uint32_t> sequence = take_decimal_line(text, at);
    if (!sequence.has_value() || at != text.size()) {
        return std::nullopt;
    }
    const bool names_turn = *state != GuardState::none;
    if (names_turn != (*sequence != 0u)) {
        return std::nullopt;
    }
    const std::optional<GuardRecord> result = GuardRecord{*state, *sequence};
    return result;
}

GuardStep guard_step(const GuardRecord& stored, std::uint32_t running_sequence, bool armed,
                     GuardEvent event) noexcept {
    const bool pending = stored.state == GuardState::pending;
    const bool running = pending && running_sequence == stored.sequence;
    GuardStep step{stored, false, GuardAction::none, armed};
    switch (event) {
    case GuardEvent::boot:
        // A boot event starts this boot's view: nothing is armed before it.
        step.armed = false;
        if (running) {
            step.action = GuardAction::arm;
            step.armed = true;
        } else if (pending) {
            step.record = GuardRecord{GuardState::reverted, stored.sequence};
            step.write = true;
        }
        return step;
    case GuardEvent::confirm:
        if (armed && running) {
            step.record = GuardRecord{GuardState::confirmed, stored.sequence};
            step.write = true;
            step.action = GuardAction::confirmed;
            step.armed = false;
        } else {
            step.action = GuardAction::refused;
        }
        return step;
    case GuardEvent::deadline:
        if (armed && running) {
            step.record = GuardRecord{GuardState::reverted, stored.sequence};
            step.write = true;
            step.action = GuardAction::revert;
            step.armed = false;
        }
        return step;
    default:
        break;
    }
    // Fallback: an event outside the enumeration changes nothing.
    return step;
}

}  // namespace stxguard
