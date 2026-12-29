#pragma once

// The I/O layer's backends (docs/dev/io_layer.md, section 4): the only code
// of the layer that issues system calls. One poller module and one handle
// module are linked, chosen by the host family in CMakeLists.txt:
//   linux/io_epoll.cpp      epoll + eventfd                    (Linux)
//   kqueue/io_kqueue.cpp    kqueue + EVFILT_USER               (macOS, FreeBSD)
//   posix/io_poll.cpp       poll + a wake pipe                 (STXLIB_IO_POLL)
//   posix/io_posix.cpp      the handle calls on every POSIX host
//   windows/io_windows.cpp  IOCP, zero-byte probes, named pipes (both parts)
//   emscripten/io_emscripten.cpp  unsupported                  (both parts)
//
// Tokens: a stream's token is its slot; listener l's is streams + l; the
// wake's is streams + listeners (LoopState::tokens).
//
// Threads: the waiter calls everything except wake (any thread) and
// attach, listen, connect_local and open_pair, which the adopting thread
// calls on a slot it has taken and not yet published. No call waits except
// wait(block = true), the waiter's sleep (section 3.1).
//
// Early exits: every call here is a foreign call made with every invariant
// of the loop whole (AGENTS.md, form 1): the core finishes its state
// change before it calls and acts on the result after.

#include "stxlib/detail/early_exit.hpp"
#include "stxlib/error.hpp"
#include "stxlib/io.hpp"
#include "stxlib/result.hpp"
#include "stxlib/types.hpp"

namespace stxlib::io {

struct LoopState;

namespace backend {

// ---- The poller ----

// Bytes of per-token records the backend keeps inside the loop's block
// (LoopState::backend_records, 64-byte aligned, zeroed).
[[nodiscard]] usize record_bytes(u32 streams, u32 listeners) noexcept;
// Makes the poller and its waker. Failures: unsupported (no backend),
// foreign_failure or limit_exceeded with the host's code.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationStatus open(LoopState& loop) noexcept;
// Closes the poller and the waker. Every stream and listener is closed.
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL void close(LoopState& loop) noexcept;
// The waiter's sleep (block) or a harvest that never sleeps. Sets bits of
// readable, writable and listener_ready; on Windows records each packet in
// its record and sets returned or listener_returned (stale packets are
// counted in counters.stale_completions). Returns the events harvested.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL OperationResult<u32> wait(LoopState& loop,
                                                                                bool block) noexcept;
// Any thread: ends the waiter's sleep. Never waits.
STXLIB_EARLY_EXIT_FOREIGN void wake(LoopState& loop) noexcept;
// The epoll or kqueue descriptor, else -1.
[[nodiscard]] i64 wait_handle(const LoopState& loop) noexcept;

// ---- Streams ----

// The handle becomes the slot's: made non-blocking and close-on-exec
// (POSIX), associated with the port in skip mode (Windows), registered.
// On failure the handle is closed and the host's code returned.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationStatus attach(LoopState& loop, u32 slot, i64 handle,
                                                             HandleKind kind) noexcept;

struct ReadStep final {
    enum class Kind : u8 {
        bytes = 0,       // count bytes were read
        would_block = 1, // readiness hosts: nothing now; an edge follows
        probe_lent = 2,  // Windows: a zero-byte probe holds the receive record
        read_lent = 3,   // Windows: a read of up to room pended
        ended = 4,       // the peer ended its sending
        failed = 5,
    };
    Kind kind{Kind::would_block};
    usize count{0};
    ForeignCode code{};
};

// Reads into [into, into + room); room > 0.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL ReadStep read(LoopState& loop, u32 slot, Byte* into,
                                                                            usize room) noexcept;

struct Segment final {
    const Byte* bytes{nullptr};
    usize count{0};
};

struct WriteStep final {
    enum class Kind : u8 {
        wrote = 0,       // count bytes were taken; fewer than offered means the kernel is full
        write_lent = 1,  // Windows: count bytes were taken, the rest of what was offered is lent
        peer_gone = 2,
        failed = 3,
    };
    Kind kind{Kind::wrote};
    usize count{0};
    ForeignCode code{};
};

// One gathered write of segments[0, count); count in [1, maximum_lanes].
// On Windows a write never comes back short with wrote: IOCP has no
// writable edge, so what is not taken at once is lent (write_lent).
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL WriteStep write(LoopState& loop, u32 slot,
                                                                              const Segment* segments,
                                                                              u32 count) noexcept;

// What a Windows record brought back (take_returned). Readiness hosts
// never set returned, and answer with nothing.
struct Returned final {
    bool receive{false};
    bool send{false};
    usize receive_count{0};
    usize send_count{0};
    ForeignCode receive_code{};    // none, or the host's error
    ForeignCode send_code{};
    bool receive_ended{false};     // the receive error means the peer's end
    bool send_peer_gone{false};    // the send error means the peer is gone
    bool receive_cancelled{false}; // the record came back from a cancel
    bool send_cancelled{false};
    bool job_exited{false};        // Windows: a process of the watched job exited
};

[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN Returned take_returned(LoopState& loop, u32 slot) noexcept;
// Windows: associates `job` with the port under a key naming `slot` at
// `generation`; its exit messages then mark the slot returned with
// job_exited. Any thread, on a live stream; touches no waiter state.
// Elsewhere unsupported.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationStatus watch_job(LoopState& loop, u32 slot, u32 generation,
                                                                i64 job) noexcept;
