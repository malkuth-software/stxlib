// The I/O layer's portable core (docs/dev/io_layer.md, which is normative):
// the loop's block, the gate word and the ticket ring, the receive windows
// and their framers, the close and debt flow, the scheduler pass, and the
// public types. Everything that touches the host is in the backends
// (src/hosted/io_backend.hpp).
//
// Names the GenMC models cite (proofs/genmc/stxlib_io_lanes.c,
// stxlib_io_cancel.c): claim_lanes, LaneClaim::publish, gather_send,
// retire_written, Loop::close, post_fact, serve_pass, sleep_or_poll,
// begin_close, take_returned.
//
// Early exits (AGENTS.md): every foreign call here (a backend call, a
// stream's or listener's event, the UI hook's post) is made with the loop's
// state whole (form 1): the machine steps and mask bits it depends on are
// finished before the call, and its result is acted on after. No lock
// exists to be held.

#include "stxlib/io.hpp"

#include "stxlib/casts.hpp"
#include "stxlib/detail/early_exit.hpp"
#include "stxlib/events.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/require.hpp"
#include "stxlib/view.hpp"

#include "core/host_failure.hpp"
#include "core/io/io_loop_ic_checks.hpp"
#include "core/io/io_machines.hpp"
#include "core/io/io_state.hpp"
#include "core/io/loop_calls.hpp"
#include "hosted/io_backend.hpp"
#include "hosted/trace/wait.hpp"

#include <cstring>
#include <new>

