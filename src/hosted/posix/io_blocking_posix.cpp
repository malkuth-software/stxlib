// The blocking edge's host calls on POSIX hosts (src/hosted/io_blocking.hpp;
// docs/dev/io_layer.md, section 15). Host facts (POSIX.1-2024; unconfirmed
// at a pin):
//   - poll on the handle and a wake pipe's read end returns when either is
//     ready; a byte written to the wake pipe ends the wait, so the wait is
//     always ended by its owner (the rule's first clause);
//   - read after POLLIN, or after POLLHUP, does not block, unless another
//     reader of a shared descriptor took the bytes first; the edge's
//     handle has no other reader in this process (a duplicate of standard
//     input that nothing else reads; pipes.hpp says so for the claim);
//   - a write of at most PIPE_BUF bytes after POLLOUT on a pipe does not
//     block (Linux and macOS report POLLOUT only with PIPE_BUF free); a
//     terminal or file takes it without waiting on a reader;
//   - the handle's own flags are never changed: it may be shared with
//     other processes (a terminal), which is why it is served by a thread.

#include "hosted/io_blocking.hpp"

#include "stxlib/capabilities.hpp"

#include "core/host_failure.hpp"
#include "core/managed_runtime.hpp"

#include "hosted/posix/broken_pipe.hpp"
#include "hosted/posix/io_posix.hpp"

#include <cerrno>
#include <climits>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace stxlib::io::blocking {

namespace {

constexpr usize write_chunk = PIPE_BUF;

int descriptor_of(const i64 handle) noexcept { return static_cast<int>(handle); }

[[nodiscard]] bool cancelled(const Call& call) noexcept {
    return __atomic_load_n(&call.cancelled, __ATOMIC_SEQ_CST) != 0;
}

// Waits for events on the handle or the wake pipe; false when cancelled
// (or the wait failed: code then says why). On a ManagedThread the run's
// condemn wake is watched too: a condemned run leaves the wait for its root
// (managed_runtime.hpp, condemn_wake), whether or not the preempt signal
// has interrupted the poll already.
// The wait is a system call's safe region (managed_runtime.hpp): the
// preempt may take the run inside the poll.
[[nodiscard]] bool wait_ready(Call& call, const short events, ForeignCode& code) noexcept {
    const managed::SafeRegion region(managed::SafeRegion::Kind::system_call);
    pollfd watched[3];
    watched[0].fd = descriptor_of(call.handle);
    watched[0].events = events;
    watched[0].revents = 0;
    watched[1].fd = descriptor_of(call.wake_read);
    watched[1].events = POLLIN;
    watched[1].revents = 0;
    const i64 condemn = managed::condemn_wake();
    watched[2].fd = condemn >= 0 ? static_cast<int>(condemn) : -1;
    watched[2].events = POLLIN;
    watched[2].revents = 0;
    const nfds_t count = condemn >= 0 ? 3 : 2;
    for (;;) {
        if (cancelled(call)) return false;
        // stxc-wait: io-backend ended by cancel's byte on the wake pipe, or the run's condemn
        const int ready = ::poll(watched, count, -1);
        if (ready < 0) {
            const int error = errno;
            if (error == EINTR) continue;
            code = posix::errno_code(error);
            return false;
        }
        if (count == 3 && watched[2].revents != 0) managed::yield_if_condemned();
        if (watched[1].revents != 0 || cancelled(call)) return false;
        if (watched[0].revents != 0) return true;
    }
}

} // namespace

OperationStatus open(Call& call, const i64 handle) noexcept {
    call.handle = handle;
    int ends[2] = {-1, -1};
    if (!posix::open_cloexec_pipe(ends)) {
        const int error = errno;
        return host_failure::failed(ErrorKind::limit_exceeded, "stxlib.io.blocking_edge", HostCode::none,
                                    posix::errno_code(error));
    }
    static_cast<void>(::fcntl(ends[0], F_SETFD, FD_CLOEXEC));
    static_cast<void>(::fcntl(ends[1], F_SETFD, FD_CLOEXEC));
    static_cast<void>(::fcntl(ends[1], F_SETFL, O_NONBLOCK));
    call.wake_read = static_cast<i64>(ends[0]);
    call.wake_write = static_cast<i64>(ends[1]);
    return OperationStatus::success();
}

OperationStatus bind_thread(Call& call) noexcept {
    static_cast<void>(call);
    return OperationStatus::success();
}

Step read(Call& call, const MutableView<Byte> into) noexcept {
    Step result;
    for (;;) {
        ForeignCode code{};
        if (!wait_ready(call, POLLIN, code)) {
            result.kind = !code.present() ? Step::Kind::cancelled : Step::Kind::failed;
            result.code = code;
            return result;
        }
        const ssize_t got = ::read(descriptor_of(call.handle), into.data(), into.count());
        if (got > 0) {
            result.kind = Step::Kind::bytes;
            result.count = static_cast<usize>(got);
            return result;
        }
        if (got == 0) {
            result.kind = Step::Kind::ended;
            return result;
        }
        const int error = errno;
        if (error == EINTR || error == EAGAIN || error == EWOULDBLOCK) continue;
        result.kind = Step::Kind::failed;
        result.code = posix::errno_code(error);
        return result;
    }
}

Step write(Call& call, const View<Byte> bytes) noexcept {
    Step result;
    const usize count = bytes.count() < write_chunk ? bytes.count() : write_chunk;
    for (;;) {
        ForeignCode code{};
        if (!wait_ready(call, POLLOUT, code)) {
            result.kind = !code.present() ? Step::Kind::cancelled : Step::Kind::failed;
            result.code = code;
            return result;
        }
        const stxlib::posix::BrokenPipeHold no_signal;
        const ssize_t put = ::write(descriptor_of(call.handle), bytes.data(), count);
        if (put > 0) {
            result.kind = Step::Kind::bytes;
            result.count = static_cast<usize>(put);
            return result;
        }
        const int error = put < 0 ? errno : EAGAIN;
        if (error == EINTR || error == EAGAIN || error == EWOULDBLOCK) continue;
        result.kind = error == EPIPE || error == ECONNRESET ? Step::Kind::ended : Step::Kind::failed;
        result.code = posix::errno_code(error);
        return result;
    }
}

void cancel(Call& call) noexcept {
    __atomic_store_n(&call.cancelled, 1u, __ATOMIC_SEQ_CST);
    if (call.wake_write < 0) return;
    const Byte one = 1;
    // A full wake pipe already holds a byte: the wait ends either way.
    static_cast<void>(::write(descriptor_of(call.wake_write), &one, 1));
}

void close_handle(Call& call) noexcept {
    if (call.handle >= 0) posix::close_ledgered(descriptor_of(call.handle));
    call.handle = -1;
}

void close(Call& call) noexcept {
    if (call.wake_read >= 0) posix::close_ledgered(descriptor_of(call.wake_read));
    if (call.wake_write >= 0) posix::close_ledgered(descriptor_of(call.wake_write));
    call.wake_read = -1;
    call.wake_write = -1;
}

} // namespace stxlib::io::blocking
