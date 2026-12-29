#pragma once

// The I/O layer: byte streams over pipes and sockets, served by one waiter
// per loop (docs/dev/io_layer.md, which is normative; the owner's rulings
// of 2026-11-29 behind it).
//
// Shape:
//   - a Loop owns a fixed table of streams and listeners, every receive
//     window and every send lane, all allocated by create and never after;
//   - one thread at a time serves the loop (serve or run): LoopThread's
//     dedicated thread on every OS, or a headless program's main thread;
//   - producers on any thread claim lanes, encode in place and publish; the
//     waiter writes published lanes in ticket order with one gathered write;
//   - received messages go to the stream's events on the waiter, as a view
//     (Delivery::in_place) or as a grant a consumer on any thread retires
//     (Delivery::granted); a consumer that cannot take a message now answers
//     Take::would_block, which leaves it in the window and pauses receive
//     until the consumer calls resume;
//   - nothing in the layer waits on a peer, a producer or a consumer: a full
//     lane pool is SendResult::would_block, a full receive window pauses
//     reads, a full kernel buffer waits for the writable edge;
//   - local endpoints (listen_local, connect_local) are the user's own: the
//     endpoint admits only the same user's processes at the same privilege,
//     and a client connects only to such an endpoint (section 4);
//   - handles the loop cannot wait on (Windows synchronous handles, POSIX
//     terminals and files) come in through a BlockingEdge: one thread per
//     direction makes the host call, and its owner cancels the call before
//     it joins the thread.
//
// Each stream is a declared state machine (src/core/io/*.ic.toml; the state
// tables are section 13 of the spec): LifeState, ReceiveState and SendState
// below are its states.
//
// Handles are the host's (descriptors on POSIX hosts, HANDLE or SOCKET
// values on Windows), carried as i64; no platform type crosses this header.
// Every call is noexcept; events must return (no longjmp, no unwinding).

#include "stxlib/error.hpp"
#include "stxlib/result.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::io {

// The limits create checks LoopLimits against.
inline constexpr u32 maximum_streams = 4096;
inline constexpr u32 maximum_listeners = 64;
// Lanes per stream: the gate word's free mask holds 16 bits.
inline constexpr u32 maximum_lanes = 16;
inline constexpr usize minimum_lane_bytes = 64;
inline constexpr usize maximum_lane_bytes = static_cast<usize>(1) << 24;
inline constexpr usize minimum_window_bytes = 256;
inline constexpr usize maximum_window_bytes = static_cast<usize>(1) << 30;

// A stream's identity: its slot and a generation that is never reused.
// Non-owning: the loop owns the stream.
struct StreamId final {
    u32 slot{u32_max};
    u32 generation{0};

    [[nodiscard]] constexpr bool present() const noexcept { return slot != u32_max; }
};

// A listener's identity, as StreamId.
struct ListenerId final {
    u32 slot{u32_max};
    u32 generation{0};

    [[nodiscard]] constexpr bool present() const noexcept { return slot != u32_max; }
};

// What a loop holds, fixed when it is created. Memory: streams times
// (receive_window_bytes + lanes * lane_bytes), plus small records.
struct LoopLimits final {
    u32 streams{64};
    u32 listeners{4};
    u32 lanes{8};
    usize lane_bytes{8 * 1024};
    usize receive_window_bytes{64 * 1024};
};

enum class Framing : u8 {
    bytes = 0,           // each read's new bytes are one message
    newline = 1,         // '\n'-terminated; the message excludes it and a trailing '\r'
    length_prefixed = 2, // a 4-byte little-endian length, then that many bytes
};

enum class Delivery : u8 {
    in_place = 0, // the message's view is valid until the event returns
    granted = 1,  // the view is valid until the consumer retires its grant
};

enum class Directions : u8 {
    both = 0,
    receive_only = 1,
    send_only = 2,
};

enum class HandleKind : u8 {
    socket = 0, // POSIX: a stream socket; Windows: a connected TCP SOCKET made overlapped
    pipe = 1,   // POSIX: a pipe or FIFO end; Windows: a byte-mode named pipe opened overlapped
};