namespace stxlib::io {

namespace {

using detail::Step;

// ---- Atomic words (section 3: shared fields are touched only here) ----

[[nodiscard]] u64 load_acquire(const u64& word) noexcept {
    const u64 result = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
    return result;
}

[[nodiscard]] u64 load_relaxed(const u64& word) noexcept {
    const u64 result = __atomic_load_n(&word, __ATOMIC_RELAXED);
    return result;
}

[[nodiscard]] u32 load_word(const u32& word) noexcept {
    const u32 result = __atomic_load_n(&word, __ATOMIC_SEQ_CST);
    return result;
}

void store_release(u64& word, const u64 value) noexcept { __atomic_store_n(&word, value, __ATOMIC_RELEASE); }

void store_relaxed(u64& word, const u64 value) noexcept { __atomic_store_n(&word, value, __ATOMIC_RELAXED); }

void store_word(u32& word, const u32 value) noexcept { __atomic_store_n(&word, value, __ATOMIC_SEQ_CST); }

// A counter only the waiter writes and any thread reads.
void add_relaxed(u64& word, const u64 amount) noexcept {
    __atomic_store_n(&word, __atomic_load_n(&word, __ATOMIC_RELAXED) + amount, __ATOMIC_RELAXED);
}

[[nodiscard]] u64 fetch_or_release(u64& word, const u64 bits) noexcept {
    const u64 result = __atomic_fetch_or(&word, bits, __ATOMIC_RELEASE);
    return result;
}

// A fact for the waiter (section 3.2): sequentially consistent, so the
// waiter's re-read before it sleeps sees it or the poster sees posted == 0.
void fetch_or_fact(u64& word, const u64 bits) noexcept {
    static_cast<void>(__atomic_fetch_or(&word, bits, __ATOMIC_SEQ_CST));
}

[[nodiscard]] u64 take_word(u64& word) noexcept {
    const u64 result = __atomic_exchange_n(&word, static_cast<u64>(0), __ATOMIC_ACQ_REL);
    return result;
}

[[nodiscard]] u32 exchange_word(u32& word, const u32 value) noexcept {
    const u32 result = __atomic_exchange_n(&word, value, __ATOMIC_SEQ_CST);
    return result;
}

// On failure `expected` holds the value found.
[[nodiscard]] bool compare_exchange(u64& word, u64& expected, const u64 desired) noexcept {
    const bool result =
        __atomic_compare_exchange_n(&word, &expected, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    return result;
}

// ---- Bits ----

[[nodiscard]] u32 bit_count(const u64 mask) noexcept {
    const u32 result = static_cast<u32>(__builtin_popcountll(mask));
    return result;
}

// Requirement: mask != 0.
[[nodiscard]] u32 lowest_index(const u64 mask) noexcept {
    const u32 result = static_cast<u32>(__builtin_ctzll(mask));
    return result;
}

// The `count` lowest set bits of mask. Requirement: bit_count(mask) >= count.
[[nodiscard]] u64 lowest_bits(const u64 mask, const u32 count) noexcept {
    u64 rest = mask;
    u64 result = 0;
    for (u32 taken = 0; taken < count; ++taken) {
        result |= static_cast<u64>(1) << lowest_index(rest);
        rest &= rest - 1;
    }
    return result;
}

// The index of the `nth` set bit of mask (0 is the lowest). Requirement:
// nth < bit_count(mask).
[[nodiscard]] u32 nth_index(const u64 mask, const u32 nth) noexcept {
    u64 rest = mask;
    for (u32 skipped = 0; skipped < nth; ++skipped) rest &= rest - 1;
    const u32 result = lowest_index(rest);
    return result;
}

[[nodiscard]] StreamId stream_id(const StreamRecord& record, const u32 slot) noexcept {
    const StreamId result{slot, record.generation};
    return result;
}

// ---- The wake protocol (section 3.2) ----

// After a fact is stored: the backend wake only when the waiter may be
// asleep (posted was 0).
void post_fact(LoopState& state) noexcept {
    if (exchange_word(state.posted, 1) == 0) backend::wake(state);
}

// ---- Machine steps ----

// A waiter-side step. A violation goes to the one fallback (section 13):
// counted here, acted on at the end of serve_stream.
void note(LoopState& state, StreamRecord& record, const Step step) noexcept {
    if (step != Step::violation) return;
    record.violated = true;
    state.counters.protocol_violations += 1;
}

// A producer-side lane step: the producer owns the lane by the gate's
// compare-exchange, so any other answer is a defect in the layer.
void require_moved(const Step step) noexcept {
    STXLIB_REQUIRE(step == Step::moved, "stxlib::io: a lane left its machine (spec section 13, Lane)");
}

// The product's invariants (section 13, "The stream as a product").
// Requirements are never compiled out (require.hpp); this is a few
// comparisons per served stream.
void check_stream(const StreamRecord& record) noexcept {
    const LifeState life = record.life.state();
    const ReceiveState receive = record.receive.state();
    const SendState send = record.send.state();
    bool whole = false;
    switch (life) {
    case LifeState::free:
    case LifeState::retired:
        whole = receive == ReceiveState::closed && send == SendState::closed;
        break;
    case LifeState::open:
        whole = receive != ReceiveState::cancelling && send != SendState::cancelling;
        break;
    case LifeState::closing:
        whole = (receive == ReceiveState::closed || receive == ReceiveState::cancelling) &&
                send != SendState::cancelling;
        break;
    case LifeState::debt_owed:
        whole = (receive == ReceiveState::closed || receive == ReceiveState::cancelling) &&
                (send == SendState::closed || send == SendState::cancelling);
        break;
    default:
        whole = false;
        break;
    }
    STXLIB_REQUIRE(whole, "stxlib::io: a stream left the product's invariants (spec section 13)");
}

void mirror_stream(StreamRecord& record) noexcept {
    const u32 states = static_cast<u32>(record.life.state()) | (static_cast<u32>(record.receive.state()) << 8) |
                       (static_cast<u32>(record.send.state()) << 16);
    __atomic_store_n(&record.states, states, __ATOMIC_RELAXED);
}

// ---- Gate word ----

// Clears accepting (and sets discard when asked) for the waiter's own
// closes: the peer's end, a failure, a violation, the stop.
void clear_accepting(StreamRecord& record, const bool discard) noexcept {
    u64 expected = load_acquire(record.gate);
    for (;;) {
        const u64 desired = (expected & ~detail::gate_accepting) | (discard ? detail::gate_discard : 0);
        if (desired == expected) return;
        if (compare_exchange(record.gate, expected, desired)) return;
    }
}

// ---- Options ----

struct StreamSizes final {
    usize message_limit{0};
    usize resume_room{0};
};

// The effective limits of a stream's options, or false when they are out
// of range for the loop's window.
[[nodiscard]] bool stream_sizes(const LoopState& state, const StreamOptions& options, StreamSizes& sizes) noexcept {
    if (static_cast<u8>(options.framing) > static_cast<u8>(Framing::length_prefixed)) return false;
    if (static_cast<u8>(options.delivery) > static_cast<u8>(Delivery::granted)) return false;
    if (static_cast<u8>(options.directions) > static_cast<u8>(Directions::send_only)) return false;
    if (static_cast<u8>(options.oversized) > static_cast<u8>(Oversized::skip)) return false;
    // Skipping drops bytes as they arrive, which only an in-place newline
    // stream can do without a grant to account for them.
    if (options.oversized == Oversized::skip &&
        (options.framing != Framing::newline || options.delivery != Delivery::in_place)) {
        return false;
    }
    const usize window = state.limits.receive_window_bytes;
    // The framing a message carries beside its payload must fit too.
    const usize framing_bytes = options.framing == Framing::length_prefixed ? 4 : 1;
    const usize largest = window - framing_bytes;
    const usize limit = options.message_limit == 0 ? largest : options.message_limit;
    if (limit > largest) return false;
    const usize resume = options.resume_room_bytes == 0 ? window / 4 : options.resume_room_bytes;
    if (resume > window) return false;
    sizes.message_limit = limit;
    sizes.resume_room = resume;
    return true;
}

// ---- Slots ----

// Takes a free stream slot (any thread), or u32_max.
[[nodiscard]] u32 take_free_slot(LoopState& state) noexcept {
    for (u32 word = 0; word < state.words; ++word) {
        u64 expected = load_acquire(state.free_slots[word]);
        while (expected != 0) {
            const u32 index = lowest_index(expected);
            const u64 desired = expected & ~(static_cast<u64>(1) << index);
            if (compare_exchange(state.free_slots[word], expected, desired)) {
                const u32 result = word * 64 + index;
                unpoison_taken_stream(state.streams[result]);
                return result;
            }
        }
    }
    return u32_max;
}

// Poisons the record's waiter fields first: once the mask publishes the
// slot, another thread may take it and open them.
void return_free_slot(LoopState& state, const u32 slot) noexcept {
    poison_released_stream(state.streams[slot]);
    static_cast<void>(fetch_or_release(state.free_slots[mask_word(slot)], mask_bit(slot)));
}

// Makes `handle` a stream (any thread). On failure the handle is closed.
[[nodiscard]] OperationResult<StreamId> adopt_handle(LoopState& state, const i64 handle, const HandleKind kind,
                                                     const StreamOptions& options, const StreamEvents& events,
                                                     const Operation operation) noexcept {
    StreamSizes sizes;
    if (!stream_sizes(state, options, sizes) || static_cast<u8>(kind) > static_cast<u8>(HandleKind::pipe)) {
        backend::close_raw(state, handle, kind);
        return OperationResult<StreamId>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    const u32 slot = take_free_slot(state);
    if (slot == u32_max) {
        backend::close_raw(state, handle, kind);
        return OperationResult<StreamId>::failure(
            host_failure::record(ErrorKind::limit_exceeded, operation, HostCode::table_full));
    }
    StreamRecord& record = state.streams[slot];
    // The slot is ours until the adopted bit publishes it (io_state.hpp).
    record.kind = kind;
    record.close_mode = CloseMode::discard;
    record.end_known = false;
    record.ended_raised = false;
    record.violated = false;
    record.held = false;
    record.skipping = false;
    record.receive_end_raised = false;
    record.process_exited = false;
    record.process_noted = false;
    record.handle = handle;
    record.options = options;
    record.events = events;
    record.end = StreamEnd::closed();
    record.base = 0;
    record.head = 0;
    record.delivered_end = 0;
    record.scan = 0;
    record.tail = 0;
    record.message_limit = sizes.message_limit;
    record.resume_room = sizes.resume_room;
    record.send_offset = 0;
    record.lent_through = 0;
    store_relaxed(record.retired_end, 0);
    store_word(record.resume_requested, 0);
    store_relaxed(record.starved, 0);
    store_relaxed(record.bytes_received, 0);
    store_relaxed(record.bytes_sent, 0);
    store_relaxed(record.messages_received, 0);
    store_relaxed(record.messages_sent, 0);
    const OperationStatus attached = backend::attach(state, slot, handle, kind);
    if (attached.failed()) {
        return_free_slot(state, slot);
        return OperationResult<StreamId>::failure(*attached.error());
    }
    require_moved(record.life.adopt());
    if (options.directions != Directions::send_only) require_moved(record.receive.start());
    if (options.directions != Directions::receive_only) require_moved(record.send.start());
    mirror_stream(record);
    const u64 sends = options.directions != Directions::receive_only ? detail::gate_sends : 0;
    store_release(record.gate, detail::gate_accepting | detail::gate_taken | sends |
                                   detail::gate_with_generation(record.generation) | state.all_lanes);
    fetch_or_fact(state.adopted[mask_word(slot)], mask_bit(slot));
    post_fact(state);
    return OperationResult<StreamId>::success(stream_id(record, slot));
}

// ---- Lanes (section 5.3; proofs/genmc/stxlib_io_lanes.c) ----

// Claims the lanes for `bytes` (any thread). One compare-exchange decides
// generation, acceptance and lanes.
[[nodiscard]] SendResult claim_lanes(LoopState& state, const StreamId stream, const usize bytes, u64& lanes,
                                     u64& ticket) noexcept {
    if (stream.slot >= state.limits.streams) return SendResult::refused_stale;
    StreamRecord& record = state.streams[stream.slot];
    const usize lane_bytes = state.limits.lane_bytes;
    if (bytes > static_cast<usize>(state.limits.lanes) * lane_bytes) {
        const u64 gate = load_acquire(record.gate);
        if ((gate & detail::gate_taken) == 0 || detail::gate_generation(gate) != stream.generation) {
            return SendResult::refused_stale;
        }
        return SendResult::refused_oversized;
    }
    const u32 wanted = bytes == 0 ? 1 : static_cast<u32>((bytes + lane_bytes - 1) / lane_bytes);
    bool marked_starved = false;
    u64 expected = load_acquire(record.gate);
    for (;;) {
        if ((expected & detail::gate_taken) == 0 || detail::gate_generation(expected) != stream.generation) {
            return SendResult::refused_stale;
        }
        if ((expected & detail::gate_accepting) == 0 || (expected & detail::gate_sends) == 0) {
            return SendResult::refused_closed;
        }
        const u64 free_lanes = expected & detail::gate_lane_bits;
        if (bit_count(free_lanes) < wanted) {
            if (marked_starved) {
                static_cast<void>(__atomic_fetch_add(&state.send_refusals, static_cast<u64>(1), __ATOMIC_RELAXED));
                return SendResult::would_block;
            }
            // Mark, then look again: either this load sees lanes the waiter
            // freed, or the waiter's exchange of starved sees the mark and
            // raises writable (retire_written).
            __atomic_store_n(&record.starved, static_cast<u64>(1), __ATOMIC_SEQ_CST);
            marked_starved = true;
            expected = __atomic_load_n(&record.gate, __ATOMIC_SEQ_CST);
            continue;
        }
        const u64 taken = lowest_bits(free_lanes, wanted);
        if (compare_exchange(record.gate, expected, expected & ~taken)) {
            lanes = taken;
            break;
        }
    }
    // acq_rel, not relaxed: it orders a ring slot's laps. Ticket t + 16 is
    // stored into t's slot only after t's own store (some ticket in between
    // claimed a lane that gathering t freed, and every later fetch_add
    // happens after its); relaxed, t's store could land last and erase
    // t + 16, which the waiter would then wait for forever
    // (proofs/genmc/stxlib_io_lanes.c, BROKEN_RELAXED_TICKET).
    ticket = __atomic_fetch_add(&record.next_ticket, static_cast<u64>(1), __ATOMIC_ACQ_REL);
    u64 rest = lanes;
    while (rest != 0) {
        require_moved(record.lanes[lowest_index(rest)].claim());
        rest &= rest - 1;
    }
    return SendResult::accepted;
}

[[nodiscard]] bool ticket_ready(const StreamRecord& record, const u64 ticket) noexcept {
    const u64 entry = load_acquire(record.ring[ticket & (detail::ring_size - 1)]);
    const bool result = (entry >> detail::ring_ticket_shift) == ticket;
    return result;
}

// ---- Events ----

void raise_ended(StreamRecord& record, const u32 slot) noexcept {
    if (record.ended_raised) return;
    record.ended_raised = true;
    if (record.events.ended == nullptr) return;
    const StreamEnd end = record.end;
    STXLIB_EARLY_EXIT_WHOLE("the stream is closed and marked ended; no lock exists in the loop");
    record.events.ended(record.events.context, stream_id(record, slot), end);
}

// ---- Close, cancel and debt (section 5.4) ----

void close_receive(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    const Step step = record.receive.close();
    if (step == Step::owed) {
        note(state, record, record.receive.cancel_lent());
        backend::cancel(state, slot, true, false);
    } else {
        note(state, record, step);
    }
    state.paused[mask_word(slot)] &= ~mask_bit(slot);
}

void close_send(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    const Step step = record.send.close();
    if (step == Step::owed) {
        note(state, record, record.send.cancel_lent());
        backend::cancel(state, slot, false, true);
    } else {
        note(state, record, step);
    }
}

// Acts on a close: the life moves to closing, receive closes at once (both
// modes stop reading), and the first reason given is kept.
void begin_close(LoopState& state, StreamRecord& record, const u32 slot, const CloseMode mode,
                 const StreamEnd& end) noexcept {
    if (!record.end_known) {
        record.end = end;
        record.end_known = true;
    }
    clear_accepting(record, mode == CloseMode::discard);
    const Step step = record.life.request_close();
    if (step != Step::moved) {
        if (mode == CloseMode::discard) record.close_mode = CloseMode::discard;
        return;
    }
    record.close_mode = mode;
    close_receive(state, record, slot);
}

// Walks the published tickets and frees their lanes unwritten. Only once
// send is closed (a cancelling send still lends lanes).
void discard_published(LoopState& state, StreamRecord& record) noexcept {
    if (record.send.state() != SendState::closed) return;
    u64 freed = 0;
    u64 ticket = record.send_next;
    for (;;) {
        const u64 entry = load_acquire(record.ring[ticket & (detail::ring_size - 1)]);
        if ((entry >> detail::ring_ticket_shift) != ticket) break;
        u64 used = entry & detail::gate_lane_bits;
        freed |= used;
        while (used != 0) {
            note(state, record, record.lanes[lowest_index(used)].discard());
            used &= used - 1;
        }
        ticket += 1;
    }
    record.send_next = ticket;
    record.send_offset = 0;
    if (freed != 0) static_cast<void>(fetch_or_release(record.gate, freed));
}

// Flushed or discarded: send closes, the handle closes, ended is raised.
void finish_close(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    close_send(state, record, slot);
    backend::forget_process(state, slot);
    backend::close_handle(state, slot);
    record.handle = -1;
    note(state, record, record.life.closed());
    discard_published(state, record);
    state.counters.streams_open -= 1;
    state.counters.debts_owed += 1;
    raise_ended(record, slot);
}

// Frees the slot once every debt is paid: every lane back in the gate,
// every grant retired, no record lent. True when it freed the slot: the
// record is then another thread's to adopt (take_free_slot), and the
// caller touches it no more.
[[nodiscard]] bool pay_debt(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    if (record.life.state() != LifeState::debt_owed) return false;
    discard_published(state, record);
    if (record.receive.state() == ReceiveState::cancelling || record.send.state() == SendState::cancelling) {
        return false;
    }
    const u64 gate = load_acquire(record.gate);
    if ((gate & detail::gate_lane_bits) != state.all_lanes) return false;
    if (record.options.delivery == Delivery::granted && load_acquire(record.retired_end) < record.delivered_end) {
        return false;
    }
    const u32 word = mask_word(slot);
    const u64 bit = mask_bit(slot);
    state.live[word] &= ~bit;
    state.readable[word] &= ~bit;
    state.writable[word] &= ~bit;
    state.paused[word] &= ~bit;
    state.returned[word] &= ~bit;
    state.counters.debts_owed -= 1;
    if (record.generation == u32_max) {
        // The identity is never reused (section 5.1): the slot stays out of
        // the free mask, and its gate admits nothing.
        note(state, record, record.life.exhausted());
        store_release(record.gate, detail::gate_with_generation(record.generation) | state.all_lanes);
        return false;
    }
    note(state, record, record.life.debt_paid());
    record.generation += 1;
    store_release(record.gate, detail::gate_with_generation(record.generation) | state.all_lanes);
    // The record's last state is mirrored and checked before the slot is
    // released, never after.
    check_stream(record);
    mirror_stream(record);
    return_free_slot(state, slot);
    return true;
}

// ---- Receive (section 5.2) ----

// Room at the window's end, compacting when no grant is live.
[[nodiscard]] usize make_room(const LoopState& state, StreamRecord& record) noexcept {
    const usize window = state.limits.receive_window_bytes;
    usize used = static_cast<usize>(record.tail - record.base);
    if (used == window && record.head == record.delivered_end && record.head > record.base) {
        const usize kept = static_cast<usize>(record.tail - record.head);
        if (kept != 0) std::memmove(record.window, record.window + (record.head - record.base), kept);
        record.base = record.head;
        used = kept;
    }
    const usize result = window - used;
    return result;
}

// Delivers one message; false when its consumer answered Take::would_block
// (nothing moved: the caller holds receive, section 5.2, "Pushback").
[[nodiscard]] bool deliver(LoopState& state, StreamRecord& record, const u32 slot, const u64 begin, const u64 payload,
                           const usize length, const u64 end, const bool oversized) noexcept {
    const u64 before = record.delivered_end;
    record.delivered_end = end;
    const bool consumed_now = record.options.delivery == Delivery::in_place || record.events.message == nullptr;
    Take take = Take::taken;
    if (record.events.message != nullptr) {
        const Message message{Grant{stream_id(record, slot), begin, end},
                              View<Byte>(record.window + (payload - record.base), length), oversized};
        STXLIB_EARLY_EXIT_WHOLE("delivered_end has moved past the message; no lock exists in the loop");
        take = record.events.message(record.events.context, message);
    }
    if (take != Take::taken) {
        // Refused: the message is still the next to deliver, and no grant
        // of it exists (the consumer took none).
        record.delivered_end = before;
        return false;
    }
    state.counters.messages_received += 1;
    add_relaxed(record.messages_received, 1);
    if (consumed_now) record.head = end;
    return true;
}

// A consumer answered Take::would_block: receive moves to full and stays
// there until Loop::resume (advance_head). Only from ready: framing runs
// only while receive is ready.
void hold_receive(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    record.held = true;
    note(state, record, record.receive.window_full());
    state.paused[mask_word(slot)] |= mask_bit(slot);
    state.counters.receive_pauses += 1;
}

void end_oversized(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    begin_close(state, record, slot, CloseMode::discard, StreamEnd::oversized());
}

// Oversized::skip: says that [begin, end) was dropped; false when the
// consumer refused the mark (receive is then held).
[[nodiscard]] bool deliver_oversized(LoopState& state, StreamRecord& record, const u32 slot, const u64 begin,
                                     const u64 end) noexcept {
    const bool result = deliver(state, record, slot, begin, end, 0, end, true);
    if (result) record.scan = end;
    return result;
}

// Frames the bytes read since the last call: one function per kind, each
// byte looked at once (a message its consumer refused is looked at again
// from its newline when it is resumed).
void frame(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    switch (record.options.framing) {
    case Framing::bytes:
        if (record.tail > record.delivered_end) {
            const u64 begin = record.delivered_end;
            if (!deliver(state, record, slot, begin, begin, static_cast<usize>(record.tail - begin), record.tail,
                         false)) {
                hold_receive(state, record, slot);
            }
        }
        break;
    case Framing::newline: {
        const bool skips = record.options.oversized == Oversized::skip;
        while (record.scan < record.tail && record.life.state() == LifeState::open) {
            const Byte* const from = record.window + (record.scan - record.base);
            const void* const found = std::memchr(from, '\n', static_cast<usize>(record.tail - record.scan));
            if (found == nullptr) {
                record.scan = record.tail;
                // The rest of an oversized line goes as it arrives (in
                // place only, so head moves with it).
                if (record.skipping) {
                    record.delivered_end = record.tail;
                    record.head = record.tail;
                }
                break;
            }
            const u64 newline = record.base + static_cast<u64>(static_cast<const Byte*>(found) - record.window);
            if (record.skipping) {
                record.skipping = false;
                record.scan = newline + 1;
                record.delivered_end = newline + 1;
                record.head = newline + 1;
                continue;
            }
            const u64 begin = record.delivered_end;
            u64 payload_end = newline;
            if (payload_end > begin && record.window[payload_end - 1 - record.base] == '\r') payload_end -= 1;
            if (payload_end - begin > record.message_limit) {
                if (!skips) {
                    end_oversized(state, record, slot);
                    return;
                }
                if (!deliver_oversized(state, record, slot, begin, newline + 1)) {
                    record.scan = newline;
                    hold_receive(state, record, slot);
                    return;
                }
                continue;
            }
            record.scan = newline + 1;
            if (!deliver(state, record, slot, begin, begin, static_cast<usize>(payload_end - begin), newline + 1,
                         false)) {
                // Looked at again from its newline once resumed.
                record.scan = newline;
                hold_receive(state, record, slot);
                return;
            }
        }
        // An unterminated line longer than the limit (a trailing '\r'
        // aside) can never become a message.
        if (!record.skipping && record.life.state() == LifeState::open &&
            record.tail - record.delivered_end > static_cast<u64>(record.message_limit) + 1) {
            if (!skips) {
                end_oversized(state, record, slot);
                break;
            }
            if (!deliver_oversized(state, record, slot, record.delivered_end, record.tail)) {
                hold_receive(state, record, slot);
                break;
            }
            record.skipping = true;
        }
        break;
    }
    case Framing::length_prefixed:
        while (record.tail - record.delivered_end >= 4 && record.life.state() == LifeState::open) {
            const Byte* const header = record.window + (record.delivered_end - record.base);
            const u64 length = static_cast<u64>(header[0]) | (static_cast<u64>(header[1]) << 8) |
                               (static_cast<u64>(header[2]) << 16) | (static_cast<u64>(header[3]) << 24);
            if (length > record.message_limit) {
                end_oversized(state, record, slot);
                return;
            }
            if (record.tail - record.delivered_end < 4 + length) break;
            const u64 begin = record.delivered_end;
            if (!deliver(state, record, slot, begin, begin + 4, static_cast<usize>(length), begin + 4 + length,
                         false)) {
                hold_receive(state, record, slot);
                return;
            }
        }
        break;
    default:
        break;
    }
}

void on_peer_end(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    note(state, record, record.receive.peer_ended());
    if (record.options.close_on_peer_end) {
        begin_close(state, record, slot, CloseMode::flush, StreamEnd::peer_closed());
        return;
    }
    // The stream stays open for sending; its consumer is told once.
    if (record.receive_end_raised) return;
    record.receive_end_raised = true;
    if (record.events.receive_ended == nullptr) return;
    STXLIB_EARLY_EXIT_WHOLE("receive is ended and marked raised; no lock exists in the loop");
    record.events.receive_ended(record.events.context, stream_id(record, slot));
}

void on_receive_failure(LoopState& state, StreamRecord& record, const u32 slot, const ForeignCode code) noexcept {
    note(state, record, record.receive.host_failed());
    begin_close(state, record, slot, CloseMode::discard, StreamEnd::failed(code));
}

// Reads while receive is ready, at most one window per pass.
void receive_pass(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    const usize window = state.limits.receive_window_bytes;
    usize budget = window;
    while (record.receive.state() == ReceiveState::ready && record.life.state() == LifeState::open) {
        const usize room = make_room(state, record);
        if (room == 0) {
            if (record.tail - record.delivered_end >= window) {
                end_oversized(state, record, slot);
                return;
            }
            note(state, record, record.receive.window_full());
            state.paused[mask_word(slot)] |= mask_bit(slot);
            state.counters.receive_pauses += 1;
            return;
        }
        Byte* const into = record.window + (record.tail - record.base);
        const backend::ReadStep step = backend::read(state, slot, into, room);
        state.counters.system_calls += 1;
        switch (step.kind) {
        case backend::ReadStep::Kind::bytes:
            record.tail += step.count;
            add_relaxed(record.bytes_received, step.count);
            state.counters.bytes_received += step.count;
            frame(state, record, slot);
            if (step.count >= budget) {
                // Cut short: the bit keeps the stream in the next pass.
                state.readable[mask_word(slot)] |= mask_bit(slot);
                return;
            }
            budget -= step.count;
            break;
        case backend::ReadStep::Kind::would_block:
            note(state, record, record.receive.would_block());
            return;
        case backend::ReadStep::Kind::probe_lent:
            note(state, record, record.receive.probe_issued());
            return;
        case backend::ReadStep::Kind::read_lent:
            note(state, record, record.receive.read_pended());
            return;
        case backend::ReadStep::Kind::ended:
            on_peer_end(state, record, slot);
            return;
        case backend::ReadStep::Kind::failed:
        default:
            on_receive_failure(state, record, slot, step.code);
            return;
        }
    }
}

// Retires moved head (granted delivery); a full window resumes once the
// resume room is free and no grant is live, so compaction can make it.
void advance_head(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    const u64 end = load_acquire(record.retired_end);
    if (record.options.delivery == Delivery::granted && end > record.head && end <= record.delivered_end) {
        record.head = end;
    }
    if (record.receive.state() != ReceiveState::full) return;
    if (record.held) {
        // Pushback (section 5.2): only the consumer's resume ends it; the
        // message it refused is framed again first.
        if (exchange_word(record.resume_requested, 0) == 0) return;
        record.held = false;
        note(state, record, record.receive.room_returned());
        state.paused[mask_word(slot)] &= ~mask_bit(slot);
        state.readable[mask_word(slot)] |= mask_bit(slot);
        if (record.life.state() == LifeState::open) frame(state, record, slot);
        return;
    }
    const usize window = state.limits.receive_window_bytes;
    if (record.head != record.delivered_end) return;
    if (window - static_cast<usize>(record.tail - record.head) < record.resume_room) return;
    note(state, record, record.receive.room_returned());
    state.paused[mask_word(slot)] &= ~mask_bit(slot);
    state.readable[mask_word(slot)] |= mask_bit(slot);
}

// ---- Send (section 5.3) ----

// Frees the lanes of each wholly written message from send_next; a partly
// written one keeps send_offset. A lane freeing is a wake: a starved stream
// gets writable.
void retire_written(LoopState& state, StreamRecord& record, const u32 slot, const usize written) noexcept {
    usize rest = written;
    u64 freed = 0;
    for (;;) {
        const u64 ticket = record.send_next;
        const u32 index = static_cast<u32>(ticket & (detail::ring_size - 1));
        const u64 entry = load_acquire(record.ring[index]);
        if ((entry >> detail::ring_ticket_shift) != ticket) break;
        const u64 remaining = record.lengths[index] - record.send_offset;
        if (rest < remaining) {
            record.send_offset += rest;
            break;
        }
        rest -= static_cast<usize>(remaining);
        u64 used = entry & detail::gate_lane_bits;
        freed |= used;
        while (used != 0) {
            note(state, record, record.lanes[lowest_index(used)].written());
            used &= used - 1;
        }
        record.send_next = ticket + 1;
        record.send_offset = 0;
        add_relaxed(record.messages_sent, 1);
        state.counters.messages_sent += 1;
    }
    add_relaxed(record.bytes_sent, written);
    state.counters.bytes_sent += written;
    if (freed == 0) return;
    static_cast<void>(__atomic_fetch_or(&record.gate, freed, __ATOMIC_SEQ_CST));
    const u64 starved = __atomic_exchange_n(&record.starved, static_cast<u64>(0), __ATOMIC_SEQ_CST);
    if (starved != 0 && record.events.writable != nullptr) {
        STXLIB_EARLY_EXIT_WHOLE("the lanes are back in the gate and send_next has moved; no lock exists");
        record.events.writable(record.events.context, stream_id(record, slot));
    }
}

void on_send_end(LoopState& state, StreamRecord& record, const u32 slot, const bool peer_gone,
                 const ForeignCode code) noexcept {
    if (peer_gone) {
        note(state, record, record.send.peer_gone());
        begin_close(state, record, slot, CloseMode::discard, StreamEnd::peer_closed());
    } else {
        note(state, record, record.send.host_failed());
        begin_close(state, record, slot, CloseMode::discard, StreamEnd::failed(code));
    }
}

// Gathers published tickets from send_next in ticket order into one write
// (at most one segment per lane), and repeats while the kernel takes all.
void gather_send(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    constexpr u32 writes_per_pass = 4;
    const usize lane_bytes = state.limits.lane_bytes;
    for (u32 writes = 0; writes < writes_per_pass; ++writes) {
        if (record.send.state() != SendState::pending) return;
        backend::Segment segments[detail::maximum_segments];
        u32 count = 0;
        usize offered = 0;
        u64 ticket = record.send_next;
        u64 skip = record.send_offset;
        u32 tickets = 0;
        while (tickets < detail::ring_size) {
            const u32 index = static_cast<u32>(ticket & (detail::ring_size - 1));
            const u64 entry = load_acquire(record.ring[index]);
            if ((entry >> detail::ring_ticket_shift) != ticket) break;
            const u64 length = record.lengths[index];
            u64 used = entry & detail::gate_lane_bits;
            u64 at = 0;
            while (used != 0 && at < length) {
                const u64 lane_end = at + lane_bytes < length ? at + lane_bytes : length;
                if (lane_end > skip) {
                    const u64 from = skip > at ? skip : at;
                    STXLIB_REQUIRE(count < detail::maximum_segments, "stxlib::io: more segments than lanes");
                    const Byte* const lane = record.slab + static_cast<usize>(lowest_index(used)) * lane_bytes;
                    segments[count] = backend::Segment{lane + (from - at), static_cast<usize>(lane_end - from)};
                    offered += static_cast<usize>(lane_end - from);
                    count += 1;
                }
                at = lane_end;
                used &= used - 1;
            }
            skip = 0;
            ticket += 1;
            tickets += 1;
        }
        if (tickets == 0) {
            note(state, record, record.send.drained());
            return;
        }
        if (count == 0) {
            // Only empty messages: retired without a system call.
            retire_written(state, record, slot, 0);
            continue;
        }
        const backend::WriteStep step = backend::write(state, slot, View<backend::Segment>(segments).data(), count);
        state.counters.system_calls += 1;
        switch (step.kind) {
        case backend::WriteStep::Kind::wrote:
            retire_written(state, record, slot, step.count);
            if (step.count < offered) {
                note(state, record, record.send.would_block());
                return;
            }
            break;
        case backend::WriteStep::Kind::write_lent: {
            retire_written(state, record, slot, step.count);
            record.lent_through = ticket;
            for (u64 lent = record.send_next; lent < ticket; ++lent) {
                u64 used = load_acquire(record.ring[lent & (detail::ring_size - 1)]) & detail::gate_lane_bits;
                while (used != 0) {
                    note(state, record, record.lanes[lowest_index(used)].lend());
                    used &= used - 1;
                }
            }
            note(state, record, record.send.write_pended());
            return;
        }
        case backend::WriteStep::Kind::peer_gone:
            on_send_end(state, record, slot, true, step.code);
            return;
        case backend::WriteStep::Kind::failed:
        default:
            on_send_end(state, record, slot, false, step.code);
            return;
        }
    }
    // The kernel took everything and more is published: next pass.
    if (record.send.state() == SendState::pending) state.writable[mask_word(slot)] |= mask_bit(slot);
}

// The lanes a Windows write lent come back.
void return_lent_lanes(LoopState& state, StreamRecord& record) noexcept {
    for (u64 lent = record.send_next; lent < record.lent_through; ++lent) {
        u64 used = load_acquire(record.ring[lent & (detail::ring_size - 1)]) & detail::gate_lane_bits;
        while (used != 0) {
            note(state, record, record.lanes[lowest_index(used)].returned());
            used &= used - 1;
        }
    }
    record.lent_through = 0;
}

// ---- Windows packets, and process exits on every host (the readiness
// backends set returned only for a watched process's exit) ----

void take_returned(LoopState& state, StreamRecord& record, const u32 slot) noexcept {
    const backend::Returned packet = backend::take_returned(state, slot);
    if (packet.job_exited && !record.ended_raised && record.events.process_exited != nullptr) {
        STXLIB_EARLY_EXIT_WHOLE("the packet is taken and nothing of the stream changed; no lock exists in the loop");
        record.events.process_exited(record.events.context, stream_id(record, slot));
    }
    if (packet.receive) {
        const ReceiveState receive = record.receive.state();
        if (receive == ReceiveState::cancelling) {
            note(state, record, record.receive.lent_returned());
        } else if (receive == ReceiveState::probe_lent || receive == ReceiveState::read_lent) {
            if (packet.receive_ended) {
                on_peer_end(state, record, slot);
            } else if (packet.receive_code.present()) {
                on_receive_failure(state, record, slot, packet.receive_code);
            } else {
                note(state, record, record.receive.lent_completed());
                if (receive == ReceiveState::read_lent && packet.receive_count != 0) {
                    record.tail += packet.receive_count;
                    add_relaxed(record.bytes_received, packet.receive_count);
                    state.counters.bytes_received += packet.receive_count;
                    frame(state, record, slot);
                }
                state.readable[mask_word(slot)] |= mask_bit(slot);
            }
        } else {
            note(state, record, Step::violation);
        }
    }
    if (packet.send) {
        const SendState send = record.send.state();
        if (send == SendState::cancelling) {
            return_lent_lanes(state, record);
            note(state, record, record.send.lent_returned());
        } else if (send == SendState::write_lent) {
            return_lent_lanes(state, record);
            if (packet.send_peer_gone || packet.send_code.present()) {
                on_send_end(state, record, slot, packet.send_peer_gone, packet.send_code);
            } else {
                note(state, record, record.send.lent_completed());
                retire_written(state, record, slot, packet.send_count);
                state.writable[mask_word(slot)] |= mask_bit(slot);
            }
        } else {
            note(state, record, Step::violation);
        }
    }
}

// ---- One stream's task (section 8: decisions on states, never per byte) ----

// The waiter's own bits for one stream. Backlog, retired and closing bits
// only make a stream run: what they announce is read from the ring, the
// retired word and the gate, so a bit taken before the slot was live loses
// nothing.
struct Facts final {
    bool writable{false};
    bool returned{false};
};

void serve_stream(LoopState& state, const u32 slot, const Facts facts) noexcept {
    StreamRecord& record = state.streams[slot];
    const u32 word = mask_word(slot);
    const u64 bit = mask_bit(slot);
    if (facts.returned) {
        state.returned[word] &= ~bit;
        take_returned(state, record, slot);
    }
    advance_head(state, record, slot);
    // A close: the gate is the request; the closing bit only made us look.
    const u64 gate = load_acquire(record.gate);
    if ((gate & detail::gate_accepting) == 0) {
        const CloseMode mode = (gate & detail::gate_discard) != 0 ? CloseMode::discard : CloseMode::flush;
        if (record.life.state() == LifeState::open) {
            begin_close(state, record, slot, mode, StreamEnd::closed());
        } else if (record.life.state() == LifeState::closing && mode == CloseMode::discard) {
            record.close_mode = CloseMode::discard;
        }
    }
    // The readable bit is read here, after the packets and the retires were
    // taken, not when the pass built its run mask: take_returned and
    // advance_head set it as they move receive to ready, and receive_pass
    // below acts on that at once. Read before them, the bit would outlive
    // this call; on Windows receive_pass has by then lent the record to the
    // next probe, and the next pass's edge in probe_lent is a violation
    // (the stream ended with protocol_violation after its second read).
    // Consumed here, the bit is set on Windows only while receive is ready.
    if ((state.readable[word] & bit) != 0 && (state.paused[word] & bit) == 0) {
        state.readable[word] &= ~bit;
        note(state, record, record.receive.edge());
    }
    if (record.receive.state() == ReceiveState::ready && record.life.state() == LifeState::open) {
        receive_pass(state, record, slot);
    }
    if (record.send.state() == SendState::idle && ticket_ready(record, record.send_next)) {
        note(state, record, record.send.published());
    }
    if (facts.writable) {
        state.writable[word] &= ~bit;
        note(state, record, record.send.edge());
    }
    const LifeState life = record.life.state();
    if (life == LifeState::open || (life == LifeState::closing && record.close_mode == CloseMode::flush)) {
        gather_send(state, record, slot);
    }
    if (record.violated) {
        record.violated = false;
        begin_close(state, record, slot, CloseMode::discard, StreamEnd::protocol_violation());
    }
    if (record.life.state() == LifeState::closing) {
        const SendState send = record.send.state();
        if (record.close_mode == CloseMode::discard || send == SendState::idle || send == SendState::ended ||
            send == SendState::failed || send == SendState::closed) {
            finish_close(state, record, slot);
        }
    }
    if (pay_debt(state, record, slot)) return;
    // A violation found while closing: counted; the close is already under way.
    record.violated = false;
    check_stream(record);
    mirror_stream(record);
}

// ---- Listeners (section 6) ----

void raise_listener_ended(ListenerRecord& record, const u32 listener, const StreamEnd& end) noexcept {
    if (record.ended_raised) return;
    record.ended_raised = true;
    if (record.options.events.ended == nullptr) return;
    const ListenerId id{listener, record.generation};
    STXLIB_EARLY_EXIT_WHOLE("the listener is closed and marked ended; no lock exists in the loop");
    record.options.events.ended(record.options.events.context, id, end);
}

void raise_refused(ListenerRecord& record, const u32 listener, const PeerRefusal why) noexcept {
    if (record.options.events.refused == nullptr) return;
    const ListenerId id{listener, record.generation};
    STXLIB_EARLY_EXIT_WHOLE("the refused handle is closed and counted; no lock exists in the loop");
    record.options.events.refused(record.options.events.context, id, why);
}

void free_listener(LoopState& state, ListenerRecord& record, const u32 listener) noexcept {
    if (record.machine.state() != detail::ListenerState::closed || !record.open) return;
    record.open = false;
    record.generation += 1;
    store_release(record.gate, detail::gate_with_generation(record.generation));
    static_cast<void>(fetch_or_release(state.listener_free, static_cast<u64>(1) << listener));
}

void close_listening(LoopState& state, ListenerRecord& record, const u32 listener, const StreamEnd& end) noexcept {
    if (!record.open || record.machine.state() == detail::ListenerState::closed ||
        record.machine.state() == detail::ListenerState::cancelling) {
        return;
    }
    const Step step = record.machine.close();
    if (step == Step::owed) {
        static_cast<void>(record.machine.cancel_lent());
        backend::cancel_accept(state, listener);
    }
    u64 expected = load_acquire(record.gate);
    bool cleared = false;
    while (!cleared) cleared = compare_exchange(record.gate, expected, expected & ~detail::gate_accepting);
    backend::close_listener(state, listener);
    record.handle = -1;
    raise_listener_ended(record, listener, end);
    free_listener(state, record, listener);
}

void serve_listener(LoopState& state, const u32 listener, const bool ready, const bool returned) noexcept {
    ListenerRecord& record = state.listeners[listener];
    const u64 bit = static_cast<u64>(1) << listener;
    if (!record.open) return;
    if (returned) {
        const backend::AcceptReturned packet = backend::take_accept_returned(state, listener);
        const detail::ListenerState machine = record.machine.state();
        if (machine == detail::ListenerState::cancelling) {
            static_cast<void>(record.machine.lent_returned());
            free_listener(state, record, listener);
            return;
        }
        if (machine == detail::ListenerState::accept_lent) {
            if (packet.connected) {
                static_cast<void>(record.machine.accept_completed());
                state.listener_ready |= bit;
            } else {
                static_cast<void>(record.machine.host_failed());
                close_listening(state, record, listener, StreamEnd::failed(packet.code));
                return;
            }
        }
    }
    const bool stop = load_word(state.stopping) != 0;
    if (stop || (load_acquire(record.gate) & detail::gate_accepting) == 0) {
        close_listening(state, record, listener, stop ? StreamEnd::stopped() : StreamEnd::closed());
        return;
    }
    if (!ready && (state.listener_ready & bit) == 0) return;
    state.listener_ready &= ~bit;
    constexpr u32 accepts_per_pass = 16;
    for (u32 accepts = 0; accepts < accepts_per_pass; ++accepts) {
        if (record.machine.state() != detail::ListenerState::listening) return;
        const backend::AcceptStep step = backend::accept(state, listener);
        state.counters.system_calls += 1;
        switch (step.kind) {
        case backend::AcceptStep::Kind::accepted: {
            // The user's own (section 4): the peer's user is read before
            // anything is, and another user's connection is closed unread.
            const backend::PeerCheck peer = backend::check_peer(state, listener, step.handle);
            if (peer.verdict != backend::PeerCheck::Verdict::same_user) {
                backend::close_raw(state, step.handle, backend::local_kind());
                state.counters.refused_connections += 1;
                raise_refused(record, listener,
                              peer.verdict == backend::PeerCheck::Verdict::other_user ? PeerRefusal::other_user
                                                                                     : PeerRefusal::unknown_user);
                break;
            }
            OperationResult<StreamId> stream =
                adopt_handle(state, step.handle, backend::local_kind(), record.options.stream,
                             record.options.stream_events, "stxlib.io.accept");
            if (stream.failed()) {
                state.counters.refused_connections += 1;
                raise_refused(record, listener, PeerRefusal::no_slot);
                break;
            }
            if (record.options.events.accepted != nullptr) {
                const ListenerId id{listener, record.generation};
                STXLIB_EARLY_EXIT_WHOLE("the stream is adopted and published; no lock exists in the loop");
                record.options.events.accepted(record.options.events.context, id, *stream.value(), peer.process);
            }
            break;
        }
        case backend::AcceptStep::Kind::would_block:
            return;
        case backend::AcceptStep::Kind::accept_lent:
            static_cast<void>(record.machine.accept_issued());
            return;
        case backend::AcceptStep::Kind::failed:
        default:
            static_cast<void>(record.machine.host_failed());
            close_listening(state, record, listener, StreamEnd::failed(step.code));
            return;
        }
    }
    state.listener_ready |= bit;
}

void serve_listeners(LoopState& state) noexcept {
    if (state.limits.listeners == 0) return;
    const u64 adopted = take_word(state.listener_adopted);
    const u64 closing = take_word(state.listener_closing);
    state.listener_ready |= adopted;
    u64 run = adopted | closing | state.listener_ready | state.listener_returned;
    if (load_word(state.stopping) != 0) {
        for (u32 listener = 0; listener < state.limits.listeners; ++listener) {
            if (state.listeners[listener].open) run |= static_cast<u64>(1) << listener;
        }
    }
    while (run != 0) {
        const u32 listener = lowest_index(run);
        run &= run - 1;
        const u64 bit = static_cast<u64>(1) << listener;
        const bool ready = (state.listener_ready & bit) != 0;
        const bool returned = (state.listener_returned & bit) != 0;
        state.listener_returned &= ~bit;
        serve_listener(state, listener, ready, returned);
    }
}

// ---- The pass (section 8) ----

[[nodiscard]] bool has_work(const LoopState& state) noexcept {
    for (u32 word = 0; word < state.words; ++word) {
        const u64 run = ((state.readable[word] & ~state.paused[word]) | state.writable[word] | state.returned[word]) &
                        state.live[word];
        if (run != 0) return true;
    }
    const bool result = state.listener_ready != 0 || state.listener_returned != 0;
    return result;
}

// The waiter's half of the wake protocol (section 3.2;
// proofs/genmc/stxlib_io_cancel.c, scenario 1): clear posted, re-read every
// fact a poster stores, and sleep only when none is there.
[[nodiscard]] bool sleep_or_poll(LoopState& state) noexcept {
    store_word(state.posted, 0);
    bool pending = load_word(state.woken) != 0 || (load_word(state.stopping) != 0 && !state.stop_seen);
    pending = pending || __atomic_load_n(&state.listener_adopted, __ATOMIC_SEQ_CST) != 0 ||
              __atomic_load_n(&state.listener_closing, __ATOMIC_SEQ_CST) != 0;
    for (u32 word = 0; word < state.words && !pending; ++word) {
        const u64 facts = __atomic_load_n(&state.backlog[word], __ATOMIC_SEQ_CST) |
                          __atomic_load_n(&state.retired[word], __ATOMIC_SEQ_CST) |
                          __atomic_load_n(&state.closing[word], __ATOMIC_SEQ_CST) |
                          __atomic_load_n(&state.adopted[word], __ATOMIC_SEQ_CST);
        pending = facts != 0;
    }
    if (pending) {
        store_word(state.posted, 1);
        return false;
    }
    return true;
}

void take_adopted(LoopState& state) noexcept {
    for (u32 word = 0; word < state.words; ++word) {
        u64 adopted = take_word(state.adopted[word]);
        if (adopted == 0) continue;
        state.live[word] |= adopted;
        // The first pass reads (receive starts ready, so an edge that came
        // before the registration is not lost) and looks at the ring.
        state.readable[word] |= adopted;
        state.writable[word] |= adopted;
        state.counters.streams_open += bit_count(adopted);
    }
}

void stop_streams(LoopState& state) noexcept {
    for (u32 word = 0; word < state.words; ++word) {
        u64 live = state.live[word];
        while (live != 0) {
            const u32 slot = word * 64 + lowest_index(live);
            live &= live - 1;
            StreamRecord& record = state.streams[slot];
            if (record.life.state() == LifeState::open || record.life.state() == LifeState::closing) {
                begin_close(state, record, slot, CloseMode::discard, StreamEnd::stopped());
                state.writable[word] |= mask_bit(slot);
            }
        }
    }
}

// Every slot closed and no record lent to the host (section 6). Lanes still
// claimed and grants still held do not count.
[[nodiscard]] bool settled(const LoopState& state) noexcept {
    for (u32 word = 0; word < state.words; ++word) {
        u64 live = state.live[word];
        while (live != 0) {
            const StreamRecord& record = state.streams[word * 64 + lowest_index(live)];
            live &= live - 1;
            if (record.life.state() == LifeState::open || record.life.state() == LifeState::closing) return false;
            if (record.receive.state() == ReceiveState::cancelling || record.send.state() == SendState::cancelling) {
                return false;
            }
        }
    }
    for (u32 listener = 0; listener < state.limits.listeners; ++listener) {
        if (state.listeners[listener].open) return false;
    }
    return true;
}

void publish_counters(LoopState& state) noexcept {
    const detail::Counters& from = state.counters;
    detail::Counters& to = state.published;
    store_relaxed(to.passes, from.passes);
    store_relaxed(to.wakes, from.wakes);
    store_relaxed(to.events, from.events);
    store_relaxed(to.system_calls, from.system_calls);
    store_relaxed(to.bytes_received, from.bytes_received);
    store_relaxed(to.bytes_sent, from.bytes_sent);
    store_relaxed(to.messages_received, from.messages_received);
    store_relaxed(to.messages_sent, from.messages_sent);
    store_relaxed(to.receive_pauses, from.receive_pauses);
    store_relaxed(to.stale_completions, from.stale_completions);
    store_relaxed(to.protocol_violations, from.protocol_violations);
    store_relaxed(to.refused_connections, from.refused_connections);
    __atomic_store_n(&to.streams_open, from.streams_open, __ATOMIC_RELAXED);
    __atomic_store_n(&to.debts_owed, from.debts_owed, __ATOMIC_RELAXED);
}

// Walks the run mask from the rotating cursor, so no stream is always first.
[[nodiscard]] u32 serve_streams(LoopState& state) noexcept {
    const u32 words = state.words;
    const u32 first_word = mask_word(state.cursor);
    const u64 below_cursor = mask_bit(state.cursor) - 1;
    u64 held_back = 0;
    u32 served = 0;
    u32 last = state.cursor;
    for (u32 step = 0; step <= words; ++step) {
        const u32 word = (first_word + step) % words;
        u64 run = 0;
        if (step == words) {
            run = held_back;
        } else {
            const u64 taken = take_word(state.backlog[word]) | take_word(state.retired[word]) |
                              take_word(state.closing[word]);
            run = ((state.readable[word] & ~state.paused[word]) | state.writable[word] | state.returned[word] |
                   taken) &
                  state.live[word];
            if (step == 0) {
                held_back = run & below_cursor;
                run &= ~below_cursor;
            }
        }
        while (run != 0) {
            const u32 index = lowest_index(run);
            run &= run - 1;
            const u32 slot = word * 64 + index;
            const u64 bit = static_cast<u64>(1) << index;
            Facts facts;
            facts.writable = (state.writable[word] & bit) != 0;
            facts.returned = (state.returned[word] & bit) != 0;
            serve_stream(state, slot, facts);
            served += 1;
            last = slot;
        }
    }
    if (served != 0) state.cursor = last + 1 < state.limits.streams ? last + 1 : 0;
    return served;
}

[[nodiscard]] OperationResult<u32> harvest(LoopState& state, const bool block) noexcept {
    if (!block) return backend::wait(state, false);
    const trace::WaitScope waiting{};
    return backend::wait(state, true);
}

// One pass: sleep (or poll), harvest, take the shared facts, serve.
[[nodiscard]] OperationResult<u32> serve_pass(LoopState& state, const bool may_block) noexcept {
    bool block = may_block && !has_work(state);
    if (block) block = sleep_or_poll(state);
    const OperationResult<u32> harvested = harvest(state, block);
    if (block) {
        store_word(state.posted, 1);
        state.counters.wakes += 1;
    }
    if (harvested.failed()) return OperationResult<u32>::failure(*harvested.error());
    state.counters.events += *harvested.value();
    store_word(state.woken, 0);
    take_adopted(state);
    if (load_word(state.stopping) != 0) {
        state.stop_seen = true;
        stop_streams(state);
    }
    serve_listeners(state);
    const u32 served = serve_streams(state);
    if (state.ui_requested) {
        state.ui_requested = false;
        if (state.ui.post != nullptr && exchange_word(state.ui_posted, 1) == 0) {
            STXLIB_EARLY_EXIT_WHOLE("the pass is finished but for its counters; no lock exists in the loop");
            state.ui.post(state.ui.context);
        }
    }
    state.counters.passes += 1;
    publish_counters(state);
    return OperationResult<u32>::success(served);
}

// Marks the loop served by this thread for the scope (one waiter, section 3).
class Serving final {
public:
    explicit Serving(LoopState& state) noexcept : state_(state) {
        STXLIB_REQUIRE(exchange_word(state_.serving, 1) == 0, "stxlib::io: a loop served by two threads at once");
    }
    ~Serving() { store_word(state_.serving, 0); }
    Serving(const Serving&) = delete;
    Serving& operator=(const Serving&) = delete;

private:
    LoopState& state_;
};

[[nodiscard]] OperationStatus run_state(LoopState& state) noexcept {
    const Serving serving(state);
    for (;;) {
        const OperationResult<u32> pass = serve_pass(state, true);
        if (pass.failed()) return pass.status();
        if (load_word(state.stopping) != 0 && settled(state)) return OperationStatus::success();
    }
}

void loop_thread_entry(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    LoopState& state = *static_cast<LoopState*>(context);
    static_cast<void>(run_state(state));
}

// ---- The block (section 2, "Allocation") ----

[[nodiscard]] bool add_size(usize& total, const usize bytes) noexcept {
    const bool result = !__builtin_add_overflow(total, bytes, &total);
    return result;
}

[[nodiscard]] bool multiply_size(const usize first, const usize second, usize& product) noexcept {
    const bool result = !__builtin_mul_overflow(first, second, &product);
    return result;
}

[[nodiscard]] bool round_size(usize& bytes) noexcept {
    if (!add_size(bytes, 63)) return false;
    bytes &= ~static_cast<usize>(63);
    return true;
}

struct Layout final {
    usize streams{0};
    usize listeners{0};
    usize masks{0};
    usize windows{0};
    usize window_stride{0};
    usize lanes{0};
    usize lane_stride{0};
    usize backend{0};
    usize total{0};
};

// Offsets of each part, every product checked; false when they overflow.
// The loop's mask arrays (readable through free_slots), words each.
constexpr usize mask_arrays = 10;

[[nodiscard]] bool layout_of(const LoopLimits& limits, const u32 words, Layout& layout) noexcept {
    usize at = sizeof(LoopState);
    bool fits = round_size(at);
    layout.streams = at;
    usize bytes = 0;
    fits = fits && multiply_size(limits.streams, sizeof(StreamRecord), bytes) && add_size(at, bytes) && round_size(at);
    layout.listeners = at;
    fits = fits && multiply_size(limits.listeners, sizeof(ListenerRecord), bytes) && add_size(at, bytes) &&
           round_size(at);
    layout.masks = at;
    fits = fits && multiply_size(static_cast<usize>(words) * mask_arrays, sizeof(u64), bytes) && add_size(at, bytes) &&
           round_size(at);
    layout.window_stride = limits.receive_window_bytes;
    fits = fits && round_size(layout.window_stride);
    layout.windows = at;
    fits = fits && multiply_size(limits.streams, layout.window_stride, bytes) && add_size(at, bytes);
    fits = fits && multiply_size(limits.lanes, limits.lane_bytes, layout.lane_stride) && round_size(layout.lane_stride);
    layout.lanes = at;
    fits = fits && multiply_size(limits.streams, layout.lane_stride, bytes) && add_size(at, bytes);
    layout.backend = at;
    fits = fits && add_size(at, backend::record_bytes(limits.streams, limits.listeners)) && round_size(at);
    layout.total = at;
    return fits;
}

// Closes everything a loop still holds before its block is released: the
// shutdown run while a slot is open or a record lent, then the debts that
// need no host (published claims).
void shut_down(LoopState& state) noexcept {
    bool any_live = false;
    for (u32 word = 0; word < state.words; ++word) any_live = any_live || state.live[word] != 0;
    for (u32 listener = 0; listener < state.limits.listeners; ++listener) {
        any_live = any_live || state.listeners[listener].open;
    }
    any_live = any_live || __atomic_load_n(&state.listener_adopted, __ATOMIC_SEQ_CST) != 0;
    for (u32 word = 0; word < state.words; ++word) {
        any_live = any_live || __atomic_load_n(&state.adopted[word], __ATOMIC_SEQ_CST) != 0;
    }
    if (!any_live) return;
    static_cast<void>(exchange_word(state.stopping, 1));
    const OperationStatus ran = run_state(state);
    STXLIB_REQUIRE(ran.succeeded() || settled(state),
                   "stxlib::io: the loop's shutdown failed with records still lent to the host");
    for (u32 word = 0; word < state.words; ++word) {
        u64 live = state.live[word];
        while (live != 0) {
            const u32 slot = word * 64 + lowest_index(live);
            live &= live - 1;
            static_cast<void>(pay_debt(state, state.streams[slot], slot));
        }
    }
}

} // namespace

// ---- LaneClaim ----

LaneClaim::~LaneClaim() {
    if (state_ != nullptr) static_cast<void>(publish(0));
}

LaneClaim::LaneClaim(LaneClaim&& other) noexcept
    : state_(other.state_), ticket_(other.ticket_), slot_(other.slot_), lanes_(other.lanes_), result_(other.result_) {
    other.state_ = nullptr;
    other.lanes_ = 0;
}

usize LaneClaim::capacity() const noexcept {
    if (state_ == nullptr) return 0;
    const usize result = static_cast<usize>(bit_count(lanes_)) * (*state_).limits.lane_bytes;
    return result;
}

u32 LaneClaim::segment_count() const noexcept {
    const u32 result = bit_count(lanes_);
    return result;
}

MutableView<Byte> LaneClaim::segment(const u32 index) & noexcept {
    STXLIB_REQUIRE(state_ != nullptr && index < bit_count(lanes_), "LaneClaim::segment: no such segment");
    const usize lane_bytes = (*state_).limits.lane_bytes;
    Byte* const lane = (*state_).streams[slot_].slab + static_cast<usize>(nth_index(lanes_, index)) * lane_bytes;
    const MutableView<Byte> result(lane, lane_bytes);
    return result;
}

SendResult LaneClaim::publish(const usize written) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "LaneClaim::publish: nothing claimed");
    LoopState& state = *state_;
    const usize lane_bytes = state.limits.lane_bytes;
    STXLIB_REQUIRE(written <= static_cast<usize>(bit_count(lanes_)) * lane_bytes,
                   "LaneClaim::publish: more bytes than the claim holds");
    StreamRecord& record = state.streams[slot_];
    // An empty message keeps one lane until the waiter walks it, so every
    // outstanding ticket holds a lane and the ring never collides.
    const u32 needed = written == 0 ? 1 : static_cast<u32>((written + lane_bytes - 1) / lane_bytes);
    const u64 used = lowest_bits(lanes_, needed);
    const u64 unused = lanes_ & ~used;
    u64 rest = used;
    while (rest != 0) {
        require_moved(record.lanes[lowest_index(rest)].publish());
        rest &= rest - 1;
    }
    rest = unused;
    while (rest != 0) {
        require_moved(record.lanes[lowest_index(rest)].release_unused());
        rest &= rest - 1;
    }
    if (unused != 0) static_cast<void>(fetch_or_release(record.gate, unused));
    const u32 index = static_cast<u32>(ticket_ & (detail::ring_size - 1));
    record.lengths[index] = written;
    store_release(record.ring[index], (ticket_ << detail::ring_ticket_shift) | used);
    fetch_or_fact(state.backlog[mask_word(slot_)], mask_bit(slot_));
    post_fact(state);
    const u64 gate = load_acquire(record.gate);
    state_ = nullptr;
    lanes_ = 0;
    result_ = (gate & detail::gate_accepting) != 0 ? SendResult::accepted : SendResult::refused_closed;
    return result_;
}

// ---- Loop ----

OperationResult<Loop> Loop::create(const LoopLimits& limits) noexcept {
    const Operation operation = "stxlib.io.create";
    if (!::stxlib::detail::ic::io_loop::admits_create_streams(limits.streams)) {
        return OperationResult<Loop>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    if (!::stxlib::detail::ic::io_loop::admits_create_listeners(limits.listeners)) {
        return OperationResult<Loop>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    if (!::stxlib::detail::ic::io_loop::admits_create_lanes(limits.lanes)) {
        return OperationResult<Loop>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    if (!::stxlib::detail::ic::io_loop::admits_create_lane_bytes(limits.lane_bytes)) {
        return OperationResult<Loop>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    if (!::stxlib::detail::ic::io_loop::admits_create_window(limits.receive_window_bytes)) {
        return OperationResult<Loop>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    const u32 words = (limits.streams + 63) / 64;
    Layout layout;
    if (!layout_of(limits, words, layout)) {
        return OperationResult<Loop>::failure(
            host_failure::record(ErrorKind::limit_exceeded, operation, HostCode::none));
    }
    Byte* const block = static_cast<Byte*>(memory::allocate(layout.total, 64));
    if (block == nullptr) {
        return OperationResult<Loop>::failure(
            host_failure::record(ErrorKind::out_of_memory, operation, HostCode::none));
    }
    std::memset(block, 0, layout.total);
    LoopState* const state = ::new (static_cast<void*>(block)) LoopState();
    (*state).limits = limits;
    (*state).words = words;
    (*state).tokens = limits.streams + limits.listeners;
    (*state).all_lanes = (static_cast<u64>(1) << limits.lanes) - 1;
    (*state).block_bytes = layout.total;
    // Every part of the block is 64-aligned (round_size; the block itself
    // is allocated at 64). Each record and mask word is created in place
    // first, then reached through storage_as (stxlib/casts.hpp).
    for (usize index = 0; index < mask_arrays * words; ++index) {
        static_cast<void>(::new (static_cast<void*>(block + layout.masks + index * sizeof(u64))) u64{0});
    }
    u64* const masks = storage_as<u64, 64>(block + layout.masks);
    u64** const arrays[] = {&(*state).readable, &(*state).writable, &(*state).paused,   &(*state).live,
                            &(*state).returned, &(*state).backlog,  &(*state).retired,  &(*state).closing,
                            &(*state).adopted,  &(*state).free_slots};
    static_assert(sizeof(arrays) / sizeof(arrays[0]) == mask_arrays, "one mask array per pointer");
    for (usize array = 0; array < mask_arrays; ++array) *arrays[array] = masks + array * words;
    for (u32 slot = 0; slot < limits.streams; ++slot) {
        Byte* const place = block + layout.streams + static_cast<usize>(slot) * sizeof(StreamRecord);
        StreamRecord* const record = ::new (static_cast<void*>(place)) StreamRecord();
        (*record).window = block + layout.windows + static_cast<usize>(slot) * layout.window_stride;
        (*record).slab = block + layout.lanes + static_cast<usize>(slot) * layout.lane_stride;
        (*record).gate = detail::gate_with_generation(0) | (*state).all_lanes;
        // Free from the start, so poisoned like every free slot.
        poison_released_stream(*record);
        (*state).free_slots[mask_word(slot)] |= mask_bit(slot);
    }
    (*state).streams = storage_as<StreamRecord, 64>(block + layout.streams);
    for (u32 listener = 0; listener < limits.listeners; ++listener) {
        Byte* const place = block + layout.listeners + static_cast<usize>(listener) * sizeof(ListenerRecord);
        static_cast<void>(::new (static_cast<void*>(place)) ListenerRecord());
        (*state).listener_free |= static_cast<u64>(1) << listener;
    }
    (*state).listeners = limits.listeners == 0 ? nullptr : storage_as<ListenerRecord, 64>(block + layout.listeners);
    (*state).backend_records = block + layout.backend;
    // A write to a closed peer is EPIPE, never a signal (section 4, POSIX).
    ignore_broken_pipes();
    const OperationStatus opened = backend::open(*state);
    if (opened.failed()) {
        memory::release(block);
        return OperationResult<Loop>::failure(*opened.error());
    }
    Loop loop;
    loop.state_ = state;
    return OperationResult<Loop>::success(static_cast<Loop&&>(loop));
}

Loop::~Loop() {
    if (state_ == nullptr) return;
    LoopState* const state = state_;
    STXLIB_REQUIRE(load_word((*state).serving) == 0, "stxlib::io: a loop destroyed while it is served");
    shut_down(*state);
    for (u32 word = 0; word < (*state).words; ++word) {
        STXLIB_REQUIRE((*state).live[word] == 0,
                       "stxlib::io: a loop destroyed with a LaneClaim alive or a grant held (spec section 2)");
    }
    backend::close(*state);
    // The block goes back to the allocator addressable: its free slots'
    // records are poisoned.
    stxlib::detail::unpoison_region(state, (*state).block_bytes);
    // Let go before release (AGENTS.md, rule 1).
    state_ = nullptr;
    memory::release(state);
}

OperationResult<u32> Loop::serve(const Wait wait) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::serve on an empty loop");
    const Serving serving(*state_);
    // Not const: OperationResult moves out (its copy is deleted).
    OperationResult<u32> result = serve_pass(*state_, wait == Wait::block);
    return result;
}

OperationStatus Loop::run() noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::run on an empty loop");
    const OperationStatus result = run_state(*state_);
    return result;
}

i64 Loop::wait_handle() const noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::wait_handle on an empty loop");
    const i64 result = backend::wait_handle(*state_);
    return result;
}

void Loop::set_ui_wake(const UiWake& hook) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::set_ui_wake on an empty loop");
    (*state_).ui = hook;
}

void Loop::request_ui_wake() noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::request_ui_wake on an empty loop");
    (*state_).ui_requested = true;
}

void Loop::wake() noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::wake on an empty loop");
    store_word((*state_).woken, 1);
    post_fact(*state_);
}

