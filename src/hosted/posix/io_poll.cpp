// The I/O layer's fallback poller on any POSIX host (STXLIB_IO_POLL;
// src/hosted/io_backend.hpp; docs/dev/io_layer.md, section 4): poll over a
// pollfd array rebuilt from the machines before each wait, and a
// non-blocking pipe for the wake. CI builds it on Linux and macOS so the
// fallback stays tested.
//
// Level-triggered: a stream asks for POLLIN only while receive is armed and
// for POLLOUT only while send is blocked, so a ready descriptor the core is
// not waiting on never spins the loop. Listeners ask for POLLIN while
// listening. Host facts (POSIX.1-2024 poll; unconfirmed at a pin): POLLHUP
// and POLLERR are reported whatever was asked.

#include "hosted/posix/io_posix.hpp"

#include "core/host_failure.hpp"
#include "core/io/io_state.hpp"
#include "hosted/io_backend.hpp"

#include <cerrno>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace stxlib::io {

namespace {

int descriptor_of(const i64 handle) noexcept { return static_cast<int>(handle); }

struct PollRecords final {
    pollfd* entries;
    u32* tokens;
};

[[nodiscard]] PollRecords records_of(LoopState& loop) noexcept {
    Byte* const at = posix::poller_records(loop);
    const usize entries = static_cast<usize>(loop.tokens) + 1;
    const PollRecords result{reinterpret_cast<pollfd*>(at), reinterpret_cast<u32*>(at + entries * sizeof(pollfd))};
    return result;
}

[[nodiscard]] bool open_wake_pipe(int (&ends)[2]) noexcept {
    if (::pipe(ends) != 0) return false;
    if (!posix::set_flags(ends[0]) || !posix::set_flags(ends[1])) {
        const int error = errno;
        static_cast<void>(::close(ends[0]));
        static_cast<void>(::close(ends[1]));
        errno = error;
        return false;
    }
    return true;
}

} // namespace

namespace posix {

OperationStatus watch(LoopState& loop, const u32 token, const int descriptor) noexcept {
    static_cast<void>(loop);
    static_cast<void>(token);
    static_cast<void>(descriptor);
    return OperationStatus::success();
}

void unwatch(LoopState& loop, const u32 token, const int descriptor) noexcept {
    static_cast<void>(loop);
    static_cast<void>(token);
    static_cast<void>(descriptor);
}

} // namespace posix

namespace backend {

usize record_bytes(const u32 streams, const u32 listeners) noexcept {
    const usize entries = static_cast<usize>(streams) + listeners + 1;
    // The listeners' paths, then pollfd entries, then their tokens.
    usize result = posix::listener_bytes(listeners);
    result = (result + alignof(pollfd) - 1) / alignof(pollfd) * alignof(pollfd);
    result += entries * (sizeof(pollfd) + sizeof(u32));
    return result;
}

OperationStatus open(LoopState& loop) noexcept {
    int ends[2] = {-1, -1};
    if (!open_wake_pipe(ends)) {
        const int error = errno;
        return host_failure::failed(ErrorKind::foreign_failure, "stxlib.io.create", HostCode::none,
                                    posix::errno_code(error));
    }
    loop.poller.wake_read = static_cast<i64>(ends[0]);
    loop.poller.wake_write = static_cast<i64>(ends[1]);
    return OperationStatus::success();
}

void close(LoopState& loop) noexcept {
    const i64 read_end = loop.poller.wake_read;
    const i64 write_end = loop.poller.wake_write;
    loop.poller.wake_read = -1;
    loop.poller.wake_write = -1;
    if (read_end >= 0) static_cast<void>(::close(descriptor_of(read_end)));
    if (write_end >= 0) static_cast<void>(::close(descriptor_of(write_end)));
}

OperationResult<u32> wait(LoopState& loop, const bool block) noexcept {
    const PollRecords records = records_of(loop);
    nfds_t used = 0;
    records.entries[used] = pollfd{descriptor_of(loop.poller.wake_read), POLLIN, 0};
    records.tokens[used] = loop.tokens;
    used += 1;
    for (u32 word = 0; word < loop.words; ++word) {
        u64 live = loop.live[word];
        while (live != 0) {
            const u32 slot = word * 64 + static_cast<u32>(__builtin_ctzll(live));
            live &= live - 1;
            const StreamRecord& record = loop.streams[slot];
            if (record.handle < 0) continue;
            short wanted = 0;
            if (record.receive.state() == ReceiveState::armed) wanted |= POLLIN;
            if (record.send.state() == SendState::blocked) wanted |= POLLOUT;
            if (wanted == 0) continue;
            records.entries[used] = pollfd{descriptor_of(record.handle), wanted, 0};
            records.tokens[used] = slot;
            used += 1;
        }
    }
    for (u32 listener = 0; listener < loop.limits.listeners; ++listener) {
        const ListenerRecord& record = loop.listeners[listener];
        if (!record.open || record.handle < 0 || record.machine.state() != detail::ListenerState::listening) continue;
        records.entries[used] = pollfd{descriptor_of(record.handle), POLLIN, 0};
        records.tokens[used] = loop.limits.streams + listener;
        used += 1;
    }
    const int count = ::poll(records.entries, used, block ? -1 : 0);
    if (count < 0) {
        const int error = errno;
        if (error == EINTR) return OperationResult<u32>::success(0);
        return OperationResult<u32>::failure(host_failure::record(ErrorKind::foreign_failure, "stxlib.io.wait",
                                                                  HostCode::none, posix::errno_code(error)));
    }
    const u32 streams = loop.limits.streams;
    for (nfds_t index = 0; index < used; ++index) {
        const short got = records.entries[index].revents;
        if (got == 0) continue;
        const u32 token = records.tokens[index];
        if (token == loop.tokens) {
            Byte drained[64];
            while (::read(descriptor_of(loop.poller.wake_read), drained, sizeof drained) > 0) {
            }
            continue;
        }
        if (token >= streams) {
            loop.listener_ready |= static_cast<u64>(1) << (token - streams);
            continue;
        }
        if ((got & (POLLIN | POLLHUP | POLLERR)) != 0) loop.readable[mask_word(token)] |= mask_bit(token);
        if ((got & (POLLOUT | POLLHUP | POLLERR)) != 0) loop.writable[mask_word(token)] |= mask_bit(token);
    }
    return OperationResult<u32>::success(static_cast<u32>(count));
}

void wake(LoopState& loop) noexcept {
    const int saved = errno;
    const Byte one = 1;
    static_cast<void>(::write(descriptor_of(loop.poller.wake_write), &one, 1));
    errno = saved;
}

i64 wait_handle(const LoopState& loop) noexcept {
    static_cast<void>(loop);
    return -1;
}

} // namespace backend

} // namespace stxlib::io
