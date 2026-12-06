// The I/O layer on Emscripten (src/hosted/io_backend.hpp;
// docs/dev/io_layer.md, section 4): no backend, by owner ruling (web I/O
// study, 2026-12-06). Nothing on the web needs the loop: GUI.Forms' browser
// host takes its input and files through the page and waits on futexes on
// its worker. A backend comes only when a streaming web feature is
// proposed; its completion-shaped edges (WebSocket callbacks) would then
// fit the core as producers (section 7). Loop::create fails with
// unsupported, so no other call here is reached.

#include "core/host_failure.hpp"
#include "core/io/io_state.hpp"
#include "hosted/io_backend.hpp"
#include "hosted/io_blocking.hpp"

namespace stxlib::io::backend {

namespace {

[[nodiscard]] ErrorRecord unsupported_record(const Operation operation) noexcept {
    const ErrorRecord result = host_failure::record(ErrorKind::unsupported, operation, HostCode::none);
    return result;
}

} // namespace

usize record_bytes(const u32 streams, const u32 listeners) noexcept {
    static_cast<void>(streams);
    static_cast<void>(listeners);
    return 0;
}

OperationStatus open(LoopState& loop) noexcept {
    static_cast<void>(loop);
    return OperationStatus::failure(unsupported_record("stxlib.io.create"));
}

void close(LoopState& loop) noexcept { static_cast<void>(loop); }

OperationResult<u32> wait(LoopState& loop, const bool block) noexcept {
    static_cast<void>(loop);
    static_cast<void>(block);
    return OperationResult<u32>::failure(unsupported_record("stxlib.io.wait"));
}

void wake(LoopState& loop) noexcept { static_cast<void>(loop); }

i64 wait_handle(const LoopState& loop) noexcept {
    static_cast<void>(loop);
    return -1;
}

OperationStatus attach(LoopState& loop, const u32 slot, const i64 handle, const HandleKind kind) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    static_cast<void>(handle);
    static_cast<void>(kind);
    return OperationStatus::failure(unsupported_record("stxlib.io.attach"));
}

ReadStep read(LoopState& loop, const u32 slot, Byte* const into, const usize room) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    static_cast<void>(into);
    static_cast<void>(room);
    ReadStep result;
    result.kind = ReadStep::Kind::failed;
    return result;
}

WriteStep write(LoopState& loop, const u32 slot, const Segment* const segments, const u32 count) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    static_cast<void>(segments);
    static_cast<void>(count);
    WriteStep result;
    result.kind = WriteStep::Kind::failed;
    return result;
}

Returned take_returned(LoopState& loop, const u32 slot) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    const Returned result;
    return result;
}

OperationStatus watch_job(LoopState& loop, const u32 slot, const u32 generation, const i64 job) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    static_cast<void>(generation);
    static_cast<void>(job);
    return OperationStatus::failure(unsupported_record("stxlib.io.watch_job"));
}

OperationStatus watch_process(LoopState& loop, const u32 slot, const u32 generation, const i64 process) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    static_cast<void>(generation);
    static_cast<void>(process);
    return OperationStatus::failure(unsupported_record("stxlib.io.watch_process"));
}

void forget_process(LoopState& loop, const u32 slot) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
}

void cancel(LoopState& loop, const u32 slot, const bool receive, const bool send) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    static_cast<void>(receive);
    static_cast<void>(send);
}

void close_handle(LoopState& loop, const u32 slot) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
}

OperationStatus listen(LoopState& loop, const u32 listener, const TextView name) noexcept {
    static_cast<void>(loop);
    static_cast<void>(listener);
    static_cast<void>(name);
    return OperationStatus::failure(unsupported_record("stxlib.io.listen_local"));
}

AcceptStep accept(LoopState& loop, const u32 listener) noexcept {
    static_cast<void>(loop);
    static_cast<void>(listener);
    AcceptStep result;
    result.kind = AcceptStep::Kind::failed;
    return result;
}

PeerCheck check_peer(LoopState& loop, const u32 listener, const i64 handle) noexcept {
    static_cast<void>(loop);
    static_cast<void>(listener);
    static_cast<void>(handle);
    const PeerCheck result;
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
    static_cast<void>(loop);
    static_cast<void>(listener);
}

OperationResult<i64> connect_local(const TextView name) noexcept {
    static_cast<void>(name);
    return OperationResult<i64>::failure(unsupported_record("stxlib.io.connect_local"));
}

OperationResult<HandlePair> open_pair(LoopState& loop) noexcept {
    static_cast<void>(loop);
    return OperationResult<HandlePair>::failure(unsupported_record("stxlib.io.open_pair"));
}

HandleKind local_kind() noexcept { return HandleKind::socket; }

void close_raw(LoopState& loop, const i64 handle, const HandleKind kind) noexcept {
    static_cast<void>(loop);
    static_cast<void>(handle);
    static_cast<void>(kind);
}

} // namespace stxlib::io::backend

namespace stxlib::io::blocking {

// A page has no inherited handles; Loop::create fails first, so these are
// never reached.
OperationStatus open(Call& call, const i64 handle) noexcept {
    call.handle = handle;
    return host_failure::failed(ErrorKind::unsupported, "stxlib.io.blocking_edge", HostCode::none);
}

OperationStatus bind_thread(Call& call) noexcept {
    static_cast<void>(call);
    return host_failure::failed(ErrorKind::unsupported, "stxlib.io.blocking_edge", HostCode::none);
}

Step read(Call& call, const MutableView<Byte> into) noexcept {
    static_cast<void>(call);
    static_cast<void>(into);
    const Step result;
    return result;
}

Step write(Call& call, const View<Byte> bytes) noexcept {
    static_cast<void>(call);
    static_cast<void>(bytes);
    const Step result;
    return result;
}

void cancel(Call& call) noexcept { __atomic_store_n(&call.cancelled, 1u, __ATOMIC_SEQ_CST); }

void close_handle(Call& call) noexcept { call.handle = -1; }

void close(Call& call) noexcept { static_cast<void>(call); }

} // namespace stxlib::io::blocking
