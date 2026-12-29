#pragma once

// stx_dbus's conversation and transport (target stxlib::dbus; the wire is
// dbus.hpp). From the D-Bus Specification 0.43: "Authentication Protocol"
// (SASL EXTERNAL over the socket's credentials), "Server Addresses"
// (unix:path= and unix:abstract=), and "Message Bus Specification" (Hello,
// AddMatch, RemoveMatch, the errors a bus sends).
//
// Shape (as stxlib::audio's PulseAudio client):
// - Connection is a pure state machine: peer bytes in (receive), our bytes
//   out (outgoing and sent), handlers called inside receive. No socket, no
//   thread, no clock: the tests replay recorded byte streams through it.
// - Bus moves a Connection's bytes over a stream of an io::Loop the program
//   owns and serves (Loop::serve on its own thread, or on a UI thread that
//   waits on Loop::wait_handle). Every handler runs on the thread serving
//   the loop; a Bus is used only from that thread.
//
// Authentication. The client sends a NUL byte and "AUTH EXTERNAL" with no
// initial response; the server's empty DATA challenge is answered with an
// empty DATA, which asks the server to take our identity from the socket's
// credentials (SO_PEERCRED and its kin), as libdbus and sd-bus accept and
// dbus-daemon and dbus-broker serve. OK then BEGIN; any REJECTED or ERROR
// ends the connection. A bus client sends Hello right after BEGIN and is
// ready when the bus names it. A peer server (ConnectionRole::server, for
// fake buses in tests and peer-to-peer use) answers that conversation
// itself.
//
// Calls. call() returns the message's serial; the reply (a method return
// or an error) reaches the call's ReplyHandler once, inside receive. A call
// still waiting when the connection ends is answered with the error
// org.freedesktop.DBus.Error.Disconnected and no body. forget() drops a
// call's handler without calling it (revocation). Calls made before the
// connection is ready are held and sent, in order, after BEGIN (and Hello).
//
// Signals. watch() asks the bus for a match rule (AddMatch, when the role
// is bus_client) and keeps a local filter; a signal reaches every live
// watch whose path, interface, member and first string argument match
// (empty matches anything). A watch's sender is matched here too, as a bus
// client: a match rule decides which broadcasts the bus copies to us, but
// any peer may send a signal addressed to our unique name, so the sender
// the bus stamps on the message is compared with the one watched. A unique
// name (":1.7") or the bus's own name is compared as written. A well-known
// name is compared with its owner's unique name, which the watch asks the
// bus for (GetNameOwner) and follows (NameOwnerChanged from the bus); until
// the bus has answered, and while the name has no owner, the watch takes no
// signal. A handler may unwatch any watch, its own included; one it removes
// is not called.
//
// Objects. One MethodHandler receives every method call addressed to us,
// except org.freedesktop.DBus.Peer's Ping and GetMachineId, answered here.
// It answers with reply() or reply_error(), at once or later (the header
// is enough to answer); a call it never answers stays unanswered. Without a
// handler a call that expects a reply gets UnknownObject.
//
// Bounds: at most maximum_pending_calls calls waiting and maximum_watches
// watches; the outgoing bytes are bounded by maximum_outgoing_bytes, past
// which call, emit and reply refuse with limit_exceeded (nothing queued),
// so a peer that stops reading cannot grow our memory without end.

#include "stxlib/dbus.hpp"
#include "stxlib/io.hpp"
#include "stxlib/result.hpp"
#include "stxlib/text.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"
#include "stxlib/vector.hpp"
#include "stxlib/view.hpp"

namespace stxlib::dbus {

inline constexpr u32 maximum_pending_calls = 1024;
inline constexpr u32 maximum_watches = 256;
inline constexpr usize maximum_outgoing_bytes = static_cast<usize>(64) << 20;
inline constexpr usize maximum_auth_line_bytes = 16384;

enum class ConnectionRole : u8 {
    bus_client = 0,  // a message bus's client: Hello, AddMatch
    peer_client = 1, // a peer's client: authentication only
    server = 2,      // the server side of the conversation (fake buses, peers)
};

enum class ConnectionPhase : u8 {
    idle = 0,
    authenticating = 1,
    greeting = 2, // BEGIN sent, Hello's reply awaited (bus_client)
    ready = 3,
    ended = 4,
};

// Why a connection ended.
enum class ConnectionEnd : u8 {
    none = 0,
    closed = 1,             // the transport closed (either side)
    rejected = 2,           // authentication refused
    protocol_violation = 3, // a malformed line or message, or one out of turn
    overflow = 4,           // our outgoing bytes reached their bound
};

// A message received, borrowed for the handler call only: header text and
// body point into the connection's receive storage.
struct Incoming final {
    const MessageHeader* header{nullptr};
    View<Byte> bytes{};

