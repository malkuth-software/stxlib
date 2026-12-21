#pragma once

// A PulseAudio client session as a pure state machine: server bytes in,
// client bytes and signals out. No socket, no thread, no clock; the
// backend (pulse_backend.cpp) moves the bytes over an io::Loop stream, and
// the tests (tests/audio_pulse_tests.cpp) replay recorded server sessions
// through it.
//
// The conversation (protocol-native.c's order):
//   AUTH -> reply (the server's version, at least 13 or we fail)
//   SET_CLIENT_NAME -> reply (our client index)
//   GET_SERVER_INFO -> reply (default sink and source)
//   list mode:   GET_SINK_INFO_LIST, GET_SOURCE_INFO_LIST -> done
//   stream mode: CREATE_PLAYBACK_STREAM and/or CREATE_RECORD_STREAM, corked
//                -> ready; then CORK false on start, REQUEST credits,
//                memblocks both ways, notifications.
//
// Device loss in stream mode comes from the server: a stream killed
// (its sink or source went away and nothing took it), moved (the server
// moved it, as it does for default-following streams when the default
// changes or the device goes), suspended. A default-following stream
// that was killed is created again on the new default (recreate()).

#include "stxlib/audio.hpp"
#include "stxlib/buffer.hpp"
#include "stxlib/result.hpp"

#include "audio/machine.hpp"
#include "audio/pulse_wire.hpp"

namespace stxlib::audio::detail::pulse {

enum class SessionMode : u8 {
    list = 0,
    stream = 1,
};

enum class SessionPhase : u8 {
    idle = 0,
    authorizing = 1,
    naming = 2,
    server_info = 3,
    listing_sinks = 4,
    listing_sources = 5,
    creating = 6, // the streams' create requests are out
    ready = 7,    // list mode: the lists are in; stream mode: the streams exist
    ended = 8,    // the server is gone or spoke out of turn
};

struct SessionSetup final {
    SessionMode mode{SessionMode::list};
    TextView application_name{};
    // PA_NATIVE_COOKIE_LENGTH bytes; empty sends zeros (PipeWire checks the
    // length only).
    View<Byte> cookie{};
    bool playback{false};
    bool capture{false};
    StreamRequest playback_request{};
    StreamRequest capture_request{};
};

// What the session tells its owner, on the caller's thread inside
// receive().
struct SessionHandler final {
    void* context{nullptr};
    // A memblock on the record stream: interleaved device bytes.
    void (*recorded)(void* context, View<Byte> bytes) noexcept{nullptr};
    // A server event about one direction's stream.
    void (*signal)(void* context, PulseSignal signal, Direction direction) noexcept{nullptr};
    // A stream was created again after recreate(); `created` false when the
    // server refused.
    void (*recreated)(void* context, Direction direction, bool created) noexcept{nullptr};
};

// A request the session waits on: its tag while it is in flight, nothing
// otherwise. No tag value means "none", so a reply or error carrying any
// tag (0xFFFFFFFF included) matches only a request still in flight
// (security audit 2026-12-20, R-192).
class PendingRequest final {
public:
    void start(const u32 tag) noexcept {
        tag_ = tag;
        in_flight_ = true;
    }
    void finish() noexcept { in_flight_ = false; }
    [[nodiscard]] bool answered_by(const u32 tag) const noexcept { return in_flight_ && tag == tag_; }

private:
    u32 tag_{0};
    bool in_flight_{false};
};

class Session final {
public:
    Session() noexcept = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;
    ~Session() = default;

    // Allocates the reassembly and send storage. Failure: out_of_memory.
    [[nodiscard]] OperationStatus allocate() noexcept;

    // Queues AUTH and SET_CLIENT_NAME. The setup's views are copied where
    // the session needs them later (device names, the application name).
    void begin(const SessionSetup& setup, const SessionHandler& handler) noexcept;

    // Server bytes, in any cut. Returns false once the session has ended
    // (a violation, an AUTH refused, a reply out of turn). A stream is
    // granted only with the spec it was requested with (no fix_* flag is
    // sent, so a server that grants another spec breaks the request): any
    // other spec is the create's error reply.
    bool receive(View<Byte> bytes) noexcept;
    // The server closed the connection.
    void server_closed() noexcept;

    // Client bytes waiting to be sent, and their consumption.
    [[nodiscard]] View<Byte> outgoing() const noexcept;
    void sent(usize bytes) noexcept;

    // Stream mode, once ready.
    void cork(Direction direction, bool corked) noexcept;
    void flush(Direction direction) noexcept;
    void recreate(Direction direction) noexcept;
    // Playback credit: the bytes the server asked for and we have not sent.
    [[nodiscard]] u64 credit() const noexcept { return credit_; }
    // Frames a memblock of `bytes` into `out` (descriptor_bytes + bytes);
    // the caller sends it. Takes the bytes off the credit.
    void frame_playback(View<Byte> bytes, Byte* out) noexcept;

    [[nodiscard]] SessionPhase phase() const noexcept { return phase_; }
    [[nodiscard]] u32 server_version() const noexcept { return server_version_; }
    [[nodiscard]] const ServerInfo& server() const noexcept { return server_; }
    [[nodiscard]] const DeviceList& devices() const noexcept { return devices_; }
    [[nodiscard]] const StreamReply& playback() const noexcept { return playback_; }
    [[nodiscard]] const StreamReply& record() const noexcept { return record_; }
    [[nodiscard]] bool playback_alive() const noexcept { return playback_alive_; }
    [[nodiscard]] bool record_alive() const noexcept { return record_alive_; }
    // The error code of the last ERROR reply (pulse/def.h pa_error_code).
    [[nodiscard]] u32 last_error() const noexcept { return last_error_; }

private:
    void send_packet(View<Byte> frame) noexcept;
    u32 next_tag() noexcept;
    void request_server_info() noexcept;
    void request_list(Command command) noexcept;
    void request_create(Direction direction) noexcept;
    void handle_frame(const Descriptor& descriptor, View<Byte> payload) noexcept;
    void handle_control(View<Byte> payload) noexcept;
    void handle_reply(u32 request_tag, TagReader& reader) noexcept;
    void handle_error(u32 request_tag, u32 code) noexcept;
    void handle_notice(Command command, TagReader& reader) noexcept;
    void emit(PulseSignal signal, Direction direction) noexcept;
    void end() noexcept;
    void create_refused(Direction direction) noexcept;
    [[nodiscard]] bool direction_of(u32 channel, Direction& direction) const noexcept;

    SessionSetup setup_{};
    SessionHandler handler_{};
    DeviceText application_name_{};
    DeviceText playback_device_{};
    DeviceText capture_device_{};
    DeviceText media_name_{};
    Byte cookie_[cookie_bytes]{};

    FrameAssembler assembler_{};
    Buffer<Byte> outgoing_{};
    usize outgoing_used_{0};

    SessionPhase phase_{SessionPhase::idle};
    u32 tag_{0};
    // The requests in flight we wait on (one per kind at most).
    PendingRequest auth_{};
    PendingRequest name_{};
    PendingRequest info_{};
    PendingRequest list_{};
    PendingRequest playback_create_{};
    PendingRequest record_create_{};
    bool recreating_playback_{false};
    bool recreating_record_{false};

    u32 server_version_{0};
    ServerInfo server_{};
    DeviceList devices_{};
    StreamReply playback_{};
    StreamReply record_{};
    bool playback_alive_{false};
    bool record_alive_{false};
    u64 credit_{0};
    u32 last_error_{0};
};

} // namespace stxlib::audio::detail::pulse
