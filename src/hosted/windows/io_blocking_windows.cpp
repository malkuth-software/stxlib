// The blocking edge's host calls on Windows (src/hosted/io_blocking.hpp;
// docs/dev/io_layer.md, section 15), after libuv's synchronous-pipe
// threads. Host facts (Microsoft's documentation as published; unconfirmed
// at a pin):
//   - CancelSynchronousIo ends a synchronous ReadFile or WriteFile in
//     progress on the named thread with ERROR_OPERATION_ABORTED; when no
//     call is in progress it fails with ERROR_NOT_FOUND and does nothing;
//   - so cancel is a handshake: the calling thread marks in_call, checks
//     cancelled, makes the call and clears in_call; the canceller sets
//     cancelled, then repeats CancelSynchronousIo while in_call is marked.
//     Both sides use sequentially consistent operations, so either the
//     caller sees cancelled before its call, or the canceller sees in_call
//     and keeps cancelling until the call has returned: the loop ends once
//     the host honours the cancel (one pass for pipes and files);
//   - a console handle's ReadFile is cancelled the same way on Windows 8
//     and later (not confirmed at a pin; the risk is named in the spec);
//   - ERROR_BROKEN_PIPE is the end of a pipe for both directions;
//     ERROR_NO_DATA a write whose reader closed.

#include "hosted/io_blocking.hpp"

#include "stxlib/capabilities.hpp"

#include "core/host_failure.hpp"
#include "core/managed_runtime.hpp"

#include <cstdint>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace stxlib::io::blocking {

namespace {

constexpr DWORD largest_call = 1u << 20;

HANDLE handle_of(const i64 value) noexcept { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(value)); }

ForeignCode error_code(const DWORD error) noexcept {
    return ForeignCode::of(ForeignFamily::windows_last_error, static_cast<i64>(error));
}

[[nodiscard]] bool means_end(const DWORD error) noexcept {
    return error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA || error == ERROR_PIPE_NOT_CONNECTED ||
           error == ERROR_HANDLE_EOF;
}

// Marks the call; false when cancelled already (nothing to undo).
[[nodiscard]] bool enter(Call& call) noexcept {
    __atomic_store_n(&call.in_call, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&call.cancelled, __ATOMIC_SEQ_CST) == 0) return true;
    __atomic_store_n(&call.in_call, 0u, __ATOMIC_SEQ_CST);
    return false;
}

void leave(Call& call) noexcept { __atomic_store_n(&call.in_call, 0u, __ATOMIC_SEQ_CST); }

Step finish(Call& call, const BOOL done, const DWORD moved, const bool reading) noexcept {
    Step result;
    if (done != FALSE) {
        if (moved == 0 && reading) {
            // A zero-byte read that succeeded: the end of a file.
            result.kind = Step::Kind::ended;
            return result;
        }
        result.kind = Step::Kind::bytes;
        result.count = static_cast<usize>(moved);
        return result;
    }
    const DWORD error = ::GetLastError();
    if (error == ERROR_OPERATION_ABORTED && __atomic_load_n(&call.cancelled, __ATOMIC_SEQ_CST) != 0) {
        result.kind = Step::Kind::cancelled;
        return result;
    }
    result.kind = means_end(error) ? Step::Kind::ended : Step::Kind::failed;
    result.code = error_code(error);
    return result;
}

} // namespace

OperationStatus open(Call& call, const i64 handle) noexcept {
    call.handle = handle;
    return OperationStatus::success();
}

// The duplicate and its ledger entry are one critical step.
OperationStatus bind_thread(Call& call) noexcept {
    const managed::CriticalScope step;
    HANDLE thread = nullptr;
    if (::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentThread(), ::GetCurrentProcess(), &thread, 0, FALSE,
                          DUPLICATE_SAME_ACCESS) == FALSE) {
        return host_failure::failed(ErrorKind::foreign_failure, "stxlib.io.blocking_edge", HostCode::none,
                                    error_code(::GetLastError()));
    }
    if (!managed::ledger_opened(managed::LedgerKind::descriptor, static_cast<u64>(reinterpret_cast<uptr>(thread)))) {
        static_cast<void>(::CloseHandle(thread));
        return host_failure::failed(ErrorKind::limit_exceeded, "stxlib.io.blocking_edge", HostCode::table_full);
    }
    __atomic_store_n(&call.thread, static_cast<i64>(reinterpret_cast<intptr_t>(thread)), __ATOMIC_SEQ_CST);
    return OperationStatus::success();
}

// A system call's safe region (managed_runtime.hpp), closed after leave:
// a condemned run's cancelled call returns, the call is marked done, and
// the region's exit takes the root.
Step read(Call& call, const MutableView<Byte> into) noexcept {
    const managed::SafeRegion region(managed::SafeRegion::Kind::system_call);
    if (!enter(call)) {
        Step result;
        result.kind = Step::Kind::cancelled;
        return result;
    }
    const DWORD wanted = into.count() < largest_call ? static_cast<DWORD>(into.count()) : largest_call;
    DWORD moved = 0;
    // stxc-wait: io-backend synchronous read on an inherited handle; cancel ends it (CancelSynchronousIo)
    const BOOL done = ::ReadFile(handle_of(call.handle), into.data(), wanted, &moved, nullptr);
    const Step result = finish(call, done, moved, true);
    leave(call);
    return result;
}

Step write(Call& call, const View<Byte> bytes) noexcept {
    const managed::SafeRegion region(managed::SafeRegion::Kind::system_call);
    if (!enter(call)) {
        Step result;
        result.kind = Step::Kind::cancelled;
        return result;
    }
    const DWORD wanted = bytes.count() < largest_call ? static_cast<DWORD>(bytes.count()) : largest_call;
    DWORD moved = 0;
    // stxc-wait: io-backend synchronous write on an inherited handle; cancel ends it (CancelSynchronousIo)
    const BOOL done = ::WriteFile(handle_of(call.handle), bytes.data(), wanted, &moved, nullptr);
    Step result = finish(call, done, moved, false);
    if (result.kind == Step::Kind::bytes && result.count == 0) {
        // A write that took nothing and did not fail: nothing will change
        // by repeating it.
        result.kind = Step::Kind::failed;
    }
    leave(call);
    return result;
}

void cancel(Call& call) noexcept {
    __atomic_store_n(&call.cancelled, 1u, __ATOMIC_SEQ_CST);
    const HANDLE thread = handle_of(__atomic_load_n(&call.thread, __ATOMIC_SEQ_CST));
    if (thread == nullptr) return;
    // Ends when the call returns; a pipe's or file's call returns at the
    // first cancel that finds it.
    while (__atomic_load_n(&call.in_call, __ATOMIC_SEQ_CST) != 0) {
        static_cast<void>(::CancelSynchronousIo(thread));
        static_cast<void>(::SwitchToThread());
    }
}

// Through the run's ledger (managed_runtime.hpp), as on POSIX: not at all
// when a killed run's root closed it already.
void close_ledgered(const HANDLE handle) noexcept {
    if (!managed::ledger_closed(managed::LedgerKind::descriptor, static_cast<u64>(reinterpret_cast<uptr>(handle)))) {
        return;
    }
    static_cast<void>(::CloseHandle(handle));
}

void close_handle(Call& call) noexcept {
    if (call.handle != -1) close_ledgered(handle_of(call.handle));
    call.handle = -1;
}

void close(Call& call) noexcept {
    const HANDLE thread = handle_of(call.thread);
    if (thread != nullptr) close_ledgered(thread);
    call.thread = 0;
}

} // namespace stxlib::io::blocking
