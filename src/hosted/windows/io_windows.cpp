// The I/O layer on Windows (src/hosted/io_backend.hpp; docs/dev/io_layer.md,
// section 4): an I/O completion port, zero-byte overlapped read probes and
// named pipes, after libuv's shape, with documented APIs only (ruling 2: no
// AFD). Host facts (Microsoft's documentation as published; unconfirmed at
// a pin; the probe test tests/io_windows_probe.cpp checks the first four on
// the Windows builder):
//   - a zero-byte overlapped ReadFile on a byte-mode named pipe, or a
//     zero-byte overlapped WSARecv on a TCP socket, completes when data
//     arrives and lends no buffer; at the pipe's end it fails with
//     ERROR_BROKEN_PIPE; on a socket the next recv tells data from the end;
//   - CancelIoEx on a pending operation completes it with
//     ERROR_OPERATION_ABORTED, and its packet is queued even after the
//     handle is closed: IOCP delivers one packet for every operation that
//     started (returned pending);
//   - with FILE_SKIP_COMPLETION_PORT_ON_SUCCESS set
//     (SetFileCompletionNotificationModes), an operation that succeeds at
//     once queues no packet;
//   - closing a server pipe instance (CloseHandle, no DisconnectNamedPipe)
//     leaves the bytes it wrote readable by the client, which then reads
//     ERROR_BROKEN_PIPE;
//   - GetOverlappedResult with bWait FALSE on a completed operation does
//     not wait and does not use the handle beyond reading the result;
//   - a handle can be associated with one completion port once, for its
//     life; packets here are told apart by their OVERLAPPED's record, so the
//     completion key is always 0 and a listener's instance keeps its
//     association when it becomes a stream;
//   - a job object associated with a port (SetInformationJobObject,
//     JobObjectAssociateCompletionPortInformation) posts its messages with
//     the key it was given, the message in the byte count and a process ID
//     in the OVERLAPPED pointer; delivery is not promised (Loop::watch_job).
//     A watched job's key names its stream's slot and generation and is
//     never 0, so it is told from the I/O packets and the wake before the
//     OVERLAPPED is read.
//
// Writes never come back short: the core waits for a writable edge after a
// short write, and IOCP has none, so a pipe write repeats until the whole
// segment is taken or pends, and a socket's remainder is sent overlapped.
//
// open_pair's name is the process id, the loop's address and a counter,
// made with FILE_FLAG_FIRST_PIPE_INSTANCE (never someone else's pipe) and
// one instance; the server checks GetNamedPipeClientProcessId is ours, so a
// process that raced in is refused.
//
// The user's own (section 4): every instance carries a protected DACL with
// one entry, GENERIC_ALL for the process token's user SID, built at open
// into the loop's record (no allocation). An accepted client is checked
// again (GetNamedPipeClientProcessId, its process token's user, EqualSid,
// and its mandatory integrity level), and connect_local checks its server
// the same way (GetNamedPipeServerProcessId), so a squatted name gets
// nothing: it can deny service, never read or write as us. A process of
// this user at another integrity level (an unelevated process and an
// elevated one) is another peer and is refused both ways, as POSIX refuses
// another effective uid or gid. A process whose token cannot be read counts
// as another user's.

#include "stxlib/capabilities.hpp"

#include "core/host_failure.hpp"
#include "core/io/io_state.hpp"
#include "core/managed_runtime.hpp"
#include "hosted/io_backend.hpp"

#include <cstdint>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>