void Loop::stop() noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::stop on an empty loop");
    static_cast<void>(exchange_word((*state_).stopping, 1));
    post_fact(*state_);
}

void Loop::ui_wake_taken() noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::ui_wake_taken on an empty loop");
    store_word((*state_).ui_posted, 0);
}

LoopProgress Loop::progress() const noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::progress on an empty loop");
    const detail::Counters& from = (*state_).published;
    LoopProgress result;
    result.passes = load_relaxed(from.passes);
    result.wakes = load_relaxed(from.wakes);
    result.events = load_relaxed(from.events);
    result.system_calls = load_relaxed(from.system_calls);
    result.bytes_received = load_relaxed(from.bytes_received);
    result.bytes_sent = load_relaxed(from.bytes_sent);
    result.messages_received = load_relaxed(from.messages_received);
    result.messages_sent = load_relaxed(from.messages_sent);
    result.send_refusals = load_relaxed((*state_).send_refusals);
    result.receive_pauses = load_relaxed(from.receive_pauses);
    result.stale_completions = load_relaxed(from.stale_completions);
    result.protocol_violations = load_relaxed(from.protocol_violations);
    result.refused_connections = load_relaxed(from.refused_connections);
    result.streams_open = __atomic_load_n(&from.streams_open, __ATOMIC_RELAXED);
    result.debts_owed = __atomic_load_n(&from.debts_owed, __ATOMIC_RELAXED);
    return result;
}

