// The Pulse backend: PulseAudio's native protocol (pulse_session.hpp) over
// an io::Loop stream to the server's local socket. Serves PulseAudio and
// PipeWire's pipewire-pulse alike. No libpulse, no host call of its own:
// the socket is STXlib's (io.hpp), the thread is a STXlib Thread.
//
// Threads: open runs the handshake on the owner's thread (the loop is
// served there until the streams exist); from then on the backend's device
// thread is the loop's only waiter, and the owner talks to it through the
// command word (start, stop) and Loop::wake. Rendering is paced by the
// server's REQUEST credits; capture by its memblocks.
//
// Built on Linux (CMakeLists.txt, the glibc and musl families).

#include "audio/backend.hpp"
#include "audio/pulse_session.hpp"

#include "stxlib/atomic_word.hpp"
#include "stxlib/environment.hpp"
#include "stxlib/files.hpp"
#include "stxlib/io.hpp"
#include "stxlib/path.hpp"
#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/view.hpp"

#include "core/host_failure.hpp"

namespace stxlib::audio::detail {

namespace {

using pulse::Session;
using pulse::SessionHandler;
using pulse::SessionMode;
using pulse::SessionPhase;
using pulse::SessionSetup;

constexpr usize device_thread_stack = 262144;
constexpr usize path_capacity = 1024;
// The most audio bytes one memblock carries; a lane holds a whole one.
constexpr usize chunk_bytes = 16384;
constexpr Duration handshake_limit = Duration::seconds(3);
constexpr Duration command_limit = Duration::seconds(2);

constexpr u32 ready_pending = 0;
constexpr u32 ready_connected = 1;
constexpr u32 ready_failed = 2;
constexpr u32 ready_finished = 3;
constexpr u32 go_run = 1;
constexpr u32 go_quit = 2;

enum class Command : u32 {
    none = 0,
    start = 1,
    stop = 2,
    quit = 3,
};

// The server's socket path: $PULSE_SERVER when it names a local socket
// ("unix:/path" or "/path"; the first entry of a list), else
// $XDG_RUNTIME_DIR/pulse/native. False when neither gives one.
bool server_path(char* const out, usize& count) noexcept {
    count = 0;
    OperationResult<Utf8String> named = read_variable("PULSE_SERVER", path_capacity);
    if (named.succeeded()) {
        const TextView value = (*named.value()).view();
        usize start = 0;
        // Skip a leading "{machine-id}" restriction and "unix:".
        if (value.count() > 0 && value.data()[0] == '{') {
            while (start < value.count() && value.data()[start] != '}') ++start;
            if (start < value.count()) ++start;
        }
        if (value.count() - start >= 5 && __builtin_memcmp(value.data() + start, "unix:", 5) == 0) start += 5;
        usize end = start;
        while (end < value.count() && value.data()[end] != ' ') ++end;
        if (end > start && value.data()[start] == '/' && end - start < path_capacity) {
            __builtin_memcpy(out, value.data() + start, end - start);
            count = end - start;
            return true;
        }
        // A TCP server or a name we do not speak: network audio is not
        // supported (rulings), so fall through to the local socket.
    }
    OperationResult<Utf8String> runtime = read_variable("XDG_RUNTIME_DIR", path_capacity);
    if (runtime.failed()) return false;
    const TextView directory = (*runtime.value()).view();
    const char suffix[] = "/pulse/native";
    const usize suffix_count = sizeof(suffix) - 1;
    if (directory.empty() || directory.count() + suffix_count >= path_capacity) return false;
    __builtin_memcpy(out, directory.data(), directory.count());
    __builtin_memcpy(out + directory.count(), suffix, suffix_count);
    count = directory.count() + suffix_count;
    return true;
}

// Reads the cookie: $PULSE_COOKIE, the configuration directory's
// pulse/cookie, then ~/.pulse-cookie. False when none has 256 bytes (the
// session then sends zeros, which a PipeWire server accepts).
bool read_cookie_at(const Path& path, Byte* const out) noexcept {
    OperationResult<Buffer<Byte>> bytes = read_file(path, pulse::cookie_bytes);
    if (bytes.failed() || (*bytes.value()).count() != pulse::cookie_bytes) return false;
    __builtin_memcpy(out, (*bytes.value()).view().data(), pulse::cookie_bytes);
    return true;
}

bool read_cookie_joined(const KnownDirectory base, const TextView relative, Byte* const out) noexcept {
    OperationResult<Path> directory = known_directory(base);
    if (directory.failed()) return false;
    OperationResult<Path> tail = Path::parse(relative);
    if (tail.failed()) return false;
    OperationResult<Path> joined = (*directory.value()).join(*tail.value());
    if (joined.failed()) return false;
    return read_cookie_at(*joined.value(), out);
}

bool read_cookie(Byte* const out) noexcept {
    OperationResult<Utf8String> named = read_variable("PULSE_COOKIE", path_capacity);
    if (named.succeeded()) {
        OperationResult<Path> path = Path::parse((*named.value()).view());
        if (path.succeeded() && read_cookie_at(*path.value(), out)) return true;
    }
    if (read_cookie_joined(KnownDirectory::user_configuration, "pulse/cookie", out)) return true;
    return read_cookie_joined(KnownDirectory::home, ".pulse-cookie", out);
}

OperationStatus no_server() noexcept {
    return host_failure::failed(ErrorKind::not_found, "stxlib.audio.pulse.connect", HostCode::none);
}

OperationStatus refused_by_server() noexcept {
    return host_failure::failed(ErrorKind::foreign_failure, "stxlib.audio.pulse.open", HostCode::none);
}

// What we ask the server for: the engine's channels, f32 at the engine's
// rate (the server converts to the device; no resampling of ours unless
// it grants another rate), latency of the stream's buffering.
pulse::StreamRequest stream_request(const Engine& engine, const u32 channels, const TextView device) noexcept {
    pulse::StreamRequest result{};
    result.spec.format = pulse::SampleCode::float32le;
    result.spec.channels = static_cast<u8>(channels);
    result.spec.rate = engine.rate();
    result.device = device;
    result.corked = true;
    const u64 frame_bytes = 4U * channels;
    const u64 frames = static_cast<u64>(engine.buffering().count_milliseconds()) * engine.rate() / 1000U;
    const u64 target = frames * frame_bytes;
    const u64 period = static_cast<u64>(engine.rate()) / 100U * frame_bytes;
    // tlength: the inventory's ceiling (adjust_latency set), the most we
    // may queue; we queue only the inventory's level of it (pump_playback).
    // minreq: one period of about 10 ms, so the server asks often; prebuf:
    // the inventory's floor, so playback starts (and restarts after an
    // underflow) once two periods are queued, not the whole tlength;
    // fragsize: one period for capture.
    result.attributes.tlength = static_cast<u32>(target);
    result.attributes.minreq = static_cast<u32>(period);
    result.attributes.prebuf = static_cast<u32>(2U * period < target ? 2U * period : target);
    result.attributes.fragsize = static_cast<u32>(period);
    result.media_name = engine.application_name().view();
    return result;
}

// What the server granted, as a device format; false for a sample format
// we have no SampleFormat for. The server may grant another rate or
// channel count than we asked; the engine admits or refuses those
// (Engine::admit).
bool granted_format(const pulse::StreamReply& reply, const bool playback, DeviceFormat& result) noexcept {
    result = DeviceFormat{};
    result.rate = reply.spec.rate;
    result.channels = reply.spec.channels;
    SampleFormat format = SampleFormat::f32;
    if (!pulse::sample_format_of(reply.spec.format, format)) return false;
    result.format = format;
    const u32 frame_bytes = sample_bytes(format) * (result.channels == 0 ? 1U : result.channels);
    // The sink's or source's own latency; for capture also the fragment we
    // wait for. Playback's queue is the inventory, which the engine adds.
    i64 fixed_ns = static_cast<i64>(reply.device_latency_usec) * 1000;
    if (!playback && result.rate != 0) {
        const u64 fragment_frames = reply.attributes.fragsize / frame_bytes;
        fixed_ns += static_cast<i64>(fragment_frames * 1000000000ULL / result.rate);
    }
    result.latency = Duration::nanoseconds(fixed_ns);
    // The period: what the server asks for at a time (minreq), at most one
    // chunk.
    u32 period_bytes = playback ? reply.attributes.minreq : reply.attributes.fragsize;
    if (period_bytes == 0 || period_bytes > chunk_bytes) period_bytes = static_cast<u32>(chunk_bytes);
    result.period_frames = period_bytes / frame_bytes;
    if (result.period_frames == 0) result.period_frames = 1;
    if (playback) result.queue_frames = reply.attributes.tlength / frame_bytes;
    return true;
}

OperationStatus unknown_granted_format() noexcept {
    return host_failure::failed(ErrorKind::unsupported, "stxlib.audio.pulse.open", HostCode::none);
}

} // namespace

class PulseBackend final : public DeviceBackend {
public:
    PulseBackend() noexcept = default;
    ~PulseBackend() override;
    PulseBackend(const PulseBackend&) = delete;
    PulseBackend& operator=(const PulseBackend&) = delete;
    PulseBackend(PulseBackend&&) = delete;
    PulseBackend& operator=(PulseBackend&&) = delete;