// POSIX: watches child `process` for `slot` at `generation`
// (Loop::watch_process); its exit marks the slot returned with job_exited.
// Any thread, on a live stream. Windows and Emscripten: unsupported.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationStatus watch_process(LoopState& loop, u32 slot, u32 generation,
                                                                    i64 process) noexcept;
// The waiter, when a stream's handle closes: ends its process watch, if
// any (closes the pidfd, deletes the knote). Elsewhere nothing.
STXLIB_EARLY_EXIT_FOREIGN void forget_process(LoopState& loop, u32 slot) noexcept;
// Windows: CancelIoEx on the lent receive or send record. Elsewhere nothing.
STXLIB_EARLY_EXIT_FOREIGN void cancel(LoopState& loop, u32 slot, bool receive, bool send) noexcept;
// Closes the slot's handle (deregistering it). A Windows record still lent
// keeps its memory: the loop's block outlives every packet.
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL void close_handle(LoopState& loop, u32 slot) noexcept;

// ---- Listeners and local endpoints ----

// A listening endpoint on token streams + listener, open to this user only
// (POSIX: mode 0600 before listen; Windows: a DACL naming the user's SID).
// Failures: invalid_argument (a name too long), foreign_failure with the
// host's code.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationStatus listen(LoopState& loop, u32 listener, TextView name) noexcept;

struct AcceptStep final {
    enum class Kind : u8 {
        accepted = 0,    // handle is a connected stream handle, the caller's
        would_block = 1, // POSIX: no connection waiting
        accept_lent = 2, // Windows: ConnectNamedPipe pended on a fresh instance
        failed = 3,
    };
    Kind kind{Kind::would_block};
    i64 handle{-1};
    ForeignCode code{};
};

[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL AcceptStep accept(LoopState& loop,
                                                                                u32 listener) noexcept;
// Windows: the accept record's packet (after listener_returned). failed or
// cancelled say how it came back.
struct AcceptReturned final {
    bool connected{false};
    bool cancelled{false};
    ForeignCode code{};
};
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN AcceptReturned take_accept_returned(LoopState& loop, u32 listener) noexcept;
STXLIB_EARLY_EXIT_FOREIGN void cancel_accept(LoopState& loop, u32 listener) noexcept;
// Closes the listening handle (POSIX: and removes the socket path it made).
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL void close_listener(LoopState& loop, u32 listener) noexcept;

// Who connected to a listener (section 4, "The user's own"): read before
// the handle becomes a stream. process is 0 when the host does not say.
// Only same_identity is admitted: the same user at the same privilege
// (POSIX: effective uid and gid; Windows: token user and integrity level).
struct PeerCheck final {
    enum class Verdict : u8 {
        same_identity = 0,
        other_user = 1,
        unknown_user = 2,    // the host would not say; refused like another user
        other_privilege = 3, // this user at another privilege (gid, integrity level)
    };
    Verdict verdict{Verdict::unknown_user};
    i64 process{0};
};
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN PeerCheck check_peer(LoopState& loop, u32 listener, i64 handle) noexcept;

// The one peer rule, the same on every host: a peer the host would not
// name is unknown; another user is another user; this user at another
// privilege (POSIX: the effective gid; Windows: the token's integrity
// level) is another privilege; only the same user at the same privilege is
// the same identity. Both check_peer and connect_local judge with it.
[[nodiscard]] constexpr PeerCheck::Verdict judge_peer(const bool known, const bool same_user,
                                                      const u64 own_privilege, const u64 peer_privilege) noexcept {
    if (!known) return PeerCheck::Verdict::unknown_user;
    if (!same_user) return PeerCheck::Verdict::other_user;
    if (own_privilege != peer_privilege) return PeerCheck::Verdict::other_privilege;
    return PeerCheck::Verdict::same_identity;
}

// The public reason ListenerEvents::refused gives for a refused verdict.
[[nodiscard]] constexpr PeerRefusal refusal_of(const PeerCheck::Verdict verdict) noexcept {
    switch (verdict) {
    case PeerCheck::Verdict::other_user:
        return PeerRefusal::other_user;
    case PeerCheck::Verdict::other_privilege:
        return PeerRefusal::other_privilege;
    case PeerCheck::Verdict::same_identity:
    case PeerCheck::Verdict::unknown_user:
        break;
    }
    return PeerRefusal::unknown_user;
}

// A connected handle to a local endpoint; the caller attaches it. Never
// waits: a busy endpoint fails with limit_exceeded (HostCode::busy). An
// endpoint served by another user fails with permission_denied, and the
// handle is closed unwritten.
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL OperationResult<i64> connect_local(
    TextView name) noexcept;

struct HandlePair final {
    i64 first{-1};
    i64 second{-1};
};
[[nodiscard]] STXLIB_EARLY_EXIT_FOREIGN OperationResult<HandlePair> open_pair(LoopState& loop) noexcept;
// The kind open_pair's and connect_local's handles are (socket on POSIX,
// pipe on Windows).
[[nodiscard]] HandleKind local_kind() noexcept;
// Closes a handle that never became a slot's.
STXLIB_EARLY_EXIT_FOREIGN STXLIB_EARLY_EXIT_CANCEL void close_raw(LoopState& loop, i64 handle,
                                                                HandleKind kind) noexcept;

} // namespace backend

} // namespace stxlib::io