// What a newline-framed, in-place stream does with a line longer than its
// message limit.
enum class Oversized : u8 {
    end_stream = 0, // the stream ends with StreamEnd::oversized
    skip = 1,       // the line's bytes are dropped and one Message with oversized set says so
};

struct StreamOptions final {
    Framing framing{Framing::newline};
    Delivery delivery{Delivery::in_place};
    Directions directions{Directions::both};
    // The longest message; 0 means the receive window less one byte. A
    // longer message ends the stream with StreamEnd::oversized.
    usize message_limit{0};
    // When the peer ends its sending, close the stream (flush mode).
    // Otherwise the stream stays open for sending and receive_ended says
    // that the peer ended.
    bool close_on_peer_end{true};
    // Oversized::skip requires Framing::newline and Delivery::in_place
    // (create and adopt refuse it otherwise: invalid_argument).
    Oversized oversized{Oversized::end_stream};
};

// A received message. In Delivery::granted, bytes stays valid until
// retire(grant()); in Delivery::in_place, until the event returns.
struct Grant final {
    StreamId stream{};
    u64 begin{0}; // the stream's byte count at the message's first byte
    u64 end{0};   // and past its framing (the newline, the next header)
};

struct Message final {
    Grant grant{};
    View<Byte> bytes{};
    // Oversized::skip: a line past the message limit was dropped; bytes is
    // empty.
    bool oversized{false};
};

// A consumer's answer to a message.
enum class Take : u8 {
    taken = 0,       // consumed (in_place) or granted (granted)
    would_block = 1, // not now: the message stays in the window, receive
                     // pauses (ReceiveState::full) and the same message is
                     // delivered again after Loop::resume
};

// Why a stream ended. One state; the host's code exists only for failed.
class StreamEnd final {
public:
    enum class Reason : u8 {
        peer_closed = 0,
        closed = 1, // our close
        stopped = 2,
        oversized = 3,
        protocol_violation = 4,
        failed = 5,
    };

    [[nodiscard]] static constexpr StreamEnd peer_closed() noexcept { return StreamEnd(Reason::peer_closed); }
    [[nodiscard]] static constexpr StreamEnd closed() noexcept { return StreamEnd(Reason::closed); }
    [[nodiscard]] static constexpr StreamEnd stopped() noexcept { return StreamEnd(Reason::stopped); }
    [[nodiscard]] static constexpr StreamEnd oversized() noexcept { return StreamEnd(Reason::oversized); }
    [[nodiscard]] static constexpr StreamEnd protocol_violation() noexcept {
        return StreamEnd(Reason::protocol_violation);
    }
    [[nodiscard]] static constexpr StreamEnd failed(const ForeignCode code) noexcept {
        StreamEnd result(Reason::failed);
        result.code_ = code;
        return result;
    }

    [[nodiscard]] constexpr Reason reason() const noexcept { return reason_; }
    // The host's code, or null in any other state. Borrowed from this value.
    [[nodiscard]] constexpr const ForeignCode* failure() const& noexcept {
        if (reason_ != Reason::failed) return nullptr;
        return &code_;
    }
    const ForeignCode* failure() const&& = delete;

private:
    constexpr explicit StreamEnd(const Reason end_reason) noexcept : reason_(end_reason) {}

    Reason reason_;
    ForeignCode code_{};
};

// A stream's events: a non-owning delegate (house style, section 5), called
// on the waiter with no layer lock held. Any may be null.
//
// Lifetime: the loop borrows context for as long as the stream may still
// raise an event. Events run only inside serve, run and ~Loop (and on a
// LoopThread's thread until Stopping::join returns); none runs after those
// return. close and stop never wait, so the ended event follows them on the
// waiter; and ~Loop closes the streams still open and raises their ended
// events itself. A context must therefore outlive its loop: declare it
// before the Loop, or end the loop (stop, then run or join) first.
struct StreamEvents final {
    void* context{nullptr};
    Take (*message)(void* context, const Message& message) noexcept{nullptr};
    // Lanes came free after a claim was refused with would_block.
    void (*writable)(void* context, StreamId stream) noexcept{nullptr};
    // Once per stream, when its handle is closed. No event of the stream
    // follows it.
    void (*ended)(void* context, StreamId stream, const StreamEnd& end) noexcept{nullptr};
    // Once, when the peer ended its sending and close_on_peer_end is false;
    // the stream stays open for sending until it is closed.
    void (*receive_ended)(void* context, StreamId stream) noexcept{nullptr};
    // A watched process exited: a process of the job given to
    // Loop::watch_job (Windows; one event may stand for several exits in a
    // pass), or the process given to Loop::watch_process (POSIX). Not after
    // ended.
    void (*process_exited)(void* context, StreamId stream) noexcept{nullptr};
};