    [[nodiscard]] Reader body() const noexcept;
};

struct ReplyHandler final {
    void* context{nullptr};
    void (*replied)(void* context, const Incoming& reply) noexcept{nullptr};
};

struct SignalHandler final {
    void* context{nullptr};
    void (*signalled)(void* context, const Incoming& signal) noexcept{nullptr};
};

struct MethodHandler final {
    void* context{nullptr};
    void (*called)(void* context, const Incoming& call) noexcept{nullptr};
};

struct ConnectionEvents final {
    void* context{nullptr};
    // The connection can carry messages: a bus client named `unique_name`,
    // a peer with an empty name.
    void (*ready)(void* context, TextView unique_name) noexcept{nullptr};
    // Once; nothing is received after it. Pending calls are answered with
    // Disconnected before it.
    void (*ended)(void* context, ConnectionEnd end) noexcept{nullptr};
};

// A method call's address.
struct CallTarget final {
    TextView destination{};
    TextView path{};
    TextView interface{};
    TextView member{};
};

// A signal filter; empty text matches anything. `sender` goes to the bus
// and is checked here against the message's sender (see "Signals").
struct SignalRule final {
    TextView sender{};
    TextView path{};
    TextView interface{};
    TextView member{};
    TextView first_argument{};
};

// The parts of a call needed to answer it, copied out of the call so an
// answer may come after the handler returns.
struct CallReturn final {
    u32 serial{0};
    bool reply_expected{false};
    char sender[maximum_name_bytes + 1]{};
    usize sender_count{0};

    [[nodiscard]] static CallReturn of(const MessageHeader& call) noexcept;
    [[nodiscard]] TextView sender_name() const& noexcept;
    TextView sender_name() const&& = delete;
};

class Connection final {
public:
    Connection() noexcept = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&&) = delete;
    Connection& operator=(Connection&&) = delete;
    ~Connection() = default;

    // Starts the conversation for `role`: a client queues its NUL and AUTH.
    void begin(ConnectionRole role, const ConnectionEvents& events) noexcept;

    // Peer bytes, in any cut. Returns false once the connection has ended.
    bool receive(View<Byte> bytes) noexcept;
    // The transport closed.
    void closed() noexcept;

    // Bytes waiting to be sent, and their consumption.
    [[nodiscard]] View<Byte> outgoing() const& noexcept;
    View<Byte> outgoing() const&& = delete;
    void sent(usize bytes) noexcept;

    [[nodiscard]] ConnectionPhase phase() const noexcept { return phase_; }
    [[nodiscard]] ConnectionEnd end_reason() const noexcept { return end_; }
    // Our unique name on the bus, empty before ready or for a peer.
    // Borrowed from the connection.
    [[nodiscard]] TextView unique_name() const& noexcept;
    TextView unique_name() const&& = delete;

    // A method call with `body` (marshaled by a complete Writer whose
    // signature is `signature`). Returns its serial. `handler` may be
    // empty: the reply is then dropped (and with message_flag::
    // no_reply_expected none is asked for). Failures: invalid_argument (a
    // name or the body), limit_exceeded (too many calls waiting, or the
    // outgoing bound), out_of_memory, interrupted once the connection ended.
    [[nodiscard]] OperationResult<u32> call(const CallTarget& target, TextView signature, View<Byte> body,
                                            const ReplyHandler& handler, u8 flags) noexcept;
    // Drops a waiting call's handler; an unknown serial does nothing.
    void forget(u32 serial) noexcept;

    // A signal from `path`; an empty destination broadcasts. Failures as
    // call's.
    [[nodiscard]] OperationStatus emit(TextView path, TextView interface, TextView member, TextView destination,
                                       TextView signature, View<Byte> body) noexcept;
    // Answers a call (nothing is sent when it asked for no reply).
    [[nodiscard]] OperationStatus reply(const CallReturn& call, TextView signature, View<Byte> body) noexcept;
    [[nodiscard]] OperationStatus reply_error(const CallReturn& call, TextView error_name, TextView message) noexcept;

