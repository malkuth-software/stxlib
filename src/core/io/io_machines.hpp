#pragma once

// The I/O layer's state machines (docs/dev/io_layer.md, section 13): a
// stream's lifecycle and its two directions, a send lane, and a listener.
// Each class holds one state and one method per event; each method is
// total. In an admitting state it moves (Step::moved); in every other state
// it changes nothing and says why: the event means nothing there and is
// ignored for the reason the table states (Step::ignored), the event must
// wait for a lent record to come back (Step::owed), or the pair cannot
// happen in a correct loop (Step::violation), which the caller sends to the
// one fallback: the stream fails with StreamEnd::protocol_violation and the
// loop counts it.
//
// The declarations beside this file (stream_life.ic.toml,
// stream_receive.ic.toml, stream_send.ic.toml, lane.ic.toml,
// listener.ic.toml) state the same tables; tools/ic_declarations.py writes
// the `// ic:` lines below from them and tools/ic_deduce.py reads these
// bodies against them.
//
// A stream is the product of its three machines (one record, one waiter).
// The product's invariants, which src/core/io.cpp keeps:
//   - life free or retired: both directions closed;
//   - life open: neither direction cancelling;
//   - life debt_owed: each direction closed or cancelling.
//
// Threads: StreamLife, ReceiveDirection, SendDirection and ListenerMachine
// belong to the waiter. A Lane belongs to whoever owns the lane: the
// producer from claim to publish (or release_unused), the waiter from
// publish to free; ownership passes through the gate word and the ticket
// ring (spec section 5.3; proofs/genmc/stxlib_io_lanes.c).

#include "stxlib/io.hpp"
#include "stxlib/types.hpp"

namespace stxlib::io::detail {

enum class Step : u8 {
    moved = 0,
    ignored = 1,
    owed = 2,
    violation = 3,
};

enum class LaneState : u8 {
    free = 0,
    claimed = 1,   // a producer encodes into it
    published = 2, // the waiter's, to write
    lent = 3,      // Windows: in a pending write
};

enum class ListenerState : u8 {
    closed = 0,
    listening = 1,
    accept_lent = 2, // Windows: a ConnectNamedPipe holds the accept record
    cancelling = 3,
    failed = 4,
};

// ic: stxlib::io::detail::StreamLife: generated from src/core/io/stream_life.ic.toml by tools/ic_declarations.py; edit
// ic: the declaration, not these lines. States: free (initial), open, closing, debt_owed, retired. Observed by state():
// ic: free ::stxlib::io::LifeState::free, open ::stxlib::io::LifeState::open, closing ::stxlib::io::LifeState::closing,
// ic: debt_owed ::stxlib::io::LifeState::debt_owed, retired ::stxlib::io::LifeState::retired. Thread: owner, unless a
// ic: call says otherwise.
class StreamLife final {
public:
    // ic: Returns LifeState.
    [[nodiscard]] LifeState state() const noexcept { return state_; }

    // ic: Admitted in free; then open. In open, closing, debt_owed, retired: returns Step::violation, unchanged.
    // ic: Returns Step.
    [[nodiscard]] Step adopt() noexcept {
        if (state_ == LifeState::free) {
            state_ = LifeState::open;
            return Step::moved;
        }
        return Step::violation;
    }

    // A close was asked (by close, the peer's end, a failure or stop).
    // ic: Admitted in open; then closing. In free, closing, debt_owed, retired: returns Step::ignored, unchanged.
    // ic: Returns Step.
    [[nodiscard]] Step request_close() noexcept {
        if (state_ == LifeState::open) {
            state_ = LifeState::closing;
            return Step::moved;
        }
        return Step::ignored;
    }

    // Flushed or discarded; the handle is closed.
    // ic: Admitted in closing; then debt_owed. In free, open, debt_owed, retired: returns Step::violation, unchanged.
    // ic: Returns Step.
    [[nodiscard]] Step closed() noexcept {
        if (state_ == LifeState::closing) {
            state_ = LifeState::debt_owed;
            return Step::moved;
        }
        return Step::violation;
    }