// Why a listener refused a connection (it was closed unread).
enum class PeerRefusal : u8 {
    other_user = 0,   // the host named another user
    unknown_user = 1, // the host did not say who connected
    no_slot = 2,      // no stream slot was free
    other_privilege = 3, // this user at another privilege: another effective
                         // gid (POSIX) or integrity level (Windows)
};

struct ListenerEvents final {
    void* context{nullptr};
    // A connection became `stream`, with the listener's stream options and
    // events. `peer_process` is the connecting process's ID when the host
    // says (SO_PEERCRED, LOCAL_PEERPID, GetNamedPipeClientProcessId), else 0.
    void (*accepted)(void* context, ListenerId listener, StreamId stream, i64 peer_process) noexcept{nullptr};
    void (*ended)(void* context, ListenerId listener, const StreamEnd& end) noexcept{nullptr};
    // A connection was closed unread (counted in refused_connections).
    void (*refused)(void* context, ListenerId listener, PeerRefusal why) noexcept{nullptr};
};

struct ListenerOptions final {
    StreamOptions stream{};
    StreamEvents stream_events{};
    ListenerEvents events{};
};

// A stream's states (the declarations in src/core/io/ hold the
// transitions).
enum class LifeState : u8 {
    free = 0,
    open = 1,
    closing = 2,
    debt_owed = 3, // closed; waiting for claimed lanes, held grants, lent records
    retired = 4,   // the generation is exhausted; the slot is never reused
};

enum class ReceiveState : u8 {
    closed = 0,
    armed = 1,      // waiting for a readable edge
    ready = 2,      // reading until would-block
    full = 3,       // the window is full: reads paused (WOULD_BLOCK as a state)
    probe_lent = 4, // Windows: a zero-byte probe holds the receive record
    read_lent = 5,  // Windows: a read pended and holds the record and a window range
    cancelling = 6, // closed while lent: waiting for the record's packet
    ended = 7,      // the peer closed its sending
    failed = 8,
};

enum class SendState : u8 {
    closed = 0,
    idle = 1,       // nothing published
    pending = 2,    // published tickets to write
    blocked = 3,    // the kernel buffer is full: waiting for the writable edge
    write_lent = 4, // Windows: a write pended and holds the send record and a lane range
    cancelling = 5, // closed while lent: waiting for the record's packet
    ended = 6,      // the peer is gone
    failed = 7,
};

// What a claim or a publish did. Never partial.
enum class SendResult : u8 {
    accepted = 0,
    would_block = 1,       // too few free lanes: nothing claimed; writable follows when lanes free
    refused_closed = 2,    // the stream is closing or closed, or does not send
    refused_stale = 3,     // the StreamId names no live stream
    refused_oversized = 4, // the message needs more lanes than the stream has
};

enum class CloseResult : u8 {
    accepted = 0,
    already_closing = 1,
    refused_stale = 2,
};

enum class CloseMode : u8 {
    discard = 0, // drop what is published but unwritten
    flush = 1,   // write it while the peer takes it, then close
};

enum class Wait : u8 {
    block = 0, // sleep until an event or a wake
    poll = 1,  // harvest what is ready, never sleep
};

// The UI hook (spec section 3.3): post is called on the waiter at most once
// per pass, when an event asked for the UI and the UI has taken the last
// post. It must not block.
struct UiWake final {
    void* context{nullptr};
    void (*post)(void* context) noexcept{nullptr};
};

// Progress for an outside hang detector (spec section 9). Counters only
// grow; the last two are gauges.
struct LoopProgress final {
    u64 passes{0};
    u64 wakes{0};
    u64 events{0};
    u64 system_calls{0};
    u64 bytes_received{0};
    u64 bytes_sent{0};
    u64 messages_received{0};
    u64 messages_sent{0};
    u64 send_refusals{0};
    u64 receive_pauses{0};
    u64 stale_completions{0};
    u64 protocol_violations{0};
    u64 refused_connections{0};
    u32 streams_open{0};
    u32 debts_owed{0};
};

