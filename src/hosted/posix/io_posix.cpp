// The I/O layer's handle calls on POSIX hosts (src/hosted/io_backend.hpp;
// docs/dev/io_layer.md, section 4, POSIX), shared by Linux, macOS and
// FreeBSD whichever poller is linked. Host facts (POSIX.1-2024 and each
// host's manual pages; unconfirmed at a pin):
//   - read returns 0 at the peer's end, and -1 with EAGAIN or EWOULDBLOCK
//     when a non-blocking descriptor has nothing;
//   - writev on a non-blocking descriptor takes what fits and returns the
//     count, or -1 with EAGAIN when nothing fits; a closed peer is EPIPE
//     (broken_pipe.hpp) or ECONNRESET;
//   - accept4 and SOCK_NONBLOCK | SOCK_CLOEXEC on socket and socketpair set
//     both flags atomically on Linux and FreeBSD; macOS has neither, so it
//     takes fcntl after the call, and a child started by another thread in
//     between could inherit the descriptor (as wake_posix.cpp notes);
//   - a non-blocking AF_UNIX connect never waits: a full backlog is EAGAIN
//     (Linux) or ECONNREFUSED; EINPROGRESS is taken as connected-to-be, and
//     the stream's first write waits for the writable edge like any other;
//   - fchmod on a socket does nothing on Linux, so the path's mode is set
//     with chmod between bind and listen: no connection is taken before
//     the mode holds (a connect before listen is refused);
//   - the peer's user: SO_PEERCRED (Linux, with its pid) and getpeereid
//     (macOS, FreeBSD); macOS gives the pid with LOCAL_PEERPID. Both read
//     the credentials fixed at connect, never the peer's current ones;
//   - process watches (Loop::watch_process): pidfd_open (Linux 5.3; the
//     descriptor is readable once the process has exited, reaped or not,
//     and reaps nothing); waitid with WEXITED | WNOHANG | WNOWAIT reports
//     an exited child without reaping it (POSIX.1-2024, XSI). Where the
//     kernel has no pidfd, a SIGCHLD handler writes to a self-pipe that
//     every such loop's epoll holds edge-triggered; the handler is taken
//     only while SIGCHLD has its default action (nobody else's handler is
//     replaced or chained, and an ignored SIGCHLD reaps children itself),
//     and it drains the pipe before it writes, so each signal is a new
//     edge in every loop.

#include "hosted/posix/broken_pipe.hpp"
#include "hosted/posix/io_posix.hpp"

#include "stxlib/capabilities.hpp"

#include "stxlib/atomic_word.hpp"
#include "stxlib/managed_thread.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/tracing_marks.hpp"

#include "core/host_failure.hpp"
#include "core/managed_runtime.hpp"
#include "core/spin_lock.hpp"
#include "core/io/io_state.hpp"
#include "hosted/io_backend.hpp"
#include "state/state.hpp"

#include <cerrno>
#include <cstddef>
#include <cstring>

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__FreeBSD__)
#include <sys/ucred.h>
#endif

#if defined(__linux__)
#include <sys/syscall.h>
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#endif

