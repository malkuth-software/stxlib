// The I/O layer's poller on Linux (src/hosted/io_backend.hpp;
// docs/dev/io_layer.md, section 4): epoll, edge-triggered, and an eventfd
// for the wake. Host facts (Linux man-pages 6.x, epoll(7), eventfd(2);
// unconfirmed at a pin):
//   - EPOLLET reports a change once; the reader reads until EAGAIN, which
//     the core's receive machine does (ready until would_block);
//   - EPOLLRDHUP (since 2.6.17) reports the peer's shutdown of its write
//     side as readable, so a read sees the 0 at once;
//   - a registration lives as long as the open file description, not the
//     descriptor: a duplicate held elsewhere keeps it alive, so unwatch
//     removes it with EPOLL_CTL_DEL before close;
//   - an eventfd write adds to its counter; a read of 8 bytes resets it.
//     The eventfd is level-triggered here, so a wake is never lost;
//   - a pidfd (pidfd_open, 5.3) is readable once its process exits; it is
//     registered EPOLLONESHOT, so it reports once, and closed when noted.
//     Without pidfd_open (ENOSYS) the SIGCHLD self-pipe is registered
//     edge-triggered once per loop (EEXIST on a second add).

#include "hosted/posix/io_posix.hpp"

#include "core/managed_runtime.hpp"

#include "core/host_failure.hpp"
#include "core/io/io_state.hpp"
#include "hosted/io_backend.hpp"

