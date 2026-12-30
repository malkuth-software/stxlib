// Tests of the I/O layer (include/stxlib/io.hpp; docs/dev/io_layer.md):
// creation refusals; framing; identities and stale refusals; lanes (claim,
// segments, an abandoned claim, would_block and the writable wake); close in
// flush and discard mode and the upgrade; a peer that never reads (the
// writer is refused, never blocked, B2); close with a claim or a grant out
// (debt_owed); receive backpressure; oversized messages; the peer's end;
// close from an event; stop; the UI hook; wake; N producers keeping their
// order; LoopThread; slots freed and taken again across threads (the
// record never touched after its slot is freed); local listeners; reads in rounds (a stream stays open
// across reads with idle passes between, which on Windows is a probe lent
// again after each read); watch_job (a stale stream refused everywhere,
// unsupported off Windows, and on Windows a job's process exit arriving as
// an event through the completion port); and on Windows the close debt
// state.
//
// Every events context is declared before its Loop: ~Loop raises the ended
// events of the streams still open (io.hpp, StreamEvents).
//
// Every pump is bounded: a broken loop fails a check, it does not hang the
// test (except wake_returns, whose serve(Wait::block) is the property).

#include "stxlib/io.hpp"
#include "stxlib/pipes.hpp"

#include "stxlib/capabilities.hpp"
#include "stxlib/clocks.hpp"
#include "stxlib/optional.hpp"
#include "stxlib/process.hpp"
#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"

#include "hosted/io_backend.hpp"
#include "test_support.hpp"

#include <atomic>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cwchar>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using stxlib::Byte;
using stxlib::Duration;
using stxlib::ErrorKind;
using stxlib::HostCode;
using stxlib::JoinResult;
using stxlib::MutableView;
using stxlib::OperationResult;
using stxlib::OperationStatus;
using stxlib::Optional;
using stxlib::StopSignal;
using stxlib::TextView;
using stxlib::Thread;
using stxlib::i64;
using stxlib::u32;
using stxlib::u64;
using stxlib::usize;
using stxlib::View;
using stxlib::io::BlockingEdge;
using stxlib::io::CloseMode;
using stxlib::io::CloseResult;
using stxlib::io::Delivery;
using stxlib::io::Directions;
using stxlib::io::Framing;
using stxlib::io::Grant;
using stxlib::io::LaneClaim;
using stxlib::io::LifeState;
using stxlib::io::ListenerEvents;
using stxlib::io::ListenerId;
using stxlib::io::ListenerOptions;
using stxlib::io::Loop;
using stxlib::io::LoopLimits;
using stxlib::io::LoopProgress;
using stxlib::io::LoopThread;
using stxlib::io::Message;
using stxlib::io::Oversized;
using stxlib::io::ReceiveState;
using stxlib::io::SendResult;
using stxlib::io::SendState;
using stxlib::io::Stopping;
using stxlib::io::StreamEnd;
using stxlib::io::StreamEvents;
using stxlib::io::StreamId;
using stxlib::io::StreamOptions;
using stxlib::io::StreamPair;
using stxlib::io::StreamProgress;
using stxlib::io::Take;
using stxlib::io::UiWake;
using stxlib::io::Wait;

constexpr u32 inbox_capacity = 64;
constexpr usize kept_bytes = 128;
constexpr u32 pump_passes = 200000;

struct Kept final {
    char text[kept_bytes]{};
};

// What one stream's events saw. Written on the waiter only.
struct Inbox final {
    Loop* loop{nullptr};
    StreamId self{};
    Kept messages[inbox_capacity]{};
    usize lengths[inbox_capacity]{};
    Grant grants[inbox_capacity]{};
    u32 count{0};
    u32 wanted{0};
    u32 writable{0};
    bool ended{false};
    StreamEnd::Reason reason{StreamEnd::Reason::closed};
    bool close_on_message{false};
    bool request_ui{false};
    u32 refuse{0};        // answers Take::would_block to this many deliveries
    u32 refused{0};
    u32 oversized{0};     // Oversized::skip marks seen
    u32 receive_ended{0};
    u32 process_exits{0}; // StreamEvents::process_exited (watch_job)
};

Take on_message(void* const context, const Message& message) noexcept {
    Inbox& inbox = *static_cast<Inbox*>(context);
    if (inbox.refuse != 0) {
        inbox.refuse -= 1;
        inbox.refused += 1;
        return Take::would_block;
    }
    if (message.oversized) inbox.oversized += 1;
    if (inbox.count < inbox_capacity) {
        const usize kept = message.bytes.count() < kept_bytes - 1 ? message.bytes.count() : kept_bytes - 1;
        if (kept != 0) std::memcpy(inbox.messages[inbox.count].text, message.bytes.data(), kept);
        inbox.messages[inbox.count].text[kept] = 0;
        inbox.lengths[inbox.count] = message.bytes.count();
        inbox.grants[inbox.count] = message.grant;
    }
    inbox.count += 1;
    if (inbox.close_on_message && inbox.loop != nullptr) {
        static_cast<void>((*inbox.loop).close(message.grant.stream, CloseMode::discard));
    }
    if (inbox.request_ui && inbox.loop != nullptr) (*inbox.loop).request_ui_wake();
    return Take::taken;
}

void on_writable(void* const context, const StreamId stream) noexcept {
    static_cast<void>(stream);
    (*static_cast<Inbox*>(context)).writable += 1;
}

void on_ended(void* const context, const StreamId stream, const StreamEnd& end) noexcept {
    static_cast<void>(stream);
    Inbox& inbox = *static_cast<Inbox*>(context);
    inbox.ended = true;
    inbox.reason = end.reason();
}

void on_receive_ended(void* const context, const StreamId stream) noexcept {
    static_cast<void>(stream);
    (*static_cast<Inbox*>(context)).receive_ended += 1;
}

void on_process_exited(void* const context, const StreamId stream) noexcept {
    static_cast<void>(stream);
    (*static_cast<Inbox*>(context)).process_exits += 1;
}

StreamEvents events_of(Inbox& inbox) {
    const StreamEvents result{&inbox, &on_message, &on_writable, &on_ended, &on_receive_ended, &on_process_exited};
    return result;
}

View<Byte> bytes_of(const char* const text) {
    const View<Byte> result(reinterpret_cast<const Byte*>(text), std::strlen(text));
    return result;
}

Loop make_loop(const LoopLimits& limits) {
    OperationResult<Loop> made = Loop::create(limits);
    CHECK(made.succeeded());
    if (made.failed()) return Loop();
    return static_cast<OperationResult<Loop>&&>(made).take_value();
}

using Done = bool (*)(const void* context);

bool pump(Loop& loop, const Done done, const void* const context) {
    for (u32 pass = 0; pass < pump_passes; ++pass) {
        if (done(context)) return true;
        const OperationResult<u32> served = loop.serve(Wait::poll);
        if (served.failed()) return false;
    }
    return done(context);
}

bool inbox_done(const void* const context) {
    const Inbox& inbox = *static_cast<const Inbox*>(context);
    return inbox.count >= inbox.wanted || inbox.ended;
}

bool inbox_ended(const void* const context) { return (*static_cast<const Inbox*>(context)).ended; }

struct Watched final {
    Loop* loop{nullptr};
    StreamId stream{};
};

bool stream_gone(const void* const context) {
    const Watched& watched = *static_cast<const Watched*>(context);
    StreamProgress progress;
    return !(*watched.loop).stream_progress(watched.stream, progress);
}

void pump_passes_only(Loop& loop, const u32 passes) {
    for (u32 pass = 0; pass < passes; ++pass) {
        const OperationResult<u32> served = loop.serve(Wait::poll);
        CHECK(served.succeeded());
    }
}

StreamProgress progress_of(const Loop& loop, const StreamId stream) {
    StreamProgress progress;
    const bool known = loop.stream_progress(stream, progress);
    CHECK(known);
    return progress;
}

StreamPair make_pair(Loop& loop, const StreamOptions& first_options, Inbox& first, const StreamOptions& second_options,
                     Inbox& second) {
    first.loop = &loop;
    second.loop = &loop;
    OperationResult<StreamPair> made =
        loop.open_pair(first_options, events_of(first), second_options, events_of(second));
    CHECK(made.succeeded());
    if (made.failed()) return StreamPair{};
    const StreamPair pair = *made.value();
    first.self = pair.first;
    second.self = pair.second;
    return pair;
}

bool same_text(const Inbox& inbox, const u32 index, const char* const text) {
    if (index >= inbox.count || index >= inbox_capacity) return false;
    const bool result = inbox.lengths[index] == std::strlen(text) && std::strcmp(inbox.messages[index].text, text) == 0;
    return result;
}

// ---- Creation ----

void create_refusals() {
    LoopLimits limits[6];
    limits[0].streams = 0;
    limits[1].streams = stxlib::io::maximum_streams + 1;
    limits[2].listeners = stxlib::io::maximum_listeners + 1;
    limits[3].lanes = 0;
    limits[4].lane_bytes = stxlib::io::minimum_lane_bytes - 1;
    limits[5].receive_window_bytes = stxlib::io::maximum_window_bytes + 1;
    for (const LoopLimits& bad : limits) {
        const OperationResult<Loop> made = Loop::create(bad);
        CHECK(made.failed());
        if (made.failed()) {
            CHECK((*made.error()).kind() == ErrorKind::invalid_argument);
            CHECK((*made.error()).code() == static_cast<u32>(HostCode::invalid_value));
        }
    }
    const Loop empty;
    CHECK(!empty.is_open());
    Loop loop = make_loop(LoopLimits{});
    CHECK(loop.is_open());
    const LoopProgress progress = loop.progress();
    CHECK(progress.streams_open == 0 && progress.debts_owed == 0);
}