    // Every claimed lane, held grant and lent record has come back.
    // ic: Admitted in debt_owed; then free. In free, open, closing, retired: returns Step::violation, unchanged.
    // ic: Returns Step.
    [[nodiscard]] Step debt_paid() noexcept {
        if (state_ == LifeState::debt_owed) {
            state_ = LifeState::free;
            return Step::moved;
        }
        return Step::violation;
    }

    // As debt_paid, for a slot whose generation cannot advance.
    // ic: Admitted in debt_owed; then retired. In free, open, closing, retired: returns Step::violation, unchanged.
    // ic: Returns Step.
    [[nodiscard]] Step exhausted() noexcept {
        if (state_ == LifeState::debt_owed) {
            state_ = LifeState::retired;
            return Step::moved;
        }
        return Step::violation;
    }

private:
    LifeState state_{LifeState::free};
};

// ic: stxlib::io::detail::ReceiveDirection: generated from src/core/io/stream_receive.ic.toml by
// ic: tools/ic_declarations.py; edit the declaration, not these lines. States: closed (initial), armed, ready, full,
// ic: probe_lent, read_lent, cancelling, ended, failed. Observed by state(): closed ::stxlib::io::ReceiveState::closed,
// ic: armed ::stxlib::io::ReceiveState::armed, ready ::stxlib::io::ReceiveState::ready, full
// ic: ::stxlib::io::ReceiveState::full, probe_lent ::stxlib::io::ReceiveState::probe_lent, read_lent
// ic: ::stxlib::io::ReceiveState::read_lent, cancelling ::stxlib::io::ReceiveState::cancelling, ended
// ic: ::stxlib::io::ReceiveState::ended, failed ::stxlib::io::ReceiveState::failed. Thread: owner, unless a call says
// ic: otherwise.
class ReceiveDirection final {
public:
    // ic: Returns ReceiveState.
    [[nodiscard]] ReceiveState state() const noexcept { return state_; }

    // Opened with the stream; the first read finds out what is there.
    // ic: Admitted in closed; then ready. In armed, ready, full, probe_lent, read_lent, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step start() noexcept {
        if (state_ == ReceiveState::closed) {
            state_ = ReceiveState::ready;
            return Step::moved;
        }
        return Step::violation;
    }

