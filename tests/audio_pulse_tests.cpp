// The PulseAudio native protocol, ours (src/audio/pulse_wire.cpp,
// pulse_session.cpp), against sessions written from the protocol's
// definition: PulseAudio v17.0's src/pulsecore/tagstruct.c (each tag's
// bytes), pstream.c (the frame descriptor), native-common.h (command
// numbers) and protocol-native.c (each command's fields for a client of
// version 32). Nothing here comes from libpulse's output.
//
// The class of defect: a field written or read in the wrong order, width,
// tag or byte order; a version-dependent field missing or extra; a frame
// cut where the socket cuts it; a malformed or hostile frame read past its
// end. So:
//   - every tag's encoding is spelled out byte by byte and compared, and
//     read back;
//   - the client's requests (AUTH, SET_CLIENT_NAME, the simple requests,
//     CREATE_PLAYBACK_STREAM, CREATE_RECORD_STREAM, CORK) are compared with
//     fixtures built by an encoder written here from the definition alone;
//   - recorded server sessions (list mode; stream mode with credits,
//     memblocks, moves, suspends, a kill; refusals) are replayed through
//     the session at every cut from 1 byte to the whole, and must end in
//     the same state;
//   - every truncation of every server packet is refused without reading
//     past it, and SHM descriptors and oversized frames end the session.

#include "audio/pulse_session.hpp"
#include "audio/pulse_wire.hpp"

#include "test_support.hpp"

#include <cstddef>
#include <cstring>
#include <vector>

namespace {

using stxlib::Byte;
using stxlib::TextView;
using stxlib::u32;
using stxlib::u64;
using stxlib::u8;
using stxlib::usize;
using stxlib::View;
using stxlib::audio::DeviceList;
using stxlib::audio::Direction;
using stxlib::audio::detail::PulseSignal;
namespace pulse = stxlib::audio::detail::pulse;

// ---- an encoder written from tagstruct.c, independent of pulse_wire ----

struct Bytes final {
    std::vector<Byte> data;