// ---- Framing ----

void newline_round_trip() {
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    CHECK(loop.send(pair.first, bytes_of("one\ntwo\r\nthr")) == SendResult::accepted);
    CHECK(loop.send(pair.first, bytes_of("ee\n")) == SendResult::accepted);
    second.wanted = 3;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(second.count == 3);
    CHECK(same_text(second, 0, "one"));
    CHECK(same_text(second, 1, "two"));
    CHECK(same_text(second, 2, "three"));
    // Grants chain: each message's begin is the last one's end.
    CHECK(second.grants[0].begin == 0 && second.grants[1].begin == second.grants[0].end);
    // 12 bytes, then 3: the '\r' and the newlines count on the wire.
    CHECK(second.grants[2].end == 15);
    const StreamProgress sent = progress_of(loop, pair.first);
    CHECK(sent.messages_sent == 2 && sent.bytes_sent == 15);
    const StreamProgress received = progress_of(loop, pair.second);
    CHECK(received.messages_received == 3 && received.bytes_received == 15);
    CHECK(received.life == LifeState::open && sent.send == SendState::idle);
    const LoopProgress progress = loop.progress();
    CHECK(progress.passes > 0 && progress.messages_received >= 3 && progress.streams_open == 2);
}

void other_framings() {
    Inbox first;
    Inbox second;
    Inbox third;
    Inbox fourth;
    Loop loop = make_loop(LoopLimits{});
    StreamOptions prefixed;
    prefixed.framing = Framing::length_prefixed;
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, prefixed, second);
    const Byte head[] = {5, 0, 0, 0, 'h', 'e'};
    CHECK(loop.send(pair.first, View<Byte>(head, sizeof head)) == SendResult::accepted);
    pump_passes_only(loop, 8);
    CHECK(second.count == 0);
    CHECK(loop.send(pair.first, bytes_of("llo")) == SendResult::accepted);
    second.wanted = 1;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(same_text(second, 0, "hello"));
    CHECK(second.grants[0].begin == 0 && second.grants[0].end == 9);

    StreamOptions raw;
    raw.framing = Framing::bytes;
    const StreamPair bytes_pair = make_pair(loop, StreamOptions{}, third, raw, fourth);
    CHECK(loop.send(bytes_pair.first, bytes_of("abc")) == SendResult::accepted);
    fourth.wanted = 1;
    CHECK(pump(loop, &inbox_done, &fourth));
    CHECK(fourth.count >= 1 && fourth.lengths[0] <= 3);
    CHECK(std::memcmp(fourth.messages[0].text, "abc", fourth.lengths[0]) == 0);
}

// ---- Identities ----

void identities() {
    Inbox first;
    Inbox second;
    Inbox third;
    Inbox fourth;
    Loop loop = make_loop(LoopLimits{});
    const StreamId nothing{};
    StreamProgress progress;
    CHECK(loop.send(nothing, bytes_of("x\n")) == SendResult::refused_stale);
    CHECK(loop.close(nothing, CloseMode::discard) == CloseResult::refused_stale);
    CHECK(!loop.stream_progress(nothing, progress));
    const StreamId never{0, 0};
    CHECK(loop.close(never, CloseMode::discard) == CloseResult::refused_stale);
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    const StreamId forged{pair.first.slot, pair.first.generation + 1};
    CHECK(loop.send(forged, bytes_of("x\n")) == SendResult::refused_stale);
    CHECK(!loop.claim(forged, 4).claimed());
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::accepted);
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::already_closing);
    CHECK(loop.close(pair.first, CloseMode::flush) == CloseResult::already_closing);
    CHECK(loop.send(pair.first, bytes_of("x\n")) == SendResult::refused_closed);
    Watched watched{&loop, pair.first};
    CHECK(pump(loop, &stream_gone, &watched));
    CHECK(first.ended && first.reason == StreamEnd::Reason::closed);
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::refused_stale);
    CHECK(loop.claim(pair.first, 4).result() == SendResult::refused_stale);
    // A freed slot comes back with the next generation, never the old one.
    const StreamPair again = make_pair(loop, StreamOptions{}, third, StreamOptions{}, fourth);
    CHECK(again.first.slot != pair.first.slot || again.first.generation == pair.first.generation + 1);
    CHECK(again.second.slot != pair.first.slot || again.second.generation == pair.first.generation + 1);
}

// ---- Lanes ----

void lanes_and_refusals() {
    LoopLimits limits;
    limits.lanes = 2;
    limits.lane_bytes = 64;
    Inbox first;
    Inbox second;
    Loop loop = make_loop(limits);
    StreamOptions receive_only;
    receive_only.directions = Directions::receive_only;
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, receive_only, second);
    CHECK(loop.claim(pair.first, 129).result() == SendResult::refused_oversized);
    CHECK(loop.claim(pair.second, 1).result() == SendResult::refused_closed);
    {
        LaneClaim whole = loop.claim(pair.first, 100);
        CHECK(whole.claimed() && whole.segment_count() == 2 && whole.capacity() == 128);
        CHECK(loop.claim(pair.first, 1).result() == SendResult::would_block);
        usize written = 0;
        for (u32 index = 0; index < whole.segment_count(); ++index) {
            MutableView<Byte> lane = whole.segment(index);
            CHECK(lane.count() == 64);
            const usize chunk = 100 - written < lane.count() ? 100 - written : lane.count();
            std::memset(lane.data(), 'x', chunk);
            written += chunk;
        }
        whole.segment(1).data()[35] = '\n';
        CHECK(whole.publish(100) == SendResult::accepted);
        CHECK(!whole.claimed());
    }
    CHECK(loop.progress().send_refusals >= 1);
    second.wanted = 1;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(second.count == 1 && second.lengths[0] == 99);
    // The refused claim's wake: writable once the lanes came back.
    CHECK(first.writable >= 1);
    {
        // An abandoned claim publishes an empty message; order holds.
        LaneClaim abandoned = loop.claim(pair.first, 10);
        CHECK(abandoned.claimed());
    }
    CHECK(loop.send(pair.first, bytes_of("z\n")) == SendResult::accepted);
    second.wanted = 2;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(same_text(second, 1, "z"));
    const StreamProgress progress = progress_of(loop, pair.first);
    CHECK(progress.free_lanes == 2);
}

// ---- Close ----

void flush_close_delivers() {
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    CHECK(loop.send(pair.first, bytes_of("a\nb\n")) == SendResult::accepted);
    CHECK(loop.close(pair.first, CloseMode::flush) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &second));
    CHECK(same_text(second, 0, "a") && same_text(second, 1, "b"));
    CHECK(second.reason == StreamEnd::Reason::peer_closed);
    CHECK(first.ended && first.reason == StreamEnd::Reason::closed);
    Watched watched{&loop, pair.second};
    CHECK(pump(loop, &stream_gone, &watched));
    CHECK(loop.progress().streams_open == 0 && loop.progress().debts_owed == 0);
}

// B2: the peer never reads. Every send answers at once; once the kernel and
// the lanes are full the answer is would_block, never a wait.
void peer_never_reads() {
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    StreamOptions mute;
    mute.directions = Directions::send_only;
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, mute, second);
    char line[1024];
    std::memset(line, 'y', sizeof line);
    line[sizeof line - 1] = '\n';
    const View<Byte> message(reinterpret_cast<const Byte*>(line), sizeof line);
    bool refused = false;
    for (u32 attempt = 0; attempt < 100000 && !refused; ++attempt) {
        const SendResult sent = loop.send(pair.first, message);
        CHECK(sent == SendResult::accepted || sent == SendResult::would_block);
        refused = sent == SendResult::would_block;
        pump_passes_only(loop, 2);
    }
    CHECK(refused);
    const StreamProgress progress = progress_of(loop, pair.first);
    CHECK(progress.send == SendState::blocked || progress.send == SendState::write_lent);
    CHECK(progress.free_lanes < 8);
    // A flush close waits for a peer that never reads; a discard ends it.
    CHECK(loop.close(pair.first, CloseMode::flush) == CloseResult::accepted);
    pump_passes_only(loop, 64);
    CHECK(progress_of(loop, pair.first).life == LifeState::closing);
    CHECK(!first.ended);
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::already_closing);
    CHECK(pump(loop, &inbox_ended, &first));
    CHECK(first.reason == StreamEnd::Reason::closed);
    Watched watched{&loop, pair.first};
    CHECK(pump(loop, &stream_gone, &watched));
}

void claim_debt() {
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    LaneClaim held = loop.claim(pair.first, 10);
    CHECK(held.claimed());
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &first));
    pump_passes_only(loop, 16);
    CHECK(progress_of(loop, pair.first).life == LifeState::debt_owed);
    CHECK(loop.progress().debts_owed >= 1);
    CHECK(held.publish(0) == SendResult::refused_closed);
    Watched watched{&loop, pair.first};
    CHECK(pump(loop, &stream_gone, &watched));
}