namespace stxlib::io {

namespace {

constexpr ULONG entries_per_wait = 64;
// A pipe name's UTF-16 units, prefix and NUL included.
constexpr usize name_units = 256;

// A lent operation's record. The OVERLAPPED is first, so a packet's
// OVERLAPPED* is the record's address.
struct Pending final {
    OVERLAPPED overlapped;
    HANDLE handle;   // the handle the operation was issued on, for its result
    u32 token;
    u32 generation;  // the slot's generation when issued
    u8 lent;         // 1 from issue until the packet (or an immediate end)
    u8 done;         // the packet came and take_returned has not taken it
    DWORD bytes;
    DWORD error;     // 0 for success
};

struct TokenRecord final {
    Pending receive; // a listener's accept record too
    Pending send;
    HANDLE instance; // a listener's pipe instance waiting for a client
    u8 connected;    // the instance has a client
    u8 job_exited;   // a process of the watched job exited; take_returned has not said so
};

// The loop's own record, after the tokens': the handle accept handed out
// last (already associated with the port), and open_pair's counter.
// A token user's SID, read into fixed room (TOKEN_USER and the SID it
// points into), and its integrity label the same way.
constexpr usize user_bytes = sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE;
constexpr usize label_bytes = sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE;
constexpr usize acl_bytes = sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE;

struct LoopRecord final {
    HANDLE accepted;
    u64 pair_counter;
    SECURITY_ATTRIBUTES attributes;
    SECURITY_DESCRIPTOR descriptor;
    alignas(8) Byte user[user_bytes];
    alignas(8) Byte acl[acl_bytes];
    DWORD integrity; // this process's mandatory integrity level, read with user
};

// A watched job's completion key: the slot plus one (never 0) and the
// generation above it.
static_assert(sizeof(ULONG_PTR) == sizeof(u64), "stxlib::io: job keys need a 64-bit completion key");
constexpr u32 job_key_generation_shift = 32;

[[nodiscard]] ULONG_PTR job_key(const u32 slot, const u32 generation) noexcept {
    const u64 key = (static_cast<u64>(generation) << job_key_generation_shift) | (static_cast<u64>(slot) + 1);
    const ULONG_PTR result = static_cast<ULONG_PTR>(key);
    return result;
}

ForeignCode error_code(const DWORD error) noexcept {
    const ForeignCode result = ForeignCode::of(ForeignFamily::windows_last_error, static_cast<i64>(error));
    return result;
}

HANDLE handle_of(const i64 value) noexcept {
    const HANDLE result = reinterpret_cast<HANDLE>(static_cast<intptr_t>(value));
    return result;
}

SOCKET socket_of(const i64 value) noexcept { return static_cast<SOCKET>(value); }

i64 value_of(const HANDLE handle) noexcept { return static_cast<i64>(reinterpret_cast<intptr_t>(handle)); }

HANDLE port_of(const LoopState& loop) noexcept { return handle_of(loop.poller.handle); }

TokenRecord& token_record(LoopState& loop, const u32 token) noexcept {
    TokenRecord* const records = reinterpret_cast<TokenRecord*>(loop.backend_records);
    return records[token];
}

LoopRecord& loop_record(LoopState& loop) noexcept {
    Byte* const at = loop.backend_records + static_cast<usize>(loop.tokens) * sizeof(TokenRecord);
    return *reinterpret_cast<LoopRecord*>(at);
}

wchar_t* listener_name(LoopState& loop, const u32 listener) noexcept {
    Byte* const at = loop.backend_records + static_cast<usize>(loop.tokens) * sizeof(TokenRecord) + sizeof(LoopRecord);
    wchar_t* const result = reinterpret_cast<wchar_t*>(at) + static_cast<usize>(listener) * name_units;
    return result;
}

u32 generation_of(const LoopState& loop, const u32 token) noexcept {
    const u32 streams = loop.limits.streams;
    const u32 result = token < streams ? loop.streams[token].generation : loop.listeners[token - streams].generation;
    return result;
}

// Ready a record for an operation on handle.
void issue(LoopState& loop, Pending& pending, const HANDLE handle, const u32 token) noexcept {
    std::memset(&pending.overlapped, 0, sizeof pending.overlapped);
    pending.handle = handle;
    pending.token = token;
    pending.generation = generation_of(loop, token);
    pending.lent = 1;
    pending.done = 0;
    pending.bytes = 0;
    pending.error = 0;
}

// An operation that ended at once queues no packet (skip mode): its record
// is not lent.
[[nodiscard]] DWORD immediate_bytes(Pending& pending) noexcept {
    DWORD bytes = 0;
    static_cast<void>(::GetOverlappedResult(pending.handle, &pending.overlapped, &bytes, FALSE));
    pending.lent = 0;
    return bytes;
}

// A probe that succeeded at once: the record comes back as if by packet, so
// the core's machine sees one shape (probe_lent, then lent_completed).
void complete_now(LoopState& loop, Pending& pending, const u32 slot) noexcept {
    pending.lent = 0;
    pending.done = 1;
    pending.bytes = 0;
    pending.error = 0;
    loop.returned[mask_word(slot)] |= mask_bit(slot);
}

[[nodiscard]] bool means_peer_end(const DWORD error) noexcept {
    const bool result = error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA || error == ERROR_PIPE_NOT_CONNECTED ||
                        error == ERROR_HANDLE_EOF || error == ERROR_NETNAME_DELETED ||
                        error == ERROR_CONNECTION_ABORTED || error == static_cast<DWORD>(WSAECONNRESET) ||
                        error == static_cast<DWORD>(WSAECONNABORTED) || error == static_cast<DWORD>(WSAESHUTDOWN);
    return result;
}

// The run's ledger (managed_runtime.hpp), as io_posix keeps it: every
// handle this module opens is recorded on a ManagedThread, in the same
// critical step as the host's open (the caller's CriticalScope), and every
// close asks first, since a killed run's root may have closed it already.
// `made` is the host's result, `failed` its failure value: the handle, or
// `failed` with the last error ERROR_TOO_MANY_OPEN_FILES when the ledger
// was full (the handle then closed unrecorded).
[[nodiscard]] HANDLE recorded(const HANDLE made, const HANDLE failed) noexcept {
    if (made == failed) return made;
    if (managed::ledger_opened(managed::LedgerKind::descriptor, static_cast<u64>(reinterpret_cast<uptr>(made)))) {
        return made;
    }
    static_cast<void>(::CloseHandle(made));
    ::SetLastError(ERROR_TOO_MANY_OPEN_FILES);
    return failed;
}

// The failure kind of an open: limit_exceeded for a full table.
[[nodiscard]] ErrorKind open_failure_kind(const DWORD error) noexcept {
    const ErrorKind result = error == ERROR_TOO_MANY_OPEN_FILES ? ErrorKind::limit_exceeded : ErrorKind::foreign_failure;
    return result;
}

void close_ledgered(const HANDLE handle) noexcept {
    if (!managed::ledger_closed(managed::LedgerKind::descriptor, static_cast<u64>(reinterpret_cast<uptr>(handle)))) {
        return;
    }
    static_cast<void>(::CloseHandle(handle));
}

void close_kind(const i64 handle, const HandleKind kind) noexcept {
    if (kind == HandleKind::socket) {
        if (!managed::ledger_closed(managed::LedgerKind::socket, static_cast<u64>(handle))) return;
        static_cast<void>(::closesocket(socket_of(handle)));
    } else {
        close_ledgered(handle_of(handle));
    }
}

// "\\.\pipe\" and name as UTF-16 into units[0, name_units), NUL-terminated,
// or false when it does not fit, is empty, is not UTF-8 or starts with a
// backslash (a backslash inside it is the pipe namespace's own character,
// as in "<id>\in"). A name that already starts with "\\.\pipe\" is
// taken without it.
[[nodiscard]] bool pipe_name(const TextView given, wchar_t* const units) noexcept {
    const wchar_t prefix[] = L"\\\\.\\pipe\\";
    const usize prefix_units = sizeof(prefix) / sizeof(prefix[0]) - 1;
    const char narrow_prefix[] = "\\\\.\\pipe\\";
    const usize narrow_units = sizeof(narrow_prefix) - 1;
    const char* data = given.data();
    usize count = given.count();
    if (count > narrow_units && std::memcmp(data, narrow_prefix, narrow_units) == 0) {
        data += narrow_units;
        count -= narrow_units;
    }
    if (count == 0 || count > 200) return false;
    if (data[0] == '\\') return false;
    if (std::memchr(data, 0, count) != nullptr) return false;
    std::memcpy(units, prefix, prefix_units * sizeof(wchar_t));
    const int room = static_cast<int>(name_units - prefix_units - 1);
    const int made = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(count),
                                           units + prefix_units, room);
    if (made <= 0) return false;
    units[prefix_units + static_cast<usize>(made)] = 0;
    return true;
}

// Who a process runs as: its token's user SID (pointing into the caller's
// room of user_bytes) and its mandatory integrity level (the label SID's
// last sub-authority: untrusted, low, medium, high, system).
struct TokenIdentity final {
    PSID user{nullptr};
    DWORD integrity{0};
};

// process's identity into room and identity, or false when its token, its
// user or its label cannot be read.
[[nodiscard]] bool token_identity(const HANDLE process, Byte* const room, TokenIdentity& identity) noexcept {
    HANDLE token = nullptr;
    if (::OpenProcessToken(process, TOKEN_QUERY, &token) == FALSE) return false;
    alignas(8) Byte label[label_bytes];
    DWORD length = 0;
    const BOOL user_read = ::GetTokenInformation(token, TokenUser, room, static_cast<DWORD>(user_bytes), &length);
    const BOOL label_read =
        ::GetTokenInformation(token, TokenIntegrityLevel, label, static_cast<DWORD>(label_bytes), &length);
    static_cast<void>(::CloseHandle(token));
    if (user_read == FALSE || label_read == FALSE) return false;
    const PSID level = (*reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label)).Label.Sid;
    const UCHAR parts = *::GetSidSubAuthorityCount(level);
    if (parts == 0) return false;
    identity.user = (*reinterpret_cast<TOKEN_USER*>(room)).User.Sid;
    identity.integrity = *::GetSidSubAuthority(level, static_cast<DWORD>(parts - 1));
    return true;
}