    void raw8(const u32 value) { data.push_back(static_cast<Byte>(value & 0xFFU)); }
    void raw32(const u32 value) {
        raw8(value >> 24U);
        raw8(value >> 16U);
        raw8(value >> 8U);
        raw8(value);
    }
    void u32_tag(const u32 value) {
        raw8('L');
        raw32(value);
    }
    void u8_tag(const u32 value) {
        raw8('B');
        raw8(value);
    }
    void usec(const u64 value) {
        raw8('U');
        raw32(static_cast<u32>(value >> 32U));
        raw32(static_cast<u32>(value));
    }
    void boolean(const bool value) { raw8(value ? '1' : '0'); }
    void text(const char* const value) {
        raw8('t');
        for (usize index = 0; value[index] != 0; ++index) raw8(static_cast<u8>(value[index]));
        raw8(0);
    }
    void null_text() { raw8('N'); }
    void spec(const u32 format, const u32 channels, const u32 rate) {
        raw8('a');
        raw8(format);
        raw8(channels);
        raw32(rate);
    }
    void stereo_map() {
        raw8('m');
        raw8(2);
        raw8(1);
        raw8(2);
    }
    void cvolume(const u32 channels, const u32 volume) {
        raw8('v');
        raw8(channels);
        for (u32 channel = 0; channel < channels; ++channel) raw32(volume);
    }
    void volume(const u32 value) {
        raw8('V');
        raw32(value);
    }
    void arbitrary(const std::vector<Byte>& bytes) {
        raw8('x');
        raw32(static_cast<u32>(bytes.size()));
        data.insert(data.end(), bytes.begin(), bytes.end());
    }
    // A proplist of one string property (stored with its NUL).
    void proplist_one(const char* const key, const char* const value) {
        raw8('P');
        text(key);
        const usize length = std::strlen(value) + 1;
        u32_tag(static_cast<u32>(length));
        raw8('x');
        raw32(static_cast<u32>(length));
        for (usize index = 0; index < length; ++index) raw8(static_cast<u8>(value[index]));
        null_text();
    }
    void proplist_empty() {
        raw8('P');
        null_text();
    }
    void format_info_pcm() {
        raw8('f');
        u8_tag(1); // PA_ENCODING_PCM
        proplist_empty();
    }
    void append(const Bytes& other) { data.insert(data.end(), other.data.begin(), other.data.end()); }
};

// A control frame: the descriptor (length, channel -1, offset 0, flags 0),
// then the payload.
Bytes control_frame(const Bytes& payload) {
    Bytes frame;
    frame.raw32(static_cast<u32>(payload.data.size()));
    frame.raw32(0xFFFFFFFFU);
    frame.raw32(0);
    frame.raw32(0);
    frame.raw32(0);
    frame.append(payload);
    return frame;
}

Bytes head(const u32 command, const u32 tag) {
    Bytes payload;
    payload.u32_tag(command);
    payload.u32_tag(tag);
    return payload;
}

constexpr u32 command_error = 0;
constexpr u32 command_reply = 2;
constexpr u32 command_create_playback = 3;
constexpr u32 command_create_record = 5;
constexpr u32 command_auth = 8;
constexpr u32 command_set_client_name = 9;
constexpr u32 command_get_server_info = 20;
constexpr u32 command_get_sink_list = 22;
constexpr u32 command_get_source_list = 24;
constexpr u32 command_cork_playback = 41;
constexpr u32 command_request = 61;
constexpr u32 command_playback_killed = 64;
constexpr u32 command_playback_suspended = 76;
constexpr u32 command_playback_moved = 78;
constexpr u32 command_started = 86;

bool same(const View<Byte> left, const std::vector<Byte>& right) {
    if (left.count() != right.size()) return false;
    return left.count() == 0 || std::memcmp(left.data(), right.data(), right.size()) == 0;
}

// ---- tags ----

void tags_are_the_definitions_bytes() {
    Byte storage[256]{};
    pulse::TagWriter writer(stxlib::MutableView<Byte>(storage, sizeof(storage)));
    writer.put_u32(0x01020304U);
    writer.put_u8(0xAB);
    writer.put_u64(0x0102030405060708ULL);
    writer.put_usec(0x00000001FFFFFFFFULL);
    writer.put_boolean(true);
    writer.put_boolean(false);
    writer.put_string("ab");
    writer.put_null_string();
    pulse::SampleSpec spec{};
    spec.format = pulse::SampleCode::s16le;
    spec.channels = 2;
    spec.rate = 44100;
    writer.put_sample_spec(spec);
    writer.put_cvolume(2, 0x10000U);
    const Byte blob[3] = {9, 8, 7};
    writer.put_arbitrary(View<Byte>(blob, 3));
    CHECK(writer.ok());
    Bytes expected;
    expected.u32_tag(0x01020304U);
    expected.u8_tag(0xAB);
    expected.raw8('R');
    expected.raw32(0x01020304U);
    expected.raw32(0x05060708U);
    expected.usec(0x00000001FFFFFFFFULL);
    expected.boolean(true);
    expected.boolean(false);
    expected.text("ab");
    expected.null_text();
    expected.spec(3, 2, 44100);
    expected.cvolume(2, 0x10000U);
    expected.arbitrary(std::vector<Byte>{9, 8, 7});
    CHECK(same(writer.written(), expected.data));

    pulse::TagReader reader(writer.written());
    u32 value32 = 0;
    u8 value8 = 0;
    u64 value64 = 0;
    u64 microseconds = 0;
    bool yes = false;
    bool no = true;
    TextView text;
    bool present = false;
    TextView nothing;
    bool nothing_present = true;
    pulse::SampleSpec read_spec{};
    u8 volume_channels = 0;
    View<Byte> read_blob;
    CHECK(reader.get_u32(value32) && value32 == 0x01020304U);
    CHECK(reader.get_u8(value8) && value8 == 0xAB);
    CHECK(reader.get_u64(value64) && value64 == 0x0102030405060708ULL);
    CHECK(reader.get_usec(microseconds) && microseconds == 0x00000001FFFFFFFFULL);
    CHECK(reader.get_boolean(yes) && yes);
    CHECK(reader.get_boolean(no) && !no);
    CHECK(reader.get_string(text, present) && present && text == TextView("ab"));
    CHECK(reader.get_string(nothing, nothing_present) && !nothing_present);
    CHECK(reader.get_sample_spec(read_spec) && read_spec.format == pulse::SampleCode::s16le &&
          read_spec.channels == 2 && read_spec.rate == 44100);
    CHECK(reader.get_cvolume(volume_channels) && volume_channels == 2);
    CHECK(reader.get_arbitrary(read_blob) && read_blob.count() == 3 && read_blob[2] == 7);
    CHECK(reader.at_end());

    // A tag read as another fails, and the reader stays failed.
    pulse::TagReader wrong(writer.written());
    u8 not_a_u8 = 0;
    CHECK(!wrong.get_u8(not_a_u8));
    CHECK(!wrong.ok());
    CHECK(!wrong.get_u32(value32));

    // A writer out of room fails whole.
    Byte small[3]{};
    pulse::TagWriter cramped(stxlib::MutableView<Byte>(small, sizeof(small)));
    cramped.put_u32(1);
    CHECK(!cramped.ok());
}

void every_truncation_is_refused() {
    Bytes payload;
    payload.u32_tag(7);
    payload.text("sink");
    payload.spec(5, 2, 48000);
    payload.stereo_map();
    payload.cvolume(2, 0x10000U);
    payload.proplist_one("media.name", "x");
    payload.format_info_pcm();
    payload.usec(42);
    for (usize cut = 0; cut < payload.data.size(); ++cut) {
        pulse::TagReader reader(View<Byte>(payload.data.data(), cut));
        u32 index = 0;
        TextView name;
        bool present = false;
        pulse::SampleSpec spec{};
        u8 channels = 0;
        u8 volumes = 0;
        TextView value;
        bool found = false;
        u64 microseconds = 0;
        const bool whole = reader.get_u32(index) && reader.get_string(name, present) && reader.get_sample_spec(spec) &&
                           reader.get_channel_map(channels) && reader.get_cvolume(volumes) &&
                           reader.get_proplist("media.name", value, found) && reader.get_format_info() &&
                           reader.get_usec(microseconds);
        CHECK(!whole);
        CHECK(reader.position() <= cut);
    }
    // A string without its NUL inside the payload.
    const Byte open_string[3] = {'t', 'a', 'b'};
    pulse::TagReader reader(View<Byte>(open_string, 3));
    TextView text;
    bool present = false;
    CHECK(!reader.get_string(text, present));
    // An arbitrary that claims more than is there.
    Bytes lying;
    lying.raw8('x');
    lying.raw32(1000);
    lying.raw8(1);
    pulse::TagReader liar(View<Byte>(lying.data.data(), lying.data.size()));
    View<Byte> blob;
    CHECK(!liar.get_arbitrary(blob));
    // A string that is not UTF-8.
    const Byte bad_text[4] = {'t', 0xC3, 0x28, 0};
    pulse::TagReader bad(View<Byte>(bad_text, 4));
    CHECK(!bad.get_string(text, present));
}

// ---- the client's requests ----

std::vector<Byte> cookie_bytes() {
    std::vector<Byte> cookie(256);
    for (usize index = 0; index < cookie.size(); ++index) cookie[index] = static_cast<Byte>(index * 7U + 1U);
    return cookie;
}

void requests_match_the_definition() {
    const std::vector<Byte> cookie = cookie_bytes();
    {
        pulse::ControlPacket packet(pulse::Command::auth, 0);
        const View<Byte> frame = pulse::build_auth(packet, View<Byte>(cookie.data(), cookie.size()));
        Bytes payload = head(command_auth, 0);
        payload.u32_tag(32);
        payload.arbitrary(cookie);
        CHECK(same(frame, control_frame(payload).data));
    }
    {
        pulse::ControlPacket packet(pulse::Command::set_client_name, 1);
        const View<Byte> frame = pulse::build_set_client_name(packet, "Player");
        Bytes payload = head(command_set_client_name, 1);
        payload.proplist_one("application.name", "Player");
        CHECK(same(frame, control_frame(payload).data));
    }
    {
        pulse::ControlPacket packet(pulse::Command::get_server_info, 2);
        CHECK(same(pulse::build_simple(packet), control_frame(head(command_get_server_info, 2)).data));
    }
    {
        pulse::ControlPacket packet(pulse::Command::cork_playback_stream, 9);
        Bytes payload = head(command_cork_playback, 9);
        payload.u32_tag(5);
        payload.boolean(false);
        CHECK(same(pulse::build_cork(packet, 5, false), control_frame(payload).data));
    }
    pulse::StreamRequest request{};
    request.spec.format = pulse::SampleCode::float32le;
    request.spec.channels = 2;
    request.spec.rate = 48000;
    request.attributes.tlength = 19200;
    request.attributes.minreq = 4800;
    request.attributes.fragsize = 4800;
    request.corked = true;
    request.media_name = "Player";
    {
        // protocol-native.c, command_create_playback_stream, client v32.
        pulse::ControlPacket packet(pulse::Command::create_playback_stream, 3);
        const View<Byte> frame = pulse::build_create_playback_stream(packet, request);
        Bytes payload = head(command_create_playback, 3);
        payload.spec(5, 2, 48000);
        payload.stereo_map();
        payload.u32_tag(0xFFFFFFFFU); // sink index
        payload.null_text();          // sink name: the default
        payload.u32_tag(0xFFFFFFFFU); // maxlength
        payload.boolean(true);        // corked
        payload.u32_tag(19200);       // tlength
        payload.u32_tag(0xFFFFFFFFU); // prebuf
        payload.u32_tag(4800);        // minreq
        payload.u32_tag(0);           // sync id
        payload.cvolume(2, 0x10000U);
        for (int flag = 0; flag < 7; ++flag) payload.boolean(false); // v12
        payload.boolean(false);                                      // v13 start_muted
        payload.boolean(true);                                       // adjust_latency
        payload.proplist_one("media.name", "Player");
        payload.boolean(false); // v14 volume_set
        payload.boolean(false); // early_requests
        payload.boolean(false); // v15 muted_set
        payload.boolean(false); // dont_inhibit_auto_suspend
        payload.boolean(false); // fail_on_suspend
        payload.boolean(false); // v17 relative_volume
        payload.boolean(false); // v18 passthrough
        payload.u8_tag(0);      // v21 formats
        CHECK(same(frame, control_frame(payload).data));
    }
    {
        // command_create_record_stream, client v32.
        request.device = "alsa_input.usb";
        pulse::ControlPacket packet(pulse::Command::create_record_stream, 4);
        const View<Byte> frame = pulse::build_create_record_stream(packet, request);
        Bytes payload = head(command_create_record, 4);
        payload.spec(5, 2, 48000);
        payload.stereo_map();
        payload.u32_tag(0xFFFFFFFFU);
        payload.text("alsa_input.usb");
        payload.u32_tag(0xFFFFFFFFU); // maxlength
        payload.boolean(true);        // corked
        payload.u32_tag(4800);        // fragsize
        for (int flag = 0; flag < 7; ++flag) payload.boolean(false);
        payload.boolean(false); // v13 peak_detect
        payload.boolean(true);  // adjust_latency
        payload.proplist_one("media.name", "Player");
        payload.u32_tag(0xFFFFFFFFU); // direct_on_input
        payload.boolean(false);       // v14 early_requests
        payload.boolean(false);       // v15 dont_inhibit_auto_suspend
        payload.boolean(false);       // fail_on_suspend
        payload.u8_tag(0);            // v22 formats
        payload.cvolume(2, 0x10000U);
        for (int flag = 0; flag < 5; ++flag) payload.boolean(false);
        CHECK(same(frame, control_frame(payload).data));
    }
    // The descriptor round-trips.
    pulse::Descriptor descriptor{};
    descriptor.length = 0x00010203U;
    descriptor.channel = 5;
    descriptor.offset_high = 0xA0A1A2A3U;
    descriptor.offset_low = 0xB0B1B2B3U;
    descriptor.flags = 0x00000001U;
    Byte bytes[pulse::descriptor_bytes]{};
    pulse::encode_descriptor(descriptor, bytes);
    CHECK(bytes[0] == 0x00 && bytes[1] == 0x01 && bytes[2] == 0x02 && bytes[3] == 0x03);
    CHECK(bytes[7] == 5 && bytes[8] == 0xA0 && bytes[19] == 1);
    const pulse::Descriptor back = pulse::decode_descriptor(bytes);
    CHECK(back.length == descriptor.length && back.channel == 5 && back.offset_high == descriptor.offset_high &&
          back.offset_low == descriptor.offset_low && back.flags == 1);
}

// ---- recorded server sessions ----

Bytes server_handshake(const u32 version) {
    Bytes server;
    Bytes auth = head(command_reply, 0);
    auth.u32_tag(version);
    server.append(control_frame(auth));
    Bytes name = head(command_reply, 1);
    name.u32_tag(7);
    server.append(control_frame(name));
    // command_get_server_info's reply.
    Bytes info = head(command_reply, 2);
    info.text("pulseaudio");
    info.text("17.0");
    info.text("user");
    info.text("host");
    info.spec(3, 2, 44100);
    info.text("alsa_output.pci");
    info.text("alsa_input.pci");
    info.u32_tag(0x1234U);
    info.stereo_map();
    server.append(control_frame(info));
    return server;
}

// One sink or source entry as sink_fill_tagstruct / source_fill_tagstruct
// write it for a client of version 32.
void device_entry(Bytes& out, const u32 index, const char* const name, const char* const description,
                  const u32 monitor_index, const bool monitor_named) {
    out.u32_tag(index);
    out.text(name);
    out.text(description);
    out.spec(3, 2, 48000);
    out.stereo_map();
    out.u32_tag(1);               // owner module
    out.cvolume(2, 0x10000U);
    out.boolean(false);           // muted
    out.u32_tag(monitor_index);   // monitor source (sinks) / monitor of (sources)
    if (monitor_named) {
        out.text("monitor");
    } else {
        out.null_text();
    }
    out.usec(5000);               // latency
    out.text("module-alsa-card.c");
    out.u32_tag(0x0001U);         // flags
    out.proplist_one("device.class", "sound"); // v13
    out.usec(10000);              // configured latency
    out.volume(0x10000U);         // v15 base volume
    out.u32_tag(0);               // state
    out.u32_tag(65537);           // volume steps
    out.u32_tag(0);               // card
    out.u32_tag(1);               // v16 ports
    out.text("analog-output");
    out.text("Analog Output");
    out.u32_tag(9900);            // priority
    out.u32_tag(2);               // v24 available
    out.text("analog-output");    // active port
    out.u8_tag(1);                // v21/v22 formats
    out.format_info_pcm();
}

Bytes list_session() {
    Bytes server = server_handshake(35);
    Bytes sinks = head(command_reply, 3);
    device_entry(sinks, 0, "alsa_output.pci", "Built-in Audio", 1, true);
    device_entry(sinks, 1, "bluez_sink.headset", "Headset", 3, true);
    server.append(control_frame(sinks));
    Bytes sources = head(command_reply, 4);
    device_entry(sources, 1, "alsa_output.pci.monitor", "Monitor of Built-in Audio", 0, true);
    device_entry(sources, 2, "alsa_input.pci", "Built-in Microphone", 0xFFFFFFFFU, false);
    server.append(control_frame(sources));
    return server;
}

struct Seen final {
    std::vector<PulseSignal> signals;
    std::vector<Direction> directions;
    std::vector<Byte> recorded;
    int recreated{0};
    int refused{0};
};

void on_recorded(void* const context, const View<Byte> bytes) noexcept {
    Seen& seen = *static_cast<Seen*>(context);
    seen.recorded.insert(seen.recorded.end(), bytes.data(), bytes.data() + bytes.count());
}

void on_signal(void* const context, const PulseSignal signal, const Direction direction) noexcept {
    Seen& seen = *static_cast<Seen*>(context);
    seen.signals.push_back(signal);
    seen.directions.push_back(direction);
}

void on_recreated(void* const context, const Direction direction, const bool created) noexcept {
    Seen& seen = *static_cast<Seen*>(context);
    static_cast<void>(direction);
    if (created) {
        ++seen.recreated;
    } else {
        ++seen.refused;
    }
}

// Replays `server` through a fresh session in pieces of `cut` bytes.
void replay(pulse::Session& session, const Bytes& server, const usize cut) {
    usize at = 0;
    while (at < server.data.size()) {
        const usize count = cut < server.data.size() - at ? cut : server.data.size() - at;
        static_cast<void>(session.receive(View<Byte>(server.data.data() + at, count)));
        // The client sends between reads; what it sent is checked apart.
        session.sent(session.outgoing().count());
        at += count;
    }
}

void begin(pulse::Session& session, Seen& seen, const pulse::SessionMode mode, const bool playback, const bool capture,
           const std::vector<Byte>& cookie) {
    CHECK(session.allocate().succeeded());
    pulse::SessionSetup setup{};
    setup.mode = mode;
    setup.application_name = "Player";
    setup.cookie = View<Byte>(cookie.data(), cookie.size());
    setup.playback = playback;
    setup.capture = capture;
    setup.playback_request.spec.format = pulse::SampleCode::float32le;
    setup.playback_request.spec.channels = 2;
    setup.playback_request.spec.rate = 48000;
    setup.capture_request = setup.playback_request;
    const pulse::SessionHandler handler{.context = &seen, .recorded = &on_recorded, .signal = &on_signal,
                                        .recreated = &on_recreated};
    session.begin(setup, handler);
}

void list_session_at_every_cut() {
    const Bytes server = list_session();
    const std::vector<Byte> cookie = cookie_bytes();
    for (usize cut = 1; cut <= server.data.size(); ++cut) {
        pulse::Session session;
        Seen seen;
        begin(session, seen, pulse::SessionMode::list, false, false, cookie);
        replay(session, server, cut);
        const bool ready = session.phase() == pulse::SessionPhase::ready;
        CHECK(ready);
        if (!ready) return;
        CHECK(session.server_version() == 35);
        CHECK(session.server().default_sink.equals("alsa_output.pci"));
        const DeviceList& devices = session.devices();
        // Two sinks, and the microphone: the monitor source is left out.
        CHECK(devices.count() == 3);
        if (devices.count() != 3) return;
        CHECK(devices[0].id.equals("alsa_output.pci") && devices[0].is_default);
        CHECK(devices[0].name.equals("Built-in Audio") && devices[0].direction == Direction::playback);
        CHECK(devices[1].id.equals("bluez_sink.headset") && !devices[1].is_default);
        CHECK(devices[2].id.equals("alsa_input.pci") && devices[2].is_default);
        CHECK(devices[2].direction == Direction::capture && devices[2].rate == 48000 && devices[2].channels == 2);
        CHECK(seen.signals.empty());
    }
}

// The client's first turn is AUTH then SET_CLIENT_NAME, byte for byte.
void session_opens_with_auth() {
    const std::vector<Byte> cookie = cookie_bytes();
    pulse::Session session;
    Seen seen;
    begin(session, seen, pulse::SessionMode::list, false, false, cookie);
    Bytes auth = head(command_auth, 0);
    auth.u32_tag(32);
    auth.arbitrary(cookie);
    Bytes name = head(command_set_client_name, 1);
    name.proplist_one("application.name", "Player");
    Bytes expected = control_frame(auth);
    expected.append(control_frame(name));
    CHECK(same(session.outgoing(), expected.data));
    // After the handshake the list requests follow, tags 3 and 4.
    Bytes server = server_handshake(35);
    static_cast<void>(session.receive(View<Byte>(server.data.data(), server.data.size())));
    Bytes info = control_frame(head(command_get_server_info, 2));
    Bytes sinks = control_frame(head(command_get_sink_list, 3));
    Bytes after = expected;
    after.append(info);
    after.append(sinks);
    CHECK(same(session.outgoing(), after.data));
    // The sources' request follows the sinks' reply.
    Bytes sink_reply = head(command_reply, 3);
    device_entry(sink_reply, 0, "alsa_output.pci", "Built-in Audio", 1, true);
    Bytes frame = control_frame(sink_reply);
    static_cast<void>(session.receive(View<Byte>(frame.data.data(), frame.data.size())));
    after.append(control_frame(head(command_get_source_list, 4)));
    CHECK(same(session.outgoing(), after.data));
}

// A playback stream's life: created (tag 3), credited, started, moved,
// suspended, recorded memblocks on a record stream (tag 4), then killed.
Bytes stream_session() {
    Bytes server = server_handshake(35);
    // command_create_playback_stream's reply for a client of version 32.
    Bytes playback = head(command_reply, 3);
    playback.u32_tag(5);        // channel
    playback.u32_tag(11);       // sink input index
    playback.u32_tag(19200);    // missing
    playback.u32_tag(4194304);  // maxlength
    playback.u32_tag(19200);    // tlength
    playback.u32_tag(19200);    // prebuf
    playback.u32_tag(4800);     // minreq
    playback.spec(5, 2, 48000); // v12
    playback.stereo_map();
    playback.u32_tag(0);
    playback.text("alsa_output.pci");
    playback.boolean(false);
    playback.usec(25000); // v13
    playback.format_info_pcm(); // v21
    server.append(control_frame(playback));
    // command_create_record_stream's reply.
    Bytes record = head(command_reply, 4);
    record.u32_tag(6);       // channel
    record.u32_tag(12);      // source output index
    record.u32_tag(4194304); // maxlength
    record.u32_tag(4800);    // fragsize
    record.spec(5, 2, 48000);
    record.stereo_map();
    record.u32_tag(2);
    record.text("alsa_input.pci");
    record.boolean(false);
    record.usec(10000);
    record.format_info_pcm(); // v22
    server.append(control_frame(record));
    // Credit, a start notice, a memblock on the record channel.
    Bytes request = head(command_request, 0xFFFFFFFFU);
    request.u32_tag(5);
    request.u32_tag(4800);
    server.append(control_frame(request));
    Bytes started = head(command_started, 0xFFFFFFFFU);
    started.u32_tag(5);
    server.append(control_frame(started));
    Bytes memblock;
    memblock.raw32(8);
    memblock.raw32(6);
    memblock.raw32(0);
    memblock.raw32(0);
    memblock.raw32(0);
    for (u32 index = 0; index < 8; ++index) memblock.raw8(index + 1U);
    server.append(memblock);
    // A request for a channel that is not ours is ignored.
    Bytes stray = head(command_request, 0xFFFFFFFFU);
    stray.u32_tag(99);
    stray.u32_tag(1000);
    server.append(control_frame(stray));
    Bytes moved = head(command_playback_moved, 0xFFFFFFFFU);
    moved.u32_tag(5);
    moved.u32_tag(1);
    moved.text("bluez_sink.headset");
    moved.boolean(false);
    server.append(control_frame(moved));
    Bytes suspended = head(command_playback_suspended, 0xFFFFFFFFU);
    suspended.u32_tag(5);
    suspended.boolean(true);
    server.append(control_frame(suspended));
    Bytes killed = head(command_playback_killed, 0xFFFFFFFFU);
    killed.u32_tag(5);
    server.append(control_frame(killed));
    return server;
}

void stream_session_at_every_cut() {
    const Bytes server = stream_session();
    const std::vector<Byte> cookie = cookie_bytes();
    for (usize cut = 1; cut <= server.data.size(); ++cut) {
        pulse::Session session;
        Seen seen;
        begin(session, seen, pulse::SessionMode::stream, true, true, cookie);
        replay(session, server, cut);
        CHECK(session.phase() == pulse::SessionPhase::ready);
        CHECK(session.playback().channel == 5 && session.playback().stream_index == 11);
        CHECK(session.playback().attributes.tlength == 19200 && session.playback().attributes.minreq == 4800);
        CHECK(session.playback().spec.rate == 48000 && session.playback().device_latency_usec == 25000);
        CHECK(session.playback().device_name.equals("alsa_output.pci"));
        CHECK(session.record().channel == 6 && session.record().attributes.fragsize == 4800);
        // Killed: the playback stream is gone and its credit with it; the
        // record stream lives.
        CHECK(!session.playback_alive());
        CHECK(session.record_alive());
        CHECK(session.credit() == 0);
        CHECK(seen.recorded.size() == 8 && seen.recorded[0] == 1 && seen.recorded[7] == 8);
        const bool signals = seen.signals.size() == 3 && seen.signals[0] == PulseSignal::stream_moved &&
                             seen.signals[1] == PulseSignal::stream_suspended &&
                             seen.signals[2] == PulseSignal::stream_killed;
        CHECK(signals);
        if (!signals) return;
        CHECK(seen.directions[2] == Direction::playback);
    }
}

// Credits add up and memblocks take them off; a killed default follower is
// created again.
void credits_and_recreation() {
    const std::vector<Byte> cookie = cookie_bytes();
    pulse::Session session;
    Seen seen;
    begin(session, seen, pulse::SessionMode::stream, true, false, cookie);
    Bytes server = server_handshake(35);
    Bytes playback = head(command_reply, 3);
    playback.u32_tag(5);
    playback.u32_tag(11);
    playback.u32_tag(1000);
    for (int field = 0; field < 4; ++field) playback.u32_tag(4096);
    playback.spec(5, 2, 48000);
    playback.stereo_map();
    playback.u32_tag(0);
    playback.text("alsa_output.pci");
    playback.boolean(false);
    playback.usec(0);
    playback.format_info_pcm();
    server.append(control_frame(playback));
    Bytes request = head(command_request, 0xFFFFFFFFU);
    request.u32_tag(5);
    request.u32_tag(24);
    server.append(control_frame(request));
    static_cast<void>(session.receive(View<Byte>(server.data.data(), server.data.size())));
    CHECK(session.phase() == pulse::SessionPhase::ready);
    CHECK(session.credit() == 1024);
    session.sent(session.outgoing().count());
    const Byte audio[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    Byte frame[pulse::descriptor_bytes + 16]{};
    session.frame_playback(View<Byte>(audio, 16), frame);
    CHECK(session.credit() == 1008);
    const pulse::Descriptor descriptor = pulse::decode_descriptor(frame);
    CHECK(descriptor.length == 16 && descriptor.channel == 5 && descriptor.flags == 0 && descriptor.offset_low == 0);
    CHECK(frame[pulse::descriptor_bytes] == 1 && frame[pulse::descriptor_bytes + 15] == 16);
    // Killed, then created again: the request goes out with a new tag.
    Bytes killed = head(command_playback_killed, 0xFFFFFFFFU);
    killed.u32_tag(5);
    Bytes killed_frame = control_frame(killed);
    static_cast<void>(session.receive(View<Byte>(killed_frame.data.data(), killed_frame.data.size())));
    CHECK(!session.playback_alive());
    session.recreate(Direction::playback);
    CHECK(!session.outgoing().empty());
    session.sent(session.outgoing().count());
    Bytes again = head(command_reply, 4);
    again.u32_tag(8);
    again.u32_tag(13);
    again.u32_tag(4096);
    for (int field = 0; field < 4; ++field) again.u32_tag(4096);
    again.spec(5, 2, 48000);
    again.stereo_map();
    again.u32_tag(1);
    again.text("bluez_sink.headset");
    again.boolean(false);
    again.usec(0);
    again.format_info_pcm();
    Bytes again_frame = control_frame(again);
    static_cast<void>(session.receive(View<Byte>(again_frame.data.data(), again_frame.data.size())));
    CHECK(seen.recreated == 1);
    CHECK(session.playback_alive() && session.playback().channel == 8 && session.credit() == 4096);
    // A refused re-creation reports, and the session goes on.
    session.recreate(Direction::playback);
    session.sent(session.outgoing().count());
    Bytes refusal = head(command_error, 6);
    refusal.u32_tag(5); // PA_ERR_NOENTITY
    Bytes refusal_frame = control_frame(refusal);
    CHECK(session.receive(View<Byte>(refusal_frame.data.data(), refusal_frame.data.size())));
    CHECK(seen.refused == 1 && session.last_error() == 5);
}

// What ends a session: AUTH refused, an old server, a reply cut short, an
// unknown command, SHM descriptors, a frame larger than we take, a close.
void hostile_and_failed_sessions() {
    const std::vector<Byte> cookie = cookie_bytes();
    {
        pulse::Session session;
        Seen seen;
        begin(session, seen, pulse::SessionMode::list, false, false, cookie);
        Bytes refusal = head(command_error, 0);
        refusal.u32_tag(1); // PA_ERR_ACCESS
        Bytes frame = control_frame(refusal);
        CHECK(!session.receive(View<Byte>(frame.data.data(), frame.data.size())));
        CHECK(session.phase() == pulse::SessionPhase::ended);
        CHECK(seen.signals.size() == 1 && seen.signals[0] == PulseSignal::error_reply);
    }
    {
        pulse::Session session;
        Seen seen;
        begin(session, seen, pulse::SessionMode::list, false, false, cookie);
        Bytes old = head(command_reply, 0);
        old.u32_tag(12);
        Bytes frame = control_frame(old);
        CHECK(!session.receive(View<Byte>(frame.data.data(), frame.data.size())));
        CHECK(seen.signals.size() == 1 && seen.signals[0] == PulseSignal::protocol_violation);
    }
    // Every truncation of the server-info reply's payload, framed whole.
    {
        Bytes info = head(command_reply, 2);
        info.text("pulseaudio");
        info.text("17.0");
        info.text("user");
        info.text("host");
        info.spec(3, 2, 44100);
        info.text("sink");
        info.text("source");
        info.u32_tag(1);
        info.stereo_map();
        for (usize cut = 0; cut < info.data.size(); ++cut) {
            pulse::Session session;
            Seen seen;
            begin(session, seen, pulse::SessionMode::list, false, false, cookie);
            // Keep AUTH and the name replies; replace the info reply.
            Bytes auth = head(command_reply, 0);
            auth.u32_tag(35);
            Bytes name = head(command_reply, 1);
            name.u32_tag(7);
            Bytes truncated;
            truncated.data.assign(info.data.begin(), info.data.begin() + static_cast<std::ptrdiff_t>(cut));
            Bytes server = control_frame(auth);
            server.append(control_frame(name));
            server.append(control_frame(truncated));
            static_cast<void>(session.receive(View<Byte>(server.data.data(), server.data.size())));
            CHECK(session.phase() == pulse::SessionPhase::ended);
        }
    }
    {
        pulse::Session session;
        Seen seen;
        begin(session, seen, pulse::SessionMode::list, false, false, cookie);
        Bytes unknown = head(200, 0xFFFFFFFFU);
        Bytes frame = control_frame(unknown);
        CHECK(!session.receive(View<Byte>(frame.data.data(), frame.data.size())));
    }
    {
        pulse::Session session;
        Seen seen;
        begin(session, seen, pulse::SessionMode::list, false, false, cookie);
        Bytes shm;
        shm.raw32(16);
        shm.raw32(5);
        shm.raw32(0);
        shm.raw32(0);
        shm.raw32(0x80000000U); // PA_FLAG_SHMDATA
        for (int index = 0; index < 16; ++index) shm.raw8(0);
        CHECK(!session.receive(View<Byte>(shm.data.data(), shm.data.size())));
        CHECK(seen.signals.size() == 1 && seen.signals[0] == PulseSignal::protocol_violation);
    }
    {
        pulse::Session session;
        Seen seen;
        begin(session, seen, pulse::SessionMode::list, false, false, cookie);
        Bytes huge;
        huge.raw32(static_cast<u32>(pulse::maximum_frame_bytes + 1U));
        huge.raw32(0xFFFFFFFFU);
        huge.raw32(0);
        huge.raw32(0);
        huge.raw32(0);
        CHECK(!session.receive(View<Byte>(huge.data.data(), huge.data.size())));
    }
    {
        pulse::Session session;
        Seen seen;
        begin(session, seen, pulse::SessionMode::list, false, false, cookie);
        session.server_closed();
        CHECK(session.phase() == pulse::SessionPhase::ended);
        CHECK(seen.signals.size() == 1 && seen.signals[0] == PulseSignal::socket_ended);
        // Closed once is reported once.
        session.server_closed();
        CHECK(seen.signals.size() == 1);
    }
}

} // namespace

int main() {
    tags_are_the_definitions_bytes();
    every_truncation_is_refused();
    requests_match_the_definition();
    session_opens_with_auth();
    list_session_at_every_cut();
    stream_session_at_every_cut();
    credits_and_recreation();
    hostile_and_failed_sessions();
    return stxlib_tests::finish("stxlib_audio_pulse_tests");
}
