// Every cell of the I/O layer's five state tables (docs/dev/io_layer.md,
// section 13), driven on the machines in src/core/io/io_machines.hpp. Each
// table below is the spec's, transcribed row by row: a state name is the
// state the event moves the machine to (Step::moved), "i" ignored, "O"
// owed, "V" violation (state unchanged in all three). Each machine is
// brought to each state by a path of moved events, then given each event.

#include "core/io/io_machines.hpp"
#include "core/io/io_state.hpp"
#include "stxlib/casts.hpp"
#include "stxlib/detail/poison.hpp"

#include "test_support.hpp"

#include <cstdio>
#include <cstring>

namespace {

using stxlib::u32;
using stxlib::u8;
using stxlib::usize;
using stxlib::io::detail::Lane;
using stxlib::io::detail::ListenerMachine;
using stxlib::io::detail::ReceiveDirection;
using stxlib::io::detail::SendDirection;
using stxlib::io::detail::Step;
using stxlib::io::detail::StreamLife;

template <typename Machine>
using Event = Step (Machine::*)() noexcept;

// A path's events, ended by `end`.
constexpr u8 end = 0xff;
constexpr usize path_length = 4;

template <typename Machine>
Machine reach(const Event<Machine>* const events, const u8 (&path)[path_length]) {
    Machine machine;
    for (usize index = 0; index < path_length && path[index] != end; ++index) {
        const Step step = (machine.*events[path[index]])();
        CHECK(step == Step::moved);
    }
    return machine;
}

// The state a cell names, or -1 for i, O and V.
template <usize States>
int state_index(const char* const cell, const char* const (&states)[States]) {
    for (usize index = 0; index < States; ++index) {
        if (std::strcmp(cell, states[index]) == 0) return static_cast<int>(index);
    }
    return -1;
}

template <typename Machine, usize Events, usize States>
void check_table(const char* const machine_name, const Event<Machine> (&events)[Events],
                 const char* const (&event_names)[Events], const char* const (&states)[States],
                 const u8 (&paths)[States][path_length], const char* const (&cells)[Events][States]) {
    // Each path reaches its state (the enum's order is the table's).
    for (usize state = 0; state < States; ++state) {
        const Machine machine = reach<Machine>(events, paths[state]);
        CHECK(static_cast<usize>(machine.state()) == state);
    }
    usize checked = 0;
    for (usize event = 0; event < Events; ++event) {
        for (usize state = 0; state < States; ++state) {
            Machine machine = reach<Machine>(events, paths[state]);
            const Step step = (machine.*events[event])();
            const usize after = static_cast<usize>(machine.state());
            const char* const cell = cells[event][state];
            const int target = state_index(cell, states);
            bool matches = false;
            if (target >= 0) {
                matches = step == Step::moved && after == static_cast<usize>(target);
            } else if (std::strcmp(cell, "i") == 0) {
                matches = step == Step::ignored && after == state;
            } else if (std::strcmp(cell, "O") == 0) {
                matches = step == Step::owed && after == state;
            } else if (std::strcmp(cell, "V") == 0) {
                matches = step == Step::violation && after == state;
            }
            if (!matches) {
                std::fprintf(stderr, "%s: event %s in state %s: expected %s\n", machine_name, event_names[event],
                             states[state], cell);
            }
            CHECK(matches);
            checked += 1;
        }
    }
    CHECK(checked == Events * States);
}

void stream_life() {
    const Event<StreamLife> events[] = {&StreamLife::adopt, &StreamLife::request_close, &StreamLife::closed,
                                        &StreamLife::debt_paid, &StreamLife::exhausted};
    const char* const event_names[] = {"adopt", "request_close", "closed", "debt_paid", "exhausted"};
    const char* const states[] = {"free", "open", "closing", "debt_owed", "retired"};
    const u8 paths[][path_length] = {
        {end, end, end, end}, {0, end, end, end}, {0, 1, end, end}, {0, 1, 2, end}, {0, 1, 2, 4},
    };
    const char* const cells[][5] = {
        {"open", "V", "V", "V", "V"},
        {"i", "closing", "i", "i", "i"},
        {"V", "V", "debt_owed", "V", "V"},
        {"V", "V", "V", "free", "V"},
        {"V", "V", "V", "retired", "V"},
    };
    check_table<StreamLife>("StreamLife", events, event_names, states, paths, cells);
}

void receive_direction() {
    const Event<ReceiveDirection> events[] = {
        &ReceiveDirection::start,          &ReceiveDirection::edge,          &ReceiveDirection::would_block,
        &ReceiveDirection::window_full,    &ReceiveDirection::room_returned, &ReceiveDirection::probe_issued,
        &ReceiveDirection::read_pended,    &ReceiveDirection::lent_completed, &ReceiveDirection::peer_ended,
        &ReceiveDirection::host_failed,    &ReceiveDirection::close,         &ReceiveDirection::cancel_lent,
        &ReceiveDirection::lent_returned};
    const char* const event_names[] = {"start",       "edge",           "would_block", "window_full", "room_returned",
                                       "probe_issued", "read_pended",   "lent_completed", "peer_ended", "host_failed",
                                       "close",       "cancel_lent",    "lent_returned"};
    const char* const states[] = {"closed",    "armed",      "ready", "full",  "probe_lent",
                                  "read_lent", "cancelling", "ended", "failed"};
    const u8 paths[][path_length] = {
        {end, end, end, end}, {0, 2, end, end},  {0, end, end, end}, {0, 3, end, end}, {0, 5, end, end},
        {0, 6, end, end},     {0, 5, 11, end},   {0, 8, end, end},   {0, 9, end, end},
    };
    const char* const cells[][9] = {
        {"ready", "V", "V", "V", "V", "V", "V", "V", "V"},
        {"i", "ready", "ready", "i", "V", "V", "i", "i", "i"},
        {"V", "V", "armed", "V", "V", "V", "V", "V", "V"},
        {"V", "V", "full", "V", "V", "V", "V", "V", "V"},
        {"i", "i", "i", "ready", "i", "i", "i", "i", "i"},
        {"V", "V", "probe_lent", "V", "V", "V", "V", "V", "V"},
        {"V", "V", "read_lent", "V", "V", "V", "V", "V", "V"},
        {"V", "V", "V", "V", "ready", "ready", "V", "V", "V"},
        {"V", "V", "ended", "V", "ended", "ended", "V", "V", "V"},
        {"V", "V", "failed", "V", "failed", "failed", "V", "V", "V"},
        {"i", "closed", "closed", "closed", "O", "O", "i", "closed", "closed"},
        {"V", "V", "V", "V", "cancelling", "cancelling", "V", "V", "V"},
        {"V", "V", "V", "V", "V", "V", "closed", "V", "V"},
    };
    check_table<ReceiveDirection>("ReceiveDirection", events, event_names, states, paths, cells);
}

void send_direction() {
    const Event<SendDirection> events[] = {
        &SendDirection::start,       &SendDirection::published,      &SendDirection::edge,
        &SendDirection::drained,     &SendDirection::would_block,    &SendDirection::write_pended,
        &SendDirection::lent_completed, &SendDirection::peer_gone,   &SendDirection::host_failed,
        &SendDirection::close,       &SendDirection::cancel_lent,    &SendDirection::lent_returned};
    const char* const event_names[] = {"start",         "published", "edge",        "drained",
                                       "would_block",   "write_pended", "lent_completed", "peer_gone",
                                       "host_failed",   "close",     "cancel_lent", "lent_returned"};
    const char* const states[] = {"closed",     "idle",       "pending", "blocked",
                                  "write_lent", "cancelling", "ended",   "failed"};
    const u8 paths[][path_length] = {
        {end, end, end, end}, {0, end, end, end}, {0, 1, end, end}, {0, 1, 4, end},
        {0, 1, 5, end},       {0, 1, 5, 10},      {0, 1, 7, end},   {0, 1, 8, end},
    };
    const char* const cells[][8] = {
        {"idle", "V", "V", "V", "V", "V", "V", "V"},
        {"i", "pending", "i", "i", "i", "i", "i", "i"},
        {"i", "i", "i", "pending", "i", "i", "i", "i"},
        {"V", "V", "idle", "V", "V", "V", "V", "V"},
        {"V", "V", "blocked", "V", "V", "V", "V", "V"},
        {"V", "V", "write_lent", "V", "V", "V", "V", "V"},
        {"V", "V", "V", "V", "pending", "V", "V", "V"},
        {"V", "V", "ended", "V", "ended", "V", "V", "V"},
        {"V", "V", "failed", "V", "failed", "V", "V", "V"},
        {"i", "closed", "closed", "closed", "O", "i", "closed", "closed"},
        {"V", "V", "V", "V", "cancelling", "V", "V", "V"},
        {"V", "V", "V", "V", "V", "closed", "V", "V"},
    };
    check_table<SendDirection>("SendDirection", events, event_names, states, paths, cells);
}

void lane() {
    const Event<Lane> events[] = {&Lane::claim, &Lane::publish, &Lane::release_unused, &Lane::lend,
                                  &Lane::returned, &Lane::written, &Lane::discard};
    const char* const event_names[] = {"claim", "publish", "release_unused", "lend", "returned", "written", "discard"};
    const char* const states[] = {"free", "claimed", "published", "lent"};
    const u8 paths[][path_length] = {{end, end, end, end}, {0, end, end, end}, {0, 1, end, end}, {0, 1, 3, end}};
    const char* const cells[][4] = {
        {"claimed", "V", "V", "V"},
        {"V", "published", "V", "V"},
        {"V", "free", "V", "V"},
        {"V", "V", "lent", "V"},
        {"V", "V", "V", "published"},
        {"V", "V", "free", "V"},
        {"V", "V", "free", "V"},
    };
    check_table<Lane>("Lane", events, event_names, states, paths, cells);
}

void listener() {
    const Event<ListenerMachine> events[] = {
        &ListenerMachine::start,       &ListenerMachine::accept_issued, &ListenerMachine::accept_completed,
        &ListenerMachine::host_failed, &ListenerMachine::close,         &ListenerMachine::cancel_lent,
        &ListenerMachine::lent_returned};
    const char* const event_names[] = {"start", "accept_issued", "accept_completed", "host_failed",
                                       "close", "cancel_lent",   "lent_returned"};
    const char* const states[] = {"closed", "listening", "accept_lent", "cancelling", "failed"};
    const u8 paths[][path_length] = {
        {end, end, end, end}, {0, end, end, end}, {0, 1, end, end}, {0, 1, 5, end}, {0, 3, end, end},
    };
    const char* const cells[][5] = {
        {"listening", "V", "V", "V", "V"},
        {"V", "accept_lent", "V", "V", "V"},
        {"V", "V", "listening", "V", "V"},
        {"V", "failed", "failed", "V", "V"},
        {"i", "closed", "O", "i", "closed"},
        {"V", "V", "cancelling", "V", "V"},
        {"V", "V", "V", "closed", "V"},
    };
    check_table<ListenerMachine>("ListenerMachine", events, event_names, states, paths, cells);
}

// The machines cycle: a stream slot's life comes back to free and a lane to
// free, so a slot and a lane serve again.
void cycles() {
    StreamLife life;
    CHECK(life.adopt() == Step::moved && life.request_close() == Step::moved && life.closed() == Step::moved &&
          life.debt_paid() == Step::moved);
    CHECK(life.state() == stxlib::io::LifeState::free);
    CHECK(life.adopt() == Step::moved);
    Lane one;
    CHECK(one.claim() == Step::moved && one.publish() == Step::moved && one.lend() == Step::moved &&
          one.returned() == Step::moved && one.written() == Step::moved);
    CHECK(one.state() == stxlib::io::detail::LaneState::free);
    CHECK(one.claim() == Step::moved && one.release_unused() == Step::moved && one.claim() == Step::moved);
    ReceiveDirection receive;
    CHECK(receive.start() == Step::moved && receive.read_pended() == Step::moved && receive.close() == Step::owed &&
          receive.cancel_lent() == Step::moved && receive.lent_returned() == Step::moved);
    CHECK(receive.state() == stxlib::io::ReceiveState::closed);
    CHECK(receive.start() == Step::moved);
}

} // namespace