// How process id compares with own: the same user at the same integrity
// level, another user, the same user at another level, or unknown when its
// token cannot be read (refused like another user).
[[nodiscard]] backend::PeerCheck::Verdict compare_peer(const ULONG process_id, const TokenIdentity& own) noexcept {
    if (process_id == ::GetCurrentProcessId()) return backend::judge_peer(true, true, own.integrity, own.integrity);
    const HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (process == nullptr) return backend::judge_peer(false, false, own.integrity, 0);
    alignas(8) Byte room[user_bytes];
    TokenIdentity peer;
    const bool read = token_identity(process, room, peer);
    static_cast<void>(::CloseHandle(process));
    const bool same_user = read && ::EqualSid(peer.user, own.user) != FALSE;
    const backend::PeerCheck::Verdict result = backend::judge_peer(read, same_user, own.integrity, peer.integrity);
    return result;
}

// This process's identity as the loop recorded it at open.
[[nodiscard]] TokenIdentity loop_identity(LoopRecord& own) noexcept {
    TokenIdentity result;
    result.user = (*reinterpret_cast<TOKEN_USER*>(own.user)).User.Sid;
    result.integrity = own.integrity;
    return result;
}

// The protected one-entry DACL (GENERIC_ALL for this process's user) in the
// loop's record; 0 or the host's error.
[[nodiscard]] DWORD build_security(LoopRecord& own) noexcept {
    TokenIdentity identity;
    if (!token_identity(::GetCurrentProcess(), own.user, identity)) return ::GetLastError();
    own.integrity = identity.integrity;
    const PSID user = identity.user;
    ACL* const acl = reinterpret_cast<ACL*>(own.acl);
    if (::InitializeAcl(acl, static_cast<DWORD>(acl_bytes), ACL_REVISION) == FALSE ||
        ::AddAccessAllowedAce(acl, ACL_REVISION, GENERIC_ALL, user) == FALSE ||
        ::InitializeSecurityDescriptor(&own.descriptor, SECURITY_DESCRIPTOR_REVISION) == FALSE ||
        ::SetSecurityDescriptorDacl(&own.descriptor, TRUE, acl, FALSE) == FALSE ||
        ::SetSecurityDescriptorControl(&own.descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED) == FALSE) {
        return ::GetLastError();
    }
    own.attributes.nLength = sizeof own.attributes;
    own.attributes.lpSecurityDescriptor = &own.descriptor;
    own.attributes.bInheritHandle = FALSE;
    return 0;
}