struct StreamProgress final {
    LifeState life{LifeState::free};
    ReceiveState receive{ReceiveState::closed};
    SendState send{SendState::closed};
    u32 free_lanes{0};
    u64 bytes_received{0};
    u64 bytes_sent{0};
    u64 messages_received{0};
    u64 messages_sent{0};
};

struct StreamPair final {
    StreamId first{};
    StreamId second{};
};

struct LoopState;
// The library's calls on a loop's state (src/core/io/loop_calls.hpp).
struct LoopCalls;

// The lanes of one message, claimed and not yet published. Any thread; one
// thread at a time. Its destructor publishes what was written, or an empty
// message, so its ticket never holds back the stream. A claim borrows its
// loop: it must end before the loop is destroyed.
class LaneClaim final {
public:
    LaneClaim() noexcept = default;
    ~LaneClaim();
    LaneClaim(const LaneClaim&) = delete;
    LaneClaim& operator=(const LaneClaim&) = delete;
    LaneClaim(LaneClaim&& other) noexcept;
    LaneClaim& operator=(LaneClaim&&) = delete;

    // accepted while claimed or published; otherwise why the claim was
    // refused.
    [[nodiscard]] SendResult result() const noexcept { return result_; }
    [[nodiscard]] bool claimed() const noexcept { return state_ != nullptr; }
    // Bytes the segments hold together: segment_count() * lane_bytes.
    [[nodiscard]] usize capacity() const noexcept;
    [[nodiscard]] u32 segment_count() const noexcept;
    // The claimed lanes in order; a message continues from one segment into
    // the next. Requirement: claimed() and index < segment_count().
    // Borrowed from the loop until publish.
    [[nodiscard]] MutableView<Byte> segment(u32 index) & noexcept;
    MutableView<Byte> segment(u32 index) && = delete;
    // Publishes the first `written` bytes as one message. Requirement:
    // claimed() and written <= capacity(). accepted, or refused_closed when
    // the stream stopped accepting meanwhile (the message is discarded).
    // The claim is empty afterwards.
    [[nodiscard]] SendResult publish(usize written) noexcept;

private:
    friend class Loop;
    friend struct LoopCalls;

    LoopState* state_{nullptr};
    u64 ticket_{0};
    u32 slot_{0};
    u32 lanes_{0}; // the claimed lanes' mask
    SendResult result_{SendResult::refused_stale};
};

// ic: stxlib::io::Loop: generated from include/stxlib/io_loop.ic.toml by tools/ic_declarations.py; edit the
// ic: declaration, not these lines. States: empty (initial), live. Observed by is_open(): empty false, live true.
// ic: Thread: any, unless a call says otherwise. Identity: StreamId: a slot and a generation never reused; a stale one:
// ic: returns SendResult::refused_stale, unchanged.
class Loop final {
public:
    // Failures: invalid_argument (HostCode::invalid_value) for limits out
    // of range; limit_exceeded when the sizes overflow; out_of_memory;
    // unsupported where the host has no backend (Emscripten);
    // foreign_failure with the host's code when the poller cannot be made.
    // ic: Requires streams in [1, maximum_streams], else failure invalid_argument (invalid_value), unchanged. Requires
    // ic: listeners <= maximum_listeners, else failure invalid_argument (invalid_value), unchanged. Requires lanes in
    // ic: [1, maximum_lanes], else failure invalid_argument (invalid_value), unchanged. Requires lane_bytes in
    // ic: [minimum_lane_bytes, maximum_lane_bytes], else failure invalid_argument (invalid_value), unchanged. Requires
    // ic: window_bytes in [minimum_window_bytes, maximum_window_bytes], else failure invalid_argument (invalid_value),
    // ic: unchanged. Fails limit_exceeded (the sizes overflow), unchanged; out_of_memory (the loop's one block),
    // ic: unchanged; unsupported (the host has no backend (Emscripten)), unchanged; foreign_failure (the poller or its
    // ic: waker cannot be made), unchanged. Returns Loop in live, owned by the caller.
    [[nodiscard]] static OperationResult<Loop> create(const LoopLimits& limits) noexcept;