// Granted delivery and receive backpressure: held grants fill the window,
// reads pause; retires resume them; a close with a grant out owes it.
void backpressure_and_grant_debt() {
    LoopLimits limits;
    limits.receive_window_bytes = 256;
    // Ten sends before any pass hold one lane each until written.
    limits.lanes = 16;
    Inbox first;
    Inbox second;
    Loop loop = make_loop(limits);
    StreamOptions granted;
    granted.delivery = Delivery::granted;
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, granted, second);
    char line[41];
    std::memset(line, 'g', 39);
    line[39] = '\n';
    line[40] = 0;
    for (u32 index = 0; index < 10; ++index) CHECK(loop.send(pair.first, bytes_of(line)) == SendResult::accepted);
    pump_passes_only(loop, 256);
    CHECK(second.count >= 1 && second.count < 10);
    CHECK(progress_of(loop, pair.second).receive == ReceiveState::full);
    CHECK(loop.progress().receive_pauses >= 1);
    u32 retired = 0;
    for (u32 round = 0; round < 64 && second.count < 10; ++round) {
        while (retired < second.count && retired < inbox_capacity) {
            loop.retire(second.grants[retired]);
            retired += 1;
        }
        pump_passes_only(loop, 64);
    }
    CHECK(second.count == 10);
    // Each round retires before it pumps, so the pass that delivered the
    // tenth message left at least that grant out.
    CHECK(retired < second.count);
    while (retired + 1 < second.count) {
        loop.retire(second.grants[retired]);
        retired += 1;
    }
    // One grant still out: the close owes it.
    CHECK(loop.close(pair.second, CloseMode::discard) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &second));
    pump_passes_only(loop, 16);
    CHECK(progress_of(loop, pair.second).life == LifeState::debt_owed);
    loop.retire(second.grants[retired]);
    Watched watched{&loop, pair.second};
    CHECK(pump(loop, &stream_gone, &watched));
}

void oversized_messages() {
    Inbox first;
    Inbox second;
    Inbox third;
    Inbox fourth;
    Inbox fifth;
    Inbox sixth;
    Loop loop = make_loop(LoopLimits{});
    StreamOptions small;
    small.message_limit = 8;
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, small, second);
    CHECK(loop.send(pair.first, bytes_of("01234567\n")) == SendResult::accepted);
    CHECK(loop.send(pair.first, bytes_of("0123456789abcdef\n")) == SendResult::accepted);
    CHECK(pump(loop, &inbox_ended, &second));
    CHECK(same_text(second, 0, "01234567"));
    CHECK(second.count == 1 && second.reason == StreamEnd::Reason::oversized);

    StreamOptions prefixed;
    prefixed.framing = Framing::length_prefixed;
    prefixed.message_limit = 100;
    const StreamPair framed = make_pair(loop, StreamOptions{}, third, prefixed, fourth);
    const Byte header[] = {0xe8, 0x03, 0, 0};
    CHECK(loop.send(framed.first, View<Byte>(header, sizeof header)) == SendResult::accepted);
    CHECK(pump(loop, &inbox_ended, &fourth));
    CHECK(fourth.count == 0 && fourth.reason == StreamEnd::Reason::oversized);

    // Options the window cannot hold are refused.
    StreamOptions too_long;
    too_long.message_limit = LoopLimits{}.receive_window_bytes;
    const OperationResult<StreamPair> refused =
        loop.open_pair(too_long, events_of(fifth), StreamOptions{}, events_of(sixth));
    CHECK(refused.failed() && (*refused.error()).kind() == ErrorKind::invalid_argument);
}

void peer_end() {
    Inbox first;
    Inbox second;
    Inbox third;
    Inbox fourth;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &second));
    CHECK(second.reason == StreamEnd::Reason::peer_closed);

    StreamOptions stays;
    stays.close_on_peer_end = false;
    const StreamPair kept = make_pair(loop, StreamOptions{}, third, stays, fourth);
    CHECK(loop.close(kept.first, CloseMode::discard) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &third));
    pump_passes_only(loop, 64);
    const StreamProgress progress = progress_of(loop, kept.second);
    CHECK(progress.life == LifeState::open && progress.receive == ReceiveState::ended);
    CHECK(!fourth.ended);
    // Told once, and the stream still sends.
    CHECK(fourth.receive_ended == 1);
    CHECK(second.receive_ended == 0);
}

// ---- Pushback: a consumer refuses, receive holds, resume redelivers ----

void pushback() {
    Inbox first;
    Inbox second;
    Inbox third;
    Inbox fourth;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    second.refuse = 1;
    CHECK(loop.send(pair.first, bytes_of("one\ntwo\n")) == SendResult::accepted);
    pump_passes_only(loop, 64);
    // Refused: nothing delivered, receive held full however long we serve.
    CHECK(second.refused == 1 && second.count == 0);
    CHECK(progress_of(loop, pair.second).receive == ReceiveState::full);
    CHECK(loop.send(pair.first, bytes_of("three\n")) == SendResult::accepted);
    pump_passes_only(loop, 64);
    CHECK(second.count == 0);
    // Resume: the refused message comes again first, then the rest in order.
    loop.resume(pair.second);
    second.wanted = 3;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(same_text(second, 0, "one") && same_text(second, 1, "two") && same_text(second, 2, "three"));
    // A refusal in the middle of a batch holds the rest.
    second.refuse = 1;
    CHECK(loop.send(pair.first, bytes_of("four\nfive\n")) == SendResult::accepted);
    pump_passes_only(loop, 64);
    CHECK(second.count == 3 && second.refused == 2);
    loop.resume(pair.second);
    second.wanted = 5;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(same_text(second, 3, "four") && same_text(second, 4, "five"));
    // A stale identity's resume does nothing.
    loop.resume(StreamId{pair.second.slot, pair.second.generation + 1});

    // Bytes framing and granted delivery hold the same way.
    StreamOptions raw;
    raw.framing = Framing::bytes;
    raw.delivery = Delivery::granted;
    const StreamPair bytes_pair = make_pair(loop, StreamOptions{}, third, raw, fourth);
    fourth.refuse = 1;
    CHECK(loop.send(bytes_pair.first, bytes_of("abc")) == SendResult::accepted);
    pump_passes_only(loop, 64);
    CHECK(fourth.count == 0 && fourth.refused == 1);
    loop.resume(bytes_pair.second);
    fourth.wanted = 1;
    CHECK(pump(loop, &inbox_done, &fourth));
    CHECK(fourth.count == 1 && same_text(fourth, 0, "abc"));
    loop.retire(fourth.grants[0]);
    // Closing a held stream ends it as usual.
    fourth.refuse = 1;
    CHECK(loop.send(bytes_pair.first, bytes_of("d")) == SendResult::accepted);
    pump_passes_only(loop, 64);
    CHECK(loop.close(bytes_pair.second, CloseMode::discard) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &fourth));
}

// ---- Oversized::skip: an over-long line is dropped, the stream goes on ----

void oversized_skip() {
    Inbox first;
    Inbox second;
    Inbox third;
    Inbox fourth;
    Loop loop = make_loop(LoopLimits{});
    StreamOptions skips;
    skips.message_limit = 8;
    skips.oversized = Oversized::skip;
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, skips, second);
    CHECK(loop.send(pair.first, bytes_of("01234567\n0123456789abcdef\nok\n")) == SendResult::accepted);
    second.wanted = 3;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(same_text(second, 0, "01234567"));
    CHECK(second.lengths[1] == 0 && second.oversized == 1);
    CHECK(same_text(second, 2, "ok"));
    CHECK(!second.ended);
    // An unterminated over-long line is marked as soon as it is too long,
    // and the rest of it is dropped up to its newline.
    CHECK(loop.send(pair.first, bytes_of("0123456789abc")) == SendResult::accepted);
    second.wanted = 4;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(second.oversized == 2);
    CHECK(loop.send(pair.first, bytes_of("defghijklmnop")) == SendResult::accepted);
    CHECK(loop.send(pair.first, bytes_of("qrs\nyes\n")) == SendResult::accepted);
    second.wanted = 5;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(same_text(second, 4, "yes") && second.oversized == 2 && !second.ended);
    // A refused mark is offered again on resume.
    second.refuse = 1;
    CHECK(loop.send(pair.first, bytes_of("0123456789\nz\n")) == SendResult::accepted);
    pump_passes_only(loop, 64);
    CHECK(second.count == 5);
    loop.resume(pair.second);
    second.wanted = 7;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(second.oversized == 3 && same_text(second, 6, "z"));

    // Skip is for in-place newline streams only.
    StreamOptions wrong;
    wrong.framing = Framing::bytes;
    wrong.oversized = Oversized::skip;
    const OperationResult<StreamPair> refused =
        loop.open_pair(wrong, events_of(third), StreamOptions{}, events_of(fourth));
    CHECK(refused.failed() && (*refused.error()).kind() == ErrorKind::invalid_argument);
    StreamOptions granted_skip;
    granted_skip.delivery = Delivery::granted;
    granted_skip.oversized = Oversized::skip;
    const OperationResult<StreamPair> also =
        loop.open_pair(granted_skip, events_of(third), StreamOptions{}, events_of(fourth));
    CHECK(also.failed());
}

void close_from_event() {
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    second.close_on_message = true;
    CHECK(loop.send(pair.first, bytes_of("bye\nmore\n")) == SendResult::accepted);
    CHECK(pump(loop, &inbox_ended, &second));
    CHECK(second.reason == StreamEnd::Reason::closed);
    CHECK(second.count >= 1 && same_text(second, 0, "bye"));
}

void stop_closes_everything() {
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    CHECK(pair.first.present());
    loop.stop();
    CHECK(loop.run().succeeded());
    CHECK(first.ended && first.reason == StreamEnd::Reason::stopped);
    CHECK(second.ended && second.reason == StreamEnd::Reason::stopped);
    CHECK(loop.progress().streams_open == 0);
}

// ---- Hooks ----

struct Posts final {
    u32 count{0};
};