namespace stxlib::io {

namespace posix {

static_assert(sizeof(sockaddr_un{}.sun_path) < listener_path_bytes, "a listener path record holds sun_path");

usize listener_bytes(const u32 listeners) noexcept {
    const usize result = static_cast<usize>(listeners) * listener_path_bytes;
    return result;
}

ForeignCode errno_code(const int error) noexcept {
    const ForeignCode result = ForeignCode::of(ForeignFamily::posix_errno, static_cast<i64>(error));
    return result;
}

// Both ends and their ledger entries are one critical step: a preempt
// never strands an end, and a full ledger refuses the pair (EMFILE).
bool open_cloexec_pipe(int (&ends)[2]) noexcept {
    const managed::CriticalScope step;
#if defined(__APPLE__)
    // No pipe2: set_flags marks both ends next. Every spawner here passes
    // POSIX_SPAWN_CLOEXEC_DEFAULT, so the gap reaches no child of ours.
    if (::pipe(ends) != 0) return false;
#else
    if (::pipe2(ends, O_CLOEXEC) != 0) return false;
#endif
    if (!managed::ledger_opened(managed::LedgerKind::descriptor, static_cast<u64>(ends[0]))) {
        static_cast<void>(::close(ends[0]));
        static_cast<void>(::close(ends[1]));
        errno = EMFILE;
        return false;
    }
    if (!managed::ledger_opened(managed::LedgerKind::descriptor, static_cast<u64>(ends[1]))) {
        posix::close_ledgered(ends[0]);
        static_cast<void>(::close(ends[1]));
        errno = EMFILE;
        return false;
    }
    return true;
}

bool set_flags(const int descriptor) noexcept {
    const int status = ::fcntl(descriptor, F_GETFL);
    if (status < 0) return false;
    if ((status & O_NONBLOCK) == 0 && ::fcntl(descriptor, F_SETFL, status | O_NONBLOCK) != 0) return false;
    const bool result = ::fcntl(descriptor, F_SETFD, FD_CLOEXEC) == 0;
    return result;
}

} // namespace posix

namespace {

int descriptor_of(const i64 handle) noexcept { return static_cast<int>(handle); }

void close_descriptor(const int descriptor) noexcept {
    // Not retried on EINTR: Linux, macOS and FreeBSD release the descriptor
    // whatever close returns.
    if (!managed::ledger_closed(managed::LedgerKind::descriptor, static_cast<u64>(descriptor))) return;
    static_cast<void>(::close(descriptor));
}

} // namespace

void posix::close_ledgered(const int descriptor) noexcept {
    close_descriptor(descriptor);
}

int posix::ledger_descriptor(const int made) noexcept {
    if (made < 0) return -1;
    if (managed::ledger_opened(managed::LedgerKind::descriptor, static_cast<u64>(made))) return made;
    static_cast<void>(::close(made));
    errno = EMFILE;
    return -1;
}

namespace {

[[nodiscard]] Byte* path_record(LoopState& loop, const u32 listener) noexcept {
    Byte* const result = loop.backend_records + static_cast<usize>(listener) * posix::listener_path_bytes;
    return result;
}

[[nodiscard]] bool peer_gone(const int error) noexcept {
    const bool result = error == EPIPE || error == ECONNRESET;
    return result;
}

// A local socket address for name and its length, or false when it does
// not fit or holds a NUL. With `abstract_allowed` (connect_local on Linux),
// a name whose first byte is NUL and that holds no other names an abstract
// socket (unix(7)): its address is exactly the name's bytes, no
// terminator. D-Bus buses announce such addresses (unix:abstract=).
[[nodiscard]] bool local_address(const TextView name, sockaddr_un& address, socklen_t& length,
                                 const bool abstract_allowed) noexcept {
    std::memset(&address, 0, sizeof address);
    address.sun_family = AF_UNIX;
    length = sizeof address;
    if (name.count() == 0 || name.count() >= sizeof address.sun_path) return false;
#if defined(__linux__)
    if (abstract_allowed && name.data()[0] == 0 && name.count() > 1 &&
        std::memchr(name.data() + 1, 0, name.count() - 1) == nullptr) {
        std::memcpy(address.sun_path, name.data(), name.count());
        length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + name.count());
        return true;
    }
#else
    static_cast<void>(abstract_allowed);
#endif
    if (std::memchr(name.data(), 0, name.count()) != nullptr) return false;
    std::memcpy(address.sun_path, name.data(), name.count());
    return true;
}

// A stream socket, non-blocking and close-on-exec, or -1 with errno set.
// The socket and its ledger entry are one critical step; a full ledger
// refuses it (EMFILE).
[[nodiscard]] int stream_socket() noexcept {
    const managed::CriticalScope step;
#if defined(__APPLE__)
    const int made = posix::ledger_descriptor(::socket(AF_UNIX, SOCK_STREAM, 0));
    if (made < 0) return -1;
    if (!posix::set_flags(made)) {
        const int error = errno;
        close_descriptor(made);
        errno = error;
        return -1;
    }
    return made;
#else
    const int result = posix::ledger_descriptor(::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    return result;
#endif
}

// The user and group at the other end of a connected local socket (the
// peer's effective uid and gid at connect), and its process when the host
// says (0 otherwise). False when the host would not say.
[[nodiscard]] bool peer_of(const int descriptor, uid_t& user, gid_t& group, i64& process) noexcept {
    process = 0;
#if defined(__linux__) || defined(__HAIKU__)
    // Linux and Haiku: SO_PEERCRED fills struct ucred (Haiku's
    // posix/sys/socket.h: pid, uid, gid of the peer); Haiku has no
    // getpeereid.
    ucred credentials{};
    socklen_t length = sizeof credentials;
    if (::getsockopt(descriptor, SOL_SOCKET, SO_PEERCRED, &credentials, &length) != 0 ||
        length != sizeof credentials) {
        return false;
    }
    user = credentials.uid;
    group = credentials.gid;
    process = static_cast<i64>(credentials.pid);
    return true;
#else
    if (::getpeereid(descriptor, &user, &group) != 0) return false;
#if defined(__APPLE__) && defined(LOCAL_PEERPID)
    pid_t pid = 0;
    socklen_t length = sizeof pid;
    if (::getsockopt(descriptor, SOL_LOCAL, LOCAL_PEERPID, &pid, &length) == 0) process = static_cast<i64>(pid);
#elif defined(__FreeBSD__) && defined(LOCAL_PEERCRED)
    // FreeBSD: LOCAL_PEERCRED fills struct xucred, whose cr_pid is the
    // peer's process at connect time (sys/sys/ucred.h, struct xucred, and
    // sys/kern/uipc_usrreq.c, unp_copy_peercred, at releng/15.2); a version
    // older than XUCRED_VERSION's leaves it 0.
    xucred credentials{};
    socklen_t length = sizeof credentials;
    if (::getsockopt(descriptor, SOL_LOCAL, LOCAL_PEERCRED, &credentials, &length) == 0 &&
        credentials.cr_version == XUCRED_VERSION) {
        process = static_cast<i64>(credentials.cr_pid);
    }
#endif
    return true;
#endif
}

// How a peer's effective uid and gid compare with ours: another uid is
// another user; the same uid with another gid (a setgid program, or one
// started under another group) is another privilege, refused the same way,
// as Windows refuses another integrity level.
[[nodiscard]] backend::PeerCheck::Verdict compare_peer(const uid_t user, const gid_t group) noexcept {
    const backend::PeerCheck::Verdict result =
        backend::judge_peer(true, user == ::geteuid(), static_cast<u64>(::getegid()), static_cast<u64>(group));
    return result;
}

[[nodiscard]] ErrorKind kind_of(const int error) noexcept {
    const ErrorKind result =
        error == EMFILE || error == ENFILE || error == ENOBUFS ? ErrorKind::limit_exceeded : ErrorKind::foreign_failure;
    return result;
}

} // namespace

namespace {

// ---- The SIGCHLD fallback (Loop::watch_process where there is no pidfd) ----

// The handler, the install flag and the self-pipe's ends live in
// stxlib_state (ProcessState: child_signal_lock, child_signal_tried,
// child_pipe_read, child_pipe_write), so a second module that links STXlib
// waits on the one pipe instead of finding a handler it did not install
// and giving up (audit 2026-12-20 L01-014). The handler's code is the
// installing module's.

// Async-signal-safe: reads and one write on non-blocking descriptors.
// Draining first makes every signal a new edge in every loop's epoll. The
// state accessor compares one integer and returns a static's address.
STXLIB_UNTRACED void on_child_signal(const int signal_number) {
    static_cast<void>(signal_number);
    const int saved = errno;
    state::ProcessState* const process = state::process_state(state::layout_key);
    if (process == nullptr) {
        errno = saved;
        return;
    }
    const u32 read_end = (*process).child_pipe_read.load(std::memory_order_acquire);
    const u32 write_end = (*process).child_pipe_write.load(std::memory_order_acquire);
    if (read_end != 0 && write_end != 0) {
        Byte drained[64];
        while (::read(static_cast<int>(read_end - 1), drained, sizeof drained) > 0) {
        }
        const Byte one = 1;
        static_cast<void>(::write(static_cast<int>(write_end - 1), &one, 1));
    }
    errno = saved;
}

// Installs the handler while SIGCHLD has its default action; otherwise the
// fallback stays unavailable (another handler is never replaced, and an
// ignored SIGCHLD reaps the children itself).
void install_child_signal(state::ProcessState& process) noexcept {
    // The pipe is the process's, for its life, whichever thread installs it
    // (managed_thread.hpp, ProcessHeapScope: not a run's to close).
    const ProcessHeapScope process_owned;
    struct sigaction previous{};
    if (::sigaction(SIGCHLD, nullptr, &previous) != 0) return;
    if ((previous.sa_flags & SA_SIGINFO) != 0 || previous.sa_handler != SIG_DFL) return;
    int ends[2] = {-1, -1};
    if (!posix::open_cloexec_pipe(ends)) return;
    if (!posix::set_flags(ends[0]) || !posix::set_flags(ends[1])) {
        close_descriptor(ends[0]);
        close_descriptor(ends[1]);
        return;
    }
    process.child_pipe_read.store(static_cast<u32>(ends[0]) + 1, std::memory_order_release);
    process.child_pipe_write.store(static_cast<u32>(ends[1]) + 1, std::memory_order_release);
    struct sigaction action{};
    action.sa_handler = &on_child_signal;
    static_cast<void>(sigemptyset(&action.sa_mask));  // unqualified: a macro on macOS
    action.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    if (::sigaction(SIGCHLD, &action, nullptr) != 0) {
        process.child_pipe_read.store(0, std::memory_order_release);
        process.child_pipe_write.store(0, std::memory_order_release);
        close_descriptor(ends[0]);
        close_descriptor(ends[1]);
    }
}

// The self-pipe's read end, installing the handler on first use; -1 when
// the fallback is unavailable. The pipe is never closed.
[[nodiscard]] int child_signal_pipe() noexcept {
    state::ProcessState& process = state::current_process();
    if (process.child_pipe_read.load(std::memory_order_acquire) == 0) {
        const spin::Guard lock(process.child_signal_lock);
        if (lock.held() && !process.child_signal_tried) {
            process.child_signal_tried = true;
            install_child_signal(process);
        }
    }
    const u32 read_end = process.child_pipe_read.load(std::memory_order_acquire);
    const int result = read_end == 0 ? -1 : static_cast<int>(read_end - 1);
    return result;
}

// Ends a watch whose handle was taken with an exchange.
void end_process_watch(LoopState& loop, const i64 handle, const i64 process) noexcept {
    if (handle >= 0) {
        close_descriptor(descriptor_of(handle));
    } else if (handle == process_watch_kqueue) {
        posix::unwatch_process(loop, handle, process);
    }
}

} // namespace

namespace posix {

int open_pidfd(const i64 process) noexcept {
#if defined(__linux__)
    const long made = ::syscall(SYS_pidfd_open, static_cast<pid_t>(process), 0U);
    if (made < 0) return -1;
    const int descriptor = static_cast<int>(made);
    // pidfd_open sets close-on-exec itself; the poller needs no more.
    return descriptor;
#else
    static_cast<void>(process);
    errno = ENOSYS;
    return -1;
#endif
}

void note_process_exit(LoopState& loop, const u32 slot, const u32 generation) noexcept {
    if (slot >= loop.limits.streams || loop.streams[slot].generation != generation) {
        loop.counters.stale_completions += 1;
        return;
    }
    StreamRecord& record = loop.streams[slot];
    const i64 handle = __atomic_exchange_n(&record.process_handle, process_watch_none, __ATOMIC_SEQ_CST);
    // The knote fired once (EV_ONESHOT); a pidfd is closed, which takes it
    // out of the poller.
    if (handle >= 0) close_descriptor(descriptor_of(handle));
    if (record.process_noted) return;
    record.process_noted = true;
    record.process_exited = true;
    loop.returned[mask_word(slot)] |= mask_bit(slot);
}

void note_process_key(LoopState& loop, const u64 key) noexcept {
    const u32 slot = static_cast<u32>(key & 0xffffu);
    const u32 generation = static_cast<u32>((key >> key_generation_shift) & 0xffffffffu);
    note_process_exit(loop, slot, generation);
}

void check_children(LoopState& loop) noexcept {
    for (u32 slot = 0; slot < loop.limits.streams; ++slot) {
        StreamRecord& record = loop.streams[slot];
        if (__atomic_load_n(&record.process_handle, __ATOMIC_SEQ_CST) != process_watch_signal) continue;
        const i64 process = __atomic_load_n(&record.process_id, __ATOMIC_SEQ_CST);
        if (process <= 0) continue;
        siginfo_t info{};
        const int looked = ::waitid(P_PID, static_cast<id_t>(process), &info, WEXITED | WNOHANG | WNOWAIT);
        // ECHILD: reaped elsewhere, so it has ended too.
        const bool exited = looked == 0 ? info.si_pid == static_cast<pid_t>(process) : errno == ECHILD;
        if (exited) note_process_exit(loop, slot, record.generation);
    }
}

} // namespace posix

namespace backend {

OperationStatus attach(LoopState& loop, const u32 slot, const i64 handle, const HandleKind kind) noexcept {
    static_cast<void>(kind);
    const Operation operation = "stxlib.io.attach";
    const int descriptor = descriptor_of(handle);
    if (!posix::set_flags(descriptor)) {
        const int error = errno;
        close_descriptor(descriptor);
        return host_failure::failed(ErrorKind::foreign_failure, operation, HostCode::none, posix::errno_code(error));
    }
    const OperationStatus watched = posix::watch(loop, slot, descriptor);
    if (watched.failed()) close_descriptor(descriptor);
    return watched;
}

ReadStep read(LoopState& loop, const u32 slot, Byte* const into, const usize room) noexcept {
    const int descriptor = descriptor_of(loop.streams[slot].handle);
    ReadStep result;
    for (;;) {
        const ssize_t got = ::read(descriptor, into, room);
        if (got > 0) {
            result.kind = ReadStep::Kind::bytes;
            result.count = static_cast<usize>(got);
            return result;
        }
        if (got == 0) {
            result.kind = ReadStep::Kind::ended;
            return result;
        }
        const int error = errno;
        if (error == EINTR) continue;
        if (error == EAGAIN || error == EWOULDBLOCK) {
            result.kind = ReadStep::Kind::would_block;
            return result;
        }
        result.kind = ReadStep::Kind::failed;
        result.code = posix::errno_code(error);
        return result;
    }
}

WriteStep write(LoopState& loop, const u32 slot, const Segment* const segments, const u32 count) noexcept {
    const int descriptor = descriptor_of(loop.streams[slot].handle);
    iovec vectors[maximum_lanes];
    const u32 used = count < maximum_lanes ? count : maximum_lanes;
    for (u32 index = 0; index < used; ++index) {
        vectors[index].iov_base = const_cast<Byte*>(segments[index].bytes);
        vectors[index].iov_len = segments[index].count;
    }
    WriteStep result;
    const stxlib::posix::BrokenPipeHold no_signal;
    for (;;) {
        const ssize_t wrote = ::writev(descriptor, vectors, static_cast<int>(used));
        if (wrote >= 0) {
            result.kind = WriteStep::Kind::wrote;
            result.count = static_cast<usize>(wrote);
            return result;
        }
        const int error = errno;
        if (error == EINTR) continue;
        if (error == EAGAIN || error == EWOULDBLOCK) {
            result.kind = WriteStep::Kind::wrote;
            result.count = 0;
            return result;
        }
        result.kind = peer_gone(error) ? WriteStep::Kind::peer_gone : WriteStep::Kind::failed;
        result.code = posix::errno_code(error);
        return result;
    }
}

Returned take_returned(LoopState& loop, const u32 slot) noexcept {
    StreamRecord& record = loop.streams[slot];
    Returned result;
    if (record.process_exited) {
        record.process_exited = false;
        result.job_exited = true;
    }
    return result;
}

OperationStatus watch_process(LoopState& loop, const u32 slot, const u32 generation, const i64 process) noexcept {
    const Operation operation = "stxlib.io.watch_process";
    StreamRecord& record = loop.streams[slot];
    // One watch per stream: the pid claims it.
    i64 unclaimed = 0;
    if (!__atomic_compare_exchange_n(&record.process_id, &unclaimed, process, false, __ATOMIC_SEQ_CST,
                                     __ATOMIC_SEQ_CST)) {
        return host_failure::failed(ErrorKind::limit_exceeded, operation, HostCode::busy);
    }
    // One watch per child in a loop (audit 2026-12-20 L01-024): a kqueue
    // keys its process knote by the pid, so a second watch would take the
    // first's key and its delete the first's knote. The claim above comes
    // first and both are sequentially consistent, so of two streams
    // claiming one child at once at least one sees the other and refuses.
    for (u32 other = 0; other < loop.limits.streams; ++other) {
        if (other != slot && __atomic_load_n(&loop.streams[other].process_id, __ATOMIC_SEQ_CST) == process) {
            __atomic_store_n(&record.process_id, static_cast<i64>(0), __ATOMIC_SEQ_CST);
            return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::busy);
        }
    }
    const posix::ProcessWatch made = posix::watch_process(loop, slot, generation, process);
    i64 handle = process_watch_none;
    switch (made.kind) {
    case posix::ProcessWatch::Kind::watched:
        handle = made.handle;
        break;
    case posix::ProcessWatch::Kind::use_signal: {
        const int pipe_end = child_signal_pipe();
        if (pipe_end < 0 || !posix::watch_child_pipe(loop, pipe_end)) {
            __atomic_store_n(&record.process_id, static_cast<i64>(0), __ATOMIC_SEQ_CST);
            return host_failure::failed(ErrorKind::unsupported, operation, HostCode::none);
        }
        handle = process_watch_signal;
        break;
    }
    case posix::ProcessWatch::Kind::gone:
        __atomic_store_n(&record.process_id, static_cast<i64>(0), __ATOMIC_SEQ_CST);
        return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_state);
    case posix::ProcessWatch::Kind::unsupported:
        __atomic_store_n(&record.process_id, static_cast<i64>(0), __ATOMIC_SEQ_CST);
        return host_failure::failed(ErrorKind::unsupported, operation, HostCode::none);
    case posix::ProcessWatch::Kind::failed:
    default:
        __atomic_store_n(&record.process_id, static_cast<i64>(0), __ATOMIC_SEQ_CST);
        return host_failure::failed(ErrorKind::foreign_failure, operation, HostCode::none,
                                    posix::errno_code(made.error));
    }
    // Published after the poller holds it. The stream may have begun to
    // close meanwhile: the closer clears accepting before the waiter's
    // forget_process exchanges the handle, so either that exchange sees
    // this store or the load below sees the close, and the handle is
    // taken back here (both are sequentially consistent).
    __atomic_store_n(&record.process_handle, handle, __ATOMIC_SEQ_CST);
    const u64 gate = __atomic_load_n(&record.gate, __ATOMIC_SEQ_CST);
    const bool open = (gate & detail::gate_taken) != 0 && (gate & detail::gate_accepting) != 0 &&
                      detail::gate_generation(gate) == generation;
    if (!open) {
        const i64 taken = __atomic_exchange_n(&record.process_handle, process_watch_none, __ATOMIC_SEQ_CST);
        end_process_watch(loop, taken, process);
        __atomic_store_n(&record.process_id, static_cast<i64>(0), __ATOMIC_SEQ_CST);
        return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_value);
    }
    if (handle == process_watch_signal) {
        // The child may have exited before the watch: the waiter looks once.
        __atomic_store_n(&loop.child_check, 1U, __ATOMIC_SEQ_CST);
        backend::wake(loop);
    }
    return OperationStatus::success();
}