    // A readable edge (epoll, kqueue, poll).
    // ic: Admitted in armed, ready; then ready. In closed, full, cancelling, ended, failed: returns Step::ignored,
    // ic: unchanged. In probe_lent, read_lent: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step edge() noexcept {
        if (state_ == ReceiveState::armed || state_ == ReceiveState::ready) {
            state_ = ReceiveState::ready;
            return Step::moved;
        }
        if (state_ == ReceiveState::probe_lent || state_ == ReceiveState::read_lent) return Step::violation;
        return Step::ignored;
    }

    // A read found nothing (EAGAIN, WSAEWOULDBLOCK).
    // ic: Admitted in ready; then armed. In closed, armed, full, probe_lent, read_lent, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step would_block() noexcept {
        if (state_ == ReceiveState::ready) {
            state_ = ReceiveState::armed;
            return Step::moved;
        }
        return Step::violation;
    }

    // The window has no room and cannot be compacted.
    // ic: Admitted in ready; then full. In closed, armed, full, probe_lent, read_lent, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step window_full() noexcept {
        if (state_ == ReceiveState::ready) {
            state_ = ReceiveState::full;
            return Step::moved;
        }
        return Step::violation;
    }

    // Every grant retired: compaction can make room.
    // ic: Admitted in full; then ready. In closed, armed, ready, probe_lent, read_lent, cancelling, ended, failed:
    // ic: returns Step::ignored, unchanged. Returns Step.
    [[nodiscard]] Step room_returned() noexcept {
        if (state_ == ReceiveState::full) {
            state_ = ReceiveState::ready;
            return Step::moved;
        }
        return Step::ignored;
    }

    // Windows: nothing to read; a zero-byte read now holds the record.
    // ic: Admitted in ready; then probe_lent. In closed, armed, full, probe_lent, read_lent, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step probe_issued() noexcept {
        if (state_ == ReceiveState::ready) {
            state_ = ReceiveState::probe_lent;
            return Step::moved;
        }
        return Step::violation;
    }

    // Windows: a read pended with a window range lent.
    // ic: Admitted in ready; then read_lent. In closed, armed, full, probe_lent, read_lent, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step read_pended() noexcept {
        if (state_ == ReceiveState::ready) {
            state_ = ReceiveState::read_lent;
            return Step::moved;
        }
        return Step::violation;
    }

    // Windows: the lent record's packet, with data or bytes.
    // ic: Admitted in probe_lent, read_lent; then ready. In closed, armed, ready, full, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step lent_completed() noexcept {
        if (state_ == ReceiveState::probe_lent || state_ == ReceiveState::read_lent) {
            state_ = ReceiveState::ready;
            return Step::moved;
        }
        return Step::violation;
    }

    // A read of 0, ERROR_BROKEN_PIPE, or a probe that ended so.
    // ic: Admitted in ready, probe_lent, read_lent; then ended. In closed, armed, full, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step peer_ended() noexcept {
        if (state_ == ReceiveState::ready || state_ == ReceiveState::probe_lent ||
            state_ == ReceiveState::read_lent) {
            state_ = ReceiveState::ended;
            return Step::moved;
        }
        return Step::violation;
    }

    // ic: Admitted in ready, probe_lent, read_lent; then failed. In closed, armed, full, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step host_failed() noexcept {
        if (state_ == ReceiveState::ready || state_ == ReceiveState::probe_lent ||
            state_ == ReceiveState::read_lent) {
            state_ = ReceiveState::failed;
            return Step::moved;
        }
        return Step::violation;
    }

    // The stream closes. A lent record is owed first (cancel_lent).
    // ic: Admitted in armed, ready, full, ended, failed; then closed. In closed, cancelling: returns Step::ignored,
    // ic: unchanged. In probe_lent, read_lent: returns Step::owed, unchanged. Returns Step.
    [[nodiscard]] Step close() noexcept {
        if (state_ == ReceiveState::armed || state_ == ReceiveState::ready || state_ == ReceiveState::full ||
            state_ == ReceiveState::ended || state_ == ReceiveState::failed) {
            state_ = ReceiveState::closed;
            return Step::moved;
        }
        if (state_ == ReceiveState::probe_lent || state_ == ReceiveState::read_lent) return Step::owed;
        return Step::ignored;
    }

    // CancelIoEx was issued for the lent record.
    // ic: Admitted in probe_lent, read_lent; then cancelling. In closed, armed, ready, full, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step cancel_lent() noexcept {
        if (state_ == ReceiveState::probe_lent || state_ == ReceiveState::read_lent) {
            state_ = ReceiveState::cancelling;
            return Step::moved;
        }
        return Step::violation;
    }

    // The cancelled record's packet: the debt is paid.
    // ic: Admitted in cancelling; then closed. In closed, armed, ready, full, probe_lent, read_lent, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step lent_returned() noexcept {
        if (state_ == ReceiveState::cancelling) {
            state_ = ReceiveState::closed;
            return Step::moved;
        }
        return Step::violation;
    }

private:
    ReceiveState state_{ReceiveState::closed};
};