void count_post(void* const context) noexcept { (*static_cast<Posts*>(context)).count += 1; }

void ui_wake_hook() {
    Posts posts;
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    loop.set_ui_wake(UiWake{&posts, &count_post});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    second.request_ui = true;
    CHECK(loop.send(pair.first, bytes_of("1\n")) == SendResult::accepted);
    second.wanted = 1;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(posts.count == 1);
    CHECK(loop.send(pair.first, bytes_of("2\n")) == SendResult::accepted);
    second.wanted = 2;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(posts.count == 1);
    loop.ui_wake_taken();
    CHECK(loop.send(pair.first, bytes_of("3\n")) == SendResult::accepted);
    second.wanted = 3;
    CHECK(pump(loop, &inbox_done, &second));
    CHECK(posts.count == 2);
}

void wake_returns() {
    Loop loop = make_loop(LoopLimits{});
    loop.wake();
    const OperationResult<u32> served = loop.serve(Wait::block);
    CHECK(served.succeeded());
}

// ---- N producers ----

constexpr u32 producers = 4;
constexpr u32 messages_per_producer = 2000;

struct Producer final {
    Loop* loop{nullptr};
    StreamId stream{};
    u32 index{0};
    u64 refusals{0};
};

void produce(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Producer& producer = *static_cast<Producer*>(context);
    for (u32 sequence = 0; sequence < messages_per_producer; ++sequence) {
        char line[32];
        const int length = std::snprintf(line, sizeof line, "%u:%u\n", producer.index, sequence);
        const View<Byte> message(reinterpret_cast<const Byte*>(line), static_cast<usize>(length));
        for (;;) {
            const SendResult sent = (*producer.loop).send(producer.stream, message);
            if (sent == SendResult::accepted) break;
            CHECK(sent == SendResult::would_block);
            if (sent != SendResult::would_block) return;
            producer.refusals += 1;
            stxlib::sleep_for(Duration::microseconds(50));
        }
    }
}

struct Order final {
    u32 next[producers]{};
    u32 total{0};
    bool in_order{true};
    bool ended{false};
};

Take check_order(void* const context, const Message& message) noexcept {
    Order& order = *static_cast<Order*>(context);
    u32 producer = 0;
    u32 sequence = 0;
    char text[32]{};
    const usize length = message.bytes.count() < sizeof text - 1 ? message.bytes.count() : sizeof text - 1;
    std::memcpy(text, message.bytes.data(), length);
    if (std::sscanf(text, "%u:%u", &producer, &sequence) != 2 || producer >= producers ||
        sequence != order.next[producer]) {
        order.in_order = false;
    } else {
        order.next[producer] += 1;
    }
    order.total += 1;
    return Take::taken;
}

bool order_done(const void* const context) {
    return (*static_cast<const Order*>(context)).total >= producers * messages_per_producer;
}

void producers_keep_order() {
    Inbox first;
    Order order;
    Loop loop = make_loop(LoopLimits{});
    first.loop = &loop;
    const StreamEvents ordered{&order, &check_order, nullptr, nullptr};
    OperationResult<StreamPair> made = loop.open_pair(StreamOptions{}, events_of(first), StreamOptions{}, ordered);
    CHECK(made.succeeded());
    if (made.failed()) return;
    const StreamPair pair = *made.value();
    Producer work[producers];
    Thread threads[producers];
    for (u32 index = 0; index < producers; ++index) {
        work[index].loop = &loop;
        work[index].stream = pair.first;
        work[index].index = index;
        OperationResult<Thread> started = Thread::start(&produce, &work[index]);
        CHECK(started.succeeded());
        if (started.succeeded()) threads[index] = static_cast<OperationResult<Thread>&&>(started).take_value();
    }
    for (u32 pass = 0; pass < 50000000 && !order_done(&order); ++pass) {
        const OperationResult<u32> served = loop.serve(Wait::poll);
        CHECK(served.succeeded());
        if (served.failed()) break;
    }
    for (u32 index = 0; index < producers; ++index) CHECK(threads[index].join() == JoinResult::joined);
    CHECK(order.total == producers * messages_per_producer);
    CHECK(order.in_order);
    for (u32 index = 0; index < producers; ++index) CHECK(order.next[index] == messages_per_producer);
}

// ---- LoopThread ----

struct Seen final {
    u32 messages{0};
    u32 ended{0};
};

Take seen_message(void* const context, const Message& message) noexcept {
    static_cast<void>(message);
    __atomic_fetch_add(&(*static_cast<Seen*>(context)).messages, 1u, __ATOMIC_RELEASE);
    return Take::taken;
}

void seen_ended(void* const context, const StreamId stream, const StreamEnd& end) noexcept {
    static_cast<void>(stream);
    static_cast<void>(end);
    __atomic_fetch_add(&(*static_cast<Seen*>(context)).ended, 1u, __ATOMIC_RELEASE);
}

void loop_thread() {
    Seen seen;
    OperationResult<LoopThread> started = LoopThread::start(LoopLimits{}, UiWake{});
    CHECK(started.succeeded());
    if (started.failed()) return;
    LoopThread thread = static_cast<OperationResult<LoopThread>&&>(started).take_value();
    CHECK(thread.running());
    const StreamEvents events{&seen, &seen_message, nullptr, &seen_ended};
    OperationResult<StreamPair> made = thread.loop().open_pair(StreamOptions{}, events, StreamOptions{}, events);
    CHECK(made.succeeded());
    if (made.failed()) return;
    const StreamPair pair = *made.value();
    CHECK(thread.loop().send(pair.first, bytes_of("ping\n")) == SendResult::accepted);
    for (u32 wait = 0; wait < 5000 && __atomic_load_n(&seen.messages, __ATOMIC_ACQUIRE) == 0; ++wait) {
        stxlib::sleep_for(Duration::milliseconds(1));
    }
    CHECK(__atomic_load_n(&seen.messages, __ATOMIC_ACQUIRE) == 1);
    Stopping stopping = thread.stop();
    CHECK(!thread.running());
    CHECK(stopping.join() == JoinResult::joined);
    CHECK(stopping.join() == JoinResult::not_joinable);
    CHECK(__atomic_load_n(&seen.ended, __ATOMIC_ACQUIRE) == 2);
    // A running LoopThread's destructor stops and joins.
    OperationResult<LoopThread> second = LoopThread::start(LoopLimits{}, UiWake{});
    CHECK(second.succeeded());
}

// ---- Slot reuse across threads ----
//
// The class: a stream's record touched after its slot was freed. Adopting
// is an any-thread call, so the moment the serve pass frees a slot another
// thread may take it and fill the record in (adopt_handle) while the pass
// is still looking at it. Found downstream once (6790bc26: pay_debt
// released the slot and the serve pass then checked and mirrored the
// record; ThreadSanitizer saw it in gui_forms_automation_attach_tests,
// adopt_handle against serve_pass on one record byte). Here churners on
// their own threads open, use and close pairs on a LoopThread whose stream
// table is small, so nearly every adopt takes a slot the loop's thread has
// just freed. Two oracles:
// - ThreadSanitizer, in the sanitizer trees, sees any touch of a freed
//   record that races the next adopt (the negative control is the class's
//   own history: with 6790bc26's io.cpp hunk reverted the race is the one
//   reported downstream);
// - in every build, each message arrives at the context of the pair it
//   was sent on, tagged with that pair's churner and round, and every
//   stream's end is raised exactly once at its own context; a record
//   whose events or identity leaked across a reuse delivers to the wrong
//   context. The control case shows the tag check sees a mismatch.
// Threads: this case needs them (a LoopThread and the churners).

constexpr u32 churners = 3;
constexpr u32 churn_rounds = 300;
constexpr u32 churn_streams = 8;

struct ChurnBox final {
    u32 churner{0};
    std::atomic<u32> round{0};
    std::atomic<u32> messages{0};
    std::atomic<u32> mismatches{0};
    std::atomic<u32> ended{0};
};

Take churn_message(void* const context, const Message& message) noexcept {
    ChurnBox& box = *static_cast<ChurnBox*>(context);
    u32 churner = 0;
    u32 round = 0;
    char text[32]{};
    const usize length = message.bytes.count() < sizeof text - 1 ? message.bytes.count() : sizeof text - 1;
    std::memcpy(text, message.bytes.data(), length);
    if (std::sscanf(text, "%u:%u", &churner, &round) != 2 || churner != box.churner ||
        round != box.round.load(std::memory_order_acquire)) {
        box.mismatches.fetch_add(1, std::memory_order_acq_rel);
    }
    box.messages.fetch_add(1, std::memory_order_acq_rel);
    return Take::taken;
}

void churn_ended(void* const context, const StreamId stream, const StreamEnd& end) noexcept {
    static_cast<void>(stream);
    static_cast<void>(end);
    (*static_cast<ChurnBox*>(context)).ended.fetch_add(1, std::memory_order_acq_rel);
}

// Declared before the LoopThread (the events contexts outlive the loop,
// whose destruction raises the ends of streams still open); a churner's
// boxes are reset for each round once its previous streams are gone.
struct Churner final {
    Loop* loop{nullptr};
    u32 index{0};
    u32 rounds_done{0};
    u32 failures{0};
    ChurnBox sender{};
    ChurnBox receiver{};
};

void reset_box(ChurnBox& box, const u32 churner, const u32 round) {
    box.churner = churner;
    box.round.store(round, std::memory_order_release);
    box.messages.store(0, std::memory_order_release);
    box.mismatches.store(0, std::memory_order_release);
    box.ended.store(0, std::memory_order_release);
}