    Loop() noexcept = default;
    // Requirement: not being served, no LaneClaim alive and no grant held.
    // Streams and listeners still open are stopped first, so their ended
    // events run inside the destructor (their contexts must still be
    // alive); none runs after it returns.
    ~Loop();
    Loop(const Loop&) = delete;
    Loop& operator=(const Loop&) = delete;
    Loop(Loop&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }
    Loop& operator=(Loop&&) = delete;

    // ic: Returns bool.
    [[nodiscard]] bool is_open() const noexcept { return state_ != nullptr; }

    // ---- The waiter (one thread at a time) ----

    // One pass: waits (Wait::block) until an event or a wake, then serves
    // every stream with something to do. Returns the streams served.
    // ic: Admitted in live. In empty: requirement, unchanged. Fails foreign_failure (the backend's wait fails),
    // ic: unchanged. Thread: owner.
    [[nodiscard]] OperationResult<u32> serve(Wait wait) noexcept;
    // Serves until stop(), then closes every stream and listener and returns
    // once none is open and no record is lent to the host.
    // ic: Admitted in live. In empty: requirement, unchanged. Fails foreign_failure (the backend's wait fails),
    // ic: unchanged. Thread: owner.
    [[nodiscard]] OperationStatus run() noexcept;
    // The epoll or kqueue descriptor a host may wait on before
    // serve(Wait::poll); -1 for the poll fallback and Windows.
    [[nodiscard]] i64 wait_handle() const noexcept;
    // Before serving.
    void set_ui_wake(const UiWake& hook) noexcept;
    // From an event: post to the UI at the end of this pass.
    void request_ui_wake() noexcept;

    // ---- Any thread ----

    void wake() noexcept;
    // Sticky; run() then shuts down.
    void stop() noexcept;
    // The UI, before it drains what the post announced.
    void ui_wake_taken() noexcept;
    [[nodiscard]] LoopProgress progress() const noexcept;
    // One stream's state; refused (false) for a stale identity.
    [[nodiscard]] bool stream_progress(StreamId stream, StreamProgress& progress) const noexcept;

    // Takes a host handle the caller gives up. Failures: limit_exceeded
    // (HostCode::table_full) when no slot is free; invalid_argument for
    // options out of range; foreign_failure with the host's code when the
    // handle cannot be made non-blocking or registered (the handle is then
    // closed).
    // ic: Admitted in live. In empty: requirement, unchanged.
    [[nodiscard]] OperationResult<StreamId> adopt(i64 handle, HandleKind kind, const StreamOptions& options,
                                                  const StreamEvents& events) noexcept;
    // Two connected streams in this loop: a socket pair on POSIX, the two
    // ends of a fresh named pipe on Windows.
    [[nodiscard]] OperationResult<StreamPair> open_pair(const StreamOptions& first_options,
                                                        const StreamEvents& first_events,
                                                        const StreamOptions& second_options,
                                                        const StreamEvents& second_events) noexcept;
    // A local endpoint: an AF_UNIX socket path on POSIX, a pipe name
    // (<name> or \\.\pipe\<name>) on Windows. connect_local never waits:
    // a busy endpoint fails with limit_exceeded (HostCode::busy).
    //
    // The user's own (section 4): listen_local makes the endpoint reachable
    // by this user only (POSIX: the socket file is 0600 before it listens;
    // Windows: each pipe instance has a protected DACL granting only the
    // process's token user, and refuses remote clients), and every accepted
    // peer's user and privilege are read from the host and compared with
    // ours (POSIX: effective uid and gid; Windows: token user and integrity
    // level): another user's connection, this user's at another privilege
    // (an unelevated process reaching an elevated one, or the reverse), or
    // one whose user the host does not say, is closed unread and
    // ListenerEvents::refused says why. connect_local refuses an endpoint
    // served by any such peer (permission_denied): a client never talks to
    // an impostor that took the name first. On Linux, a name that
    // starts with a NUL byte (and holds no other) names an abstract socket,
    // which connect_local reaches and listen_local refuses.
    [[nodiscard]] OperationResult<StreamId> connect_local(TextView name, const StreamOptions& options,
                                                          const StreamEvents& events) noexcept;
    [[nodiscard]] OperationResult<ListenerId> listen_local(TextView name, const ListenerOptions& options) noexcept;
    [[nodiscard]] CloseResult close_listener(ListenerId listener) noexcept;