bool Loop::stream_progress(const StreamId stream, StreamProgress& progress) const noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::stream_progress on an empty loop");
    if (stream.slot >= (*state_).limits.streams) return false;
    StreamRecord& record = (*state_).streams[stream.slot];
    const u64 gate = load_acquire(record.gate);
    if ((gate & detail::gate_taken) == 0 || detail::gate_generation(gate) != stream.generation) return false;
    const u32 states = __atomic_load_n(&record.states, __ATOMIC_RELAXED);
    progress.life = static_cast<LifeState>(states & 0xff);
    progress.receive = static_cast<ReceiveState>((states >> 8) & 0xff);
    progress.send = static_cast<SendState>((states >> 16) & 0xff);
    progress.free_lanes = bit_count(gate & detail::gate_lane_bits);
    progress.bytes_received = load_relaxed(record.bytes_received);
    progress.bytes_sent = load_relaxed(record.bytes_sent);
    progress.messages_received = load_relaxed(record.messages_received);
    progress.messages_sent = load_relaxed(record.messages_sent);
    return true;
}

OperationResult<StreamId> Loop::adopt(const i64 handle, const HandleKind kind, const StreamOptions& options,
                                      const StreamEvents& events) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::adopt on an empty loop");
    OperationResult<StreamId> result = adopt_handle(*state_, handle, kind, options, events, "stxlib.io.adopt");
    return result;
}