// A server instance, overlapped, byte mode, local clients only, this
// user's only.
[[nodiscard]] HANDLE pipe_instance(LoopRecord& own, const wchar_t* const name, const bool first,
                                   const DWORD instances) noexcept {
    const DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
    const DWORD pipe_mode = PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;
    const managed::CriticalScope step;
    const HANDLE result = recorded(
        ::CreateNamedPipeW(name, open_mode, pipe_mode, instances, 64 * 1024, 64 * 1024, 0, &own.attributes),
        INVALID_HANDLE_VALUE);
    return result;
}

// A watched job's message: an exit marks its stream returned with
// job_exited, unless the stream it named has gone (counted as stale). Other
// messages (a new process, a limit) are not the loop's.
void note_job_message(LoopState& loop, const ULONG_PTR key, const DWORD message) noexcept {
    if (message != JOB_OBJECT_MSG_EXIT_PROCESS && message != JOB_OBJECT_MSG_ABNORMAL_EXIT_PROCESS) return;
    const u64 value = static_cast<u64>(key);
    const u64 slot_plus_one = value & 0xffffffffu;
    const u32 generation = static_cast<u32>(value >> job_key_generation_shift);
    if (slot_plus_one == 0 || slot_plus_one > loop.limits.streams) {
        loop.counters.stale_completions += 1;
        return;
    }
    const u32 slot = static_cast<u32>(slot_plus_one - 1);
    if (loop.streams[slot].generation != generation) {
        loop.counters.stale_completions += 1;
        return;
    }
    token_record(loop, slot).job_exited = 1;
    loop.returned[mask_word(slot)] |= mask_bit(slot);
}

// Associates handle with the port in skip mode; 0 or the host's error.
[[nodiscard]] DWORD associate(const LoopState& loop, const HANDLE handle) noexcept {
    if (::CreateIoCompletionPort(handle, port_of(loop), 0, 0) == nullptr) return ::GetLastError();
    if (::SetFileCompletionNotificationModes(handle, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS |
                                                         FILE_SKIP_SET_EVENT_ON_HANDLE) == FALSE) {
        return ::GetLastError();
    }
    return 0;
}

} // namespace

namespace backend {

usize record_bytes(const u32 streams, const u32 listeners) noexcept {
    const usize tokens = static_cast<usize>(streams) + listeners;
    const usize result = tokens * sizeof(TokenRecord) + sizeof(LoopRecord) +
                         static_cast<usize>(listeners) * name_units * sizeof(wchar_t);
    return result;
}

OperationStatus open(LoopState& loop) noexcept {
    const managed::CriticalScope step;
    const HANDLE port = recorded(::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1), nullptr);
    if (port == nullptr) {
        const DWORD error = ::GetLastError();
        return host_failure::failed(open_failure_kind(error), "stxlib.io.create", HostCode::none, error_code(error));
    }
    const DWORD error = build_security(loop_record(loop));
    if (error != 0) {
        close_ledgered(port);
        return host_failure::failed(ErrorKind::foreign_failure, "stxlib.io.create", HostCode::none, error_code(error));
    }
    loop.poller.handle = value_of(port);
    return OperationStatus::success();
}

void close(LoopState& loop) noexcept {
    const HANDLE port = port_of(loop);
    loop.poller.handle = -1;
    if (port != nullptr) close_ledgered(port);
}

OperationResult<u32> wait(LoopState& loop, const bool block) noexcept {
    OVERLAPPED_ENTRY entries[entries_per_wait];
    ULONG count = 0;
    if (::GetQueuedCompletionStatusEx(port_of(loop), entries, entries_per_wait, &count, block ? INFINITE : 0,
                                      FALSE) == FALSE) {
        const DWORD error = ::GetLastError();
        if (error == WAIT_TIMEOUT) return OperationResult<u32>::success(0);
        return OperationResult<u32>::failure(
            host_failure::record(ErrorKind::foreign_failure, "stxlib.io.wait", HostCode::none, error_code(error)));
    }
    const u32 streams = loop.limits.streams;
    for (ULONG index = 0; index < count; ++index) {
        if (entries[index].lpCompletionKey != 0) {
            note_job_message(loop, entries[index].lpCompletionKey, entries[index].dwNumberOfBytesTransferred);
            continue;
        }
        OVERLAPPED* const overlapped = entries[index].lpOverlapped;
        if (overlapped == nullptr) continue; // the wake
        Pending& pending = *reinterpret_cast<Pending*>(overlapped);
        if (pending.lent == 0 || pending.token >= loop.tokens ||
            pending.generation != generation_of(loop, pending.token)) {
            loop.counters.stale_completions += 1;
            continue;
        }
        DWORD bytes = 0;
        const BOOL succeeded = ::GetOverlappedResult(pending.handle, &pending.overlapped, &bytes, FALSE);
        pending.bytes = bytes;
        pending.error = succeeded != FALSE ? 0 : ::GetLastError();
        pending.lent = 0;
        pending.done = 1;
        if (pending.token < streams) {
            loop.returned[mask_word(pending.token)] |= mask_bit(pending.token);
        } else {
            loop.listener_returned |= static_cast<u64>(1) << (pending.token - streams);
        }
    }
    return OperationResult<u32>::success(static_cast<u32>(count));
}

void wake(LoopState& loop) noexcept { static_cast<void>(::PostQueuedCompletionStatus(port_of(loop), 0, 0, nullptr)); }