void forget_process(LoopState& loop, const u32 slot) noexcept {
    StreamRecord& record = loop.streams[slot];
    const i64 handle = __atomic_exchange_n(&record.process_handle, process_watch_none, __ATOMIC_SEQ_CST);
    const i64 process = __atomic_exchange_n(&record.process_id, static_cast<i64>(0), __ATOMIC_SEQ_CST);
    end_process_watch(loop, handle, process);
    record.process_exited = false;
    record.process_noted = false;
}

OperationStatus watch_job(LoopState& loop, const u32 slot, const u32 generation, const i64 job) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    static_cast<void>(generation);
    static_cast<void>(job);
    return OperationStatus::failure(host_failure::record(ErrorKind::unsupported, "stxlib.io.watch_job", HostCode::none));
}

void cancel(LoopState& loop, const u32 slot, const bool receive, const bool send) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    static_cast<void>(receive);
    static_cast<void>(send);
}

void close_handle(LoopState& loop, const u32 slot) noexcept {
    const int descriptor = descriptor_of(loop.streams[slot].handle);
    if (descriptor < 0) return;
    posix::unwatch(loop, slot, descriptor);
    close_descriptor(descriptor);
}

OperationStatus listen(LoopState& loop, const u32 listener, const TextView name) noexcept {
    const Operation operation = "stxlib.io.listen_local";
    sockaddr_un address;
    socklen_t address_length = 0;
    if (!local_address(name, address, address_length, false)) {
        return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_value);
    }
    const int descriptor = stream_socket();
    if (descriptor < 0) {
        const int error = errno;
        return host_failure::failed(kind_of(error), operation, HostCode::none, posix::errno_code(error));
    }
    if (::bind(descriptor, reinterpret_cast<const sockaddr*>(&address), address_length) != 0) {
        const int error = errno;
        close_descriptor(descriptor);
        const ErrorKind kind = error == EADDRINUSE ? ErrorKind::limit_exceeded : kind_of(error);
        const HostCode code = error == EADDRINUSE ? HostCode::busy : HostCode::none;
        return host_failure::failed(kind, operation, code, posix::errno_code(error));
    }
    // This user's only, before anyone can connect.
    if (::chmod(address.sun_path, S_IRUSR | S_IWUSR) != 0 || ::listen(descriptor, SOMAXCONN) != 0) {
        const int error = errno;
        close_descriptor(descriptor);
        static_cast<void>(::unlink(address.sun_path));
        return host_failure::failed(kind_of(error), operation, HostCode::none, posix::errno_code(error));
    }
    const u32 token = loop.limits.streams + listener;
    const OperationStatus watched = posix::watch(loop, token, descriptor);
    if (watched.failed()) {
        close_descriptor(descriptor);
        static_cast<void>(::unlink(address.sun_path));
        return watched;
    }
    // The path is ours from here: close_listener removes it.
    Byte* const record = path_record(loop, listener);
    record[0] = static_cast<Byte>(name.count());
    std::memcpy(record + 1, name.data(), name.count());
    record[1 + name.count()] = 0;
    loop.listeners[listener].handle = static_cast<i64>(descriptor);
    return OperationStatus::success();
}

