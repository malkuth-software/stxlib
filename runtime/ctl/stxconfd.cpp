// stxconfd: relays stxctl's requests to the supervisor (ctl_socket.h).
//
// Runs as a factory service with control = operate (the testhost
// configuration, appliance/disk/testhost-appliance.conf), so the supervisor
// hands it the control channel on descriptor 3. It listens on
// ctl_socket_path and serves one peer at a time, one request each; a peer
// that is not uid 0, a frame that is not a request, or no frame in time
// gets the connection closed. The supervisor applies its own authority on
// top (control = operate allows every command but a service's stop of
// itself).
//
// System calls: socket, bind, listen, accept, getpeereid, poll, recv,
// send, close, mkdir, chmod, unlink.
//
// Console lines (stdout, the supervisor's log of the service):
//   stxconfd listening path=<p>
//   stxconfd refused uid=<n> | stxconfd failed step=<s> errno=<n>
//   stxconfd <command> status=<status>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include "../supervisor/control/control_protocol.h"
#include "../web/control_client.h"
#include "ctl_socket.h"

namespace {

using stxcontrol::Request;
using stxcontrol::RequestOutcome;
using stxcontrol::ResponseView;

stxweb::ControlClient client(-1);
std::uint8_t request_frame[stxcontrol::request_frame_bytes_max];
std::uint8_t response_frame[stxcontrol::response_frame_bytes_max];

void report_failure(const char* step) noexcept {
    std::printf("stxconfd failed step=%s errno=%d\n", step, errno);
    (void)std::fflush(stdout);
}

[[nodiscard]] int listen_socket() noexcept {
    (void)mkdir(stxctl::ctl_socket_directory, 0700);
    if (chmod(stxctl::ctl_socket_directory, 0700) != 0) {
        report_failure("chmod-directory");
        return -1;
    }
    (void)unlink(stxctl::ctl_socket_path);
    const int descriptor = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (descriptor < 0) {
        report_failure("socket");
        return -1;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::size_t length = std::strlen(stxctl::ctl_socket_path);
    std::memcpy(address.sun_path, stxctl::ctl_socket_path, length);
    if (bind(descriptor, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        chmod(stxctl::ctl_socket_path, 0600) != 0 || listen(descriptor, 4) != 0) {
        report_failure("bind");
        (void)close(descriptor);
        return -1;
    }
    std::printf("stxconfd listening path=%s\n", stxctl::ctl_socket_path);
    (void)std::fflush(stdout);
    return descriptor;
}

void serve(int peer) noexcept {
    uid_t uid = 0;
    gid_t gid = 0;
    if (getpeereid(peer, &uid, &gid) != 0) {
        report_failure("getpeereid");
        return;
    }
    if (uid != 0) {
        std::printf("stxconfd refused uid=%u\n", static_cast<unsigned int>(uid));
        (void)std::fflush(stdout);
        return;
    }
    pollfd watch{peer, POLLIN, 0};
    if (poll(&watch, 1, stxctl::ctl_answer_timeout_ms) != 1) {
        return;
    }
    // stxc-wait: peer the poll above waited at most ctl_answer_timeout_ms and saw the frame; recv takes it at once
    const ssize_t received = recv(peer, request_frame, sizeof(request_frame), 0);
    if (received <= 0) {
        return;
    }
    const RequestOutcome outcome =
        stxcontrol::decode_request(std::span<const std::uint8_t>(request_frame, static_cast<std::size_t>(received)));
    const Request* const request = outcome.as_request();
    if (request == nullptr) {
        return;
    }
    const std::uint32_t peer_request_id = (*request).request_id;
    const std::optional<ResponseView> answer = client.ask(*request);
    if (!answer.has_value()) {
        std::printf("stxconfd %s status=no-answer\n", stxcontrol::command_name((*request).command));
        (void)std::fflush(stdout);
        return;
    }
    stxcontrol::ResponseHeader header{};
    header.command_code = static_cast<std::uint16_t>((*answer).command);
    header.request_id = peer_request_id;
    header.status = (*answer).status;
    const std::optional<std::size_t> size = stxcontrol::encode_response(header, (*answer).payload, response_frame);
    if (size.has_value()) {
        // stxc-wait: peer one frame to stxctl, which waits for it; its close ends a blocked send (EPIPE)
        (void)send(peer, response_frame, *size, MSG_NOSIGNAL);
    }
    std::printf("stxconfd %s status=%s\n", stxcontrol::command_name((*answer).command),
                stxcontrol::status_name((*answer).status));
    (void)std::fflush(stdout);
}

}  // namespace

int main() {
    const int channel = stxweb::ControlClient::inherited_descriptor();
    if (channel < 0) {
        std::printf("stxconfd failed step=control-channel errno=0\n");
        return 1;
    }
    client.adopt(channel);
    const int listener = listen_socket();
    if (listener < 0) {
        return 1;
    }
    for (;;) {
        const int peer = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (peer < 0) {
            if (errno == EINTR || errno == ECONNABORTED) {
                continue;
            }
            report_failure("accept");
            return 1;
        }
        serve(peer);
        (void)close(peer);
        if (client.closed()) {
            // The supervisor's end closed (it restarts the service).
            return 1;
        }
    }
}