OperationResult<StreamPair> Loop::open_pair(const StreamOptions& first_options, const StreamEvents& first_events,
                                            const StreamOptions& second_options,
                                            const StreamEvents& second_events) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::open_pair on an empty loop");
    const Operation operation = "stxlib.io.open_pair";
    OperationResult<backend::HandlePair> pair = backend::open_pair(*state_);
    if (pair.failed()) return OperationResult<StreamPair>::failure(*pair.error());
    const backend::HandlePair handles = *pair.value();
    const HandleKind kind = backend::local_kind();
    OperationResult<StreamId> first =
        adopt_handle(*state_, handles.first, kind, first_options, first_events, operation);
    if (first.failed()) {
        backend::close_raw(*state_, handles.second, kind);
        return OperationResult<StreamPair>::failure(*first.error());
    }
    OperationResult<StreamId> second =
        adopt_handle(*state_, handles.second, kind, second_options, second_events, operation);
    if (second.failed()) {
        static_cast<void>(close(*first.value(), CloseMode::discard));
        return OperationResult<StreamPair>::failure(*second.error());
    }
    const StreamPair result{*first.value(), *second.value()};
    return OperationResult<StreamPair>::success(result);
}

OperationResult<StreamId> Loop::connect_local(const TextView name, const StreamOptions& options,
                                              const StreamEvents& events) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::connect_local on an empty loop");
    OperationResult<i64> handle = backend::connect_local(name);
    if (handle.failed()) return OperationResult<StreamId>::failure(*handle.error());
    OperationResult<StreamId> result =
        adopt_handle(*state_, *handle.value(), backend::local_kind(), options, events, "stxlib.io.connect_local");
    return result;
}

