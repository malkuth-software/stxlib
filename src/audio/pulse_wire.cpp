// PulseAudio's native protocol on the wire (pulse_wire.hpp). Field orders
// are protocol-native.c's at v17.0, for a client of version 32; the
// citations name its functions.

#include "audio/pulse_wire.hpp"

#include "stxlib/casts.hpp"
#include "stxlib/text.hpp"
#include "stxlib/view.hpp"

#include "core/host_failure.hpp"

namespace stxlib::audio::detail::pulse {

namespace {

void put_be32(Byte* const out, const u32 value) noexcept {
    out[0] = static_cast<Byte>((value >> 24U) & 0xFFU);
    out[1] = static_cast<Byte>((value >> 16U) & 0xFFU);
    out[2] = static_cast<Byte>((value >> 8U) & 0xFFU);
    out[3] = static_cast<Byte>(value & 0xFFU);
}

u32 get_be32(const Byte* const in) noexcept {
    const u32 result = (static_cast<u32>(in[0]) << 24U) | (static_cast<u32>(in[1]) << 16U) |
                       (static_cast<u32>(in[2]) << 8U) | static_cast<u32>(in[3]);
    return result;
}

} // namespace

void encode_descriptor(const Descriptor& descriptor, Byte* const out) noexcept {
    put_be32(out, descriptor.length);
    put_be32(out + 4, descriptor.channel);
    put_be32(out + 8, descriptor.offset_high);
    put_be32(out + 12, descriptor.offset_low);
    put_be32(out + 16, descriptor.flags);
}

Descriptor decode_descriptor(const Byte* const in) noexcept {
    Descriptor result{};
    result.length = get_be32(in);
    result.channel = get_be32(in + 4);
    result.offset_high = get_be32(in + 8);
    result.offset_low = get_be32(in + 12);
    result.flags = get_be32(in + 16);
    return result;
}

bool sample_code_of(const SampleFormat format, SampleCode& code) noexcept {
    switch (format) {
    case SampleFormat::s16:
        code = SampleCode::s16le;
        return true;
    case SampleFormat::s24_packed:
        code = SampleCode::s24le;
        return true;
    case SampleFormat::s24_in_32:
        code = SampleCode::s24_32le;
        return true;
    case SampleFormat::s32:
        code = SampleCode::s32le;
        return true;
    case SampleFormat::f32:
        code = SampleCode::float32le;
        return true;
    }
    return false;
}

bool sample_format_of(const SampleCode code, SampleFormat& format) noexcept {
    switch (code) {
    case SampleCode::s16le:
        format = SampleFormat::s16;
        return true;
    case SampleCode::s24le:
        format = SampleFormat::s24_packed;
        return true;
    case SampleCode::s24_32le:
        format = SampleFormat::s24_in_32;
        return true;
    case SampleCode::s32le:
        format = SampleFormat::s32;
        return true;
    case SampleCode::float32le:
        format = SampleFormat::f32;
        return true;
    case SampleCode::u8_value:
    case SampleCode::alaw:
    case SampleCode::ulaw:
    case SampleCode::s16be:
    case SampleCode::float32be:
    case SampleCode::s32be:
    case SampleCode::s24be:
    case SampleCode::s24_32be:
        return false;
    }
    return false;
}

// ---- TagWriter ----

bool TagWriter::room(const usize bytes) noexcept {
    if (failed_) return false;
    if (bytes > storage_.count() - used_) {
        failed_ = true;
        return false;
    }
    return true;
}

void TagWriter::raw_u8(const u8 value) noexcept {
    if (!room(1)) return;
    storage_[used_] = value;
    ++used_;
}

void TagWriter::raw_u32(const u32 value) noexcept {
    if (!room(4)) return;
    put_be32(storage_.data() + used_, value);
    used_ += 4;
}

void TagWriter::raw_bytes(const Byte* const bytes, const usize count) noexcept {
    if (!room(count)) return;
    if (count != 0) __builtin_memcpy(storage_.data() + used_, bytes, count);
    used_ += count;
}

void TagWriter::put_u32(const u32 value) noexcept {
    raw_u8(tag::u32_value);
    raw_u32(value);
}

void TagWriter::put_u8(const u8 value) noexcept {
    raw_u8(tag::u8_value);
    raw_u8(value);
}

void TagWriter::put_u64(const u64 value) noexcept {
    raw_u8(tag::u64_value);
    raw_u32(static_cast<u32>(value >> 32U));
    raw_u32(static_cast<u32>(value & 0xFFFFFFFFULL));
}

void TagWriter::put_s64(const i64 value) noexcept {
    const u64 bits = static_cast<u64>(value);
    raw_u8(tag::s64_value);
    raw_u32(static_cast<u32>(bits >> 32U));
    raw_u32(static_cast<u32>(bits & 0xFFFFFFFFULL));
}

void TagWriter::put_usec(const u64 microseconds) noexcept {
    raw_u8(tag::usec);
    raw_u32(static_cast<u32>(microseconds >> 32U));
    raw_u32(static_cast<u32>(microseconds & 0xFFFFFFFFULL));
}

void TagWriter::put_boolean(const bool value) noexcept { raw_u8(value ? tag::boolean_true : tag::boolean_false); }

void TagWriter::put_string(const TextView text) noexcept {
    raw_u8(tag::string);
    raw_bytes(stxlib::byte_view<const Byte>(text.data()), text.count());
    raw_u8(0);
}

void TagWriter::put_null_string() noexcept { raw_u8(tag::string_null); }

void TagWriter::put_arbitrary(const View<Byte> bytes) noexcept {
    raw_u8(tag::arbitrary);
    raw_u32(static_cast<u32>(bytes.count()));
    raw_bytes(bytes.data(), bytes.count());
}

void TagWriter::put_sample_spec(const SampleSpec& spec) noexcept {
    raw_u8(tag::sample_spec);
    raw_u8(static_cast<u8>(spec.format));
    raw_u8(spec.channels);
    raw_u32(spec.rate);
}

void TagWriter::put_channel_map(const View<u8> positions) noexcept {
    raw_u8(tag::channel_map);
    raw_u8(static_cast<u8>(positions.count()));
    raw_bytes(positions.data(), positions.count());
}

void TagWriter::put_cvolume(const u8 channels, const u32 volume) noexcept {
    raw_u8(tag::cvolume);
    raw_u8(channels);
    for (u8 channel = 0; channel < channels; ++channel) raw_u32(volume);
}

void TagWriter::put_timeval(const u32 seconds, const u32 microseconds) noexcept {
    raw_u8(tag::timeval);
    raw_u32(seconds);
    raw_u32(microseconds);
}

// pa_tagstruct_put_proplist: 'P', then per entry the key (string), the
// value's length (u32) and the value (arbitrary), then the null string. A
// string value is stored with its NUL (pa_proplist_sets).
void TagWriter::put_proplist(const View<TextView> keys, const View<TextView> values) noexcept {
    raw_u8(tag::proplist);
    const usize count = keys.count() < values.count() ? keys.count() : values.count();
    for (usize index = 0; index < count; ++index) {
        const TextView value = values[index];
        const u32 length = static_cast<u32>(value.count() + 1);
        put_string(keys[index]);
        put_u32(length);
        raw_u8(tag::arbitrary);
        raw_u32(length);
        raw_bytes(stxlib::byte_view<const Byte>(value.data()), value.count());
        raw_u8(0);
    }
    put_null_string();
}

// pa_tagstruct_put_format_info: 'f', the encoding (u8), its proplist.
void TagWriter::put_format_info(const u8 encoding) noexcept {
    raw_u8(tag::format_info);
    put_u8(encoding);
    put_proplist(View<TextView>(), View<TextView>());
}

// ---- TagReader ----

bool TagReader::fail() noexcept {
    failed_ = true;
    return false;
}

bool TagReader::raw_u8(u8& value) noexcept {
    if (failed_ || read_ + 1 > payload_.count()) return fail();
    value = payload_[read_];
    ++read_;
    return true;
}

bool TagReader::raw_u32(u32& value) noexcept {
    if (failed_ || read_ > payload_.count() || payload_.count() - read_ < 4) return fail();
    value = get_be32(payload_.data() + read_);
    read_ += 4;
    return true;
}

bool TagReader::expect(const Byte tag_value) noexcept {
    u8 found = 0;
    if (!raw_u8(found)) return false;
    if (found != tag_value) return fail();
    return true;
}

bool TagReader::get_u32(u32& value) noexcept {
    if (!expect(tag::u32_value)) return false;
    return raw_u32(value);
}

bool TagReader::get_u8(u8& value) noexcept {
    if (!expect(tag::u8_value)) return false;
    return raw_u8(value);
}

bool TagReader::get_u64(u64& value) noexcept {
    u32 high = 0;
    u32 low = 0;
    if (!expect(tag::u64_value) || !raw_u32(high) || !raw_u32(low)) return false;
    value = (static_cast<u64>(high) << 32U) | low;
    return true;
}

bool TagReader::get_s64(i64& value) noexcept {
    u32 high = 0;
    u32 low = 0;
    if (!expect(tag::s64_value) || !raw_u32(high) || !raw_u32(low)) return false;
    const u64 bits = (static_cast<u64>(high) << 32U) | low;
    value = static_cast<i64>(bits);
    return true;
}

bool TagReader::get_usec(u64& value) noexcept {
    u32 high = 0;
    u32 low = 0;
    if (!expect(tag::usec) || !raw_u32(high) || !raw_u32(low)) return false;
    value = (static_cast<u64>(high) << 32U) | low;
    return true;
}

bool TagReader::get_boolean(bool& value) noexcept {
    u8 found = 0;
    if (!raw_u8(found)) return false;
    if (found == tag::boolean_true) {
        value = true;
        return true;
    }
    if (found == tag::boolean_false) {
        value = false;
        return true;
    }
    return fail();
}

bool TagReader::get_string(TextView& text, bool& present) noexcept {
    u8 found = 0;
    if (!raw_u8(found)) return false;
    if (found == tag::string_null) {
        text = TextView();
        present = false;
        return true;
    }
    if (found != tag::string) return fail();
    // The bytes up to the NUL, which must be inside the payload.
    const usize start = read_;
    usize end = start;
    while (end < payload_.count() && payload_[end] != 0) ++end;
    if (end == payload_.count()) return fail();
    const OperationResult<TextView> checked =
        validate_utf8(stxlib::byte_view<const char>(payload_.data() + start), end - start);
    if (checked.failed()) return fail();
    text = *checked.value();
    present = true;
    read_ = end + 1;
    return true;
}

bool TagReader::get_arbitrary(View<Byte>& bytes) noexcept {
    u32 length = 0;
    if (!expect(tag::arbitrary) || !raw_u32(length)) return false;
    if (static_cast<usize>(length) > payload_.count() - read_) return fail();
    bytes = View<Byte>(payload_.data() + read_, length);
    read_ += length;
    return true;
}

bool TagReader::get_sample_spec(SampleSpec& spec) noexcept {
    u8 format = 0;
    u8 channels = 0;
    u32 rate = 0;
    if (!expect(tag::sample_spec) || !raw_u8(format) || !raw_u8(channels) || !raw_u32(rate)) return false;
    spec.format = static_cast<SampleCode>(format);
    spec.channels = channels;
    spec.rate = rate;
    return true;
}

bool TagReader::get_channel_map(u8& channels) noexcept {
    if (!expect(tag::channel_map) || !raw_u8(channels)) return false;
    if (channels > 32 || static_cast<usize>(channels) > payload_.count() - read_) return fail();
    read_ += channels;
    return true;
}

bool TagReader::get_cvolume(u8& channels) noexcept {
    if (!expect(tag::cvolume) || !raw_u8(channels)) return false;
    if (channels > 32) return fail();
    for (u8 channel = 0; channel < channels; ++channel) {
        u32 ignored = 0;
        if (!raw_u32(ignored)) return false;
    }
    return true;
}

bool TagReader::get_volume(u32& value) noexcept {
    if (!expect(tag::volume)) return false;
    return raw_u32(value);
}

bool TagReader::get_timeval(u32& seconds, u32& microseconds) noexcept {
    if (!expect(tag::timeval)) return false;
    return raw_u32(seconds) && raw_u32(microseconds);
}

bool TagReader::get_proplist(const TextView key, TextView& value, bool& found) noexcept {
    found = false;
    if (!expect(tag::proplist)) return false;
    // Each entry is at least a key, a length and a value: the payload bounds
    // the count, so the loop ends.
    for (;;) {
        TextView name;
        bool present = false;
        if (!get_string(name, present)) return false;
        if (!present) return true;
        u32 length = 0;
        View<Byte> bytes;
        if (!get_u32(length) || !get_arbitrary(bytes)) return false;
        if (bytes.count() != length) return fail();
        if (!key.empty() && name == key && length >= 1 && bytes[bytes.count() - 1] == 0) {
            const OperationResult<TextView> checked =
                validate_utf8(stxlib::byte_view<const char>(bytes.data()), bytes.count() - 1);
            if (checked.succeeded()) {
                value = *checked.value();
                found = true;
            }
        }
    }
}

bool TagReader::get_format_info() noexcept {
    u8 encoding = 0;
    TextView ignored_value;
    bool ignored_found = false;
    if (!expect(tag::format_info) || !get_u8(encoding)) return false;
    return get_proplist(TextView(), ignored_value, ignored_found);
}

// ---- control packets ----

ControlPacket::ControlPacket(const Command command, const u32 request_tag) noexcept
    : writer_(MutableView<Byte>(bytes_).from(descriptor_bytes)) {
    writer_.put_u32(static_cast<u32>(command));
    writer_.put_u32(request_tag);
}

View<Byte> ControlPacket::finish() noexcept {
    if (!writer_.ok()) return View<Byte>();
    Descriptor descriptor{};
    descriptor.length = static_cast<u32>(writer_.size());
    encode_descriptor(descriptor, MutableView<Byte>(bytes_).data());
    const View<Byte> result = View<Byte>(bytes_).first(descriptor_bytes + writer_.size());
    return result;
}

// command_auth: version, then the 256-byte cookie (arbitrary). No SHM or
// memfd bit: inline transport on every server.
View<Byte> build_auth(ControlPacket& packet STXLIB_LIFETIMEBOUND, const View<Byte> cookie) noexcept {
    TagWriter& writer = packet.writer();
    writer.put_u32(protocol_version);
    writer.put_arbitrary(cookie);
    return packet.finish();
}

// command_set_client_name (v13+): one proplist.
View<Byte> build_set_client_name(ControlPacket& packet STXLIB_LIFETIMEBOUND, const TextView application_name) noexcept {
    const TextView keys[1] = {TextView("application.name")};
    const TextView values[1] = {application_name};
    packet.writer().put_proplist(View<TextView>(keys), View<TextView>(values));
    return packet.finish();
}

View<Byte> build_simple(ControlPacket& packet STXLIB_LIFETIMEBOUND) noexcept { return packet.finish(); }

View<Byte> build_subscribe(ControlPacket& packet STXLIB_LIFETIMEBOUND, const u32 mask) noexcept {
    packet.writer().put_u32(mask);
    return packet.finish();
}

namespace {

void put_positions(TagWriter& writer, const u8 channels) noexcept {
    if (channels == 1) {
        const u8 mono[1] = {position_mono};
        writer.put_channel_map(View<u8>(mono));
        return;
    }
    const u8 stereo[2] = {position_front_left, position_front_right};
    writer.put_channel_map(View<u8>(stereo));
}

void put_device(TagWriter& writer, const TextView device) noexcept {
    writer.put_u32(invalid_index);
    if (device.empty()) {
        writer.put_null_string();
    } else {
        writer.put_string(device);
    }
}

void put_media_name(TagWriter& writer, const TextView media_name) noexcept {
    const TextView keys[1] = {TextView("media.name")};
    const TextView values[1] = {media_name};
    if (media_name.empty()) {
        writer.put_proplist(View<TextView>(), View<TextView>());
    } else {
        writer.put_proplist(View<TextView>(keys), View<TextView>(values));
    }
}

} // namespace

// command_create_playback_stream for a client of version 32. Flags: the
// server may remap, remix, move and convert; adjust_latency on, so tlength
// is the whole latency; no early requests; volume not set (the server's).
View<Byte> build_create_playback_stream(ControlPacket& packet STXLIB_LIFETIMEBOUND, const StreamRequest& request) noexcept {
    TagWriter& writer = packet.writer();
    writer.put_sample_spec(request.spec);
    put_positions(writer, request.spec.channels);
    put_device(writer, request.device);
    writer.put_u32(request.attributes.maxlength);
    writer.put_boolean(request.corked);
    writer.put_u32(request.attributes.tlength);
    writer.put_u32(request.attributes.prebuf);
    writer.put_u32(request.attributes.minreq);
    writer.put_u32(0); // sync id: a group of one
    writer.put_cvolume(request.spec.channels, volume_norm);
    // v12: no_remap, no_remix, fix_format, fix_rate, fix_channels, no_move,
    // variable_rate.
    for (i32 flag = 0; flag < 7; ++flag) writer.put_boolean(false);
    // v13: start_muted, adjust_latency, proplist.
    writer.put_boolean(false);
    writer.put_boolean(true);
    put_media_name(writer, request.media_name);
    // v14: volume_set, early_requests.
    writer.put_boolean(false);
    writer.put_boolean(false);
    // v15: muted_set, dont_inhibit_auto_suspend, fail_on_suspend.
    writer.put_boolean(false);
    writer.put_boolean(false);
    writer.put_boolean(false);
    // v17: relative_volume. v18: passthrough.
    writer.put_boolean(false);
    writer.put_boolean(false);
    // v21: no formats (the sample spec stands).
    writer.put_u8(0);
    return packet.finish();
}

// command_create_record_stream for a client of version 32.
View<Byte> build_create_record_stream(ControlPacket& packet STXLIB_LIFETIMEBOUND, const StreamRequest& request) noexcept {
    TagWriter& writer = packet.writer();
    writer.put_sample_spec(request.spec);
    put_positions(writer, request.spec.channels);
    put_device(writer, request.device);
    writer.put_u32(request.attributes.maxlength);
    writer.put_boolean(request.corked);
    writer.put_u32(request.attributes.fragsize);
    // v12: the seven remap and move flags.
    for (i32 flag = 0; flag < 7; ++flag) writer.put_boolean(false);
    // v13: peak_detect, adjust_latency, proplist, direct_on_input.
    writer.put_boolean(false);
    writer.put_boolean(true);
    put_media_name(writer, request.media_name);
    writer.put_u32(invalid_index);
    // v14: early_requests. v15: dont_inhibit_auto_suspend, fail_on_suspend.
    writer.put_boolean(false);
    writer.put_boolean(false);
    writer.put_boolean(false);
    // v22: no formats, then volume, muted, volume_set, muted_set,
    // relative_volume, passthrough.
    writer.put_u8(0);
    writer.put_cvolume(request.spec.channels, volume_norm);
    for (i32 flag = 0; flag < 5; ++flag) writer.put_boolean(false);
    return packet.finish();
}

View<Byte> build_stream_command(ControlPacket& packet STXLIB_LIFETIMEBOUND, const u32 channel) noexcept {
    packet.writer().put_u32(channel);
    return packet.finish();
}

View<Byte> build_cork(ControlPacket& packet STXLIB_LIFETIMEBOUND, const u32 channel, const bool corked) noexcept {
    packet.writer().put_u32(channel);
    packet.writer().put_boolean(corked);
    return packet.finish();
}

// ---- parsing ----

bool read_head(TagReader& reader, PacketHead& head) noexcept {
    u32 command = 0;
    u32 request_tag = 0;
    if (!reader.get_u32(command) || !reader.get_u32(request_tag)) return false;
    head.command = static_cast<Command>(command);
    head.tag = request_tag;
    return true;
}

bool read_auth_reply(TagReader& reader, u32& server_version) noexcept {
    const bool result = reader.get_u32(server_version) && reader.at_end();
    return result;
}

bool read_client_name_reply(TagReader& reader, u32& client_index) noexcept {
    const bool result = reader.get_u32(client_index) && reader.at_end();
    return result;
}

// command_get_server_info: package name, version, user, host, the default
// sample spec, default sink, default source, the cookie, and (v15) the
// default channel map.
bool read_server_info(TagReader& reader, ServerInfo& info) noexcept {
    TextView text;
    bool present = false;
    for (i32 field = 0; field < 4; ++field) {
        if (!reader.get_string(text, present)) return false;
    }
    if (!reader.get_sample_spec(info.spec)) return false;
    if (!reader.get_string(text, present)) return false;
    info.default_sink = present ? DeviceText::of(text) : DeviceText();
    if (!reader.get_string(text, present)) return false;
    info.default_source = present ? DeviceText::of(text) : DeviceText();
    u32 cookie = 0;
    u8 channels = 0;
    const bool result = reader.get_u32(cookie) && reader.get_channel_map(channels) && reader.at_end();
    return result;
}

namespace {

// One sink or source entry (sink_fill_tagstruct, source_fill_tagstruct) at
// version 32.
bool read_device_entry(TagReader& reader, const Direction direction, const DeviceText& default_name,
                       DeviceList& devices) noexcept {
    u32 index = 0;
    TextView name;
    TextView description;
    bool name_present = false;
    bool description_present = false;
    SampleSpec spec{};
    u8 map_channels = 0;
    u32 module = 0;
    u8 volume_channels = 0;
    bool muted = false;
    u32 monitor_index = 0;
    TextView monitor_name;
    bool monitor_present = false;
    u64 latency = 0;
    TextView driver;
    bool driver_present = false;
    u32 flags = 0;
    if (!reader.get_u32(index) || !reader.get_string(name, name_present) ||
        !reader.get_string(description, description_present) || !reader.get_sample_spec(spec) ||
        !reader.get_channel_map(map_channels) || !reader.get_u32(module) || !reader.get_cvolume(volume_channels) ||
        !reader.get_boolean(muted) || !reader.get_u32(monitor_index) ||
        !reader.get_string(monitor_name, monitor_present) || !reader.get_usec(latency) ||
        !reader.get_string(driver, driver_present) || !reader.get_u32(flags)) {
        return false;
    }
    // v13: proplist, requested latency.
    TextView ignored_value;
    bool ignored_found = false;
    u64 requested_latency = 0;
    if (!reader.get_proplist(TextView(), ignored_value, ignored_found) || !reader.get_usec(requested_latency)) {
        return false;
    }
    // v15: base volume, state, volume steps, card.
    u32 base_volume = 0;
    u32 state = 0;
    u32 steps = 0;
    u32 card = 0;
    if (!reader.get_volume(base_volume) || !reader.get_u32(state) || !reader.get_u32(steps) ||
        !reader.get_u32(card)) {
        return false;
    }
    // v16: ports (v24: with availability), then the active port.
    u32 ports = 0;
    if (!reader.get_u32(ports)) return false;
    for (u32 port = 0; port < ports; ++port) {
        TextView port_text;
        bool port_present = false;
        u32 priority = 0;
        u32 available = 0;
        if (!reader.get_string(port_text, port_present) || !reader.get_string(port_text, port_present) ||
            !reader.get_u32(priority) || !reader.get_u32(available)) {
            return false;
        }
    }
    TextView active_port;
    bool active_present = false;
    if (!reader.get_string(active_port, active_present)) return false;
    // v21 (sinks) and v22 (sources): formats.
    u8 formats = 0;
    if (!reader.get_u8(formats)) return false;
    for (u8 format = 0; format < formats; ++format) {
        if (!reader.get_format_info()) return false;
    }
    // A source that monitors a sink is not a capture device.
    if (direction == Direction::capture && monitor_index != invalid_index) return true;
    if (!name_present) return true;
    DeviceInfo device{};
    device.id = DeviceText::of(name);
    device.name = DeviceText::of(description_present ? description : name);
    device.backend = Backend::pulse;
    device.direction = direction;
    device.is_default = default_name.equals(name);
    device.channels = spec.channels < maximum_channels ? spec.channels : maximum_channels;
    device.rate = spec.rate;
    devices.append(device);
    return true;
}

} // namespace

bool read_device_list(TagReader& reader, const Direction direction, const DeviceText& default_name,
                      DeviceList& devices) noexcept {
    while (!reader.at_end()) {
        if (!reader.ok()) return false;
        if (!read_device_entry(reader, direction, default_name, devices)) return false;
    }
    return reader.ok();
}

namespace {

bool read_stream_tail(TagReader& reader, StreamReply& reply) noexcept {
    u8 channels = 0;
    TextView device;
    bool present = false;
    if (!reader.get_sample_spec(reply.spec) || !reader.get_channel_map(channels) ||
        !reader.get_u32(reply.device_index) || !reader.get_string(device, present) ||
        !reader.get_boolean(reply.suspended) || !reader.get_usec(reply.device_latency_usec) ||
        !reader.get_format_info()) {
        return false;
    }
    reply.device_name = present ? DeviceText::of(device) : DeviceText();
    return reader.at_end();
}

} // namespace

// command_create_playback_stream's reply: channel, sink input index,
// missing; (v9) maxlength, tlength, prebuf, minreq; (v12) spec, map, sink
// index and name, suspended; (v13) configured latency; (v21) format.
bool read_playback_reply(TagReader& reader, StreamReply& reply) noexcept {
    if (!reader.get_u32(reply.channel) || !reader.get_u32(reply.stream_index) || !reader.get_u32(reply.missing) ||
        !reader.get_u32(reply.attributes.maxlength) || !reader.get_u32(reply.attributes.tlength) ||
        !reader.get_u32(reply.attributes.prebuf) || !reader.get_u32(reply.attributes.minreq)) {
        return false;
    }
    return read_stream_tail(reader, reply);
}

// command_create_record_stream's reply: channel, source output index;
// (v9) maxlength, fragsize; then as playback (format at v22).
bool read_record_reply(TagReader& reader, StreamReply& reply) noexcept {
    if (!reader.get_u32(reply.channel) || !reader.get_u32(reply.stream_index) ||
        !reader.get_u32(reply.attributes.maxlength) || !reader.get_u32(reply.attributes.fragsize)) {
        return false;
    }
    return read_stream_tail(reader, reply);
}

bool read_request(TagReader& reader, u32& channel, u32& bytes) noexcept {
    const bool result = reader.get_u32(channel) && reader.get_u32(bytes) && reader.at_end();
    return result;
}

bool read_channel(TagReader& reader, u32& channel) noexcept { return reader.get_u32(channel); }

bool read_subscribe_event(TagReader& reader, u32& event, u32& index) noexcept {
    const bool result = reader.get_u32(event) && reader.get_u32(index) && reader.at_end();
    return result;
}

bool read_error(TagReader& reader, u32& code) noexcept {
    const bool result = reader.get_u32(code) && reader.at_end();
    return result;
}

// ---- FrameAssembler ----

OperationStatus FrameAssembler::allocate() noexcept {
    OperationResult<Buffer<Byte>> made = Buffer<Byte>::allocate_zeroed(maximum_frame_bytes + descriptor_bytes);
    if (made.failed()) return made.status();
    storage_ = static_cast<OperationResult<Buffer<Byte>>&&>(made).take_value();
    filled_ = 0;
    consumed_ = 0;
    violated_ = false;
    return OperationStatus::success();
}

usize FrameAssembler::append(const View<Byte> bytes) noexcept {
    if (violated_ || storage_.empty()) return 0;
    // Drop the frame handed out last, then slide what is left to the front.
    if (consumed_ != 0) {
        Byte* const base = storage_.mutable_view().data();
        __builtin_memmove(base, base + consumed_, filled_ - consumed_);
        filled_ -= consumed_;
        consumed_ = 0;
    }
    const usize room = storage_.count() - filled_;
    const usize taken = bytes.count() < room ? bytes.count() : room;
    if (taken != 0) __builtin_memcpy(storage_.mutable_view().data() + filled_, bytes.data(), taken);
    filled_ += taken;
    return taken;
}

FrameAssembler::Status FrameAssembler::next() noexcept {
    if (violated_ || storage_.empty()) return Status::violation;
    if (consumed_ != 0) {
        Byte* const base = storage_.mutable_view().data();
        __builtin_memmove(base, base + consumed_, filled_ - consumed_);
        filled_ -= consumed_;
        consumed_ = 0;
    }
    if (filled_ < descriptor_bytes) return Status::need_more;
    const Descriptor descriptor = decode_descriptor(storage_.view().data());
    if (static_cast<usize>(descriptor.length) > maximum_frame_bytes || (descriptor.flags & frame_shm_mask) != 0) {
        violated_ = true;
        return Status::violation;
    }
    const usize whole = descriptor_bytes + static_cast<usize>(descriptor.length);
    if (filled_ < whole) return Status::need_more;
    current_ = descriptor;
    consumed_ = whole;
    return Status::frame;
}

View<Byte> FrameAssembler::payload() const noexcept {
    if (consumed_ < descriptor_bytes) return View<Byte>();
    const View<Byte> result(storage_.view().data() + descriptor_bytes, consumed_ - descriptor_bytes);
    return result;
}

} // namespace stxlib::audio::detail::pulse