i64 wait_handle(const LoopState& loop) noexcept {
    static_cast<void>(loop);
    return -1;
}

OperationStatus attach(LoopState& loop, const u32 slot, const i64 handle, const HandleKind kind) noexcept {
    const Operation operation = "stxlib.io.attach";
    LoopRecord& own = loop_record(loop);
    const HANDLE host = handle_of(handle);
    if (own.accepted != nullptr && own.accepted == host) {
        // A listener's instance: associated when it was made.
        own.accepted = nullptr;
    } else {
        if (kind == HandleKind::socket) {
            u_long non_blocking = 1;
            if (::ioctlsocket(socket_of(handle), FIONBIO, &non_blocking) != 0) {
                const DWORD error = static_cast<DWORD>(::WSAGetLastError());
                close_kind(handle, kind);
                return host_failure::failed(ErrorKind::foreign_failure, operation, HostCode::none, error_code(error));
            }
        }
        const DWORD error = associate(loop, host);
        if (error != 0) {
            close_kind(handle, kind);
            return host_failure::failed(ErrorKind::foreign_failure, operation, HostCode::none, error_code(error));
        }
    }
    TokenRecord& record = token_record(loop, slot);
    record.receive.lent = 0;
    record.receive.done = 0;
    record.send.lent = 0;
    record.send.done = 0;
    record.job_exited = 0;
    return OperationStatus::success();
}

ReadStep read(LoopState& loop, const u32 slot, Byte* const into, const usize room) noexcept {
    const StreamRecord& stream = loop.streams[slot];
    Pending& pending = token_record(loop, slot).receive;
    ReadStep result;
    if (stream.kind == HandleKind::socket) {
        const SOCKET socket = socket_of(stream.handle);
        const int asked = room < 0x40000000 ? static_cast<int>(room) : 0x40000000;
        const int got = ::recv(socket, reinterpret_cast<char*>(into), asked, 0);
        if (got > 0) {
            result.kind = ReadStep::Kind::bytes;
            result.count = static_cast<usize>(got);
            return result;
        }
        if (got == 0) {
            result.kind = ReadStep::Kind::ended;
            return result;
        }
        const int error = ::WSAGetLastError();
        if (error != WSAEWOULDBLOCK) {
            result.kind = ReadStep::Kind::failed;
            result.code = error_code(static_cast<DWORD>(error));
            return result;
        }
        // The probe: a zero-byte overlapped receive lends no buffer.
        WSABUF buffer{0, reinterpret_cast<char*>(into)};
        DWORD flags = 0;
        issue(loop, pending, handle_of(stream.handle), slot);
        if (::WSARecv(socket, &buffer, 1, nullptr, &flags, &pending.overlapped, nullptr) == 0) {
            complete_now(loop, pending, slot);
            result.kind = ReadStep::Kind::probe_lent;
            return result;
        }
        const int issued = ::WSAGetLastError();
        if (issued == WSA_IO_PENDING) {
            result.kind = ReadStep::Kind::probe_lent;
            return result;
        }
        pending.lent = 0;
        result.kind = means_peer_end(static_cast<DWORD>(issued)) ? ReadStep::Kind::ended : ReadStep::Kind::failed;
        result.code = error_code(static_cast<DWORD>(issued));
        return result;
    }
    const HANDLE pipe = handle_of(stream.handle);
    DWORD available = 0;
    if (::PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) == FALSE) {
        const DWORD error = ::GetLastError();
        result.kind = means_peer_end(error) ? ReadStep::Kind::ended : ReadStep::Kind::failed;
        result.code = error_code(error);
        return result;
    }
    usize wanted = room < 0x40000000 ? room : 0x40000000;
    if (available < wanted) wanted = available;
    const DWORD asked = static_cast<DWORD>(wanted);
    issue(loop, pending, pipe, slot);
    if (::ReadFile(pipe, into, asked, nullptr, &pending.overlapped) != FALSE) {
        if (asked == 0) {
            complete_now(loop, pending, slot);
            result.kind = ReadStep::Kind::probe_lent;
            return result;
        }
        result.kind = ReadStep::Kind::bytes;
        result.count = immediate_bytes(pending);
        return result;
    }
    const DWORD error = ::GetLastError();
    if (error == ERROR_IO_PENDING) {
        result.kind = asked == 0 ? ReadStep::Kind::probe_lent : ReadStep::Kind::read_lent;
        return result;
    }
    pending.lent = 0;
    result.kind = means_peer_end(error) ? ReadStep::Kind::ended : ReadStep::Kind::failed;
    result.code = error_code(error);
    return result;
}