    [[nodiscard]] Backend kind() const noexcept override { return Backend::pulse; }
    [[nodiscard]] OperationStatus open(Engine& engine) noexcept override;
    [[nodiscard]] OperationStatus start() noexcept override;
    [[nodiscard]] OperationStatus stop() noexcept override;
    void close() noexcept override;

    // Shared with list_pulse_devices: connect and run a session to ready.
    [[nodiscard]] OperationStatus connect(const SessionSetup& setup, const StopSignal* stop) noexcept;
    [[nodiscard]] const Session& session() const noexcept { return session_; }

private:
    static io::Take on_message(void* context, const io::Message& message) noexcept;
    static void on_writable(void* context, io::StreamId stream) noexcept;
    static void on_ended(void* context, io::StreamId stream, const io::StreamEnd& end) noexcept;
    static void on_recorded(void* context, View<Byte> bytes) noexcept;
    static void on_signal(void* context, PulseSignal signal, Direction direction) noexcept;
    static void on_recreated(void* context, Direction direction, bool created) noexcept;
    static void run(const StopSignal& stop, void* context) noexcept;

    [[nodiscard]] OperationStatus prepare(Engine& engine) noexcept;
    [[nodiscard]] OperationStatus admit_granted(Engine& engine, Direction direction) noexcept;
    void flush_outgoing() noexcept;
    void pump_playback() noexcept;
    void take_command() noexcept;
    void act(const Transition& taken, Direction direction) noexcept;
    [[nodiscard]] OperationStatus send_command(Command command) noexcept;