// The released-slot poisoning (io_state.hpp, sanitizer audit 2026-12-10,
// finding 9's class): a released record's waiter fields are poisoned, the
// fields other threads and late completions read for any slot stay
// readable, and taking the slot opens every byte. A field added to the
// waiter section is covered by its range. AddressSanitizer builds only.
void released_stream_poisoning() {
    using stxlib::detail::address_poisoned;
    if (!stxlib::detail::poisoning) {
        std::puts("released stream poisoning: skipped, no AddressSanitizer");
        return;
    }
    stxlib::io::StreamRecord record{};
    stxlib::io::poison_released_stream(record);
    CHECK(address_poisoned(&record.life));
    CHECK(address_poisoned(&record.receive));
    CHECK(address_poisoned(&record.send));
    CHECK(address_poisoned(&record.violated));
    CHECK(address_poisoned(&record.process_noted));
    CHECK(address_poisoned(&record.options));
    CHECK(address_poisoned(&record.end));
    CHECK(address_poisoned(&record.base));
    CHECK(address_poisoned(&record.message_limit));
    CHECK(address_poisoned(&record.send_next));
    CHECK(address_poisoned(&record.lent_through));
    CHECK(!address_poisoned(&record.gate));
    CHECK(!address_poisoned(&record.ring[0]));
    CHECK(!address_poisoned(&record.retired_end));
    CHECK(!address_poisoned(&record.process_handle));
    CHECK(!address_poisoned(&record.handle));
    CHECK(!address_poisoned(&record.generation));
    CHECK(!address_poisoned(&record.window));
    CHECK(!address_poisoned(&record.slab));
    stxlib::io::unpoison_taken_stream(record);
    const unsigned char* const bytes = stxlib::byte_view<const unsigned char>(&record);
    usize poisoned = 0;
    for (usize index = 0; index < sizeof(record); ++index) {
        if (address_poisoned(bytes + index)) poisoned += 1;
    }
    CHECK(poisoned == 0);
}

int main() {
    released_stream_poisoning();
    stream_life();
    receive_direction();
    send_direction();
    lane();
    listener();
    cycles();
    return stxlib_tests::finish("io_machines");
}