WriteStep write(LoopState& loop, const u32 slot, const Segment* const segments, const u32 count) noexcept {
    const StreamRecord& stream = loop.streams[slot];
    Pending& pending = token_record(loop, slot).send;
    WriteStep result;
    usize taken = 0;
    if (stream.kind == HandleKind::pipe) {
        // A pipe write takes one buffer: segment by segment.
        const HANDLE pipe = handle_of(stream.handle);
        for (u32 index = 0; index < count; ++index) {
            usize done = 0;
            while (done < segments[index].count) {
                const usize rest = segments[index].count - done;
                const DWORD asked = rest < 0x40000000 ? static_cast<DWORD>(rest) : 0x40000000;
                issue(loop, pending, pipe, slot);
                if (::WriteFile(pipe, segments[index].bytes + done, asked, nullptr, &pending.overlapped) != FALSE) {
                    const DWORD wrote = immediate_bytes(pending);
                    done += wrote;
                    taken += wrote;
                    if (wrote == 0) break;
                    continue;
                }
                const DWORD error = ::GetLastError();
                if (error == ERROR_IO_PENDING) {
                    result.kind = WriteStep::Kind::write_lent;
                    result.count = taken;
                    return result;
                }
                pending.lent = 0;
                result.kind = means_peer_end(error) ? WriteStep::Kind::peer_gone : WriteStep::Kind::failed;
                result.count = taken;
                result.code = error_code(error);
                return result;
            }
        }
        result.kind = WriteStep::Kind::wrote;
        result.count = taken;
        return result;
    }
    const SOCKET socket = socket_of(stream.handle);
    WSABUF buffers[maximum_lanes];
    usize offered = 0;
    const u32 used = count < maximum_lanes ? count : maximum_lanes;
    for (u32 index = 0; index < used; ++index) {
        buffers[index].len = static_cast<ULONG>(segments[index].count);
        buffers[index].buf = reinterpret_cast<char*>(const_cast<Byte*>(segments[index].bytes));
        offered += segments[index].count;
    }
    DWORD sent = 0;
    if (::WSASend(socket, buffers, used, &sent, 0, nullptr, nullptr) != 0) {
        const int error = ::WSAGetLastError();
        if (error != WSAEWOULDBLOCK) {
            const bool gone = means_peer_end(static_cast<DWORD>(error));
            result.kind = gone ? WriteStep::Kind::peer_gone : WriteStep::Kind::failed;
            result.code = error_code(static_cast<DWORD>(error));
            return result;
        }
        sent = 0;
    }
    taken = sent;
    if (taken == offered) {
        result.kind = WriteStep::Kind::wrote;
        result.count = taken;
        return result;
    }
    // The remainder goes overlapped: the buffers past what was taken.
    u32 first = 0;
    usize skip = taken;
    while (first < used && skip >= buffers[first].len) {
        skip -= buffers[first].len;
        first += 1;
    }
    buffers[first].buf += skip;
    buffers[first].len -= static_cast<ULONG>(skip);
    issue(loop, pending, handle_of(stream.handle), slot);
    if (::WSASend(socket, buffers + first, used - first, nullptr, 0, &pending.overlapped, nullptr) == 0) {
        taken += immediate_bytes(pending);
        result.kind = WriteStep::Kind::wrote;
        result.count = taken;
        return result;
    }
    const int error = ::WSAGetLastError();
    if (error == WSA_IO_PENDING) {
        result.kind = WriteStep::Kind::write_lent;
        result.count = taken;
        return result;
    }
    pending.lent = 0;
    result.kind = means_peer_end(static_cast<DWORD>(error)) ? WriteStep::Kind::peer_gone : WriteStep::Kind::failed;
    result.count = taken;
    result.code = error_code(static_cast<DWORD>(error));
    return result;
}

Returned take_returned(LoopState& loop, const u32 slot) noexcept {
    TokenRecord& record = token_record(loop, slot);
    Returned result;
    if (record.receive.done != 0) {
        record.receive.done = 0;
        const DWORD error = record.receive.error;
        result.receive = true;
        result.receive_count = record.receive.bytes;
        result.receive_cancelled = error == ERROR_OPERATION_ABORTED;
        result.receive_ended = means_peer_end(error);
        if (error != 0 && !result.receive_ended) result.receive_code = error_code(error);
    }
    if (record.send.done != 0) {
        record.send.done = 0;
        const DWORD error = record.send.error;
        result.send = true;
        result.send_count = record.send.bytes;
        result.send_cancelled = error == ERROR_OPERATION_ABORTED;
        result.send_peer_gone = means_peer_end(error);
        if (error != 0 && !result.send_peer_gone) result.send_code = error_code(error);
    }
    if (record.job_exited != 0) {
        record.job_exited = 0;
        result.job_exited = true;
    }
    return result;
}

OperationStatus watch_job(LoopState& loop, const u32 slot, const u32 generation, const i64 job) noexcept {
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT association{};
    association.CompletionKey = reinterpret_cast<PVOID>(job_key(slot, generation));
    association.CompletionPort = port_of(loop);
    if (::SetInformationJobObject(handle_of(job), JobObjectAssociateCompletionPortInformation, &association,
                                  sizeof(association)) == FALSE) {
        return host_failure::failed(ErrorKind::foreign_failure, "stxlib.io.watch_job", HostCode::none,
                                    error_code(::GetLastError()));
    }
    return OperationStatus::success();
}

OperationStatus watch_process(LoopState& loop, const u32 slot, const u32 generation, const i64 process) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
    static_cast<void>(generation);
    static_cast<void>(process);
    return OperationStatus::failure(host_failure::record(ErrorKind::unsupported, "stxlib.io.watch_process", HostCode::none));
}

void forget_process(LoopState& loop, const u32 slot) noexcept {
    static_cast<void>(loop);
    static_cast<void>(slot);
}

void cancel(LoopState& loop, const u32 slot, const bool receive, const bool send) noexcept {
    TokenRecord& record = token_record(loop, slot);
    // ERROR_NOT_FOUND: the operation already ended and its packet is queued.
    if (receive && record.receive.lent != 0) {
        static_cast<void>(::CancelIoEx(record.receive.handle, &record.receive.overlapped));
    }
    if (send && record.send.lent != 0) static_cast<void>(::CancelIoEx(record.send.handle, &record.send.overlapped));
}

