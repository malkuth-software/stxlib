// The I/O layer's poller on macOS and FreeBSD (src/hosted/io_backend.hpp;
// docs/dev/io_layer.md, section 4): kqueue with EV_CLEAR filters and an
// EVFILT_USER event for the wake. A family directory of its own, like elf/:
// the same code serves both hosts. Host facts (kqueue(2) on macOS 15 and
// FreeBSD 15.2; unconfirmed at a pin):
//   - EV_CLEAR resets a filter's state once it is reported, so it behaves
//     as an edge; the reader reads until EAGAIN;
//   - EVFILT_READ sets EV_EOF when the peer has shut its write side; the
//     read that follows sees the 0;
//   - closing a descriptor removes its knotes from every kqueue of the
//     process, so unwatch has nothing to do;
//   - EVFILT_USER (macOS 10.6, FreeBSD 8.1) with NOTE_TRIGGER raises the
//     user event from any thread; with EV_CLEAR it resets once reported;
//   - a kqueue is not inherited by fork's child; FD_CLOEXEC is set anyway.

#include "hosted/posix/io_posix.hpp"

#include "core/managed_runtime.hpp"

#include "core/host_failure.hpp"
#include "core/io/io_state.hpp"
#include "hosted/io_backend.hpp"

#include <cerrno>
#include <cstdint>

#include <fcntl.h>
#include <sys/event.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

namespace stxlib::io {

namespace {

constexpr int events_per_wait = 64;
constexpr uintptr_t wake_ident = 0;

int descriptor_of(const i64 handle) noexcept { return static_cast<int>(handle); }

void* token_data(const u32 token) noexcept {
    void* const result = reinterpret_cast<void*>(static_cast<uintptr_t>(token));
    return result;
}

[[nodiscard]] int change(const int poller, const struct kevent* changes, const int count) noexcept {
    int result = -1;
    for (;;) {
        result = ::kevent(poller, changes, count, nullptr, 0, nullptr);
        if (result >= 0 || errno != EINTR) break;
    }
    return result;
}

} // namespace

namespace posix {

OperationStatus watch(LoopState& loop, const u32 token, const int descriptor) noexcept {
    struct kevent changes[2];
    EV_SET(&changes[0], static_cast<uintptr_t>(descriptor), EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, token_data(token));
    EV_SET(&changes[1], static_cast<uintptr_t>(descriptor), EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, token_data(token));
    if (change(descriptor_of(loop.poller.handle), changes, 2) == 0) return OperationStatus::success();
    const int error = errno;
    const ErrorKind kind = error == ENOMEM ? ErrorKind::limit_exceeded : ErrorKind::foreign_failure;
    return host_failure::failed(kind, "stxlib.io.watch", HostCode::none, errno_code(error));
}

void unwatch(LoopState& loop, const u32 token, const int descriptor) noexcept {
    static_cast<void>(loop);
    static_cast<void>(token);
    static_cast<void>(descriptor);
}

ProcessWatch watch_process(LoopState& loop, const u32 slot, const u32 generation, const i64 process) noexcept {
    ProcessWatch result;
    struct kevent watch;
    void* const key = reinterpret_cast<void*>(static_cast<uintptr_t>(process_key(slot, generation)));
    EV_SET(&watch, static_cast<uintptr_t>(process), EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, key);
    if (change(descriptor_of(loop.poller.handle), &watch, 1) == 0) {
        result.kind = ProcessWatch::Kind::watched;
        result.handle = process_watch_kqueue;
        return result;
    }
    const int error = errno;
    if (error == ESRCH) {
        result.kind = ProcessWatch::Kind::gone;
    } else {
        result.kind = ProcessWatch::Kind::failed;
        result.error = error;
    }
    return result;
}

void unwatch_process(LoopState& loop, const i64 handle, const i64 process) noexcept {
    static_cast<void>(handle);
    // ESRCH or ENOENT when it already fired or the process is gone.
    struct kevent removal;
    EV_SET(&removal, static_cast<uintptr_t>(process), EVFILT_PROC, EV_DELETE, 0, 0, nullptr);
    static_cast<void>(change(descriptor_of(loop.poller.handle), &removal, 1));
}

bool watch_child_pipe(LoopState& loop, const int read_end) noexcept {
    static_cast<void>(loop);
    static_cast<void>(read_end);
    return false;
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
    // The queue and its ledger entry are one critical step; a full ledger
    // refuses it (EMFILE: limit_exceeded).
    const managed::CriticalScope step;
    const int poller = posix::ledger_descriptor(::kqueue());
    if (poller < 0) {
        const int error = errno;
        const ErrorKind kind = error == EMFILE ? ErrorKind::limit_exceeded : ErrorKind::foreign_failure;
        return host_failure::failed(kind, operation, HostCode::none, posix::errno_code(error));
    }
    struct kevent wake_event;
    EV_SET(&wake_event, wake_ident, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, token_data(loop.tokens));
    if (::fcntl(poller, F_SETFD, FD_CLOEXEC) != 0 || change(poller, &wake_event, 1) != 0) {
        const int error = errno;
        posix::close_ledgered(poller);
        return host_failure::failed(ErrorKind::foreign_failure, operation, HostCode::none, posix::errno_code(error));
    }
    loop.poller.handle = static_cast<i64>(poller);
    return OperationStatus::success();
}

void close(LoopState& loop) noexcept {
    const i64 poller = loop.poller.handle;
    loop.poller.handle = -1;
    if (poller >= 0) posix::close_ledgered(descriptor_of(poller));
}

OperationResult<u32> wait(LoopState& loop, const bool block) noexcept {
    struct kevent events[events_per_wait];
    const timespec zero{0, 0};
    const int count = ::kevent(descriptor_of(loop.poller.handle), nullptr, 0, events, events_per_wait,
                               block ? nullptr : &zero);
    if (count < 0) {
        const int error = errno;
        // A signal ends the sleep; it is a return, not an event.
        if (error == EINTR) return OperationResult<u32>::success(0);
        return OperationResult<u32>::failure(host_failure::record(ErrorKind::foreign_failure, "stxlib.io.wait",
                                                                  HostCode::none, posix::errno_code(error)));
    }
    const u32 streams = loop.limits.streams;
    for (int index = 0; index < count; ++index) {
        const struct kevent& event = events[index];
        if (event.filter == EVFILT_USER) continue;
        if (event.filter == EVFILT_PROC) {
            // A watched process exited (NOTE_EXIT, EV_ONESHOT).
            posix::note_process_key(loop, static_cast<u64>(reinterpret_cast<uintptr_t>(event.udata)));
            continue;
        }
        const u32 token = static_cast<u32>(reinterpret_cast<uintptr_t>(event.udata));
        if (token >= loop.tokens) continue;
        if (token >= streams) {
            if (event.filter == EVFILT_READ) loop.listener_ready |= static_cast<u64>(1) << (token - streams);
            continue;
        }
        if (event.filter == EVFILT_READ) loop.readable[mask_word(token)] |= mask_bit(token);
        if (event.filter == EVFILT_WRITE) loop.writable[mask_word(token)] |= mask_bit(token);
    }
    return OperationResult<u32>::success(static_cast<u32>(count));
}

void wake(LoopState& loop) noexcept {
    const int saved = errno;
    struct kevent trigger;
    EV_SET(&trigger, wake_ident, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    static_cast<void>(change(descriptor_of(loop.poller.handle), &trigger, 1));
    errno = saved;
}

i64 wait_handle(const LoopState& loop) noexcept { return loop.poller.handle; }

} // namespace backend

} // namespace stxlib::io