// ic: stxlib::io::detail::SendDirection: generated from src/core/io/stream_send.ic.toml by tools/ic_declarations.py;
// ic: edit the declaration, not these lines. States: closed (initial), idle, pending, blocked, write_lent, cancelling,
// ic: ended, failed. Observed by state(): closed ::stxlib::io::SendState::closed, idle ::stxlib::io::SendState::idle,
// ic: pending ::stxlib::io::SendState::pending, blocked ::stxlib::io::SendState::blocked, write_lent
// ic: ::stxlib::io::SendState::write_lent, cancelling ::stxlib::io::SendState::cancelling, ended
// ic: ::stxlib::io::SendState::ended, failed ::stxlib::io::SendState::failed. Thread: owner, unless a call says
// ic: otherwise.
class SendDirection final {
public:
    // ic: Returns SendState.
    [[nodiscard]] SendState state() const noexcept { return state_; }

    // ic: Admitted in closed; then idle. In idle, pending, blocked, write_lent, cancelling, ended, failed: returns
    // ic: Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step start() noexcept {
        if (state_ == SendState::closed) {
            state_ = SendState::idle;
            return Step::moved;
        }
        return Step::violation;
    }

    // The backlog bit: a ticket was published.
    // ic: Admitted in idle; then pending. In closed, pending, blocked, write_lent, cancelling, ended, failed: returns
    // ic: Step::ignored, unchanged. Returns Step.
    [[nodiscard]] Step published() noexcept {
        if (state_ == SendState::idle) {
            state_ = SendState::pending;
            return Step::moved;
        }
        return Step::ignored;
    }

    // A writable edge.
    // ic: Admitted in blocked; then pending. In closed, idle, pending, write_lent, cancelling, ended, failed: returns
    // ic: Step::ignored, unchanged. Returns Step.
    [[nodiscard]] Step edge() noexcept {
        if (state_ == SendState::blocked) {
            state_ = SendState::pending;
            return Step::moved;
        }
        return Step::ignored;
    }

    // Every published ticket is written.
    // ic: Admitted in pending; then idle. In closed, idle, blocked, write_lent, cancelling, ended, failed: returns
    // ic: Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step drained() noexcept {
        if (state_ == SendState::pending) {
            state_ = SendState::idle;
            return Step::moved;
        }
        return Step::violation;
    }

    // A write took less than offered, or nothing (EAGAIN).
    // ic: Admitted in pending; then blocked. In closed, idle, blocked, write_lent, cancelling, ended, failed: returns
    // ic: Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step would_block() noexcept {
        if (state_ == SendState::pending) {
            state_ = SendState::blocked;
            return Step::moved;
        }
        return Step::violation;
    }

    // Windows: a write pended with a lane range lent.
    // ic: Admitted in pending; then write_lent. In closed, idle, blocked, write_lent, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step write_pended() noexcept {
        if (state_ == SendState::pending) {
            state_ = SendState::write_lent;
            return Step::moved;
        }
        return Step::violation;
    }

    // Windows: the lent write's packet.
    // ic: Admitted in write_lent; then pending. In closed, idle, pending, blocked, cancelling, ended, failed: returns
    // ic: Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step lent_completed() noexcept {
        if (state_ == SendState::write_lent) {
            state_ = SendState::pending;
            return Step::moved;
        }
        return Step::violation;
    }

    // EPIPE, ERROR_NO_DATA, ERROR_BROKEN_PIPE.
    // ic: Admitted in pending, write_lent; then ended. In closed, idle, blocked, cancelling, ended, failed: returns
    // ic: Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step peer_gone() noexcept {
        if (state_ == SendState::pending || state_ == SendState::write_lent) {
            state_ = SendState::ended;
            return Step::moved;
        }
        return Step::violation;
    }

    // ic: Admitted in pending, write_lent; then failed. In closed, idle, blocked, cancelling, ended, failed: returns
    // ic: Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step host_failed() noexcept {
        if (state_ == SendState::pending || state_ == SendState::write_lent) {
            state_ = SendState::failed;
            return Step::moved;
        }
        return Step::violation;
    }

    // ic: Admitted in idle, pending, blocked, ended, failed; then closed. In closed, cancelling: returns Step::ignored,
    // ic: unchanged. In write_lent: returns Step::owed, unchanged. Returns Step.
    [[nodiscard]] Step close() noexcept {
        if (state_ == SendState::idle || state_ == SendState::pending || state_ == SendState::blocked ||
            state_ == SendState::ended || state_ == SendState::failed) {
            state_ = SendState::closed;
            return Step::moved;
        }
        if (state_ == SendState::write_lent) return Step::owed;
        return Step::ignored;
    }

    // ic: Admitted in write_lent; then cancelling. In closed, idle, pending, blocked, cancelling, ended, failed:
    // ic: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step cancel_lent() noexcept {
        if (state_ == SendState::write_lent) {
            state_ = SendState::cancelling;
            return Step::moved;
        }
        return Step::violation;
    }

    // ic: Admitted in cancelling; then closed. In closed, idle, pending, blocked, write_lent, ended, failed: returns
    // ic: Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step lent_returned() noexcept {
        if (state_ == SendState::cancelling) {
            state_ = SendState::closed;
            return Step::moved;
        }
        return Step::violation;
    }