// Waits up to five seconds for `value` to reach `wanted`.
bool wait_count(const std::atomic<u32>& value, const u32 wanted) {
    for (u32 wait = 0; wait < 5000; ++wait) {
        if (value.load(std::memory_order_acquire) >= wanted) return true;
        stxlib::sleep_for(Duration::milliseconds(1));
    }
    return value.load(std::memory_order_acquire) >= wanted;
}

// Opens a pair, waiting out a full table: the other churners' streams and
// the ones still paying their debt hold slots, never for long. False when
// it could not.
bool open_churn_pair(Loop& loop, const StreamEvents& first, const StreamEvents& second, StreamPair& pair) {
    for (u32 tries = 0; tries < 1000; ++tries) {
        OperationResult<StreamPair> made = loop.open_pair(StreamOptions{}, first, StreamOptions{}, second);
        if (made.succeeded()) {
            pair = *made.value();
            return true;
        }
        if ((*made.error()).kind() != ErrorKind::limit_exceeded) return false;
        stxlib::sleep_for(Duration::microseconds(200));
    }
    return false;
}

// One round's streams, gone: both ends raised, both identities refused.
bool round_gone(Loop& loop, const StreamPair& pair, const ChurnBox& sender, const ChurnBox& receiver) {
    if (!wait_count(sender.ended, 1) || !wait_count(receiver.ended, 1)) return false;
    StreamProgress progress;
    for (u32 waits = 0; waits < 5000; ++waits) {
        if (!loop.stream_progress(pair.first, progress) && !loop.stream_progress(pair.second, progress)) return true;
        stxlib::sleep_for(Duration::microseconds(100));
    }
    return false;
}

void churn(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    Churner& churner = *static_cast<Churner*>(context);
    Loop& loop = *churner.loop;
    for (u32 round = 0; round < churn_rounds; ++round) {
        // A round begins only once the last round's streams are gone, so
        // nothing raises into the boxes as they are reset.
        ChurnBox& sender = churner.sender;
        ChurnBox& receiver = churner.receiver;
        reset_box(sender, churner.index, round);
        reset_box(receiver, churner.index, round);
        const StreamEvents sender_events{&sender, &churn_message, nullptr, &churn_ended};
        const StreamEvents receiver_events{&receiver, &churn_message, nullptr, &churn_ended};
        StreamPair pair{};
        if (!open_churn_pair(loop, sender_events, receiver_events, pair)) {
            churner.failures += 1;
            return;
        }
        char line[32];
        const int length = std::snprintf(line, sizeof line, "%u:%u\n", churner.index, round);
        const View<Byte> message(reinterpret_cast<const Byte*>(line), static_cast<usize>(length));
        if (loop.send(pair.first, message) != SendResult::accepted) churner.failures += 1;
        if (!wait_count(receiver.messages, 1)) churner.failures += 1;
        static_cast<void>(loop.close(pair.first, CloseMode::discard));
        static_cast<void>(loop.close(pair.second, CloseMode::discard));
        if (!round_gone(loop, pair, sender, receiver)) {
            churner.failures += 1;
            return;
        }
        if (receiver.mismatches.load(std::memory_order_acquire) != 0 ||
            receiver.messages.load(std::memory_order_acquire) != 1 ||
            sender.messages.load(std::memory_order_acquire) != 0 || sender.ended.load(std::memory_order_acquire) != 1 ||
            receiver.ended.load(std::memory_order_acquire) != 1) {
            churner.failures += 1;
        }
        churner.rounds_done += 1;
    }
}

void slot_reuse_across_threads() {
    ChurnBox control_sender;
    ChurnBox control_receiver;
    Churner work[churners];
    LoopLimits limits;
    limits.streams = churn_streams;
    OperationResult<LoopThread> started = LoopThread::start(limits, UiWake{});
    CHECK(started.succeeded());
    if (started.failed()) return;
    LoopThread thread = static_cast<OperationResult<LoopThread>&&>(started).take_value();
    // The control: a message tagged for another round is a mismatch.
    {
        ChurnBox& sender = control_sender;
        ChurnBox& receiver = control_receiver;
        reset_box(receiver, 7, 1);
        const StreamEvents sender_events{&sender, &churn_message, nullptr, &churn_ended};
        const StreamEvents receiver_events{&receiver, &churn_message, nullptr, &churn_ended};
        StreamPair pair{};
        CHECK(open_churn_pair(thread.loop(), sender_events, receiver_events, pair));
        CHECK(thread.loop().send(pair.first, bytes_of("7:2\n")) == SendResult::accepted);
        CHECK(wait_count(receiver.messages, 1));
        CHECK(receiver.mismatches.load(std::memory_order_acquire) == 1);
        static_cast<void>(thread.loop().close(pair.first, CloseMode::discard));
        static_cast<void>(thread.loop().close(pair.second, CloseMode::discard));
        CHECK(round_gone(thread.loop(), pair, sender, receiver));
    }
    Thread threads[churners];
    for (u32 index = 0; index < churners; ++index) {
        work[index].loop = &thread.loop();
        work[index].index = index;
        OperationResult<Thread> made = Thread::start(&churn, &work[index]);
        CHECK(made.succeeded());
        if (made.succeeded()) threads[index] = static_cast<OperationResult<Thread>&&>(made).take_value();
    }
    for (u32 index = 0; index < churners; ++index) CHECK(threads[index].join() == JoinResult::joined);
    for (u32 index = 0; index < churners; ++index) {
        CHECK(work[index].failures == 0);
        CHECK(work[index].rounds_done == churn_rounds);
    }
    Stopping stopping = thread.stop();
    CHECK(stopping.join() == JoinResult::joined);
}

// ---- Listeners ----

struct Accepts final {
    Loop* loop{nullptr};
    u32 accepted{0};
    StreamId stream{};
    i64 peer_process{0};
    bool ended{false};
};

void on_accepted(void* const context, const ListenerId listener, const StreamId stream,
                 const i64 peer_process) noexcept {
    static_cast<void>(listener);
    (*static_cast<Accepts*>(context)).peer_process = peer_process;
    Accepts& accepts = *static_cast<Accepts*>(context);
    accepts.accepted += 1;
    accepts.stream = stream;
}

void on_listener_ended(void* const context, const ListenerId listener, const StreamEnd& end) noexcept {
    static_cast<void>(listener);
    static_cast<void>(end);
    (*static_cast<Accepts*>(context)).ended = true;
}

bool accepted_one(const void* const context) { return (*static_cast<const Accepts*>(context)).accepted >= 1; }

bool listener_ended(const void* const context) { return (*static_cast<const Accepts*>(context)).ended; }

struct WatchedListener final {
    Loop* loop{nullptr};
    ListenerId listener{};
};

// A listener is gone once its identity is stale (on Windows, after the
// cancelled accept record's packet).
bool listener_gone(const void* const context) {
    const WatchedListener& watched = *static_cast<const WatchedListener*>(context);
    return (*watched.loop).close_listener(watched.listener) == CloseResult::refused_stale;
}

void local_listener() {
    Accepts accepts;
    Inbox served;
    Inbox client;
    Inbox nobody;
    Loop loop = make_loop(LoopLimits{});
    char name[96];
#if defined(_WIN32)
    const int length = std::snprintf(name, sizeof name, "stxlib-io-test-%llu",
                                     static_cast<unsigned long long>(stxlib::process_id()));
#else
    const int length = std::snprintf(name, sizeof name, "/tmp/stxlib-io-test-%llu.sock",
                                     static_cast<unsigned long long>(stxlib::process_id()));
#endif
    const OperationResult<TextView> text = stxlib::validate_utf8(name, static_cast<usize>(length));
    CHECK(text.succeeded());
    if (text.failed()) return;
    served.loop = &loop;
    ListenerOptions options;
    options.stream_events = events_of(served);
    options.events = ListenerEvents{&accepts, &on_accepted, &on_listener_ended};
    OperationResult<ListenerId> listening = loop.listen_local(*text.value(), options);
    CHECK(listening.succeeded());
    if (listening.failed()) return;
    const ListenerId listener = *listening.value();
    client.loop = &loop;
    OperationResult<StreamId> connected = loop.connect_local(*text.value(), StreamOptions{}, events_of(client));
    CHECK(connected.succeeded());
    if (connected.failed()) return;
    CHECK(pump(loop, &accepted_one, &accepts));
    // The peer is this process, of this user (a refusal would not count).
    CHECK(accepts.peer_process == static_cast<i64>(stxlib::process_id()));
    CHECK(loop.progress().refused_connections == 0);
    CHECK(loop.send(*connected.value(), bytes_of("hello server\n")) == SendResult::accepted);
    served.wanted = 1;
    CHECK(pump(loop, &inbox_done, &served));
    CHECK(same_text(served, 0, "hello server"));
    CHECK(loop.send(accepts.stream, bytes_of("hello client\n")) == SendResult::accepted);
    client.wanted = 1;
    CHECK(pump(loop, &inbox_done, &client));
    CHECK(same_text(client, 0, "hello client"));
    CHECK(loop.close_listener(listener) == CloseResult::accepted);
    CHECK(loop.close_listener(listener) == CloseResult::already_closing);
    CHECK(pump(loop, &listener_ended, &accepts));
    const WatchedListener watched{&loop, listener};
    CHECK(pump(loop, &listener_gone, &watched));
    // The accepted stream outlives its listener.
    CHECK(progress_of(loop, accepts.stream).life == LifeState::open);
    // Nobody listens there now.
    const OperationResult<StreamId> refused = loop.connect_local(*text.value(), StreamOptions{}, events_of(nobody));
    CHECK(refused.failed());
}

