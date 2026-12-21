// A PulseAudio client session (pulse_session.hpp).

#include "audio/pulse_session.hpp"
#include "stxlib/view.hpp"

namespace stxlib::audio::detail::pulse {

namespace {

// Room for the control packets of a session's turn: a few requests at
// most (the create requests are under a kilobyte each).
constexpr usize outgoing_capacity = 16384;
// The oldest server we speak to: version 13 brought proplists to every
// request we send in the layout we write.
constexpr u32 minimum_server_version = 13;

bool same_spec(const SampleSpec& granted, const SampleSpec& requested) noexcept {
    const bool same =
        granted.format == requested.format && granted.channels == requested.channels && granted.rate == requested.rate;
    return same;
}

} // namespace

OperationStatus Session::allocate() noexcept {
    const OperationStatus frames = assembler_.allocate();
    if (frames.failed()) return frames;
    OperationResult<Buffer<Byte>> made = Buffer<Byte>::allocate_zeroed(outgoing_capacity);
    if (made.failed()) return made.status();
    outgoing_ = static_cast<OperationResult<Buffer<Byte>>&&>(made).take_value();
    outgoing_used_ = 0;
    return OperationStatus::success();
}

void Session::begin(const SessionSetup& setup, const SessionHandler& handler) noexcept {
    setup_ = setup;
    handler_ = handler;
    application_name_ = DeviceText::of(setup.application_name.empty() ? TextView("STXlib") : setup.application_name);
    playback_device_ = DeviceText::of(setup.playback_request.device);
    capture_device_ = DeviceText::of(setup.capture_request.device);
    media_name_ = DeviceText::of(setup.playback_request.media_name.empty() ? application_name_.view()
                                                                            : setup.playback_request.media_name);
    // The views the setup keeps point at our copies from here on.
    setup_.application_name = application_name_.view();
    setup_.playback_request.device = playback_device_.view();
    setup_.capture_request.device = capture_device_.view();
    setup_.playback_request.media_name = media_name_.view();
    setup_.capture_request.media_name = media_name_.view();
    for (usize index = 0; index < cookie_bytes; ++index) cookie_[index] = 0;
    if (setup.cookie.count() == cookie_bytes) {
        __builtin_memcpy(MutableView<Byte>(cookie_).data(), setup.cookie.data(), cookie_bytes);
    }
    setup_.cookie = View<Byte>(cookie_);

    phase_ = SessionPhase::authorizing;
    {
        ControlPacket packet(Command::auth, next_tag());
        auth_.start(tag_ - 1U);
        send_packet(build_auth(packet, setup_.cookie));
    }
    {
        ControlPacket packet(Command::set_client_name, next_tag());
        name_.start(tag_ - 1U);
        send_packet(build_set_client_name(packet, setup_.application_name));
    }
}

u32 Session::next_tag() noexcept {
    const u32 result = tag_;
    ++tag_;
    // The server answers with the tag we sent; invalid_index marks "none"
    // here, so it is skipped.
    if (tag_ == invalid_index) tag_ = 0;
    return result;
}

void Session::send_packet(const View<Byte> frame) noexcept {
    if (phase_ == SessionPhase::ended) return;
    if (frame.empty() || frame.count() > outgoing_.count() - outgoing_used_) {
        // A packet that does not fit (the server has not read what we sent)
        // or a frame that did not build: the session cannot go on without
        // it, and its owner hears that it ended.
        end();
        emit(PulseSignal::socket_ended, Direction::playback);
        return;
    }
    __builtin_memcpy(outgoing_.mutable_view().data() + outgoing_used_, frame.data(), frame.count());
    outgoing_used_ += frame.count();
}

View<Byte> Session::outgoing() const noexcept {
    const View<Byte> result(outgoing_.view().data(), outgoing_used_);
    return result;
}

void Session::sent(const usize bytes) noexcept {
    const usize taken = bytes < outgoing_used_ ? bytes : outgoing_used_;
    Byte* const base = outgoing_.mutable_view().data();
    __builtin_memmove(base, base + taken, outgoing_used_ - taken);
    outgoing_used_ -= taken;
}

void Session::request_server_info() noexcept {
    ControlPacket packet(Command::get_server_info, next_tag());
    info_.start(tag_ - 1U);
    send_packet(build_simple(packet));
}

void Session::request_list(const Command command) noexcept {
    ControlPacket packet(command, next_tag());
    list_.start(tag_ - 1U);
    send_packet(build_simple(packet));
}

void Session::request_create(const Direction direction) noexcept {
    if (direction == Direction::playback) {
        ControlPacket packet(Command::create_playback_stream, next_tag());
        playback_create_.start(tag_ - 1U);
        send_packet(build_create_playback_stream(packet, setup_.playback_request));
        return;
    }
    ControlPacket packet(Command::create_record_stream, next_tag());
    record_create_.start(tag_ - 1U);
    send_packet(build_create_record_stream(packet, setup_.capture_request));
}

void Session::emit(const PulseSignal signal, const Direction direction) noexcept {
    if (handler_.signal != nullptr) handler_.signal(handler_.context, signal, direction);
}

void Session::end() noexcept {
    if (phase_ == SessionPhase::ended) return;
    phase_ = SessionPhase::ended;
    playback_alive_ = false;
    record_alive_ = false;
}

void Session::server_closed() noexcept {
    const bool was_ended = phase_ == SessionPhase::ended;
    end();
    if (!was_ended) emit(PulseSignal::socket_ended, Direction::playback);
}

bool Session::receive(View<Byte> bytes) noexcept {
    while (phase_ != SessionPhase::ended) {
        const usize taken = assembler_.append(bytes);
        bytes = bytes.from(taken);
        bool progressed = false;
        for (;;) {
            const FrameAssembler::Status status = assembler_.next();
            if (status == FrameAssembler::Status::need_more) break;
            if (status == FrameAssembler::Status::violation) {
                end();
                emit(PulseSignal::protocol_violation, Direction::playback);
                return false;
            }
            progressed = true;
            handle_frame(assembler_.descriptor(), assembler_.payload());
            if (phase_ == SessionPhase::ended) return false;
        }
        if (bytes.empty()) break;
        // Bytes left and no whole frame: the assembler is full of one frame
        // larger than its storage, which next() reports; an empty pass here
        // cannot repeat.
        if (taken == 0 && !progressed) {
            end();
            emit(PulseSignal::protocol_violation, Direction::playback);
            return false;
        }
    }
    return phase_ != SessionPhase::ended;
}

bool Session::direction_of(const u32 channel, Direction& direction) const noexcept {
    if (playback_alive_ && channel == playback_.channel) {
        direction = Direction::playback;
        return true;
    }
    if (record_alive_ && channel == record_.channel) {
        direction = Direction::capture;
        return true;
    }
    return false;
}

void Session::handle_frame(const Descriptor& descriptor, const View<Byte> payload) noexcept {
    if (descriptor.channel == control_channel) {
        handle_control(payload);
        return;
    }
    // A memblock: only the record stream's are ours to read. Others (a
    // stream we deleted, still draining) are dropped.
    if (record_alive_ && descriptor.channel == record_.channel) {
        if (handler_.recorded != nullptr && !payload.empty()) handler_.recorded(handler_.context, payload);
    }
}

void Session::handle_control(const View<Byte> payload) noexcept {
    TagReader reader(payload);
    PacketHead head{};
    if (!read_head(reader, head)) {
        end();
        emit(PulseSignal::protocol_violation, Direction::playback);
        return;
    }
    switch (head.command) {
    case Command::reply:
        handle_reply(head.tag, reader);
        return;
    case Command::error: {
        u32 code = 0;
        if (!read_error(reader, code)) {
            end();
            emit(PulseSignal::protocol_violation, Direction::playback);
            return;
        }
        handle_error(head.tag, code);
        return;
    }
    default:
        handle_notice(head.command, reader);
        return;
    }
}

void Session::handle_error(const u32 request_tag, const u32 code) noexcept {
    last_error_ = code;
    if (auth_.answered_by(request_tag) || name_.answered_by(request_tag) || info_.answered_by(request_tag) ||
        list_.answered_by(request_tag)) {
        end();
        emit(PulseSignal::error_reply, Direction::playback);
        return;
    }
    if (playback_create_.answered_by(request_tag) || record_create_.answered_by(request_tag)) {
        create_refused(playback_create_.answered_by(request_tag) ? Direction::playback : Direction::capture);
        return;
    }
    // An error to a request we no longer wait on (a cork, a flush): the
    // stream it named is gone, which its own notice reports.
}

// A create request answered with an error, or granted with a spec other
// than the request's: a recreate reports it to its owner, a first create
// ends the session.
void Session::create_refused(const Direction direction) noexcept {
    const bool playback = direction == Direction::playback;
    (playback ? playback_create_ : record_create_).finish();
    bool& recreating = playback ? recreating_playback_ : recreating_record_;
    if (recreating) {
        recreating = false;
        if (handler_.recreated != nullptr) handler_.recreated(handler_.context, direction, false);
        return;
    }
    end();
    emit(PulseSignal::error_reply, direction);
}


void Session::handle_reply(const u32 request_tag, TagReader& reader) noexcept {
    if (auth_.answered_by(request_tag)) {
        auth_.finish();
        u32 version = 0;
        if (!read_auth_reply(reader, version) || (version & version_mask) < minimum_server_version) {
            end();
            emit(PulseSignal::protocol_violation, Direction::playback);
            return;
        }
        server_version_ = version & version_mask;
        phase_ = SessionPhase::naming;
        return;
    }
    if (name_.answered_by(request_tag)) {
        name_.finish();
        u32 client_index = 0;
        if (!read_client_name_reply(reader, client_index)) {
            end();
            emit(PulseSignal::protocol_violation, Direction::playback);
            return;
        }
        phase_ = SessionPhase::server_info;
        request_server_info();
        return;
    }
    if (info_.answered_by(request_tag)) {
        info_.finish();
        if (!read_server_info(reader, server_)) {
            end();
            emit(PulseSignal::protocol_violation, Direction::playback);
            return;
        }
        if (setup_.mode == SessionMode::list) {
            devices_.clear();
            phase_ = SessionPhase::listing_sinks;
            request_list(Command::get_sink_info_list);
            return;
        }
        phase_ = SessionPhase::creating;
        if (setup_.playback) request_create(Direction::playback);
        if (setup_.capture) request_create(Direction::capture);
        return;
    }
    if (list_.answered_by(request_tag)) {
        list_.finish();
        const bool sinks = phase_ == SessionPhase::listing_sinks;
        const DeviceText& default_name = sinks ? server_.default_sink : server_.default_source;
        if (!read_device_list(reader, sinks ? Direction::playback : Direction::capture, default_name, devices_)) {
            end();
            emit(PulseSignal::protocol_violation, Direction::playback);
            return;
        }
        if (sinks) {
            phase_ = SessionPhase::listing_sources;
            request_list(Command::get_source_info_list);
            return;
        }
        phase_ = SessionPhase::ready;
        return;
    }
    if (playback_create_.answered_by(request_tag) || record_create_.answered_by(request_tag)) {
        const bool playback = playback_create_.answered_by(request_tag);
        StreamReply reply{};
        const bool read = playback ? read_playback_reply(reader, reply) : read_record_reply(reader, reply);
        if (!read) {
            end();
            emit(PulseSignal::protocol_violation, playback ? Direction::playback : Direction::capture);
            return;
        }
        const SampleSpec& requested = playback ? setup_.playback_request.spec : setup_.capture_request.spec;
        if (!same_spec(reply.spec, requested)) {
            // The stream exists on the server with a spec we did not ask
            // for; it is not ours to use: delete it, then refuse.
            ControlPacket packet(playback ? Command::delete_playback_stream : Command::delete_record_stream,
                                 next_tag());
            send_packet(build_stream_command(packet, reply.channel));
            create_refused(playback ? Direction::playback : Direction::capture);
            return;
        }
        if (playback) {
            playback_create_.finish();
            playback_ = reply;
            playback_alive_ = true;
            credit_ = reply.missing;
        } else {
            record_create_.finish();
            record_ = reply;
            record_alive_ = true;
        }
        bool& recreating = playback ? recreating_playback_ : recreating_record_;
        if (recreating) {
            recreating = false;
            if (handler_.recreated != nullptr) {
                handler_.recreated(handler_.context, playback ? Direction::playback : Direction::capture, true);
            }
            return;
        }
        const bool playback_done = !setup_.playback || playback_alive_;
        const bool record_done = !setup_.capture || record_alive_;
        if (phase_ == SessionPhase::creating && playback_done && record_done) phase_ = SessionPhase::ready;
        return;
    }
    // A reply to a request we did not keep (a cork, a flush, a delete):
    // nothing to read from it.
}

void Session::handle_notice(const Command command, TagReader& reader) noexcept {
    u32 channel = 0;
    Direction direction = Direction::playback;
    switch (command) {
    case Command::request: {
        u32 bytes = 0;
        if (!read_request(reader, channel, bytes)) {
            end();
            emit(PulseSignal::protocol_violation, Direction::playback);
            return;
        }
        if (playback_alive_ && channel == playback_.channel) credit_ += bytes;
        return;
    }
    case Command::playback_stream_killed:
    case Command::record_stream_killed:
        if (!read_channel(reader, channel)) break;
        if (!direction_of(channel, direction)) return;
        if (direction == Direction::playback) {
            playback_alive_ = false;
            credit_ = 0;
        } else {
            record_alive_ = false;
        }
        emit(PulseSignal::stream_killed, direction);
        return;
    case Command::playback_stream_moved:
    case Command::record_stream_moved:
        if (!read_channel(reader, channel)) break;
        if (!direction_of(channel, direction)) return;
        emit(PulseSignal::stream_moved, direction);
        return;
    case Command::playback_stream_suspended:
    case Command::record_stream_suspended:
        if (!read_channel(reader, channel)) break;
        if (!direction_of(channel, direction)) return;
        emit(PulseSignal::stream_suspended, direction);
        return;
    case Command::underflow:
        if (!read_channel(reader, channel)) break;
        if (!direction_of(channel, direction)) return;
        emit(PulseSignal::underflow, direction);
        return;
    case Command::overflow:
        if (!read_channel(reader, channel)) break;
        if (!direction_of(channel, direction)) return;
        emit(PulseSignal::overflow, direction);
        return;
    // Notices we read nothing from: the stream carries on.
    case Command::started:
    case Command::playback_buffer_attr_changed:
    case Command::record_buffer_attr_changed:
    case Command::playback_stream_event:
    case Command::record_stream_event:
    case Command::subscribe_event:
        return;
    default:
        // A command a server never sends a client, or one newer than our
        // version (which the server does not send to us): out of turn.
        end();
        emit(PulseSignal::protocol_violation, Direction::playback);
        return;
    }
    // A notice whose channel field did not read.
    end();
    emit(PulseSignal::protocol_violation, Direction::playback);
}

void Session::cork(const Direction direction, const bool corked) noexcept {
    const bool playback = direction == Direction::playback;
    if (playback ? !playback_alive_ : !record_alive_) return;
    ControlPacket packet(playback ? Command::cork_playback_stream : Command::cork_record_stream, next_tag());
    send_packet(build_cork(packet, playback ? playback_.channel : record_.channel, corked));
}

void Session::flush(const Direction direction) noexcept {
    const bool playback = direction == Direction::playback;
    if (playback ? !playback_alive_ : !record_alive_) return;
    ControlPacket packet(playback ? Command::flush_playback_stream : Command::flush_record_stream, next_tag());
    send_packet(build_stream_command(packet, playback ? playback_.channel : record_.channel));
}

void Session::recreate(const Direction direction) noexcept {
    if (phase_ == SessionPhase::ended) return;
    const bool playback = direction == Direction::playback;
    if (playback ? playback_alive_ : record_alive_) {
        // Delete the old stream first; its channel is not ours after this.
        ControlPacket packet(playback ? Command::delete_playback_stream : Command::delete_record_stream, next_tag());
        send_packet(build_stream_command(packet, playback ? playback_.channel : record_.channel));
        if (playback) {
            playback_alive_ = false;
            credit_ = 0;
        } else {
            record_alive_ = false;
        }
    }
    if (playback) {
        recreating_playback_ = true;
    } else {
        recreating_record_ = true;
    }
    request_create(direction);
}

void Session::frame_playback(const View<Byte> bytes, Byte* const out) noexcept {
    Descriptor descriptor{};
    descriptor.length = static_cast<u32>(bytes.count());
    descriptor.channel = playback_.channel;
    // Offset 0 and seek mode PA_SEEK_RELATIVE (0): after what was written.
    encode_descriptor(descriptor, out);
    if (!bytes.empty()) __builtin_memcpy(out + descriptor_bytes, bytes.data(), bytes.count());
    credit_ = bytes.count() < credit_ ? credit_ - bytes.count() : 0;
}

} // namespace stxlib::audio::detail::pulse