    // Lanes for a message of `bytes` (at least one lane). Never waits.
    // ic: Admitted in live. In empty: requirement, unchanged.
    [[nodiscard]] LaneClaim claim(StreamId stream, usize bytes) noexcept;
    // claim, copy, publish.
    // ic: Admitted in live. In empty: requirement, unchanged.
    [[nodiscard]] SendResult send(StreamId stream, View<Byte> bytes) noexcept;
    // Sticky; never waits. ended follows once the handle is closed.
    // ic: Admitted in live. In empty: requirement, unchanged.
    [[nodiscard]] CloseResult close(StreamId stream, CloseMode mode) noexcept;
    // Returns a grant (Delivery::granted). Each grant exactly once, in the
    // order delivered.
    // ic: Admitted in live. In empty: requirement, unchanged.
    void retire(const Grant& grant) noexcept;
    // Delivers again the message a consumer answered Take::would_block,
    // and resumes receive. Sticky until the waiter acts on it, so a resume
    // that races ahead of its refusal is not lost (the consumer is asked
    // again at once); never waits; a stale identity does nothing.
    // ic: Admitted in live. In empty: requirement, unchanged.
    void resume(StreamId stream) noexcept;
    // Windows: makes the exits of `job`'s processes events of `stream`
    // (StreamEvents::process_exited), delivered through the loop's
    // completion port (JOBOBJECT_ASSOCIATE_COMPLETION_PORT; the job's
    // JOB_OBJECT_MSG_EXIT_PROCESS and JOB_OBJECT_MSG_ABNORMAL_EXIT_PROCESS
    // messages), so a waiter learns of an exit without looking. `job` is a
    // job object handle the caller keeps; a job is associated with one port
    // for its life, so once per job. Associate it while one of its
    // processes is still running (start the process suspended and resume it
    // after this call): a job that is already empty sends nothing. The host
    // does not promise delivery of these messages, so a consumer treats the
    // event as a prompt to look at its process, and still learns of the end
    // from the stream or its own bound. Failures: invalid_argument
    // (HostCode::invalid_value) for a stale stream or a job below 1 (no
    // handle; -1 is the process's own pseudo-handle), on every host;
    // unsupported on other hosts; foreign_failure with the host's code when
    // the job refuses the port.
    // ic: Admitted in live. In empty: requirement, unchanged. Fails invalid_argument (the stream is stale, or job is
    // ic: below 1 (no handle; -1 is the process's own pseudo-handle)), unchanged; unsupported (every host but Windows),
    // ic: unchanged; foreign_failure (the job refuses the port (not a job, or associated with a port already)),
    // ic: unchanged.
    [[nodiscard]] OperationStatus watch_job(StreamId stream, i64 job) noexcept;
    // POSIX: makes the exit of child process `process` (a pid) an event of
    // `stream` (StreamEvents::process_exited), so a waiter learns of it
    // without looking: a pidfd (pidfd_open) in the poller on Linux, with a
    // SIGCHLD self-pipe where the kernel has no pidfd (epoll only); kqueue's
    // EVFILT_PROC with NOTE_EXIT on macOS and FreeBSD. Nothing is reaped:
    // after the event the caller reaps the child with one waitpid. A child
    // that already exited still raises the event (pidfd, signal fallback);
    // kqueue refuses one that is gone (invalid_argument, HostCode::
    // invalid_state), and the caller then reaps it at once. One process per
    // stream; the watch ends with the stream's handle, so a stream that
    // must hear the exit after its peer's end sets close_on_peer_end to
    // false. Failures: unsupported on Windows (use watch_job), Emscripten
    // and the poll fallback without a pidfd; invalid_argument
    // (HostCode::invalid_value) for a stale stream or a pid below 1;
    // limit_exceeded (HostCode::busy) when the stream watches a process
    // already; invalid_argument (HostCode::busy) when another stream of the
    // loop watches the same process (one watch per child in a loop);
    // foreign_failure with the host's code otherwise.
    // ic: Admitted in live. In empty: requirement, unchanged. Fails invalid_argument (the stream is stale, the pid is
    // ic: below 1, kqueue finds the process gone, or another stream of the loop watches the process), unchanged; limit_exceeded (the stream watches a process already),
    // ic: unchanged; unsupported (Windows, Emscripten, and the poll fallback without a pidfd), unchanged;
    // ic: foreign_failure (the host refuses the watch), unchanged.
    [[nodiscard]] OperationStatus watch_process(StreamId stream, i64 process) noexcept;

private:
    friend class LoopThread;
    friend class Stopping;
    friend struct LoopCalls;

