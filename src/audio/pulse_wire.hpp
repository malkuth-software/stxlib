#pragma once

// PulseAudio's native protocol on the wire, spoken by us (rulings: no
// libpulse). Written from the protocol's own definition at PulseAudio v17.0
// (protocol version 35): PROTOCOL, src/pulsecore/native-common.h (command
// numbers), tagstruct.h and tagstruct.c (value encodings), pstream.c (frame
// descriptors) and protocol-native.c (each command's fields, by version).
// pipewire-pulse (module-protocol-pulse/pulse-server.c) serves the same
// wire. Pure: no host call, no allocation; tests/audio_pulse_tests.cpp
// round-trips fixtures written from those sources.
//
// Transport (the only one we speak): inline. Every frame is a 20-byte
// descriptor of five big-endian u32 (length, channel, offset high, offset
// low, flags), then `length` payload bytes. Control packets have channel
// 0xFFFFFFFF and a tagstruct payload; audio is a memblock frame on the
// stream's channel, its offset a seek offset and its flags' low byte the
// seek mode. We never set the SHM or memfd bits in AUTH, so no server
// sends SHM descriptors; a frame with SHM flags is a protocol violation.
//
// We announce protocol version 32 and read every reply in that version's
// layout; the server writes by our version (protocol-native.c compares
// c->version).

#include "stxlib/audio.hpp"
#include "stxlib/buffer.hpp"
#include "stxlib/result.hpp"
#include "stxlib/text_view.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::audio::detail::pulse {

// native-common.h's enum, by value.
enum class Command : u32 {
    error = 0,
    timeout = 1,
    reply = 2,
    create_playback_stream = 3,
    delete_playback_stream = 4,
    create_record_stream = 5,
    delete_record_stream = 6,
    exit = 7,
    auth = 8,
    set_client_name = 9,
    lookup_sink = 10,
    lookup_source = 11,
    drain_playback_stream = 12,
    stat = 13,
    get_playback_latency = 14,
    get_server_info = 20,
    get_sink_info = 21,
    get_sink_info_list = 22,
    get_source_info = 23,
    get_source_info_list = 24,
    subscribe = 35,
    cork_playback_stream = 41,
    flush_playback_stream = 42,
    trigger_playback_stream = 43,
    get_record_latency = 57,
    cork_record_stream = 58,
    flush_record_stream = 59,
    prebuf_playback_stream = 60,
    request = 61,
    overflow = 62,
    underflow = 63,
    playback_stream_killed = 64,
    record_stream_killed = 65,
    subscribe_event = 66,
    playback_stream_suspended = 76,
    record_stream_suspended = 77,
    playback_stream_moved = 78,
    record_stream_moved = 79,
    started = 86,
    playback_stream_event = 92,
    record_stream_event = 93,
    playback_buffer_attr_changed = 94,
    record_buffer_attr_changed = 95,
    register_memfd_shmid = 103,
};

// tagstruct.h's tags.
namespace tag {
inline constexpr Byte string = 't';
inline constexpr Byte string_null = 'N';
inline constexpr Byte u32_value = 'L';
inline constexpr Byte u8_value = 'B';
inline constexpr Byte u64_value = 'R';
inline constexpr Byte s64_value = 'r';
inline constexpr Byte sample_spec = 'a';
inline constexpr Byte arbitrary = 'x';
inline constexpr Byte boolean_true = '1';
inline constexpr Byte boolean_false = '0';
inline constexpr Byte timeval = 'T';
inline constexpr Byte usec = 'U';
inline constexpr Byte channel_map = 'm';
inline constexpr Byte cvolume = 'v';
inline constexpr Byte proplist = 'P';
inline constexpr Byte volume = 'V';
inline constexpr Byte format_info = 'f';
} // namespace tag