    Engine* engine_{nullptr};
    Session session_{};
    Unique<io::Loop> loop_{};
    io::StreamId stream_{};
    bool connected_{false};
    bool ended_{false};
    Thread thread_{};
    bool thread_running_{false};
    // A memblock rendered but refused by the lanes, sent first next time.
    Buffer<Byte> frame_{};
    usize frame_pending_{0};
    Buffer<Byte> render_bytes_{};
    u32 playback_frame_bytes_{0};
    u32 record_frame_bytes_{0};
    bool streams_running_{false};
    // The owner's command, and the device thread's answer (the command it
    // carried out last).
    AtomicWord command_{0};
    AtomicWord done_{0};
    // The handshake's outcome (ready_*), and the owner's go (go_*).
    SessionSetup setup_{};
    AtomicWord ready_{0};
    AtomicWord go_{0};
    ErrorRecord open_failure_ = ErrorRecord::make(ErrorKind::internal_failure, "stxlib.audio.pulse.open");
};

PulseBackend::~PulseBackend() { close(); }

io::Take PulseBackend::on_message(void* const context, const io::Message& message) noexcept {
    PulseBackend& backend = *static_cast<PulseBackend*>(context);
    static_cast<void>(backend.session_.receive(message.bytes));
    return io::Take::taken;
}

void PulseBackend::on_writable(void* const context, const io::StreamId stream) noexcept {
    static_cast<void>(context);
    static_cast<void>(stream);
    // The pass that follows sends what is pending (run's loop).
}

void PulseBackend::on_ended(void* const context, const io::StreamId stream, const io::StreamEnd& end) noexcept {
    PulseBackend& backend = *static_cast<PulseBackend*>(context);
    static_cast<void>(stream);
    static_cast<void>(end);
    backend.ended_ = true;
    backend.connected_ = false;
    backend.session_.server_closed();
}

void PulseBackend::on_recorded(void* const context, const View<Byte> bytes) noexcept {
    PulseBackend& backend = *static_cast<PulseBackend*>(context);
    if (backend.engine_ == nullptr || !backend.streams_running_) return;
    Engine& engine = *backend.engine_;
    const u32 frame_bytes = backend.record_frame_bytes_;
    if (frame_bytes == 0) return;
    DeviceTiming timing{};
    timing.now = IntervalTime::now();
    // Whole frames only; the server sends memblocks of whole frames.
    const u32 frames = static_cast<u32>(bytes.count() / frame_bytes);
    engine.capture(bytes.data(), frames, timing);
}

void PulseBackend::on_signal(void* const context, const PulseSignal signal, const Direction direction) noexcept {
    PulseBackend& backend = *static_cast<PulseBackend*>(context);
    if (backend.engine_ == nullptr) return;
    Engine& engine = *backend.engine_;
    const Classification classification = classify_pulse(signal);
    if (signal == PulseSignal::underflow) engine.note_output_underflow();
    if (signal == PulseSignal::overflow) engine.note_input_overflow();
    if (classification.kind != Classified::input) return;
    if (classification.input == MachineInput::backend_failure) {
        engine.record_failure(host_failure::record(ErrorKind::foreign_failure, "stxlib.audio.pulse.stream",
                                                   HostCode::none));
    }
    backend.act(engine.apply(classification.input, direction), direction);
}

void PulseBackend::on_recreated(void* const context, const Direction direction, const bool created) noexcept {
    PulseBackend& backend = *static_cast<PulseBackend*>(context);
    Engine& engine = *backend.engine_;
    if (!created) {
        backend.act(engine.apply(MachineInput::reroute_failed, direction), direction);
        return;
    }
    // The new stream's spec may differ from the old one's (the new default
    // at another rate or channel count): admit it again, which rebuilds
    // the direction's scratch and resampler and the frame size, on this
    // thread, between engine calls. What admit refuses fails the reroute.
    if (backend.admit_granted(engine, direction).failed()) {
        backend.act(engine.apply(MachineInput::reroute_failed, direction), direction);
        return;
    }
    // Uncork it if the stream runs.
    if (backend.streams_running_) backend.session_.cork(direction, false);
    engine.rerouted(direction);
}

void PulseBackend::act(const Transition& taken, const Direction direction) noexcept {
    switch (taken.action) {
    case MachineAction::reroute:
        // A default follower: create the stream again on the null device
        // name, which the server resolves to its current default.
        session_.recreate(direction);
        return;
    case MachineAction::report_lost:
    case MachineAction::report_failure:
        streams_running_ = false;
        return;
    case MachineAction::none:
    case MachineAction::ignored:
    case MachineAction::refuse:
    case MachineAction::start_device:
    case MachineAction::drain_device:
    case MachineAction::stop_device:
    case MachineAction::report_changed:
        return;
    }
}

void PulseBackend::flush_outgoing() noexcept {
    if (!connected_) return;
    const View<Byte> waiting = session_.outgoing();
    if (waiting.empty()) return;
    // Control packets are small; a refusal leaves them for the next pass.
    if ((*loop_).send(stream_, waiting) == io::SendResult::accepted) session_.sent(waiting.count());
}

void PulseBackend::pump_playback() noexcept {
    if (!connected_ || engine_ == nullptr || !session_.playback_alive()) return;
    Engine& engine = *engine_;
    if (frame_pending_ != 0) {
        const View<Byte> pending(frame_.view().data(), frame_pending_);
        if ((*loop_).send(stream_, pending) != io::SendResult::accepted) return;
        frame_pending_ = 0;
    }
    if (!streams_running_ || playback_frame_bytes_ == 0) return;
    // The server's queue holds tlength less its credit (what it asked for
    // and we have not sent); render up to the inventory's level of it, a
    // chunk at a time, never more than the credit.
    for (;;) {
        const u64 credit = session_.credit();
        const u64 tlength = session_.playback().attributes.tlength;
        const u64 queued_bytes = credit < tlength ? tlength - credit : 0;
        const u32 wanted = engine.output_wanted(static_cast<u32>(queued_bytes / playback_frame_bytes_));
        u64 bytes = static_cast<u64>(wanted) * playback_frame_bytes_;
        if (bytes > credit) bytes = credit;
        if (bytes > chunk_bytes) bytes = chunk_bytes;
        bytes -= bytes % playback_frame_bytes_;
        if (bytes == 0) break;
        const u32 frames = static_cast<u32>(bytes / playback_frame_bytes_);
        DeviceTiming timing{};
        timing.now = IntervalTime::now();
        timing.delay = engine.facts().output_latency;
        Byte* const audio = render_bytes_.mutable_view().data();
        engine.render(audio, frames, timing);
        session_.frame_playback(View<Byte>(audio, static_cast<usize>(bytes)), frame_.mutable_view().data());
        const usize whole = pulse::descriptor_bytes + static_cast<usize>(bytes);
        if ((*loop_).send(stream_, View<Byte>(frame_.view().data(), whole)) != io::SendResult::accepted) {
            frame_pending_ = whole;
            return;
        }
    }
}

void PulseBackend::take_command() noexcept {
    const u32 command = command_.exchange(static_cast<u32>(Command::none));
    if (command == static_cast<u32>(Command::none)) return;
    if (command == static_cast<u32>(Command::start)) {
        streams_running_ = true;
        if (session_.playback_alive()) session_.cork(Direction::playback, false);
        if (session_.record_alive()) session_.cork(Direction::capture, false);
    } else if (command == static_cast<u32>(Command::stop)) {
        streams_running_ = false;
        if (session_.playback_alive()) {
            session_.cork(Direction::playback, true);
            session_.flush(Direction::playback);
        }
        if (session_.record_alive()) {
            session_.cork(Direction::capture, true);
            session_.flush(Direction::capture);
        }
    }
    done_.store(command, MemoryOrder::release);
    done_.notify_all();
}

void PulseBackend::run(const StopSignal& stop, void* const context) noexcept {
    PulseBackend& backend = *static_cast<PulseBackend*>(context);
    // The handshake, on this thread: the loop is made, connected and
    // served here only.
    const OperationStatus connected = backend.connect(backend.setup_, &stop);
    if (connected.failed()) {
        backend.open_failure_ = *connected.error();
        backend.ready_.store(ready_failed, MemoryOrder::release);
        backend.ready_.notify_all();
        return;
    }
    backend.ready_.store(ready_connected, MemoryOrder::release);
    backend.ready_.notify_all();
    // The owner prepares the engine with what the server granted, then
    // lets this thread go on (or tells it to quit).
    for (;;) {
        const u32 go = backend.go_.load(MemoryOrder::acquire);
        if (go != 0) break;
        static_cast<void>(backend.go_.wait(go, MemoryOrder::acquire));
    }
    if (backend.go_.load(MemoryOrder::acquire) != go_run) return;
    raise_audio_thread_priority(Duration::milliseconds((*backend.engine_).buffering().count_milliseconds() / 4));
    while (!stop.requested()) {
        backend.take_command();
        backend.flush_outgoing();
        backend.pump_playback();
        if (backend.engine_ != nullptr) (*backend.engine_).deliver_notices();
        if (stop.requested()) break;
        // Woken by the server's next frame, a lane coming free, or the
        // owner's command.
        const OperationResult<u32> served = (*backend.loop_).serve(io::Wait::block);
        if (served.failed()) {
            if (backend.engine_ != nullptr) {
                Engine& engine = *backend.engine_;
                const OperationStatus status = served.status();
                engine.record_failure(*status.error());
                backend.act(engine.apply(MachineInput::backend_failure, Direction::playback), Direction::playback);
            }
            break;
        }
        if (backend.ended_) {
            // The loss reached the engine through the session's signal.
            if (backend.engine_ != nullptr) (*backend.engine_).deliver_notices();
            break;
        }
    }
    // Answer a command left waiting, so the owner never waits out its limit.
    const u32 left = backend.command_.exchange(static_cast<u32>(Command::none));
    if (left != static_cast<u32>(Command::none)) {
        backend.done_.store(left, MemoryOrder::release);
        backend.done_.notify_all();
    }
    backend.ready_.store(ready_finished, MemoryOrder::release);
}

OperationStatus PulseBackend::connect(const SessionSetup& setup, const StopSignal* const stop) noexcept {
    char path[path_capacity]{};
    usize path_count = 0;
    if (!server_path(MutableView<char>(path).data(), path_count)) return no_server();
    const OperationResult<TextView> name = validate_utf8(View<char>(path).data(), path_count);
    if (name.failed()) return no_server();
    const OperationStatus allocated = session_.allocate();
    if (allocated.failed()) return allocated;
    const io::LoopLimits limits{.streams = 1,
                                .listeners = 0,
                                .lanes = 16,
                                .lane_bytes = chunk_bytes + pulse::descriptor_bytes,
                                .receive_window_bytes = 262144};
    OperationResult<io::Loop> made = io::Loop::create(limits);
    if (made.failed()) return made.status();
    OperationResult<Unique<io::Loop>> held =
        Unique<io::Loop>::make(static_cast<OperationResult<io::Loop>&&>(made).take_value());
    if (held.failed()) return held.status();
    loop_ = static_cast<OperationResult<Unique<io::Loop>>&&>(held).take_value();
    const io::StreamOptions options{.framing = io::Framing::bytes, .delivery = io::Delivery::in_place};
    const io::StreamEvents events{.context = this,
                                  .message = &PulseBackend::on_message,
                                  .writable = &PulseBackend::on_writable,
                                  .ended = &PulseBackend::on_ended};
    OperationResult<io::StreamId> connected = (*loop_).connect_local(*name.value(), options, events);
    if (connected.failed()) {
        const OperationStatus status = connected.status();
        const ErrorRecord* const record = status.error();
        if ((*record).kind() == ErrorKind::permission_denied) return status;
        return no_server();
    }
    stream_ = *connected.value();
    connected_ = true;
    ended_ = false;
    Byte cookie[pulse::cookie_bytes]{};
    SessionSetup with_cookie = setup;
    if (read_cookie(MutableView<Byte>(cookie).data())) with_cookie.cookie = View<Byte>(cookie);
    const SessionHandler handler{.context = this,
                                 .recorded = &PulseBackend::on_recorded,
                                 .signal = &PulseBackend::on_signal,
                                 .recreated = &PulseBackend::on_recreated};
    session_.begin(with_cookie, handler);
    // The handshake, served here on the owner's thread: poll the loop until
    // the session is ready or ends, or the limit passes.
    const IntervalTime deadline = IntervalTime::now().after(handshake_limit);
    while (session_.phase() != SessionPhase::ready) {
        if (session_.phase() == SessionPhase::ended || ended_) return refused_by_server();
        if (stop != nullptr && (*stop).requested()) {
            return host_failure::failed(ErrorKind::interrupted, "stxlib.audio.pulse.open", HostCode::none);
        }
        if (IntervalTime::now().count_nanoseconds() >= deadline.count_nanoseconds()) {
            return host_failure::failed(ErrorKind::limit_exceeded, "stxlib.audio.pulse.open", HostCode::timed_out);
        }
        flush_outgoing();
        const OperationResult<u32> served = (*loop_).serve(io::Wait::poll);
        if (served.failed()) return served.status();
        if (*served.value() == 0) sleep_for(Duration::milliseconds(1));
    }
    flush_outgoing();
    return OperationStatus::success();
}

OperationStatus PulseBackend::open(Engine& engine) noexcept {
    engine_ = nullptr; // no signal reaches the engine before it is prepared
    engine.set_backend(Backend::pulse);
    setup_ = SessionSetup{};
    setup_.mode = SessionMode::stream;
    setup_.application_name = engine.application_name().view();
    setup_.playback = engine.wants_output();
    setup_.capture = engine.wants_input();
    setup_.playback_request = stream_request(engine, engine.output_channels(), engine.output_device().view());
    setup_.capture_request = stream_request(engine, engine.input_channels(), engine.input_device().view());
    ready_.store(ready_pending, MemoryOrder::release);
    go_.store(0, MemoryOrder::release);
    OperationResult<Thread> started = Thread::start(&PulseBackend::run, this, device_thread_stack);
    if (started.failed()) return started.status();
    thread_ = static_cast<OperationResult<Thread>&&>(started).take_value();
    thread_running_ = true;
    // The thread ends its handshake by handshake_limit; a second more
    // covers its start.
    const IntervalTime deadline = IntervalTime::now().after(handshake_limit.plus(Duration::seconds(1)));
    for (;;) {
        const u32 seen = ready_.load(MemoryOrder::acquire);
        if (seen != ready_pending) break;
        if (ready_.wait_until(seen, deadline) == WaitResult::timed_out) break;
    }
    const u32 ready = ready_.load(MemoryOrder::acquire);
    if (ready != ready_connected) {
        const OperationStatus failure =
            ready == ready_failed ? OperationStatus::failure(open_failure_)
                                  : host_failure::failed(ErrorKind::limit_exceeded, "stxlib.audio.pulse.open",
                                                         HostCode::timed_out);
        close();
        return failure;
    }
    const OperationStatus prepared = prepare(engine);
    if (prepared.failed()) {
        close();
        return prepared;
    }
    engine_ = &engine;
    go_.store(go_run, MemoryOrder::release);
    go_.notify_all();
    return OperationStatus::success();
}

// The engine's device side from what the server granted. On the owner's
// thread while the device thread waits for go_.
// One direction's granted spec, admitted and prepared (Engine::admit): at
// open, and again after a recreate.
OperationStatus PulseBackend::admit_granted(Engine& engine, const Direction direction) noexcept {
    const bool playback = direction == Direction::playback;
    DeviceFormat format{};
    if (!granted_format(playback ? session_.playback() : session_.record(), playback, format)) {
        return unknown_granted_format();
    }
    const OperationResult<AdmittedFormat> admitted = engine.admit(format);
    if (admitted.failed()) return admitted.status();
    const OperationStatus prepared =
        playback ? engine.prepare_output(*admitted.value()) : engine.prepare_input(*admitted.value());
    if (prepared.failed()) return prepared;
    const u32 frame_bytes = sample_bytes(format.format) * format.channels;
    if (playback) {
        playback_frame_bytes_ = frame_bytes;
    } else {
        record_frame_bytes_ = frame_bytes;
    }
    return OperationStatus::success();
}

OperationStatus PulseBackend::prepare(Engine& engine) noexcept {
    if (engine.wants_output()) {
        const OperationStatus admitted = admit_granted(engine, Direction::playback);
        if (admitted.failed()) return admitted;
        OperationResult<Buffer<Byte>> audio = Buffer<Byte>::allocate_zeroed(chunk_bytes);
        OperationResult<Buffer<Byte>> frame = Buffer<Byte>::allocate_zeroed(chunk_bytes + pulse::descriptor_bytes);
        if (audio.failed() || frame.failed()) {
            return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.pulse.open", HostCode::none);
        }
        render_bytes_ = static_cast<OperationResult<Buffer<Byte>>&&>(audio).take_value();
        frame_ = static_cast<OperationResult<Buffer<Byte>>&&>(frame).take_value();
    }
    if (engine.wants_input()) {
        const OperationStatus admitted = admit_granted(engine, Direction::capture);
        if (admitted.failed()) return admitted;
    }
    return OperationStatus::success();
}

OperationStatus PulseBackend::send_command(const Command command) noexcept {
    if (!thread_running_) return host_failure::failed(ErrorKind::disposed, "stxlib.audio.pulse", HostCode::none);
    done_.store(static_cast<u32>(Command::none), MemoryOrder::release);
    command_.store(static_cast<u32>(command), MemoryOrder::release);
    if (!loop_.empty()) (*loop_).wake();
    const IntervalTime deadline = IntervalTime::now().after(command_limit);
    for (;;) {
        const u32 seen = done_.load(MemoryOrder::acquire);
        if (seen == static_cast<u32>(command)) return OperationStatus::success();
        if (done_.wait_until(seen, deadline) == WaitResult::timed_out) {
            return host_failure::failed(ErrorKind::limit_exceeded, "stxlib.audio.pulse", HostCode::timed_out);
        }
    }
}

OperationStatus PulseBackend::start() noexcept { return send_command(Command::start); }

// The device thread's acknowledgement, within the command limit; a failure
// says it may still be running (security audit 2026-12-20, R-050's class).
OperationStatus PulseBackend::stop() noexcept { return send_command(Command::stop); }

void PulseBackend::close() noexcept {
    if (thread_running_) {
        thread_.request_stop();
        // A thread still waiting for go_ quits; one serving wakes.
        go_.store(go_quit, MemoryOrder::release);
        go_.notify_all();
        if (ready_.load(MemoryOrder::acquire) == ready_connected && !loop_.empty()) (*loop_).wake();
        // stxc-wait: join stop then join: request_stop(), go_quit and the loop's wake just above end the thread's waits
        static_cast<void>(thread_.join());
        thread_running_ = false;
    }
    engine_ = nullptr;
    // ~Loop closes the stream; its ended event runs while this object lives.
    loop_ = Unique<io::Loop>();
    connected_ = false;
}

OperationResult<Unique<DeviceBackend>> make_pulse_backend() noexcept {
    OperationResult<Unique<PulseBackend>> made = Unique<PulseBackend>::make();
    if (made.failed()) {
        const OperationStatus status = made.status();
        return OperationResult<Unique<DeviceBackend>>::failure(*status.error());
    }
    Unique<DeviceBackend> result = static_cast<OperationResult<Unique<PulseBackend>>&&>(made).take_value();
    return OperationResult<Unique<DeviceBackend>>::success(static_cast<Unique<DeviceBackend>&&>(result));
}

OperationStatus list_pulse_devices(DeviceList& devices) noexcept {
    OperationResult<Unique<PulseBackend>> made = Unique<PulseBackend>::make();
    if (made.failed()) return made.status();
    PulseBackend& backend = *(*made.value());
    SessionSetup setup{};
    setup.mode = SessionMode::list;
    const OperationStatus connected = backend.connect(setup, nullptr);
    if (connected.failed()) return connected;
    const DeviceList& found = backend.session().devices();
    for (usize index = 0; index < found.count(); ++index) devices.append(found[index]);
    backend.close();
    return OperationStatus::success();
}

} // namespace stxlib::audio::detail