OperationResult<ListenerId> Loop::listen_local(const TextView name, const ListenerOptions& options) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::listen_local on an empty loop");
    const Operation operation = "stxlib.io.listen_local";
    LoopState& state = *state_;
    StreamSizes sizes;
    if (!stream_sizes(state, options.stream, sizes)) {
        return OperationResult<ListenerId>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    u64 expected = load_acquire(state.listener_free);
    u32 listener = u32_max;
    while (expected != 0) {
        const u32 index = lowest_index(expected);
        if (compare_exchange(state.listener_free, expected, expected & ~(static_cast<u64>(1) << index))) {
            listener = index;
            break;
        }
    }
    if (listener == u32_max) {
        return OperationResult<ListenerId>::failure(
            host_failure::record(ErrorKind::limit_exceeded, operation, HostCode::table_full));
    }
    ListenerRecord& record = state.listeners[listener];
    record.options = options;
    record.ended_raised = false;
    const OperationStatus listening = backend::listen(state, listener, name);
    if (listening.failed()) {
        static_cast<void>(fetch_or_release(state.listener_free, static_cast<u64>(1) << listener));
        return OperationResult<ListenerId>::failure(*listening.error());
    }
    static_cast<void>(record.machine.start());
    record.open = true;
    store_release(record.gate,
                  detail::gate_accepting | detail::gate_taken | detail::gate_with_generation(record.generation));
    fetch_or_fact(state.listener_adopted, static_cast<u64>(1) << listener);
    post_fact(state);
    const ListenerId result{listener, record.generation};
    return OperationResult<ListenerId>::success(result);
}