#include <cerrno>

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace stxlib::io {

namespace {

// The most events one harvest takes (section 4: at most 64, only ORing bits).
constexpr int events_per_wait = 64;

int descriptor_of(const i64 handle) noexcept { return static_cast<int>(handle); }

} // namespace

namespace posix {

OperationStatus watch(LoopState& loop, const u32 token, const int descriptor) noexcept {
    epoll_event event{};
    event.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET;
    event.data.u32 = token;
    if (::epoll_ctl(descriptor_of(loop.poller.handle), EPOLL_CTL_ADD, descriptor, &event) == 0) {
        return OperationStatus::success();
    }
    const int error = errno;
    const ErrorKind kind = error == ENOSPC || error == ENOMEM ? ErrorKind::limit_exceeded : ErrorKind::foreign_failure;
    return host_failure::failed(kind, "stxlib.io.watch", HostCode::none, errno_code(error));
}

void unwatch(LoopState& loop, const u32 token, const int descriptor) noexcept {
    static_cast<void>(token);
    epoll_event event{};
    static_cast<void>(::epoll_ctl(descriptor_of(loop.poller.handle), EPOLL_CTL_DEL, descriptor, &event));
}

ProcessWatch watch_process(LoopState& loop, const u32 slot, const u32 generation, const i64 process) noexcept {
    ProcessWatch result;
    const int pidfd = open_pidfd(process);
    if (pidfd < 0) {
        const int error = errno;
        if (error == ENOSYS) {
            result.kind = ProcessWatch::Kind::use_signal;
        } else if (error == ESRCH) {
            result.kind = ProcessWatch::Kind::gone;
        } else {
            result.kind = ProcessWatch::Kind::failed;
            result.error = error;
        }
        return result;
    }
    epoll_event event{};
    event.events = EPOLLIN | EPOLLONESHOT;
    event.data.u64 = process_key(slot, generation);
    if (::epoll_ctl(descriptor_of(loop.poller.handle), EPOLL_CTL_ADD, pidfd, &event) != 0) {
        result.kind = ProcessWatch::Kind::failed;
        result.error = errno;
        static_cast<void>(::close(pidfd));
        return result;
    }
    result.kind = ProcessWatch::Kind::watched;
    result.handle = static_cast<i64>(pidfd);
    return result;
}

void unwatch_process(LoopState& loop, const i64 handle, const i64 process) noexcept {
    static_cast<void>(loop);
    static_cast<void>(handle);
    static_cast<void>(process);
}

bool watch_child_pipe(LoopState& loop, const int read_end) noexcept {
    epoll_event event{};
    event.events = EPOLLIN | EPOLLET;
    event.data.u64 = key_kind_child_pipe << key_kind_shift;
    const bool result =
        ::epoll_ctl(descriptor_of(loop.poller.handle), EPOLL_CTL_ADD, read_end, &event) == 0 || errno == EEXIST;
    return result;
}

} // namespace posix

namespace backend {

usize record_bytes(const u32 streams, const u32 listeners) noexcept {
    static_cast<void>(streams);
    const usize result = posix::listener_bytes(listeners);
    return result;
}

OperationStatus open(LoopState& loop) noexcept {
    const Operation operation = "stxlib.io.create";
    // Each descriptor and its ledger entry are one critical step; a full
    // ledger refuses them (EMFILE: limit_exceeded).
    const managed::CriticalScope step;
    const int poller = posix::ledger_descriptor(::epoll_create1(EPOLL_CLOEXEC));
    if (poller < 0) {
        const int error = errno;
        const ErrorKind kind = error == EMFILE ? ErrorKind::limit_exceeded : ErrorKind::foreign_failure;
        return host_failure::failed(kind, operation, HostCode::none, posix::errno_code(error));
    }
    const int waker = posix::ledger_descriptor(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    if (waker < 0) {
        const int error = errno;
        posix::close_ledgered(poller);
        const ErrorKind kind = error == EMFILE ? ErrorKind::limit_exceeded : ErrorKind::foreign_failure;
        return host_failure::failed(kind, operation, HostCode::none, posix::errno_code(error));
    }
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u32 = loop.tokens;
    if (::epoll_ctl(poller, EPOLL_CTL_ADD, waker, &event) != 0) {
        const int error = errno;
        posix::close_ledgered(waker);
        posix::close_ledgered(poller);
        return host_failure::failed(ErrorKind::foreign_failure, operation, HostCode::none, posix::errno_code(error));
    }
    loop.poller.handle = static_cast<i64>(poller);
    loop.poller.wake_read = static_cast<i64>(waker);
    return OperationStatus::success();
}

void close(LoopState& loop) noexcept {
    const i64 waker = loop.poller.wake_read;
    const i64 poller = loop.poller.handle;
    loop.poller.wake_read = -1;
    loop.poller.handle = -1;
    if (waker >= 0) posix::close_ledgered(descriptor_of(waker));
    if (poller >= 0) posix::close_ledgered(descriptor_of(poller));
}

OperationResult<u32> wait(LoopState& loop, const bool block) noexcept {
    epoll_event events[events_per_wait];
    int count = -1;
    for (;;) {
        count = ::epoll_wait(descriptor_of(loop.poller.handle), events, events_per_wait, block ? -1 : 0);
        if (count >= 0) break;
        const int error = errno;
        if (error == EINTR) {
            // A signal ends the sleep; it is a return, not an event.
            count = 0;
            break;
        }
        return OperationResult<u32>::failure(host_failure::record(ErrorKind::foreign_failure, "stxlib.io.wait",
                                                                  HostCode::none, posix::errno_code(error)));
    }
    const u32 streams = loop.limits.streams;
    bool child_signalled = false;
    for (int index = 0; index < count; ++index) {
        // A process watch's key has a kind above the token's 32 bits; a
        // stream's, listener's or the wake's registration leaves them 0.
        const u64 key = events[index].data.u64;
        if (posix::key_kind(key) == posix::key_kind_process) {
            posix::note_process_key(loop, key);
            continue;
        }
        if (posix::key_kind(key) == posix::key_kind_child_pipe) {
            child_signalled = true;
            continue;
        }
        const u32 token = events[index].data.u32;
        const u32 flags = events[index].events;
        if (token == loop.tokens) {
            u64 value = 0;
            static_cast<void>(::read(descriptor_of(loop.poller.wake_read), &value, sizeof value));
            continue;
        }
        if (token >= streams) {
            loop.listener_ready |= static_cast<u64>(1) << (token - streams);
            continue;
        }
        if ((flags & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0) {
            loop.readable[mask_word(token)] |= mask_bit(token);
        }
        if ((flags & (EPOLLOUT | EPOLLHUP | EPOLLERR)) != 0) loop.writable[mask_word(token)] |= mask_bit(token);
    }
    if (__atomic_exchange_n(&loop.child_check, 0U, __ATOMIC_SEQ_CST) != 0) child_signalled = true;
    if (child_signalled) posix::check_children(loop);
    return OperationResult<u32>::success(static_cast<u32>(count));
}

void wake(LoopState& loop) noexcept {
    // Async-signal-safe: one write. EAGAIN means the counter is full, so a
    // wake is already pending. errno is restored for a signal handler's
    // caller.
    const int saved = errno;
    const u64 one = 1;
    static_cast<void>(::write(descriptor_of(loop.poller.wake_read), &one, sizeof one));
    errno = saved;
}

i64 wait_handle(const LoopState& loop) noexcept { return loop.poller.handle; }

} // namespace backend

} // namespace stxlib::io