// ---- Reads in rounds ----

// Each round's message is read, then the loop idles. On Windows the read
// that delivers a round lends the receive record to the next probe in the
// same pass; the readable bit that pass was given must not outlive it (an
// edge in probe_lent is a violation, and the stream used to end with
// protocol_violation in the round after its first read).
// The peer rule of local endpoints (section 4), the one both hosts judge
// with: every combination of known, user and privilege, so a peer that
// differs in any of them is refused and only the same identity is
// admitted (the negative control). A privilege that differs while the user
// matches is the elevated/unelevated case (Windows integrity level, POSIX
// effective gid).
void peer_identity_rule() {
    using stxlib::io::PeerRefusal;
    using stxlib::io::backend::judge_peer;
    using stxlib::io::backend::refusal_of;
    using Verdict = stxlib::io::backend::PeerCheck::Verdict;
    const u64 privileges[] = {0, 1, 0x2000, 0x3000, 0x4000, ~static_cast<u64>(0)};
    const bool both[] = {false, true};
    u32 admitted = 0;
    for (const bool known : both) {
        for (const bool same_user : both) {
            for (const u64 own : privileges) {
                for (const u64 peer : privileges) {
                    const Verdict verdict = judge_peer(known, same_user, own, peer);
                    const bool same = known && same_user && own == peer;
                    CHECK((verdict == Verdict::same_identity) == same);
                    if (same) {
                        admitted += 1;
                        continue;
                    }
                    const PeerRefusal why = refusal_of(verdict);
                    CHECK(why != PeerRefusal::no_slot);
                    if (!known) CHECK(why == PeerRefusal::unknown_user);
                    if (known && !same_user) CHECK(why == PeerRefusal::other_user);
                    if (known && same_user) CHECK(why == PeerRefusal::other_privilege);
                }
            }
        }
    }
    // Control: the same identity is admitted at every privilege, once each.
    CHECK(admitted == sizeof privileges / sizeof privileges[0]);
    // The host's own process (the local_listener test) is the same identity.
    static_assert(judge_peer(true, true, 0x2000, 0x2000) == Verdict::same_identity);
    static_assert(judge_peer(true, true, 0x2000, 0x3000) == Verdict::other_privilege);
}

void reads_in_rounds() {
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    const char* const lines[] = {"round 1\n", "round 2\n", "round 3\n", "round 4\n"};
    u32 round = 0;
    for (const char* const line : lines) {
        round += 1;
        CHECK(loop.send(pair.first, bytes_of(line)) == SendResult::accepted);
        second.wanted = round;
        CHECK(pump(loop, &inbox_done, &second));
        CHECK(!second.ended && second.count == round);
        pump_passes_only(loop, 16);
        CHECK(!second.ended && !first.ended);
        const StreamProgress progress = progress_of(loop, pair.second);
        CHECK(progress.life == LifeState::open && progress.messages_received == round);
    }
    CHECK(same_text(second, 0, "round 1") && same_text(second, 3, "round 4"));
    CHECK(loop.progress().protocol_violations == 0);
    // The peer's end still arrives through the probe lent last.
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &second));
    CHECK(second.reason == StreamEnd::Reason::peer_closed);
    CHECK(loop.progress().protocol_violations == 0);
}

// ---- The blocking edge (section 15) ----

// What the edge's input stream delivered; written on the loop's thread,
// read on the main thread through the atomic length.
struct EdgeInbox final {
    char text[256]{};
    u32 length{0};
    u32 ended{0};
};

Take edge_message(void* const context, const Message& message) noexcept {
    EdgeInbox& inbox = *static_cast<EdgeInbox*>(context);
    const u32 have = __atomic_load_n(&inbox.length, __ATOMIC_RELAXED);
    const usize room = sizeof inbox.text - 1 - have;
    const usize count = message.bytes.count() < room ? message.bytes.count() : room;
    if (count != 0) std::memcpy(inbox.text + have, message.bytes.data(), count);
    __atomic_store_n(&inbox.length, have + static_cast<u32>(count), __ATOMIC_RELEASE);
    return Take::taken;
}

void edge_ended(void* const context, const StreamId stream, const StreamEnd& end) noexcept {
    static_cast<void>(stream);
    static_cast<void>(end);
    __atomic_store_n(&(*static_cast<EdgeInbox*>(context)).ended, 1u, __ATOMIC_RELEASE);
}

// The edge's events come from its threads: these wait on that progress
// with no deadline (a hang is the watchdog's and the ctest cap's), look
// again every millisecond, and say once what they wait for when it is slow
// (after about a second: a message, never a give-up).
bool wait_for_text(const EdgeInbox& inbox, const char* const text) {
    const usize length = std::strlen(text);
    u32 looks = 0;
    for (;;) {
        const u32 have = __atomic_load_n(&inbox.length, __ATOMIC_ACQUIRE);
        if (have >= length) return std::memcmp(inbox.text, text, length) == 0;
        if (++looks == 1000) std::fprintf(stderr, "io tests: waiting for the edge's text\n");
        stxlib::sleep_for(Duration::milliseconds(1));
    }
}

bool wait_for_flag(const u32& flag) {
    u32 looks = 0;
    while (__atomic_load_n(&flag, __ATOMIC_ACQUIRE) == 0) {
        if (++looks == 1000) std::fprintf(stderr, "io tests: waiting for the edge's event\n");
        stxlib::sleep_for(Duration::milliseconds(1));
    }
    return true;
}

// Reads from reader until `wanted` bytes or the end; the count read.
usize read_some(stxlib::PipeReader& reader, Byte* const into, const usize room, const usize wanted, bool& end_seen) {
    usize have = 0;
    end_seen = false;
    while (have < wanted && !end_seen) {
        OperationResult<stxlib::PipeRead> read = reader.read(MutableView<Byte>(into + have, room - have));
        CHECK(read.succeeded());
        if (read.failed()) break;
        if ((*read.value()).is_end()) {
            end_seen = true;
        } else {
            have += *(*read.value()).byte_count();
        }
    }
    return have;
}

// The inbox is declared before the loop thread (~LoopThread raises the
// ended events of the streams still open), and the edge after it (the edge
// stops while the loop is open). LoopThread and BlockingEdge move by
// construction only, so make_rig builds each in place (Optional::set).
struct EdgeRig final {
    stxlib::PipePair in{};
    stxlib::PipePair out{};
    EdgeInbox inbox{};
    Optional<LoopThread> started_thread{};
    Optional<BlockingEdge> started_edge{};

    // Requirement: make_rig succeeded.
    LoopThread& thread() { return *started_thread.value(); }
    BlockingEdge& edge() { return *started_edge.value(); }
};

// Pipes, a loop thread and an edge over the pipes' far ends; false when
// this host has no pipes.
bool make_rig(EdgeRig& rig) {
    OperationResult<stxlib::PipePair> made_in = stxlib::create_pipe();
    OperationResult<stxlib::PipePair> made_out = stxlib::create_pipe();
    if (made_in.failed() || made_out.failed()) return false;
    rig.in = static_cast<OperationResult<stxlib::PipePair>&&>(made_in).take_value();
    rig.out = static_cast<OperationResult<stxlib::PipePair>&&>(made_out).take_value();
    OperationResult<LoopThread> started = LoopThread::start(LoopLimits{}, UiWake{});
    CHECK(started.succeeded());
    if (started.failed()) return false;
    rig.started_thread.set(static_cast<OperationResult<LoopThread>&&>(started).take_value());
    StreamOptions bytes_options;
    bytes_options.framing = Framing::bytes;
    const StreamEvents events{&rig.inbox, &edge_message, nullptr, &edge_ended, nullptr};
    OperationResult<BlockingEdge> made =
        BlockingEdge::start(rig.thread().loop(), rig.in.reader.release(), bytes_options, events,
                            rig.out.writer.release(), StreamOptions{}, StreamEvents{});
    CHECK(made.succeeded());
    if (made.failed()) return false;
    rig.started_edge.set(static_cast<OperationResult<BlockingEdge>&&>(made).take_value());
    return true;
}

void blocking_edge() {
    EdgeRig rig;
    if (!make_rig(rig)) return;
    Loop& loop = rig.thread().loop();
    CHECK(rig.edge().running() && rig.edge().input().present() && rig.edge().output().present());
    // In: written to the inherited handle, received on the stream.
    CHECK(rig.in.writer.write_all(bytes_of("hello\n")).succeeded());
    CHECK(wait_for_text(rig.inbox, "hello\n"));
    // Out: sent on the stream, read from the inherited handle.
    CHECK(loop.send(rig.edge().output(), bytes_of("world\n")) == SendResult::accepted);
    Byte got[16]{};
    bool end_seen = false;
    usize have = read_some(rig.out.reader, got, sizeof got, 6, end_seen);
    CHECK(have == 6 && std::memcmp(got, "world\n", 6) == 0 && !end_seen);
    // Closing the output stream flushing closes the handle: its reader sees
    // the end after every byte.
    CHECK(loop.send(rig.edge().output(), bytes_of("bye")) == SendResult::accepted);
    CHECK(loop.close(rig.edge().output(), CloseMode::flush) == CloseResult::accepted);
    have = read_some(rig.out.reader, got, sizeof got, sizeof got, end_seen);
    CHECK(end_seen && have == 3 && std::memcmp(got, "bye", 3) == 0);
    // The input's end reaches the stream as its peer's end.
    rig.in.writer.close();
    CHECK(wait_for_flag(rig.inbox.ended));
    rig.edge().stop();
    CHECK(!rig.edge().running());
    rig.edge().stop();
    Stopping stopping = rig.thread().stop();
    CHECK(stopping.join() == JoinResult::joined);
}