CloseResult Loop::close_listener(const ListenerId listener) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::close_listener on an empty loop");
    LoopState& state = *state_;
    if (listener.slot >= state.limits.listeners) return CloseResult::refused_stale;
    ListenerRecord& record = state.listeners[listener.slot];
    u64 expected = load_acquire(record.gate);
    for (;;) {
        if ((expected & detail::gate_taken) == 0 || detail::gate_generation(expected) != listener.generation) {
            return CloseResult::refused_stale;
        }
        if ((expected & detail::gate_accepting) == 0) return CloseResult::already_closing;
        if (compare_exchange(record.gate, expected, expected & ~detail::gate_accepting)) break;
    }
    fetch_or_fact(state.listener_closing, static_cast<u64>(1) << listener.slot);
    post_fact(state);
    return CloseResult::accepted;
}

LoopState& LoopCalls::state_of(Loop& loop) noexcept {
    STXLIB_REQUIRE(loop.state_ != nullptr, "LoopCalls::state_of on an empty loop");
    return *loop.state_;
}

LaneClaim Loop::claim(const StreamId stream, const usize bytes) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::claim on an empty loop");
    LaneClaim result = LoopCalls::claim(*state_, stream, bytes);
    return result;
}

LaneClaim LoopCalls::claim(LoopState& state, const StreamId stream, const usize bytes) noexcept {
    LaneClaim result;
    u64 lanes = 0;
    u64 ticket = 0;
    result.result_ = claim_lanes(state, stream, bytes, lanes, ticket);
    if (result.result_ == SendResult::accepted) {
        result.state_ = &state;
        result.ticket_ = ticket;
        result.slot_ = stream.slot;
        result.lanes_ = static_cast<u32>(lanes);
    }
    return result;
}