void close_handle(LoopState& loop, const u32 slot) noexcept {
    const StreamRecord& stream = loop.streams[slot];
    if (stream.handle == -1) return;
    // A server instance is closed, not disconnected: the client still reads
    // what was written, then the end.
    close_kind(stream.handle, stream.kind);
}

OperationStatus listen(LoopState& loop, const u32 listener, const TextView name) noexcept {
    const Operation operation = "stxlib.io.listen_local";
    wchar_t* const units = listener_name(loop, listener);
    if (!pipe_name(name, units)) {
        return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_value);
    }
    const HANDLE instance = pipe_instance(loop_record(loop), units, true, PIPE_UNLIMITED_INSTANCES);
    if (instance == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        const bool taken = error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY;
        return host_failure::failed(taken ? ErrorKind::limit_exceeded : open_failure_kind(error), operation,
                                    taken ? HostCode::busy : HostCode::none, error_code(error));
    }
    const DWORD error = associate(loop, instance);
    if (error != 0) {
        close_ledgered(instance);
        return host_failure::failed(ErrorKind::foreign_failure, operation, HostCode::none, error_code(error));
    }
    TokenRecord& record = token_record(loop, loop.limits.streams + listener);
    record.instance = instance;
    record.connected = 0;
    record.receive.lent = 0;
    record.receive.done = 0;
    loop.listeners[listener].handle = value_of(instance);
    return OperationStatus::success();
}

AcceptStep accept(LoopState& loop, const u32 listener) noexcept {
    const u32 token = loop.limits.streams + listener;
    TokenRecord& record = token_record(loop, token);
    AcceptStep result;
    if (record.connected != 0) {
        result.kind = AcceptStep::Kind::accepted;
        result.handle = value_of(record.instance);
        loop_record(loop).accepted = record.instance;
        record.instance = nullptr;
        record.connected = 0;
        return result;
    }
    if (record.instance == nullptr) {
        const HANDLE instance =
            pipe_instance(loop_record(loop), listener_name(loop, listener), false, PIPE_UNLIMITED_INSTANCES);
        if (instance == INVALID_HANDLE_VALUE) {
            result.kind = AcceptStep::Kind::failed;
            result.code = error_code(::GetLastError());
            return result;
        }
        const DWORD error = associate(loop, instance);
        if (error != 0) {
            close_ledgered(instance);
            result.kind = AcceptStep::Kind::failed;
            result.code = error_code(error);
            return result;
        }
        record.instance = instance;
        loop.listeners[listener].handle = value_of(instance);
    }
    issue(loop, record.receive, record.instance, token);
    const BOOL connected = ::ConnectNamedPipe(record.instance, &record.receive.overlapped);
    const DWORD error = connected != FALSE ? ERROR_PIPE_CONNECTED : ::GetLastError();
    if (error == ERROR_IO_PENDING) {
        result.kind = AcceptStep::Kind::accept_lent;
        return result;
    }
    record.receive.lent = 0;
    if (error == ERROR_PIPE_CONNECTED || error == ERROR_NO_DATA) {
        // A client came first (ERROR_NO_DATA: and left already; the stream
        // it becomes ends at once).
        result.kind = AcceptStep::Kind::accepted;
        result.handle = value_of(record.instance);
        loop_record(loop).accepted = record.instance;
        record.instance = nullptr;
        return result;
    }
    result.kind = AcceptStep::Kind::failed;
    result.code = error_code(error);
    return result;
}

AcceptReturned take_accept_returned(LoopState& loop, const u32 listener) noexcept {
    TokenRecord& record = token_record(loop, loop.limits.streams + listener);
    AcceptReturned result;
    if (record.receive.done == 0) return result;
    record.receive.done = 0;
    const DWORD error = record.receive.error;
    result.cancelled = error == ERROR_OPERATION_ABORTED;
    result.connected =
        error == 0 || error == ERROR_PIPE_CONNECTED || error == ERROR_NO_DATA || error == ERROR_BROKEN_PIPE;
    if (!result.connected) result.code = error_code(error);
    if (result.connected) record.connected = 1;
    return result;
}

PeerCheck check_peer(LoopState& loop, const u32 listener, const i64 handle) noexcept {
    static_cast<void>(listener);
    PeerCheck result;
    ULONG process = 0;
    if (::GetNamedPipeClientProcessId(handle_of(handle), &process) == FALSE) return result;
    result.process = static_cast<i64>(process);
    result.verdict = compare_peer(process, loop_identity(loop_record(loop)));
    return result;
}

void cancel_accept(LoopState& loop, const u32 listener) noexcept {
    TokenRecord& record = token_record(loop, loop.limits.streams + listener);
    if (record.receive.lent != 0) static_cast<void>(::CancelIoEx(record.receive.handle, &record.receive.overlapped));
}

void close_listener(LoopState& loop, const u32 listener) noexcept {
    TokenRecord& record = token_record(loop, loop.limits.streams + listener);
    const HANDLE instance = record.instance;
    record.instance = nullptr;
    record.connected = 0;
    loop.listeners[listener].handle = -1;
    if (instance != nullptr) close_ledgered(instance);
}