    // A watch's identity (1, 2, ...; never reused), or a failure:
    // limit_exceeded past maximum_watches, invalid_argument, out_of_memory.
    [[nodiscard]] OperationResult<u32> watch(const SignalRule& rule, const SignalHandler& handler) noexcept;
    void unwatch(u32 watch) noexcept;

    // The handler of every method call to us; an empty one removes it.
    void serve_objects(const MethodHandler& handler) noexcept;

private:
    struct Pending final {
        u32 serial{0};
        ReplyHandler handler{};
    };
    struct Watch final {
        u32 identity{0};
        SignalHandler handler{};
        // The rule's parts, copied one after another: sender, path,
        // interface, member, first argument.
        Vector<char> text{};
        usize sender_count{0};
        usize path_count{0};
        usize interface_count{0};
        usize member_count{0};
        usize argument_count{0};
        // A well-known sender's owner (bus_client): the GetNameOwner call
        // that asks for it (0 once answered, or when none was asked), and
        // the owner's unique name, empty while unknown or unowned.
        u32 owner_serial{0};
        char owner[maximum_name_bytes + 1]{};
        usize owner_count{0};
    };

    void end(ConnectionEnd reason) noexcept;
    [[nodiscard]] u32 next_serial() noexcept;
    [[nodiscard]] OperationStatus queue(const MessageFields& fields, TextView signature, View<Byte> body) noexcept;
    [[nodiscard]] OperationStatus queue_line(TextView line) noexcept;
    [[nodiscard]] OperationStatus send_hello() noexcept;
    [[nodiscard]] OperationStatus send_match(TextView member, const SignalRule& rule) noexcept;
    void release_held() noexcept;
    [[nodiscard]] bool take_lines() noexcept;
    [[nodiscard]] bool client_line(TextView line) noexcept;
    [[nodiscard]] bool server_line(TextView line) noexcept;
    [[nodiscard]] bool take_messages() noexcept;
    void dispatch(const Incoming& message) noexcept;
    void dispatch_reply(const Incoming& message) noexcept;
    void dispatch_signal(const Incoming& message) noexcept;
    void dispatch_call(const Incoming& message) noexcept;
    [[nodiscard]] bool matches(const Watch& watch, const Incoming& message) const noexcept;
    static void hello_replied(void* context, const Incoming& reply) noexcept;
    static void owner_replied(void* context, const Incoming& reply) noexcept;
    [[nodiscard]] OperationStatus follow_owner(Watch& entry, TextView member, TextView name) noexcept;
    void owner_changed(const Incoming& message) noexcept;

    ConnectionRole role_{ConnectionRole::bus_client};
    ConnectionPhase phase_{ConnectionPhase::idle};
    ConnectionEnd end_{ConnectionEnd::none};
    ConnectionEvents events_{};
    MethodHandler objects_{};
    // Received bytes not yet taken: [received_taken_, count).
    Vector<Byte> received_{};
    usize received_taken_{0};
    // Bytes to send: [outgoing_sent_, count).
    Vector<Byte> outgoing_{};
    usize outgoing_sent_{0};
    // Messages made before BEGIN, sent after it.
    Vector<Byte> held_{};
    Vector<Pending> pending_{};
    Vector<Watch> watches_{};
    u32 serial_{0};
    u32 watch_issued_{0};
    char unique_name_[maximum_name_bytes + 1]{};
    usize unique_name_count_{0};
    bool server_saw_nul_{false};
};

// ---- addresses --------------------------------------------------------------

// One address we can connect to: a socket path, or an abstract name (Linux;
// its bytes then start with the NUL that marks the abstract namespace).
struct BusAddress final {
    static constexpr usize capacity = 108; // sockaddr_un's sun_path
    char bytes[capacity]{};
    usize count{0};
    bool abstract_name{false};

    // The name io::Loop::connect_local takes. Borrowed from this address.
    [[nodiscard]] TextView name() const& noexcept;
    TextView name() const&& = delete;
};