SendResult Loop::send(const StreamId stream, const View<Byte> bytes) noexcept {
    LaneClaim claimed = claim(stream, bytes.count());
    if (!claimed.claimed()) return claimed.result();
    const usize lane_bytes = (*state_).limits.lane_bytes;
    usize copied = 0;
    for (u32 index = 0; copied < bytes.count(); ++index) {
        const MutableView<Byte> lane = claimed.segment(index);
        const usize chunk = bytes.count() - copied < lane_bytes ? bytes.count() - copied : lane_bytes;
        std::memcpy(lane.data(), bytes.data() + copied, chunk);
        copied += chunk;
    }
    const SendResult result = claimed.publish(bytes.count());
    return result;
}

CloseResult Loop::close(const StreamId stream, const CloseMode mode) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::close on an empty loop");
    const CloseResult result = LoopCalls::close(*state_, stream, mode);
    return result;
}

CloseResult LoopCalls::close(LoopState& state, const StreamId stream, const CloseMode mode) noexcept {
    if (stream.slot >= state.limits.streams) return CloseResult::refused_stale;
    StreamRecord& record = state.streams[stream.slot];
    const u64 discard = mode == CloseMode::discard ? detail::gate_discard : 0;
    u64 expected = load_acquire(record.gate);
    CloseResult result = CloseResult::accepted;
    for (;;) {
        if ((expected & detail::gate_taken) == 0 || detail::gate_generation(expected) != stream.generation) {
            return CloseResult::refused_stale;
        }
        if ((expected & detail::gate_accepting) == 0) {
            // Already closing; a discard upgrades a flush (section 5.4).
            if (discard == 0 || (expected & detail::gate_discard) != 0) return CloseResult::already_closing;
            result = CloseResult::already_closing;
        }
        if (compare_exchange(record.gate, expected, (expected & ~detail::gate_accepting) | discard)) break;
    }
    fetch_or_fact(state.closing[mask_word(stream.slot)], mask_bit(stream.slot));
    post_fact(state);
    return result;
}

void Loop::retire(const Grant& grant) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::retire on an empty loop");
    LoopCalls::retire(*state_, grant);
}

void LoopCalls::retire(LoopState& state, const Grant& grant) noexcept {
    const StreamId stream = grant.stream;
    if (stream.slot >= state.limits.streams) return;
    StreamRecord& record = state.streams[stream.slot];
    const u64 gate = load_acquire(record.gate);
    if ((gate & detail::gate_taken) == 0 || detail::gate_generation(gate) != stream.generation) return;
    store_release(record.retired_end, grant.end);
    fetch_or_fact(state.retired[mask_word(stream.slot)], mask_bit(stream.slot));
    post_fact(state);
}

void Loop::resume(const StreamId stream) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::resume on an empty loop");
    LoopCalls::resume(*state_, stream);
}

void LoopCalls::resume(LoopState& state, const StreamId stream) noexcept {
    if (stream.slot >= state.limits.streams) return;
    StreamRecord& record = state.streams[stream.slot];
    const u64 gate = load_acquire(record.gate);
    if ((gate & detail::gate_taken) == 0 || detail::gate_generation(gate) != stream.generation) return;
    // The request first, then the bit that makes the stream run (the retired
    // mask: the waiter reads the request in advance_head, as it reads
    // retired_end), then the wake (section 3.2).
    store_word(record.resume_requested, 1);
    fetch_or_fact(state.retired[mask_word(stream.slot)], mask_bit(stream.slot));
    post_fact(state);
}

OperationStatus Loop::watch_job(const StreamId stream, const i64 job) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::watch_job on an empty loop");
    LoopState& state = *state_;
    const Operation operation = "stxlib.io.watch_job";
    // A job handle is above 0 on every host that has jobs: 0 is no handle,
    // and -1 is the process's own pseudo-handle, never a job.
    bool live = stream.slot < state.limits.streams && job > 0;
    if (live) {
        const u64 gate = load_acquire(state.streams[stream.slot].gate);
        live = (gate & detail::gate_taken) != 0 && detail::gate_generation(gate) == stream.generation;
    }
    if (!live) {
        return OperationStatus::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    const OperationStatus watched = backend::watch_job(state, stream.slot, stream.generation, job);
    return watched;
}

OperationStatus Loop::watch_process(const StreamId stream, const i64 process) noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "Loop::watch_process on an empty loop");
    LoopState& state = *state_;
    const Operation operation = "stxlib.io.watch_process";
    bool live = stream.slot < state.limits.streams && process > 0;
    if (live) {
        const u64 gate = load_acquire(state.streams[stream.slot].gate);
        live = (gate & detail::gate_taken) != 0 && detail::gate_generation(gate) == stream.generation;
    }
    if (!live) {
        return OperationStatus::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    const OperationStatus watched = backend::watch_process(state, stream.slot, stream.generation, process);
    return watched;
}

// ---- LoopThread and Stopping ----

OperationResult<LoopThread> LoopThread::start(const LoopLimits& limits, const UiWake& ui_wake) noexcept {
    OperationResult<Loop> created = Loop::create(limits);
    if (created.failed()) return OperationResult<LoopThread>::failure(*created.error());
    Loop loop = static_cast<OperationResult<Loop>&&>(created).take_value();
    loop.set_ui_wake(ui_wake);
    OperationResult<Thread> started = Thread::start(&loop_thread_entry, loop.state_);
    if (started.failed()) return OperationResult<LoopThread>::failure(*started.error());
    Thread thread = static_cast<OperationResult<Thread>&&>(started).take_value();
    LoopThread result(static_cast<Loop&&>(loop), static_cast<Thread&&>(thread));
    return OperationResult<LoopThread>::success(static_cast<LoopThread&&>(result));
}

LoopThread::LoopThread(Loop&& loop, Thread&& thread) noexcept
    : loop_(static_cast<Loop&&>(loop)), thread_(static_cast<Thread&&>(thread)) {}

LoopThread::LoopThread(LoopThread&& other) noexcept
    : loop_(static_cast<Loop&&>(other.loop_)), thread_(static_cast<Thread&&>(other.thread_)) {}

LoopThread::~LoopThread() {
    if (!loop_.is_open()) return;
    Stopping stopping = stop();
    // stxc-wait: join stop then join: stop() set the sticky stop bit; run closes every stream and returns
    static_cast<void>(stopping.join());
}

Loop& LoopThread::loop() & noexcept {
    STXLIB_REQUIRE(loop_.state_ != nullptr, "LoopThread::loop on an empty LoopThread");
    return loop_;
}

Stopping LoopThread::stop() noexcept {
    STXLIB_REQUIRE(loop_.state_ != nullptr, "LoopThread::stop on an empty LoopThread");
    // The stop is delivered through the Stopping, which now holds the loop.
    Stopping result(static_cast<Loop&&>(loop_), static_cast<Thread&&>(thread_));
    result.loop_.stop();
    return result;
}

Stopping::Stopping(Loop&& loop, Thread&& thread) noexcept
    : loop_(static_cast<Loop&&>(loop)), thread_(static_cast<Thread&&>(thread)) {}

Stopping::Stopping(Stopping&& other) noexcept
    : loop_(static_cast<Loop&&>(other.loop_)), thread_(static_cast<Thread&&>(other.thread_)) {}

Stopping::~Stopping() {
    if (loop_.is_open()) static_cast<void>(join());
}

JoinResult Stopping::join() noexcept {
    if (loop_.state_ == nullptr) return ::stxlib::JoinResult::not_joinable;
    // stxc-wait: join stop then join: LoopThread::stop set the stop bit before this Stopping was made
    const JoinResult result = thread_.join();
    // The thread's run has returned: the loop is destroyed on this thread.
    const Loop finished(static_cast<Loop&&>(loop_));
    return result;
}

} // namespace stxlib::io