    LoopState* state_{nullptr};
};

class Stopping;

// The dedicated I/O thread and its loop. Joining is reachable only through
// stop(): the type has no join of its own, and Stopping is made only by
// stop(), so the stop is always delivered before the wait.
// ic: stxlib::io::LoopThread: generated from include/stxlib/io_loop_thread.ic.toml by tools/ic_declarations.py; edit
// ic: the declaration, not these lines. States: empty (initial), running. Observed by running(): empty false, running
// ic: true. Thread: owner, unless a call says otherwise.
class LoopThread final {
public:
    // Failures: Loop::create's, and Thread::start's.
    // ic: Fails any (Loop::create's failures), unchanged; limit_exceeded (the host refuses the thread), unchanged.
    // ic: Thread: any. Returns LoopThread in running, owned by the caller.
    [[nodiscard]] static OperationResult<LoopThread> start(const LoopLimits& limits, const UiWake& ui_wake) noexcept;

    LoopThread() noexcept = default;
    // stop().join() while running.
    ~LoopThread();
    LoopThread(const LoopThread&) = delete;
    LoopThread& operator=(const LoopThread&) = delete;
    LoopThread(LoopThread&& other) noexcept;
    LoopThread& operator=(LoopThread&&) = delete;

    // ic: Returns bool.
    [[nodiscard]] bool running() const noexcept { return loop_.is_open(); }
    // The loop, for any-thread calls. Requirement: running().
    // ic: Admitted in running. In empty: requirement, unchanged. Returns a borrow of the object.
    [[nodiscard]] Loop& loop() & noexcept;
    Loop& loop() && = delete;
    // Delivers the stop (sticky) and hands the thread and the loop to the
    // returned Stopping. Requirement: running().
    // ic: Admitted in running; then empty. In empty: requirement, unchanged. Returns Stopping, owned by the caller.
    [[nodiscard]] Stopping stop() noexcept;

private:
    LoopThread(Loop&& loop, Thread&& thread) noexcept;

    Loop loop_{};
    Thread thread_{};
};

// A stopped loop's thread, still to be joined. Joined by join() or by its
// destructor; the loop is destroyed after the thread has returned.
// ic: stxlib::io::Stopping: generated from include/stxlib/io_stopping.ic.toml by tools/ic_declarations.py; edit the
// ic: declaration, not these lines. States: empty (initial), pending. Thread: owner, unless a call says otherwise.
class Stopping final {
public:
    Stopping() noexcept = default;
    ~Stopping();
    Stopping(const Stopping&) = delete;
    Stopping& operator=(const Stopping&) = delete;
    Stopping(Stopping&& other) noexcept;
    Stopping& operator=(Stopping&&) = delete;

    // Waits for the thread's run to return (it does once every stream is
    // closed and every lent record returned), then destroys the loop.
    // ic: Admitted in pending; then empty. In empty: returns ::stxlib::JoinResult::not_joinable, unchanged. Returns
    // ic: JoinResult.
    [[nodiscard]] JoinResult join() noexcept;

private:
    friend class LoopThread;

    Stopping(Loop&& loop, Thread&& thread) noexcept;

    Loop loop_{};
    Thread thread_{};
};

// ---- The blocking edge (section 15) ----