// Reads a server address list ("unix:path=/run/user/1000/bus;unix:..."):
// each entry's transport and key=value pairs, with %xx escapes undone.
// Fills `out` with the entries we can connect to, in order (unix: path or
// abstract; tcp:, nonce-tcp:, unixexec:, launchd:, autolaunch: and unix:
// dir/tmpdir/runtime, which only servers use, are skipped) and returns how
// many. Failures: invalid_argument for an entry that is malformed (no ':',
// a key without '=', a bad escape, a path that does not fit).
struct parse_bus_address_t final {
    [[nodiscard]] OperationResult<usize> operator()(TextView address, MutableView<BusAddress> out) const noexcept;
};
inline constexpr parse_bus_address_t parse_bus_address{};

// The session bus's address: DBUS_SESSION_BUS_ADDRESS, else
// unix:path=$XDG_RUNTIME_DIR/bus. Failure: not_found when neither is set.
struct session_bus_address_t final {
    [[nodiscard]] OperationResult<Utf8String> operator()() const noexcept;
};
inline constexpr session_bus_address_t session_bus_address{};

// ---- the transport ----------------------------------------------------------

// A Connection over one stream of an io::Loop the program owns. Every call
// on it and every handler is on the thread serving the loop. Each call
// that queues bytes sends what it can at once; what the loop's lanes
// refuse goes when they free (the stream's writable event).
//
// Lifetime: the Bus is the context of every stream it opens, and the loop
// raises a stream's ended event after the Bus closes it (on a later pass,
// or in ~Loop). So a Bus must outlive its loop: declare the Bus before the
// Loop, or end the loop first. A Bus may be opened again after close;
// events of a stream it no longer holds are ignored.
class Bus final {
public:
    // The stream options a Bus reads with, for Loop::open_pair.
    [[nodiscard]] static io::StreamOptions stream_options() noexcept;

    Bus() noexcept = default;
    ~Bus();
    Bus(const Bus&) = delete;
    Bus& operator=(const Bus&) = delete;
    Bus(Bus&&) = delete;
    Bus& operator=(Bus&&) = delete;

    // Connects to the first entry of `address` that connects, and begins.
    // `send_chunk` bounds each send (at most the loop's lanes times lane
    // bytes). Failures: invalid_argument (the address), not_found (no entry
    // we can use connected), permission_denied (another user's socket),
    // the loop's failures; nothing is left open.
    [[nodiscard]] OperationStatus open(io::Loop& loop, TextView address, ConnectionRole role,
                                       const ConnectionEvents& events, usize send_chunk) noexcept;
    // The events a stream made for this Bus must carry (Loop::open_pair).
    [[nodiscard]] io::StreamEvents stream_events() noexcept;
    // Begins over a stream already made with stream_options and
    // stream_events.
    void attach(io::Loop& loop, io::StreamId stream, ConnectionRole role, const ConnectionEvents& events,
                usize send_chunk) noexcept;
    // Closes the stream (discarding what is unsent) and ends the
    // connection; pending calls are answered with Disconnected. Repeated
    // calls do nothing.
    void close() noexcept;

    [[nodiscard]] bool open_now() const noexcept { return loop_ != nullptr; }
    [[nodiscard]] const Connection& connection() const& noexcept { return connection_; }
    const Connection& connection() const&& = delete;

    // As Connection's, then sends.
    [[nodiscard]] OperationResult<u32> call(const CallTarget& target, TextView signature, View<Byte> body,
                                            const ReplyHandler& handler, u8 flags) noexcept;
    void forget(u32 serial) noexcept;
    [[nodiscard]] OperationStatus emit(TextView path, TextView interface, TextView member, TextView destination,
                                       TextView signature, View<Byte> body) noexcept;
    [[nodiscard]] OperationStatus reply(const CallReturn& call, TextView signature, View<Byte> body) noexcept;
    [[nodiscard]] OperationStatus reply_error(const CallReturn& call, TextView error_name, TextView message) noexcept;
    [[nodiscard]] OperationResult<u32> watch(const SignalRule& rule, const SignalHandler& handler) noexcept;
    void unwatch(u32 watch) noexcept;
    void serve_objects(const MethodHandler& handler) noexcept;

    // Sends what the connection holds, as far as the loop takes it.
    void flush() noexcept;

private:
    static io::Take on_message(void* context, const io::Message& message) noexcept;
    static void on_writable(void* context, io::StreamId stream) noexcept;
    static void on_ended(void* context, io::StreamId stream, const io::StreamEnd& end) noexcept;

    Connection connection_{};
    io::Loop* loop_{nullptr};
    io::StreamId stream_{};
    usize chunk_{0};
};

} // namespace stxlib::dbus