// stop() ends a read nobody feeds and a write nobody drains: the wait
// rule's first clause, every wait ended by its owner.
void blocking_edge_stops_blocked_calls() {
    EdgeRig rig;
    if (!make_rig(rig)) return;
    Loop& loop = rig.thread().loop();
    // Fill the output pipe: the writer blocks in its write, then the ring
    // and the lanes fill and the stream refuses.
    static Byte chunk[16 * 1024];
    std::memset(chunk, 'x', sizeof chunk);
    u32 refusals = 0;
    for (u32 attempt = 0; attempt < 4096 && refusals < 64; ++attempt) {
        if (loop.send(rig.edge().output(), View<Byte>(chunk, sizeof chunk)) == SendResult::would_block) {
            refusals += 1;
            stxlib::sleep_for(Duration::milliseconds(1));
        }
    }
    CHECK(refusals == 64);
    // The reader is blocked too: nothing was written to the input.
    stxlib::sleep_for(Duration::milliseconds(20));
    rig.edge().stop();
    CHECK(!rig.edge().running());
    Stopping stopping = rig.thread().stop();
    CHECK(stopping.join() == JoinResult::joined);
    // The edge closed both handles: the input's writer finds its reader
    // gone, and the output's reader reads what was written, then the end.
    CHECK(rig.in.writer.write_all(bytes_of("late\n")).failed());
    Byte drain[4096];
    bool end_seen = false;
    for (u32 pass = 0; pass < 100000 && !end_seen; ++pass) {
        OperationResult<stxlib::PipeRead> read = rig.out.reader.read(MutableView<Byte>(drain, sizeof drain));
        if (read.failed()) break;
        end_seen = (*read.value()).is_end();
    }
    CHECK(end_seen);
    // Starting with no handle at all is refused.
    OperationResult<LoopThread> again = LoopThread::start(LoopLimits{}, UiWake{});
    CHECK(again.succeeded());
    if (again.failed()) return;
    LoopThread second = static_cast<OperationResult<LoopThread>&&>(again).take_value();
    const OperationResult<BlockingEdge> nothing =
        BlockingEdge::start(second.loop(), -1, StreamOptions{}, StreamEvents{}, -1, StreamOptions{}, StreamEvents{});
    CHECK(nothing.failed() && (*nothing.error()).kind() == ErrorKind::invalid_argument);
}

// finish(): the reader's wait (nobody writes the input) ends at once, and
// the writer writes everything the output stream was sent before the
// handle closes, so a bridge about to exit loses no byte.
void blocking_edge_finish() {
    EdgeRig rig;
    if (!make_rig(rig)) return;
    Loop& loop = rig.thread().loop();
    for (u32 index = 0; index < 8; ++index) {
        CHECK(loop.send(rig.edge().output(), bytes_of("line of output\n")) == SendResult::accepted);
    }
    CHECK(loop.close(rig.edge().output(), CloseMode::flush) == CloseResult::accepted);
    rig.edge().finish();
    CHECK(!rig.edge().running());
    Byte got[256]{};
    bool end_seen = false;
    const usize have = read_some(rig.out.reader, got, sizeof got, sizeof got, end_seen);
    CHECK(end_seen && have == 8 * 15);
    Stopping stopping = rig.thread().stop();
    CHECK(stopping.join() == JoinResult::joined);
}

// interrupt() from another thread racing stop() (state-machine audit H5):
// stop() waits for an interrupt under way before it frees the state, and an
// interrupt of a stopped edge does nothing. The class hunted is a call on
// another thread outliving the state it reached; run under TSan.
struct InterruptRace final {
    BlockingEdge* edge{nullptr};
    u32 done{0};
};

void interrupt_until_done(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    InterruptRace& race = *static_cast<InterruptRace*>(context);
    while (__atomic_load_n(&race.done, __ATOMIC_ACQUIRE) == 0) (*race.edge).interrupt();
}

void blocking_edge_interrupt_races_stop() {
    for (u32 round = 0; round < 32; ++round) {
        EdgeRig rig;
        if (!make_rig(rig)) return;
        InterruptRace race{&rig.edge(), 0};
        OperationResult<Thread> started = Thread::start(&interrupt_until_done, &race);
        CHECK(started.succeeded());
        if (started.failed()) return;
        Thread interrupter = static_cast<OperationResult<Thread>&&>(started).take_value();
        if (round % 2 == 0) rig.edge().drain();
        rig.edge().stop();
        CHECK(!rig.edge().running());
        __atomic_store_n(&race.done, 1u, __ATOMIC_RELEASE);
        CHECK(interrupter.join() == JoinResult::joined);
        Stopping stopping = rig.thread().stop();
        CHECK(stopping.join() == JoinResult::joined);
    }
}

bool edge_inbox_ended(const void* const context) {
    return __atomic_load_n(&(*static_cast<const EdgeInbox*>(context)).ended, __ATOMIC_ACQUIRE) != 0;
}

// A message reaching the edge's output after its writer is done is retired
// on the loop's thread from the edge's own hold on the loop. LoopThread::stop
// moves its Loop handle into the Stopping while the thread still serves, so
// that hold must be on the loop's state, which stays put, not on the handle
// (it was: the late retire went through the moved-from handle and failed its
// requirement). Forced without timing: a loop served here, the writer done
// by interrupt() and drain() (it waited on an empty ring, so the far end
// stays open), a send, the handle moved as LoopThread::stop moves it, then
// the serve that delivers the message.
void blocking_edge_late_message_after_loop_moved() {
    OperationResult<stxlib::PipePair> made_out = stxlib::create_pipe();
    if (made_out.failed()) return;
    stxlib::PipePair out = static_cast<OperationResult<stxlib::PipePair>&&>(made_out).take_value();
    Loop loop = make_loop(LoopLimits{});
    if (!loop.is_open()) return;
    EdgeInbox near_out{};
    const StreamEvents near_out_events{&near_out, nullptr, nullptr, &edge_ended, nullptr};
    OperationResult<BlockingEdge> made_edge = BlockingEdge::start(loop, -1, StreamOptions{}, StreamEvents{},
                                                                  out.writer.release(), StreamOptions{}, near_out_events);
    CHECK(made_edge.succeeded());
    if (made_edge.failed()) return;
    BlockingEdge edge = static_cast<OperationResult<BlockingEdge>&&>(made_edge).take_value();
    edge.interrupt();
    edge.drain();
    CHECK(edge.running());
    const StreamId output = edge.output();
    CHECK(loop.send(output, bytes_of("late\n")) == SendResult::accepted);
    CHECK(loop.close(output, CloseMode::flush) == CloseResult::accepted);
    Loop moved(static_cast<Loop&&>(loop));
    CHECK(!loop.is_open() && moved.is_open());
    // The flushing close ends once the far end took the message: delivered
    // and retired through the edge's hold, with the handle it was given
    // empty.
    CHECK(pump(moved, &edge_inbox_ended, &near_out));
    edge.stop();
    CHECK(!edge.running());
    // Nothing reached the handle: the message was retired unwritten.
    Byte got[16]{};
    bool end_seen = false;
    const usize have = read_some(out.reader, got, sizeof got, sizeof got, end_seen);
    CHECK(end_seen && have == 0);
}

// ---- Process exits as events (Loop::watch_job) ----

// The Windows half: a suspended cmd.exe that exits at once, in a job
// watched by the stream. The loop is served with Wait::block, so the exit
// must arrive as a packet on the port: nothing else wakes the loop. Bounded
// in passes (a job's other messages also end a pass), never in time.
#if defined(_WIN32)
constexpr u32 exit_passes = 64;

void windows_job_exit(Loop& loop, const StreamId stream, const Inbox& inbox) {
    const HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    CHECK(job != nullptr);
    if (job == nullptr) return;
    wchar_t application[MAX_PATH + 16]{};
    const UINT folder = ::GetSystemDirectoryW(application, MAX_PATH);
    CHECK(folder != 0 && folder < MAX_PATH);
    if (folder == 0 || folder >= MAX_PATH) {
        static_cast<void>(::CloseHandle(job));
        return;
    }
    static_cast<void>(std::wcscat(application, L"\\cmd.exe"));
    wchar_t command_line[] = L"cmd.exe /d /c exit 0";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION started{};
    const BOOL made = ::CreateProcessW(application, command_line, nullptr, nullptr, FALSE,
                                       CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &started);
    CHECK(made != FALSE);
    if (made == FALSE) {
        static_cast<void>(::CloseHandle(job));
        return;
    }
    CHECK(::AssignProcessToJobObject(job, started.hProcess) != FALSE);
    const i64 job_value = static_cast<i64>(reinterpret_cast<std::uintptr_t>(job));
    const OperationStatus watched = loop.watch_job(stream, job_value);
    CHECK(watched.succeeded());
    // Once per job: a second port, or the same one again, is refused.
    CHECK(loop.watch_job(stream, job_value).failed());
    CHECK(::ResumeThread(started.hThread) != static_cast<DWORD>(-1));
    for (u32 pass = 0; pass < exit_passes && inbox.process_exits == 0; ++pass) {
        const OperationResult<u32> served = loop.serve(Wait::block);
        CHECK(served.succeeded());
        if (served.failed()) break;
    }
    CHECK(inbox.process_exits >= 1);
    // The job's message can come before the process object is signalled,
    // so the exit is waited on, not sampled: a hang is the watchdog's and
    // the ctest cap's.
    CHECK(::WaitForSingleObject(started.hProcess, INFINITE) == WAIT_OBJECT_0);
    static_cast<void>(::CloseHandle(started.hThread));
    static_cast<void>(::CloseHandle(started.hProcess));
    static_cast<void>(::CloseHandle(job));
}
#endif