private:
    SendState state_{SendState::closed};
};

// ic: stxlib::io::detail::Lane: generated from src/core/io/lane.ic.toml by tools/ic_declarations.py; edit the
// ic: declaration, not these lines. States: free (initial), claimed, published, lent. Observed by state(): free
// ic: ::stxlib::io::detail::LaneState::free, claimed ::stxlib::io::detail::LaneState::claimed, published
// ic: ::stxlib::io::detail::LaneState::published, lent ::stxlib::io::detail::LaneState::lent. Thread: owner, unless a
// ic: call says otherwise.
class Lane final {
public:
    // ic: Returns LaneState.
    [[nodiscard]] LaneState state() const noexcept { return state_; }

    // The producer's compare-exchange took the lane's bit from the gate.
    // ic: Admitted in free; then claimed. In claimed, published, lent: returns Step::violation, unchanged. Returns
    // ic: Step.
    [[nodiscard]] Step claim() noexcept {
        if (state_ == LaneState::free) {
            state_ = LaneState::claimed;
            return Step::moved;
        }
        return Step::violation;
    }

    // The producer published a message using the lane.
    // ic: Admitted in claimed; then published. In free, published, lent: returns Step::violation, unchanged. Returns
    // ic: Step.
    [[nodiscard]] Step publish() noexcept {
        if (state_ == LaneState::claimed) {
            state_ = LaneState::published;
            return Step::moved;
        }
        return Step::violation;
    }

    // The producer gives back a lane its message did not need.
    // ic: Admitted in claimed; then free. In free, published, lent: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step release_unused() noexcept {
        if (state_ == LaneState::claimed) {
            state_ = LaneState::free;
            return Step::moved;
        }
        return Step::violation;
    }

    // Windows: a pending write holds the lane's bytes.
    // ic: Admitted in published; then lent. In free, claimed, lent: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step lend() noexcept {
        if (state_ == LaneState::published) {
            state_ = LaneState::lent;
            return Step::moved;
        }
        return Step::violation;
    }

    // Windows: the pending write's packet came back.
    // ic: Admitted in lent; then published. In free, claimed, published: returns Step::violation, unchanged. Returns
    // ic: Step.
    [[nodiscard]] Step returned() noexcept {
        if (state_ == LaneState::lent) {
            state_ = LaneState::published;
            return Step::moved;
        }
        return Step::violation;
    }

    // Every byte of the lane's part of its message was written.
    // ic: Admitted in published; then free. In free, claimed, lent: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step written() noexcept {
        if (state_ == LaneState::published) {
            state_ = LaneState::free;
            return Step::moved;
        }
        return Step::violation;
    }

    // The stream closed before the lane was written.
    // ic: Admitted in published; then free. In free, claimed, lent: returns Step::violation, unchanged. Returns Step.
    [[nodiscard]] Step discard() noexcept {
        if (state_ == LaneState::published) {
            state_ = LaneState::free;
            return Step::moved;
        }
        return Step::violation;
    }