inline constexpr u32 control_channel = 0xFFFFFFFFU;
inline constexpr u32 invalid_index = 0xFFFFFFFFU;
inline constexpr u32 default_value = 0xFFFFFFFFU; // (uint32_t) -1 in a buffer attribute: the server's choice
inline constexpr usize descriptor_bytes = 20;
// The largest frame we accept; the server's own limit is 16 MiB
// (pstream.c, FRAME_SIZE_MAX_ALLOW). Ours bounds every allocation that a
// peer's frame sizes.
inline constexpr usize maximum_frame_bytes = static_cast<usize>(2) << 20;
inline constexpr u32 protocol_version = 32;
inline constexpr u32 version_mask = 0x0000FFFFU;  // pulse/internal.h PA_PROTOCOL_VERSION_MASK
inline constexpr u32 flag_shm = 0x80000000U;      // PA_PROTOCOL_FLAG_SHM
inline constexpr u32 flag_memfd = 0x40000000U;    // PA_PROTOCOL_FLAG_MEMFD
inline constexpr u32 frame_shm_mask = 0xFF000000U; // pstream.c PA_FLAG_SHMMASK
inline constexpr usize cookie_bytes = 256;        // PA_NATIVE_COOKIE_LENGTH
inline constexpr u32 volume_norm = 0x10000U;      // PA_VOLUME_NORM

// pulse/sample.h's pa_sample_format_t, by value.
enum class SampleCode : u8 {
    u8_value = 0,
    alaw = 1,
    ulaw = 2,
    s16le = 3,
    s16be = 4,
    float32le = 5,
    float32be = 6,
    s32le = 7,
    s32be = 8,
    s24le = 9,
    s24be = 10,
    s24_32le = 11,
    s24_32be = 12,
};

// pulse/channelmap.h's positions we use.
inline constexpr u8 position_mono = 0;
inline constexpr u8 position_front_left = 1;
inline constexpr u8 position_front_right = 2;

// pulse/def.h's subscription masks and event fields.
inline constexpr u32 subscribe_sink = 0x0001U;
inline constexpr u32 subscribe_source = 0x0002U;
inline constexpr u32 subscribe_server = 0x0080U;
inline constexpr u32 event_facility_mask = 0x000FU;
inline constexpr u32 event_facility_sink = 0x0000U;
inline constexpr u32 event_facility_source = 0x0001U;
inline constexpr u32 event_facility_server = 0x0007U;
inline constexpr u32 event_type_mask = 0x0030U;
inline constexpr u32 event_type_new = 0x0000U;
inline constexpr u32 event_type_change = 0x0010U;
inline constexpr u32 event_type_remove = 0x0020U;

struct Descriptor final {
    u32 length{0};
    u32 channel{control_channel};
    u32 offset_high{0};
    u32 offset_low{0};
    u32 flags{0};
};

void encode_descriptor(const Descriptor& descriptor, Byte* out) noexcept;
[[nodiscard]] Descriptor decode_descriptor(const Byte* in) noexcept;

struct SampleSpec final {
    SampleCode format{SampleCode::float32le};
    u8 channels{2};
    u32 rate{48000};
};

// Maps a device format onto Pulse's code, and back; false for
// a format the other side has no code for.
[[nodiscard]] bool sample_code_of(SampleFormat format, SampleCode& code) noexcept;
[[nodiscard]] bool sample_format_of(SampleCode code, SampleFormat& format) noexcept;

struct BufferAttributes final {
    u32 maxlength{default_value};
    u32 tlength{default_value};
    u32 prebuf{default_value};
    u32 minreq{default_value};
    u32 fragsize{default_value};
};

// A tagstruct written into fixed storage. A put that does not fit marks the
// writer failed and writes nothing more; the caller checks ok() once.
class TagWriter final {
public:
    explicit TagWriter(MutableView<Byte> storage) noexcept : storage_(storage) {}

    [[nodiscard]] bool ok() const noexcept { return !failed_; }
    [[nodiscard]] usize size() const noexcept { return used_; }
    [[nodiscard]] View<Byte> written() const noexcept { return View<Byte>(storage_.data(), used_); }