// Synchronous handles a process inherits (its standard streams, a child's
// pipes on Windows, a console) cannot be made non-blocking without
// changing them for every process that shares them. A BlockingEdge serves
// one input handle and one output handle with a thread each, and gives
// the loop two ordinary streams in their place:
//   - input(): receive-only; bytes read from the input handle arrive as
//     messages with the caller's options and events;
//   - output(): send-only; messages sent on it are written to the output
//     handle in order, each wholly.
// Either handle may be -1 (that direction is absent and its StreamId is
// empty). The edge owns both handles: the output is closed once output()
// is closed and everything sent before was written, so its reader sees
// the end; the input is closed by stop().
//
// Every wait of the two threads can be ended by stop(): a POSIX thread
// waits in poll on its handle and a wake pipe; a Windows thread is in a
// synchronous ReadFile or WriteFile that stop() ends with
// CancelSynchronousIo, retried until the call has returned. stop() then
// joins both threads and closes the edge's own ends discarding; it never
// needs the loop served. The edge's state is freed by the last of stop()
// and its two ends' ended events (Loop::run delivers them as it shuts
// down). Requirement: stop() (or the destructor) runs while the loop is
// open, before LoopThread::stop() or the loop's destruction. Any thread;
// one thread at a time.
class BlockingEdge final {
public:
    // Failures: invalid_argument (HostCode::empty_request) when both
    // handles are -1; Loop::open_pair's (options out of range among them);
    // Thread::start's; out_of_memory. On failure both handles are closed,
    // and a near end already made is closed too (its ended event comes).
    [[nodiscard]] static OperationResult<BlockingEdge> start(Loop& loop, i64 input,
                                                             const StreamOptions& input_options,
                                                             const StreamEvents& input_events, i64 output,
                                                             const StreamOptions& output_options,
                                                             const StreamEvents& output_events) noexcept;

    BlockingEdge() noexcept = default;
    // stop().
    ~BlockingEdge();
    BlockingEdge(const BlockingEdge&) = delete;
    BlockingEdge& operator=(const BlockingEdge&) = delete;
    // Moving an edge while interrupt() runs on it is not allowed (the
    // caller keeps it in place across the call).
    BlockingEdge(BlockingEdge&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }
    BlockingEdge& operator=(BlockingEdge&&) = delete;

    [[nodiscard]] bool running() const noexcept { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE) != nullptr; }
    // The loop's ends. Requirement: running().
    [[nodiscard]] StreamId input() const noexcept;
    [[nodiscard]] StreamId output() const noexcept;
    // Ends both threads' waits, joins them, closes the edge's ends
    // (discarding) and the handles still open. Does nothing when not
    // running. The streams input() and output() end as their peers close.
    // The output's last bytes, then stop(): ends the reader's wait at once,
    // waits for the writer to write everything the output stream was sent
    // (it ends early when the output breaks), then stops. For a process
    // about to exit, whose output's reader must see every byte (the attach
    // bridge after the program closed): a reader that never reads holds
    // this wait, which only stop() from another thread ends. Call it with
    // the output stream closed (flushing) or its loop stopped, so the
    // writer sees the end; while the loop's state exists, before its
    // destruction. Does nothing when not running.
    void finish() noexcept;
    // finish() without its stop(): the reader ends, the writer writes
    // everything the output stream was sent (or ends early when the output
    // breaks or interrupt() comes), and both threads are joined; the edge
    // stays running until stop(). For an owner whose escalation runs on
    // another thread (an MCP server's wait() and abort()). Same
    // requirements as finish().
    void drain() noexcept;
    // Ends a drain() in progress on another thread at once: both threads
    // stop as in stop(), and what the writer has not written is retired
    // unwritten. Any thread, at any time, also while stop(), finish() or
    // the destructor runs on another thread: stop() waits for an interrupt
    // under way before it frees anything, and an interrupt of a stopped
    // edge does nothing (state-machine audit H5; design in the audit's
    // FIXES.md). The caller keeps the edge object itself alive and in
    // place across the call.
    void interrupt() noexcept;
    void stop() noexcept;

    struct State;

private:
    explicit BlockingEdge(State* const state) noexcept : state_(state) {}
    // Read and written atomically: interrupt() loads it on any thread.
    State* state_{nullptr};
    // interrupt() calls under way on this edge; stop() waits for 0.
    u32 interrupters_{0};
};

} // namespace stxlib::io