private:
    LaneState state_{LaneState::free};
};

// ic: stxlib::io::detail::ListenerMachine: generated from src/core/io/listener.ic.toml by tools/ic_declarations.py;
// ic: edit the declaration, not these lines. States: closed (initial), listening, accept_lent, cancelling, failed.
// ic: Observed by state(): closed ::stxlib::io::detail::ListenerState::closed, listening
// ic: ::stxlib::io::detail::ListenerState::listening, accept_lent ::stxlib::io::detail::ListenerState::accept_lent,
// ic: cancelling ::stxlib::io::detail::ListenerState::cancelling, failed ::stxlib::io::detail::ListenerState::failed.
// ic: Thread: owner, unless a call says otherwise.
class ListenerMachine final {
public:
    // ic: Returns ListenerState.
    [[nodiscard]] ListenerState state() const noexcept { return state_; }

    // ic: Admitted in closed; then listening. In listening, accept_lent, cancelling, failed: returns Step::violation,
    // ic: unchanged. Returns Step.
    [[nodiscard]] Step start() noexcept {
        if (state_ == ListenerState::closed) {
            state_ = ListenerState::listening;
            return Step::moved;
        }
        return Step::violation;
    }

    // Windows: ConnectNamedPipe pended.
    // ic: Admitted in listening; then accept_lent. In closed, accept_lent, cancelling, failed: returns Step::violation,
    // ic: unchanged. Returns Step.
    [[nodiscard]] Step accept_issued() noexcept {
        if (state_ == ListenerState::listening) {
            state_ = ListenerState::accept_lent;
            return Step::moved;
        }
        return Step::violation;
    }

    // Windows: its packet; the instance is a connection.
    // ic: Admitted in accept_lent; then listening. In closed, listening, cancelling, failed: returns Step::violation,
    // ic: unchanged. Returns Step.
    [[nodiscard]] Step accept_completed() noexcept {
        if (state_ == ListenerState::accept_lent) {
            state_ = ListenerState::listening;
            return Step::moved;
        }
        return Step::violation;
    }

    // ic: Admitted in listening, accept_lent; then failed. In closed, cancelling, failed: returns Step::violation,
    // ic: unchanged. Returns Step.
    [[nodiscard]] Step host_failed() noexcept {
        if (state_ == ListenerState::listening || state_ == ListenerState::accept_lent) {
            state_ = ListenerState::failed;
            return Step::moved;
        }
        return Step::violation;
    }

    // ic: Admitted in listening, failed; then closed. In closed, cancelling: returns Step::ignored, unchanged. In
    // ic: accept_lent: returns Step::owed, unchanged. Returns Step.
    [[nodiscard]] Step close() noexcept {
        if (state_ == ListenerState::listening || state_ == ListenerState::failed) {
            state_ = ListenerState::closed;
            return Step::moved;
        }
        if (state_ == ListenerState::accept_lent) return Step::owed;
        return Step::ignored;
    }

    // ic: Admitted in accept_lent; then cancelling. In closed, listening, cancelling, failed: returns Step::violation,
    // ic: unchanged. Returns Step.
    [[nodiscard]] Step cancel_lent() noexcept {
        if (state_ == ListenerState::accept_lent) {
            state_ = ListenerState::cancelling;
            return Step::moved;
        }
        return Step::violation;
    }

    // ic: Admitted in cancelling; then closed. In closed, listening, accept_lent, failed: returns Step::violation,
    // ic: unchanged. Returns Step.
    [[nodiscard]] Step lent_returned() noexcept {
        if (state_ == ListenerState::cancelling) {
            state_ = ListenerState::closed;
            return Step::moved;
        }
        return Step::violation;
    }

private:
    ListenerState state_{ListenerState::closed};
};

} // namespace stxlib::io::detail