AcceptStep accept(LoopState& loop, const u32 listener) noexcept {
    const int descriptor = descriptor_of(loop.listeners[listener].handle);
    AcceptStep result;
    for (;;) {
        int accepted = -1;
        {
            // The accept and its ledger entry are one critical step. A full
            // ledger closes the connection and reads as EMFILE below.
            const managed::CriticalScope step;
#if defined(__APPLE__)
            accepted = posix::ledger_descriptor(::accept(descriptor, nullptr, nullptr));
#else
            accepted = posix::ledger_descriptor(::accept4(descriptor, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
#endif
        }
        if (accepted >= 0) {
            result.kind = AcceptStep::Kind::accepted;
            result.handle = static_cast<i64>(accepted);
            return result;
        }
        const int error = errno;
        if (error == EINTR || error == ECONNABORTED) continue;
        // Out of descriptors or buffers: the connection stays queued and the
        // listener keeps listening; the next edge tries again.
        if (error == EAGAIN || error == EWOULDBLOCK || error == EMFILE || error == ENFILE || error == ENOBUFS ||
            error == ENOMEM) {
            result.kind = AcceptStep::Kind::would_block;
            return result;
        }
        result.kind = AcceptStep::Kind::failed;
        result.code = posix::errno_code(error);
        return result;
    }
}

PeerCheck check_peer(LoopState& loop, const u32 listener, const i64 handle) noexcept {
    static_cast<void>(loop);
    static_cast<void>(listener);
    PeerCheck result;
    uid_t user = 0;
    gid_t group = 0;
    if (!peer_of(descriptor_of(handle), user, group, result.process)) return result;
    result.verdict = compare_peer(user, group);
    return result;
}

AcceptReturned take_accept_returned(LoopState& loop, const u32 listener) noexcept {
    static_cast<void>(loop);
    static_cast<void>(listener);
    const AcceptReturned result;
    return result;
}

void cancel_accept(LoopState& loop, const u32 listener) noexcept {
    static_cast<void>(loop);
    static_cast<void>(listener);
}

void close_listener(LoopState& loop, const u32 listener) noexcept {
    const int descriptor = descriptor_of(loop.listeners[listener].handle);
    if (descriptor < 0) return;
    posix::unwatch(loop, loop.limits.streams + listener, descriptor);
    close_descriptor(descriptor);
    loop.listeners[listener].handle = -1;
    Byte* const record = path_record(loop, listener);
    if (record[0] != 0) {
        static_cast<void>(::unlink(reinterpret_cast<const char*>(record + 1)));
        record[0] = 0;
    }
}

OperationResult<i64> connect_local(const TextView name) noexcept {
    const Operation operation = "stxlib.io.connect_local";
    sockaddr_un address;
    socklen_t address_length = 0;
    if (!local_address(name, address, address_length, true)) {
        return OperationResult<i64>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    const int descriptor = stream_socket();
    if (descriptor < 0) {
        const int error = errno;
        return OperationResult<i64>::failure(
            host_failure::record(kind_of(error), operation, HostCode::none, posix::errno_code(error)));
    }
    for (;;) {
        if (::connect(descriptor, reinterpret_cast<const sockaddr*>(&address), address_length) == 0) break;
        const int error = errno;
        if (error == EINTR) continue;
        close_descriptor(descriptor);
        // Not connected yet: its server's user cannot be read, and waiting
        // for it is not ours to do; the caller tries again like a busy one.
        if (error == EINPROGRESS) {
            return OperationResult<i64>::failure(host_failure::record(ErrorKind::limit_exceeded, operation,
                                                                      HostCode::busy, posix::errno_code(error)));
        }
        if (error == EAGAIN || error == EWOULDBLOCK) {
            return OperationResult<i64>::failure(host_failure::record(ErrorKind::limit_exceeded, operation,
                                                                      HostCode::busy, posix::errno_code(error)));
        }
        return OperationResult<i64>::failure(
            host_failure::record(kind_of(error), operation, HostCode::none, posix::errno_code(error)));
    }
    // The user's own (section 4): a server of another user, or of this
    // user at another privilege (another effective gid), hears nothing.
    uid_t user = 0;
    gid_t group = 0;
    i64 process = 0;
    if (!peer_of(descriptor, user, group, process) ||
        compare_peer(user, group) != PeerCheck::Verdict::same_identity) {
        close_descriptor(descriptor);
        return OperationResult<i64>::failure(
            host_failure::record(ErrorKind::permission_denied, operation, HostCode::none));
    }
    return OperationResult<i64>::success(static_cast<i64>(descriptor));
}

namespace {

// Both ends of a pair the host just made, in the run's ledger; false with
// errno EMFILE when it was full (both ends then closed).
[[nodiscard]] bool record_pair(const int (&ends)[2]) noexcept {
    if (posix::ledger_descriptor(ends[0]) < 0) {
        static_cast<void>(::close(ends[1]));
        return false;
    }
    if (posix::ledger_descriptor(ends[1]) < 0) {
        posix::close_ledgered(ends[0]);
        errno = EMFILE;
        return false;
    }
    return true;
}

} // namespace

OperationResult<HandlePair> open_pair(LoopState& loop) noexcept {
    static_cast<void>(loop);
    const Operation operation = "stxlib.io.open_pair";
    int ends[2] = {-1, -1};
    // The pair and its ledger entries are one critical step; a full ledger
    // refuses the pair (EMFILE, limit_exceeded).
    const managed::CriticalScope step;
#if defined(__APPLE__)
    bool made = ::socketpair(AF_UNIX, SOCK_STREAM, 0, ends) == 0;
    if (made && !record_pair(ends)) made = false;
    if (made && (!posix::set_flags(ends[0]) || !posix::set_flags(ends[1]))) {
        const int error = errno;
        close_descriptor(ends[0]);
        close_descriptor(ends[1]);
        errno = error;
        made = false;
    }
#else
    const bool made = ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, ends) == 0 && record_pair(ends);
#endif
    if (!made) {
        const int error = errno;
        return OperationResult<HandlePair>::failure(
            host_failure::record(kind_of(error), operation, HostCode::none, posix::errno_code(error)));
    }
    const HandlePair result{static_cast<i64>(ends[0]), static_cast<i64>(ends[1])};
    return OperationResult<HandlePair>::success(result);
}

HandleKind local_kind() noexcept { return HandleKind::socket; }

void close_raw(LoopState& loop, const i64 handle, const HandleKind kind) noexcept {
    static_cast<void>(loop);
    static_cast<void>(kind);
    if (handle >= 0) close_descriptor(descriptor_of(handle));
}

} // namespace backend

} // namespace stxlib::io
