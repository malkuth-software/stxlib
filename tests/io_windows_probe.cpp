// The Windows host facts the I/O layer's IOCP backend stands on
// (src/hosted/windows/io_windows.cpp; docs/dev/io_layer.md, section 4),
// checked on the host itself rather than taken from the documentation. Each
// probe prints one PASS or FAIL line; the program fails if any probe fails.
// It uses the host's API directly and no STXlib code, so a FAIL is a fact
// about the host, not about the layer.
//
// The probes:
//   1. a zero-byte overlapped ReadFile on a byte-mode named pipe pends while
//      the pipe is empty, completes with 0 bytes when data arrives, writes
//      nothing to the buffer it was given, and leaves all the data readable;
//   2. the same for a zero-byte overlapped WSARecv on a loopback TCP socket;
//   3. CancelIoEx on a pending zero-byte read (pipe, then socket) completes
//      it with ERROR_OPERATION_ABORTED;
//   4. closing a server pipe instance with CloseHandle, without
//      DisconnectNamedPipe, leaves the data already written readable by the
//      client, which then sees the end as ERROR_BROKEN_PIPE.
//
// Every wait is bounded (timeout_ms), so a host that never completes an
// operation fails its probe instead of hanging the run.

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <cwchar>

namespace {

constexpr DWORD timeout_ms = 5000;
// How long a read must stay incomplete to count as pending.
constexpr DWORD settle_ms = 50;
constexpr unsigned char canary = 0xa5;
constexpr DWORD canary_bytes = 16;
constexpr DWORD message_bytes = 200;
constexpr DWORD tail_bytes = 300;

void report(int& failures, const bool passed, const char* const probe, const char* const detail) {
    if (passed) {
        std::printf("PASS %s\n", probe);
    } else {
        std::printf("FAIL %s: %s\n", probe, detail);
        failures += 1;
    }
    static_cast<void>(std::fflush(stdout));
}

// An OVERLAPPED with its own manual-reset event; `ready` is false when the
// event could not be made.
struct Pending final {
    OVERLAPPED overlapped;
    bool ready;
};

void open_pending(Pending& pending) {
    std::memset(&pending.overlapped, 0, sizeof pending.overlapped);
    pending.overlapped.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    pending.ready = pending.overlapped.hEvent != nullptr;
}

void close_pending(Pending& pending) {
    if (pending.ready) static_cast<void>(::CloseHandle(pending.overlapped.hEvent));
    pending.ready = false;
}

// Clears the OVERLAPPED for the next operation, keeping its event.
void arm(Pending& pending) {
    const HANDLE event = pending.overlapped.hEvent;
    std::memset(&pending.overlapped, 0, sizeof pending.overlapped);
    pending.overlapped.hEvent = event;
    static_cast<void>(::ResetEvent(event));
}

bool still_pending(const Pending& pending) {
    const bool result = ::WaitForSingleObject(pending.overlapped.hEvent, settle_ms) == WAIT_TIMEOUT;
    return result;
}

// A connected pair of overlapped pipe handles: the server instance and the
// client's file. Either is INVALID_HANDLE_VALUE when it could not be opened.
struct PipePair final {
    HANDLE server;
    HANDLE client;
};

PipePair open_pipe_pair(const wchar_t* const name) {
    PipePair result{INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE};
    const DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE;
    const DWORD pipe_mode = PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;
    result.server = ::CreateNamedPipeW(name, open_mode, pipe_mode, 1, 64 * 1024, 64 * 1024, 0, nullptr);
    if (result.server == INVALID_HANDLE_VALUE) return result;
    result.client =
        ::CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (result.client == INVALID_HANDLE_VALUE) return result;
    // The client is already connected, so ConnectNamedPipe answers
    // ERROR_PIPE_CONNECTED; anything else leaves the pair unusable.
    Pending connecting{};
    open_pending(connecting);
    const bool connected = connecting.ready &&
                           ::ConnectNamedPipe(result.server, &connecting.overlapped) == FALSE &&
                           ::GetLastError() == ERROR_PIPE_CONNECTED;
    close_pending(connecting);
    if (!connected) {
        static_cast<void>(::CloseHandle(result.client));
        result.client = INVALID_HANDLE_VALUE;
    }
    return result;
}

bool pipe_pair_open(const PipePair& pair) {
    const bool result = pair.server != INVALID_HANDLE_VALUE && pair.client != INVALID_HANDLE_VALUE;
    return result;
}

void close_pipe_pair(PipePair& pair) {
    if (pair.client != INVALID_HANDLE_VALUE) static_cast<void>(::CloseHandle(pair.client));
    if (pair.server != INVALID_HANDLE_VALUE) static_cast<void>(::CloseHandle(pair.server));
    pair.client = INVALID_HANDLE_VALUE;
    pair.server = INVALID_HANDLE_VALUE;
}

// Each probe names its own pipe, so a probe's leftover instance never meets
// the next one's FILE_FLAG_FIRST_PIPE_INSTANCE.
void pipe_name(wchar_t (&name)[96], const unsigned probe) {
    static_cast<void>(std::swprintf(name, 96, L"\\\\.\\pipe\\stxlib-io-probe-%lu-%u",
                                    static_cast<unsigned long>(::GetCurrentProcessId()), probe));
}

// Writes all of `count` bytes to an overlapped handle, waiting for each
// write.
bool write_all(const HANDLE handle, const unsigned char* const bytes, const DWORD count) {
    Pending pending{};
    open_pending(pending);
    bool result = pending.ready;
    DWORD done = 0;
    while (result && done < count) {
        arm(pending);
        DWORD wrote = 0;
        if (::WriteFile(handle, bytes + done, count - done, nullptr, &pending.overlapped) == FALSE &&
            ::GetLastError() != ERROR_IO_PENDING) {
            result = false;
        } else if (::GetOverlappedResultEx(handle, &pending.overlapped, &wrote, timeout_ms, FALSE) == FALSE) {
            result = false;
        } else {
            done += wrote;
        }
    }
    close_pending(pending);
    return result;
}

// Reads exactly `count` bytes from an overlapped pipe handle.
bool read_exactly(const HANDLE handle, unsigned char* const into, const DWORD count) {
    Pending pending{};
    open_pending(pending);
    bool result = pending.ready;
    DWORD done = 0;
    while (result && done < count) {
        arm(pending);
        DWORD got = 0;
        if (::ReadFile(handle, into + done, count - done, nullptr, &pending.overlapped) == FALSE &&
            ::GetLastError() != ERROR_IO_PENDING) {
            result = false;
        } else if (::GetOverlappedResultEx(handle, &pending.overlapped, &got, timeout_ms, FALSE) == FALSE) {
            result = false;
        } else if (got == 0) {
            result = false;
        } else {
            done += got;
        }
    }
    close_pending(pending);
    return result;
}

void fill_message(unsigned char* const bytes, const DWORD count, const unsigned seed) {
    for (DWORD index = 0; index < count; ++index) bytes[index] = static_cast<unsigned char>(seed + index * 7);
}

bool canary_intact(const unsigned char (&bytes)[canary_bytes]) {
    bool result = true;
    for (DWORD index = 0; index < canary_bytes; ++index) result = result && bytes[index] == canary;
    return result;
}

// Probe 1. The probe's buffer is a canary: a zero-byte read lends it to the
// host for no bytes, so it must come back untouched.
void pipe_zero_byte_read(int& failures) {
    const char* const probe = "pipe zero-byte read";
    wchar_t name[96];
    pipe_name(name, 1);
    PipePair pair = open_pipe_pair(name);
    Pending pending{};
    open_pending(pending);
    unsigned char guard[canary_bytes];
    std::memset(guard, canary, sizeof guard);
    unsigned char sent[message_bytes];
    unsigned char got[message_bytes];
    fill_message(sent, message_bytes, 1);
    const char* detail = nullptr;
    DWORD transferred = 0xffffffff;
    DWORD available = 0;
    if (!pipe_pair_open(pair) || !pending.ready) {
        detail = "could not open the pipe pair";
    } else if (::ReadFile(pair.client, guard, 0, nullptr, &pending.overlapped) != FALSE) {
        detail = "the zero-byte read completed at once on an empty pipe; it should pend";
    } else if (::GetLastError() != ERROR_IO_PENDING) {
        detail = "the zero-byte read failed instead of pending";
    } else if (!still_pending(pending)) {
        detail = "the zero-byte read completed with no data written";
    } else if (!write_all(pair.server, sent, message_bytes)) {
        detail = "the server's write failed";
    } else if (::GetOverlappedResultEx(pair.client, &pending.overlapped, &transferred, timeout_ms, FALSE) == FALSE) {
        detail = "the zero-byte read did not complete after the data arrived";
    } else if (transferred != 0) {
        detail = "the zero-byte read reported bytes transferred";
    } else if (!canary_intact(guard)) {
        detail = "the zero-byte read wrote into its buffer";
    } else if (::PeekNamedPipe(pair.client, nullptr, 0, nullptr, &available, nullptr) == FALSE ||
               available != message_bytes) {
        detail = "PeekNamedPipe does not report all the written bytes after the probe";
    } else if (!read_exactly(pair.client, got, message_bytes) || std::memcmp(got, sent, message_bytes) != 0) {
        detail = "the data read after the probe differs from what was written";
    }
    report(failures, detail == nullptr, probe, detail);
    close_pending(pending);
    close_pipe_pair(pair);
}

// A connected loopback TCP pair, overlapped sockets; INVALID_SOCKET where it
// could not be made.
struct SocketPair final {
    SOCKET near_end;
    SOCKET far_end;
};

SOCKET overlapped_socket() {
    const SOCKET result = ::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    return result;
}

SocketPair open_socket_pair() {
    SocketPair result{INVALID_SOCKET, INVALID_SOCKET};
    const SOCKET listener = overlapped_socket();
    if (listener == INVALID_SOCKET) return result;
    SOCKADDR_IN address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    // 127.0.0.1.
    address.sin_addr.S_un.S_addr = ::htonl(0x7f000001UL);
    int length = sizeof address;
    const bool listening = ::bind(listener, reinterpret_cast<const SOCKADDR*>(&address), sizeof address) == 0 &&
                           ::listen(listener, 1) == 0 &&
                           ::getsockname(listener, reinterpret_cast<SOCKADDR*>(&address), &length) == 0;
    if (listening) {
        result.far_end = overlapped_socket();
        if (result.far_end != INVALID_SOCKET &&
            ::connect(result.far_end, reinterpret_cast<const SOCKADDR*>(&address), sizeof address) == 0) {
            result.near_end = ::accept(listener, nullptr, nullptr);
        }
    }
    static_cast<void>(::closesocket(listener));
    return result;
}

void close_socket_pair(SocketPair& pair) {
    if (pair.near_end != INVALID_SOCKET) static_cast<void>(::closesocket(pair.near_end));
    if (pair.far_end != INVALID_SOCKET) static_cast<void>(::closesocket(pair.far_end));
    pair.near_end = INVALID_SOCKET;
    pair.far_end = INVALID_SOCKET;
}

bool send_all(const SOCKET socket, const unsigned char* const bytes, const DWORD count) {
    DWORD done = 0;
    bool result = true;
    while (result && done < count) {
        const int sent = ::send(socket, reinterpret_cast<const char*>(bytes + done), static_cast<int>(count - done), 0);
        if (sent <= 0) {
            result = false;
        } else {
            done += static_cast<DWORD>(sent);
        }
    }
    return result;
}

// The accepted socket is blocking unless made otherwise; recv waits for the
// bytes the probe has just seen arrive.
bool receive_exactly(const SOCKET socket, unsigned char* const into, const DWORD count) {
    DWORD done = 0;
    bool result = true;
    while (result && done < count) {
        const int got = ::recv(socket, reinterpret_cast<char*>(into + done), static_cast<int>(count - done), 0);
        if (got <= 0) {
            result = false;
        } else {
            done += static_cast<DWORD>(got);
        }
    }
    return result;
}

// Probe 2.
void socket_zero_byte_read(int& failures) {
    const char* const probe = "socket zero-byte read";
    SocketPair pair = open_socket_pair();
    Pending pending{};
    open_pending(pending);
    unsigned char guard[canary_bytes];
    std::memset(guard, canary, sizeof guard);
    unsigned char sent[message_bytes];
    unsigned char got[message_bytes];
    fill_message(sent, message_bytes, 2);
    WSABUF buffer{0, reinterpret_cast<char*>(guard)};
    DWORD flags = 0;
    DWORD transferred = 0xffffffff;
    const char* detail = nullptr;
    if (pair.near_end == INVALID_SOCKET || pair.far_end == INVALID_SOCKET || !pending.ready) {
        detail = "could not open the loopback TCP pair";
    } else if (::WSARecv(pair.near_end, &buffer, 1, nullptr, &flags, &pending.overlapped, nullptr) == 0) {
        detail = "the zero-byte receive completed at once on an empty socket; it should pend";
    } else if (::WSAGetLastError() != WSA_IO_PENDING) {
        detail = "the zero-byte receive failed instead of pending";
    } else if (!still_pending(pending)) {
        detail = "the zero-byte receive completed with no data sent";
    } else if (!send_all(pair.far_end, sent, message_bytes)) {
        detail = "the peer's send failed";
    } else if (::WaitForSingleObject(pending.overlapped.hEvent, timeout_ms) != WAIT_OBJECT_0) {
        detail = "the zero-byte receive did not complete after the data arrived";
    } else if (::WSAGetOverlappedResult(pair.near_end, &pending.overlapped, &transferred, FALSE, &flags) == FALSE) {
        detail = "the zero-byte receive completed with an error";
    } else if (transferred != 0) {
        detail = "the zero-byte receive reported bytes transferred";
    } else if (!canary_intact(guard)) {
        detail = "the zero-byte receive wrote into its buffer";
    } else if (!receive_exactly(pair.near_end, got, message_bytes) || std::memcmp(got, sent, message_bytes) != 0) {
        detail = "the data received after the probe differs from what was sent";
    }
    report(failures, detail == nullptr, probe, detail);
    close_pending(pending);
    close_socket_pair(pair);
}

// Probe 3, on a pipe.
void pipe_cancel(int& failures) {
    const char* const probe = "CancelIoEx on a pending pipe zero-byte read";
    wchar_t name[96];
    pipe_name(name, 3);
    PipePair pair = open_pipe_pair(name);
    Pending pending{};
    open_pending(pending);
    unsigned char guard[canary_bytes];
    std::memset(guard, canary, sizeof guard);
    DWORD transferred = 0;
    const char* detail = nullptr;
    if (!pipe_pair_open(pair) || !pending.ready) {
        detail = "could not open the pipe pair";
    } else if (::ReadFile(pair.client, guard, 0, nullptr, &pending.overlapped) != FALSE ||
               ::GetLastError() != ERROR_IO_PENDING) {
        detail = "the zero-byte read did not pend";
    } else if (::CancelIoEx(pair.client, &pending.overlapped) == FALSE) {
        detail = "CancelIoEx failed on the pending read";
    } else if (::GetOverlappedResultEx(pair.client, &pending.overlapped, &transferred, timeout_ms, FALSE) != FALSE) {
        detail = "the cancelled read completed successfully";
    } else if (::GetLastError() != ERROR_OPERATION_ABORTED) {
        detail = "the cancelled read completed with an error other than ERROR_OPERATION_ABORTED";
    }
    report(failures, detail == nullptr, probe, detail);
    close_pending(pending);
    close_pipe_pair(pair);
}

// Probe 3, on a socket.
void socket_cancel(int& failures) {
    const char* const probe = "CancelIoEx on a pending socket zero-byte read";
    SocketPair pair = open_socket_pair();
    Pending pending{};
    open_pending(pending);
    unsigned char guard[canary_bytes];
    WSABUF buffer{0, reinterpret_cast<char*>(guard)};
    DWORD flags = 0;
    DWORD transferred = 0;
    const char* detail = nullptr;
    if (pair.near_end == INVALID_SOCKET || pair.far_end == INVALID_SOCKET || !pending.ready) {
        detail = "could not open the loopback TCP pair";
    } else if (::WSARecv(pair.near_end, &buffer, 1, nullptr, &flags, &pending.overlapped, nullptr) == 0 ||
               ::WSAGetLastError() != WSA_IO_PENDING) {
        detail = "the zero-byte receive did not pend";
    } else if (::CancelIoEx(reinterpret_cast<HANDLE>(pair.near_end), &pending.overlapped) == FALSE) {
        detail = "CancelIoEx failed on the pending receive";
    } else if (::WaitForSingleObject(pending.overlapped.hEvent, timeout_ms) != WAIT_OBJECT_0) {
        detail = "the cancelled receive never completed";
    } else if (::WSAGetOverlappedResult(pair.near_end, &pending.overlapped, &transferred, FALSE, &flags) != FALSE) {
        detail = "the cancelled receive completed successfully";
    } else if (::WSAGetLastError() != ERROR_OPERATION_ABORTED) {
        detail = "the cancelled receive completed with an error other than ERROR_OPERATION_ABORTED";
    }
    report(failures, detail == nullptr, probe, detail);
    close_pending(pending);
    close_socket_pair(pair);
}

// Probe 4. The server instance is closed with the bytes still in its
// outbound buffer; DisconnectNamedPipe would discard them.
void close_keeps_data(int& failures) {
    const char* const probe = "closing a server instance keeps its data";
    wchar_t name[96];
    pipe_name(name, 4);
    PipePair pair = open_pipe_pair(name);
    Pending pending{};
    open_pending(pending);
    unsigned char sent[tail_bytes];
    unsigned char got[tail_bytes];
    fill_message(sent, tail_bytes, 4);
    unsigned char extra[canary_bytes];
    DWORD transferred = 0;
    DWORD error = 0;
    const char* detail = nullptr;
    if (!pipe_pair_open(pair) || !pending.ready) {
        detail = "could not open the pipe pair";
    } else if (!write_all(pair.server, sent, tail_bytes)) {
        detail = "the server's write failed";
    } else if (::CloseHandle(pair.server) == FALSE) {
        detail = "closing the server instance failed";
    } else {
        pair.server = INVALID_HANDLE_VALUE;
        if (!read_exactly(pair.client, got, tail_bytes)) {
            detail = "the client could not read the bytes written before the close";
        } else if (std::memcmp(got, sent, tail_bytes) != 0) {
            detail = "the bytes read after the close differ from what was written";
        } else {
            if (::ReadFile(pair.client, extra, canary_bytes, nullptr, &pending.overlapped) != FALSE) {
                error = ERROR_SUCCESS;
            } else {
                error = ::GetLastError();
                if (error == ERROR_IO_PENDING) {
                    error = ::GetOverlappedResultEx(pair.client, &pending.overlapped, &transferred, timeout_ms,
                                                    FALSE) != FALSE
                                ? ERROR_SUCCESS
                                : ::GetLastError();
                }
            }
            if (error != ERROR_BROKEN_PIPE) {
                detail = "the read after the data did not end with ERROR_BROKEN_PIPE";
            }
        }
    }
    report(failures, detail == nullptr, probe, detail);
    close_pending(pending);
    close_pipe_pair(pair);
}

} // namespace

int main() {
    WSADATA data{};
    if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        std::printf("FAIL WSAStartup: Winsock 2.2 is not available\n");
        return 1;
    }
    int failures = 0;
    pipe_zero_byte_read(failures);
    socket_zero_byte_read(failures);
    pipe_cancel(failures);
    socket_cancel(failures);
    close_keeps_data(failures);
    static_cast<void>(::WSACleanup());
    std::printf("%s io_windows_probe: %d failed\n", failures == 0 ? "PASS" : "FAIL", failures);
    const int result = failures == 0 ? 0 : 1;
    return result;
}

#else

#include <cstdio>

// The probes are facts about Windows; elsewhere there is nothing to check.
int main() {
    std::printf("SKIP io_windows_probe: not Windows\n");
    return 0;
}

#endif