    void put_u32(u32 value) noexcept;
    void put_u8(u8 value) noexcept;
    void put_u64(u64 value) noexcept;
    void put_s64(i64 value) noexcept;
    void put_usec(u64 microseconds) noexcept;
    void put_boolean(bool value) noexcept;
    // A NUL-terminated string; text must hold no NUL.
    void put_string(TextView text) noexcept;
    void put_null_string() noexcept;
    void put_arbitrary(View<Byte> bytes) noexcept;
    void put_sample_spec(const SampleSpec& spec) noexcept;
    void put_channel_map(View<u8> positions) noexcept;
    void put_cvolume(u8 channels, u32 volume) noexcept;
    void put_timeval(u32 seconds, u32 microseconds) noexcept;
    // A property list of string values (each stored with its NUL, as
    // pa_proplist_sets does); `keys` and `values` pair up.
    void put_proplist(View<TextView> keys, View<TextView> values) noexcept;
    // A format info of `encoding` with an empty property list.
    void put_format_info(u8 encoding) noexcept;

private:
    bool room(usize bytes) noexcept;
    void raw_u8(u8 value) noexcept;
    void raw_u32(u32 value) noexcept;
    void raw_bytes(const Byte* bytes, usize count) noexcept;

    MutableView<Byte> storage_;
    usize used_{0};
    bool failed_{false};
};

// A tagstruct read from a borrowed payload. A get whose tag or length does
// not match marks the reader failed; every later get fails too.
class TagReader final {
public:
    explicit TagReader(View<Byte> payload) noexcept : payload_(payload) {}

    [[nodiscard]] bool ok() const noexcept { return !failed_; }
    [[nodiscard]] bool at_end() const noexcept { return !failed_ && read_ == payload_.count(); }
    [[nodiscard]] usize position() const noexcept { return read_; }

    bool get_u32(u32& value) noexcept;
    bool get_u8(u8& value) noexcept;
    bool get_u64(u64& value) noexcept;
    bool get_s64(i64& value) noexcept;
    bool get_usec(u64& value) noexcept;
    bool get_boolean(bool& value) noexcept;
    // A string or the null string (`present` false). The text is borrowed
    // from the payload and checked as UTF-8.
    bool get_string(TextView& text, bool& present) noexcept;
    bool get_arbitrary(View<Byte>& bytes) noexcept;
    bool get_sample_spec(SampleSpec& spec) noexcept;
    // Up to 32 positions (PA_CHANNELS_MAX); the count is returned.
    bool get_channel_map(u8& channels) noexcept;
    bool get_cvolume(u8& channels) noexcept;
    bool get_volume(u32& value) noexcept;
    bool get_timeval(u32& seconds, u32& microseconds) noexcept;
    // Reads a property list; when `key` is present, `value` receives its
    // string value (without the NUL) and `found` says whether it was.
    bool get_proplist(TextView key, TextView& value, bool& found) noexcept;
    bool get_format_info() noexcept;

private:
    bool expect(Byte tag_value) noexcept;
    bool raw_u8(u8& value) noexcept;
    bool raw_u32(u32& value) noexcept;
    bool fail() noexcept;

    View<Byte> payload_;
    usize read_{0};
    bool failed_{false};
};

// ---- control packets ----

// A control packet in fixed storage: the descriptor, then the command, the
// tag and the command's fields (writer()). finish() writes the length.
inline constexpr usize control_packet_capacity = 2048;

class ControlPacket final {
public:
    ControlPacket(Command command, u32 request_tag) noexcept;
    ControlPacket(const ControlPacket&) = delete;
    ControlPacket& operator=(const ControlPacket&) = delete;
    ControlPacket(ControlPacket&&) = delete;
    ControlPacket& operator=(ControlPacket&&) = delete;
    ~ControlPacket() = default;

    [[nodiscard]] TagWriter& writer() noexcept { return writer_; }
    // The whole frame; empty when a put did not fit.
    [[nodiscard]] View<Byte> finish() noexcept;

private:
    Byte bytes_[control_packet_capacity]{};
    TagWriter writer_;
};

// The requests the client sends. Each returns the finished frame borrowed
// from `packet`, or an empty view when it did not fit.
View<Byte> build_auth(ControlPacket& packet STXLIB_LIFETIMEBOUND, View<Byte> cookie) noexcept;
View<Byte> build_set_client_name(ControlPacket& packet STXLIB_LIFETIMEBOUND, TextView application_name) noexcept;
// A command with no fields (server info, the lists).
View<Byte> build_simple(ControlPacket& packet STXLIB_LIFETIMEBOUND) noexcept;
View<Byte> build_subscribe(ControlPacket& packet STXLIB_LIFETIMEBOUND, u32 mask) noexcept;