void watch_job_events() {
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    pump_passes_only(loop, 4);
    const StreamId stale{pair.first.slot, pair.first.generation + 1};
    const OperationStatus refused = loop.watch_job(stale, 4);
    CHECK(refused.failed());
    if (refused.failed()) CHECK((*refused.error()).kind() == ErrorKind::invalid_argument);
    // No handle (0) and the process's own pseudo-handle (-1) are refused on
    // every host, before the host is asked.
    const stxlib::i64 no_jobs[] = {0, -1};
    for (const stxlib::i64 no_job : no_jobs) {
        const OperationStatus no_handle = loop.watch_job(pair.first, no_job);
        CHECK(no_handle.failed());
        if (no_handle.failed()) CHECK((*no_handle.error()).kind() == ErrorKind::invalid_argument);
    }
#if defined(_WIN32)
    windows_job_exit(loop, pair.first, first);
    // The other stream heard nothing.
    CHECK(second.process_exits == 0);
#else
    // Any value that could be a handle reaches the host, which has no jobs.
    const OperationStatus unsupported = loop.watch_job(pair.first, 4);
    CHECK(unsupported.failed());
    if (unsupported.failed()) CHECK((*unsupported.error()).kind() == ErrorKind::unsupported);
    CHECK(first.process_exits == 0);
#endif
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::accepted);
    CHECK(loop.close(pair.second, CloseMode::discard) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &first));
    CHECK(pump(loop, &inbox_ended, &second));
}

// ---- process exit as an event (POSIX) ----

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
// A child that waits on a pipe until the test closes its end, then exits:
// it is alive when watched, and exits only after the watch is in place.
// The loop is served with Wait::block, so the exit must arrive as an event
// (a pidfd, kqueue's EVFILT_PROC or the SIGCHLD self-pipe): nothing else
// wakes the loop. Bounded in passes, never in time.
constexpr u32 process_passes = 64;

void posix_process_exit(Loop& loop, const StreamId stream, const Inbox& inbox) {
    int gate[2] = {-1, -1};
    CHECK(::pipe(gate) == 0);
    const pid_t child = ::fork();
    CHECK(child >= 0);
    if (child == 0) {
        static_cast<void>(::close(gate[1]));
        char byte = 0;
        static_cast<void>(::read(gate[0], &byte, 1));
        ::_exit(0);
    }
    static_cast<void>(::close(gate[0]));
    const OperationStatus watched = loop.watch_process(stream, static_cast<i64>(child));
    if (watched.failed()) {
        // The poll backend without pidfd_open has no event to wait on.
        CHECK((*watched.error()).kind() == ErrorKind::unsupported);
    } else {
        // Once per stream: a second watch is refused.
        const OperationStatus again = loop.watch_process(stream, static_cast<i64>(child));
        CHECK(again.failed());
        if (again.failed()) CHECK((*again.error()).kind() == ErrorKind::limit_exceeded);
    }
    static_cast<void>(::close(gate[1]));
    if (watched.succeeded()) {
        for (u32 pass = 0; pass < process_passes && inbox.process_exits == 0; ++pass) {
            const OperationResult<u32> served = loop.serve(Wait::block);
            CHECK(served.succeeded());
            if (served.failed()) break;
        }
        CHECK(inbox.process_exits == 1);
        // Reported once, however long the stream lives.
        pump_passes_only(loop, 2);
        CHECK(inbox.process_exits == 1);
    }
    // One reap after the event: the child is already a zombie.
    int status = 0;
    const pid_t reaped = ::waitpid(child, &status, watched.succeeded() ? WNOHANG : 0);
    CHECK(reaped == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#endif

void watch_process_events() {
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    pump_passes_only(loop, 4);
    const StreamId stale{pair.first.slot, pair.first.generation + 1};
    const OperationStatus refused = loop.watch_process(stale, 1);
    CHECK(refused.failed());
    if (refused.failed()) CHECK((*refused.error()).kind() == ErrorKind::invalid_argument);
    const OperationStatus no_pid = loop.watch_process(pair.first, 0);
    CHECK(no_pid.failed());
    if (no_pid.failed()) CHECK((*no_pid.error()).kind() == ErrorKind::invalid_argument);
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
    const OperationStatus unsupported = loop.watch_process(pair.first, 1);
    CHECK(unsupported.failed());
    if (unsupported.failed()) CHECK((*unsupported.error()).kind() == ErrorKind::unsupported);
#else
    posix_process_exit(loop, pair.first, first);
#endif
    // The other stream heard nothing.
    CHECK(second.process_exits == 0);
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::accepted);
    CHECK(loop.close(pair.second, CloseMode::discard) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &first));
    CHECK(pump(loop, &inbox_ended, &second));
}

// ---- Windows: the close debt ----

// One watch per child in a loop, on every POSIX backend: a second stream
// asking to watch a child another stream watches is refused (invalid_argument),
// whichever backend serves the loop (kqueue keys a process knote by the pid
// alone). The negative control: the same second stream may watch another
// child, so the refusal is about the child, not the stream.
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
struct GatedChild final {
    pid_t pid{-1};
    int gate{-1};
};

GatedChild start_gated_child() {
    int gate[2] = {-1, -1};
    CHECK(::pipe(gate) == 0);
    const pid_t child = ::fork();
    CHECK(child >= 0);
    if (child == 0) {
        static_cast<void>(::close(gate[1]));
        char byte = 0;
        static_cast<void>(::read(gate[0], &byte, 1));
        ::_exit(0);
    }
    static_cast<void>(::close(gate[0]));
    GatedChild made{};
    made.pid = child;
    made.gate = gate[1];
    return made;
}

void end_gated_child(const GatedChild& child) {
    static_cast<void>(::close(child.gate));
    int status = 0;
    const pid_t reaped = ::waitpid(child.pid, &status, 0);
    CHECK(reaped == child.pid);
}
#endif

void one_watch_per_child() {
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    pump_passes_only(loop, 4);
    const GatedChild shared = start_gated_child();
    const GatedChild other = start_gated_child();
    const OperationStatus watched = loop.watch_process(pair.first, static_cast<i64>(shared.pid));
    if (watched.failed()) {
        // The poll backend without pidfd_open watches nothing.
        CHECK((*watched.error()).kind() == ErrorKind::unsupported);
    } else {
        const OperationStatus twice = loop.watch_process(pair.second, static_cast<i64>(shared.pid));
        CHECK(twice.failed());
        if (twice.failed()) CHECK((*twice.error()).kind() == ErrorKind::invalid_argument);
        // The negative control: the second stream watches another child.
        const OperationStatus another = loop.watch_process(pair.second, static_cast<i64>(other.pid));
        CHECK(another.succeeded());
    }
    CHECK(loop.close(pair.first, CloseMode::discard) == CloseResult::accepted);
    CHECK(loop.close(pair.second, CloseMode::discard) == CloseResult::accepted);
    CHECK(pump(loop, &inbox_ended, &first));
    CHECK(pump(loop, &inbox_ended, &second));
    // `other` was forked after `shared`'s gate was made, so it holds that
    // gate's write end too: it ends first, or `shared` never reads its end.
    end_gated_child(other);
    end_gated_child(shared);
#endif
}

void windows_close_debt() {
#if defined(_WIN32)
    Inbox first;
    Inbox second;
    Loop loop = make_loop(LoopLimits{});
    const StreamPair pair = make_pair(loop, StreamOptions{}, first, StreamOptions{}, second);
    pump_passes_only(loop, 16);
    // Nothing to read: the receive record is lent to a zero-byte probe.
    CHECK(progress_of(loop, pair.second).receive == ReceiveState::probe_lent);
    CHECK(loop.close(pair.second, CloseMode::discard) == CloseResult::accepted);
    pump_passes_only(loop, 1);
    // Closed while lent: the slot owes the probe's packet (cancelled).
    StreamProgress owed;
    if (loop.stream_progress(pair.second, owed)) {
        CHECK(owed.life == LifeState::debt_owed && owed.receive == ReceiveState::cancelling);
    }
    Watched watched{&loop, pair.second};
    CHECK(pump(loop, &stream_gone, &watched));
    CHECK(second.ended && second.reason == StreamEnd::Reason::closed);
    CHECK(loop.progress().stale_completions == 0);
#endif
}

} // namespace

int main() {
    create_refusals();
    newline_round_trip();
    other_framings();
    identities();
    lanes_and_refusals();
    flush_close_delivers();
    peer_never_reads();
    claim_debt();
    backpressure_and_grant_debt();
    oversized_messages();
    peer_end();
    pushback();
    oversized_skip();
    close_from_event();
    stop_closes_everything();
    ui_wake_hook();
    wake_returns();
    producers_keep_order();
    loop_thread();
    slot_reuse_across_threads();
    local_listener();
    peer_identity_rule();
    reads_in_rounds();
    blocking_edge();
    blocking_edge_stops_blocked_calls();
    blocking_edge_finish();
    blocking_edge_interrupt_races_stop();
    blocking_edge_late_message_after_loop_moved();
    watch_job_events();
    watch_process_events();
    one_watch_per_child();
    windows_close_debt();
    return stxlib_tests::finish("io");
}