OperationResult<i64> connect_local(const TextView name) noexcept {
    const Operation operation = "stxlib.io.connect_local";
    wchar_t units[name_units];
    if (!pipe_name(name, units)) {
        return OperationResult<i64>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_value));
    }
    // SECURITY_IDENTIFICATION: the server may learn who we are, never act
    // as us.
    const DWORD flags = FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION;
    const managed::CriticalScope step;
    const HANDLE client = recorded(
        ::CreateFileW(units, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, flags, nullptr),
        INVALID_HANDLE_VALUE);
    if (client == INVALID_HANDLE_VALUE) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_PIPE_BUSY) {
            return OperationResult<i64>::failure(
                host_failure::record(ErrorKind::limit_exceeded, operation, HostCode::busy, error_code(error)));
        }
        return OperationResult<i64>::failure(
            host_failure::record(open_failure_kind(error), operation, HostCode::none, error_code(error)));
    }
    // The user's own: a server of another user (a squatter), or of this
    // user at another integrity level, hears nothing.
    alignas(8) Byte room[user_bytes];
    TokenIdentity own;
    ULONG server = 0;
    if (!token_identity(::GetCurrentProcess(), room, own) || ::GetNamedPipeServerProcessId(client, &server) == FALSE ||
        compare_peer(server, own) != PeerCheck::Verdict::same_identity) {
        close_ledgered(client);
        return OperationResult<i64>::failure(
            host_failure::record(ErrorKind::permission_denied, operation, HostCode::none));
    }
    return OperationResult<i64>::success(value_of(client));
}

OperationResult<HandlePair> open_pair(LoopState& loop) noexcept {
    const Operation operation = "stxlib.io.open_pair";
    LoopRecord& own = loop_record(loop);
    constexpr u32 attempts = 8;
    for (u32 attempt = 0; attempt < attempts; ++attempt) {
        // \\.\pipe\stxlib-io-<pid>-<loop>-<counter>, in hexadecimal.
        wchar_t units[name_units];
        const wchar_t prefix[] = L"\\\\.\\pipe\\stxlib-io";
        usize at = sizeof(prefix) / sizeof(prefix[0]) - 1;
        std::memcpy(units, prefix, at * sizeof(wchar_t));
        own.pair_counter += 1;
        const u64 parts[3] = {static_cast<u64>(::GetCurrentProcessId()),
                              static_cast<u64>(reinterpret_cast<uintptr_t>(&loop)), own.pair_counter};
        for (const u64 part : parts) {
            units[at] = L'-';
            at += 1;
            for (int shift = 60; shift >= 0; shift -= 4) {
                const u32 digit = static_cast<u32>((part >> shift) & 0xf);
                units[at] = static_cast<wchar_t>(digit < 10 ? L'0' + digit : L'a' + (digit - 10));
                at += 1;
            }
        }
        units[at] = 0;
        const HANDLE server = pipe_instance(own, units, true, 1);
        if (server == INVALID_HANDLE_VALUE) {
            const DWORD error = ::GetLastError();
            if (error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY) continue;
            return OperationResult<HandlePair>::failure(
                host_failure::record(open_failure_kind(error), operation, HostCode::none, error_code(error)));
        }
        HANDLE client = INVALID_HANDLE_VALUE;
        {
            const managed::CriticalScope step;
            client = recorded(::CreateFileW(units, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                                            nullptr),
                              INVALID_HANDLE_VALUE);
        }
        if (client == INVALID_HANDLE_VALUE) {
            const DWORD error = ::GetLastError();
            close_ledgered(server);
            return OperationResult<HandlePair>::failure(
                host_failure::record(open_failure_kind(error), operation, HostCode::none, error_code(error)));
        }
        // The client is connected already, so the server's connect answers
        // ERROR_PIPE_CONNECTED at once and lends nothing.
        OVERLAPPED overlapped;
        std::memset(&overlapped, 0, sizeof overlapped);
        const BOOL connected = ::ConnectNamedPipe(server, &overlapped);
        const DWORD error = connected != FALSE ? ERROR_PIPE_CONNECTED : ::GetLastError();
        ULONG client_process = 0;
        const bool ours = ::GetNamedPipeClientProcessId(server, &client_process) != FALSE &&
                          client_process == ::GetCurrentProcessId();
        if (error == ERROR_PIPE_CONNECTED && ours) {
            const HandlePair result{value_of(server), value_of(client)};
            return OperationResult<HandlePair>::success(result);
        }
        if (error == ERROR_IO_PENDING) {
            // Unreachable while the client above is connected: the record is
            // on this stack, so its end is waited for before it goes.
            static_cast<void>(::CancelIoEx(server, &overlapped));
            DWORD ignored = 0;
            static_cast<void>(::GetOverlappedResult(server, &overlapped, &ignored, TRUE));
        }
        close_ledgered(client);
        close_ledgered(server);
        if (error != ERROR_PIPE_CONNECTED) {
            return OperationResult<HandlePair>::failure(
                host_failure::record(ErrorKind::foreign_failure, operation, HostCode::none, error_code(error)));
        }
    }
    return OperationResult<HandlePair>::failure(
        host_failure::record(ErrorKind::limit_exceeded, operation, HostCode::busy));
}

HandleKind local_kind() noexcept { return HandleKind::pipe; }

void close_raw(LoopState& loop, const i64 handle, const HandleKind kind) noexcept {
    LoopRecord& own = loop_record(loop);
    if (own.accepted == handle_of(handle)) own.accepted = nullptr;
    close_kind(handle, kind);
}

} // namespace backend

} // namespace stxlib::io