struct StreamRequest final {
    SampleSpec spec{};
    TextView device{};   // empty: the default (sent as the null string)
    BufferAttributes attributes{};
    bool corked{true};
    TextView media_name{}; // media.name
};
View<Byte> build_create_playback_stream(ControlPacket& packet STXLIB_LIFETIMEBOUND, const StreamRequest& request) noexcept;
View<Byte> build_create_record_stream(ControlPacket& packet STXLIB_LIFETIMEBOUND, const StreamRequest& request) noexcept;
// CORK, DELETE, DRAIN, FLUSH, TRIGGER on one stream: the channel, and for
// CORK the corked flag.
View<Byte> build_stream_command(ControlPacket& packet STXLIB_LIFETIMEBOUND, u32 channel) noexcept;
View<Byte> build_cork(ControlPacket& packet STXLIB_LIFETIMEBOUND, u32 channel, bool corked) noexcept;

// ---- parsing what the server sends ----

// A control packet's first two fields.
struct PacketHead final {
    Command command{Command::error};
    u32 tag{0};
};
[[nodiscard]] bool read_head(TagReader& reader, PacketHead& head) noexcept;

// AUTH's reply: the server's version word (flags in the high bits).
[[nodiscard]] bool read_auth_reply(TagReader& reader, u32& server_version) noexcept;
[[nodiscard]] bool read_client_name_reply(TagReader& reader, u32& client_index) noexcept;

struct ServerInfo final {
    DeviceText default_sink{};
    DeviceText default_source{};
    SampleSpec spec{};
};
[[nodiscard]] bool read_server_info(TagReader& reader, ServerInfo& info) noexcept;

// GET_SINK_INFO_LIST's or GET_SOURCE_INFO_LIST's reply in version 32's
// layout (protocol-native.c sink_fill_tagstruct, source_fill_tagstruct):
// appends one DeviceInfo per entry. Monitor sources are left out of a
// capture list.
[[nodiscard]] bool read_device_list(TagReader& reader, Direction direction, const DeviceText& default_name,
                                    DeviceList& devices) noexcept;

struct StreamReply final {
    u32 channel{0};
    u32 stream_index{0};
    u32 missing{0}; // playback: bytes the server wants first
    BufferAttributes attributes{};
    SampleSpec spec{};
    u32 device_index{invalid_index};
    DeviceText device_name{};
    bool suspended{false};
    u64 device_latency_usec{0};
};
[[nodiscard]] bool read_playback_reply(TagReader& reader, StreamReply& reply) noexcept;
[[nodiscard]] bool read_record_reply(TagReader& reader, StreamReply& reply) noexcept;

// REQUEST: the channel and the bytes the server wants.
[[nodiscard]] bool read_request(TagReader& reader, u32& channel, u32& bytes) noexcept;
// A notification whose first field is the stream's channel (killed,
// started, underflow, overflow, suspended, moved, buffer attributes).
[[nodiscard]] bool read_channel(TagReader& reader, u32& channel) noexcept;
[[nodiscard]] bool read_subscribe_event(TagReader& reader, u32& event, u32& index) noexcept;
[[nodiscard]] bool read_error(TagReader& reader, u32& code) noexcept;

// ---- reassembly ----

// Collects bytes from the socket into whole frames. Storage is fixed at
// maximum_frame_bytes + descriptor_bytes; a frame larger than that, or one
// with SHM flags, is a protocol violation.
class FrameAssembler final {
public:
    enum class Status : u8 {
        need_more = 0,
        frame = 1,     // frame() and payload() hold one whole frame
        violation = 2, // the stream cannot be read further
    };

    // Allocates the storage. Failure: out_of_memory.
    [[nodiscard]] OperationStatus allocate() noexcept;

    // Takes as many of `bytes` as fit; returns them.
    usize append(View<Byte> bytes) noexcept;
    // The next whole frame, if one is held. After Status::frame the frame
    // stays valid until the next call to next() or append().
    [[nodiscard]] Status next() noexcept;
    [[nodiscard]] const Descriptor& descriptor() const noexcept { return current_; }
    [[nodiscard]] View<Byte> payload() const noexcept;

private:
    Buffer<Byte> storage_{};
    usize filled_{0};
    usize consumed_{0}; // bytes of the frame handed out last
    Descriptor current_{};
    bool violated_{false};
};

} // namespace stxlib::audio::detail::pulse
