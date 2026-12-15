// ctl_socket.h: the local socket between stxctl and stxconfd.
//
// stxconfd (a supervisor service with control = operate) listens on
// ctl_socket_path, a SOCK_SEQPACKET socket in a directory only root can
// enter; it serves a peer only when getpeereid says uid 0 (OS-user
// authority: whoever is root on the unit, over SSH with a key from
// [access] or the factory's authorized_keys, may configure it). One
// connection carries one request frame and its response frame, both in
// the control protocol's format (supervisor/control/control_protocol.h);
// stxconfd relays them on its control channel unchanged but for the
// request id.

#ifndef STXLIB_RUNTIME_CTL_CTL_SOCKET_H
#define STXLIB_RUNTIME_CTL_CTL_SOCKET_H

namespace stxctl {

constexpr const char* ctl_socket_directory = "/var/run/stx";
constexpr const char* ctl_socket_path = "/var/run/stx/ctl.sock";
// How long either side waits for the other's frame.
constexpr int ctl_answer_timeout_ms = 10000;

}  // namespace stxctl

#endif  // STXLIB_RUNTIME_CTL_CTL_SOCKET_H
