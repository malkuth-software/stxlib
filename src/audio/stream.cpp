// stxlib::audio's public surface: names, device lists, Stream (layer a) and
// BlockingStream (layer b). The engine (engine.hpp) does the work; this
// file owns the objects and drives the machine for the owner's calls.

#include "stxlib/audio.hpp"

#include "stxlib/memory.hpp"
#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"
#include "stxlib/view.hpp"

#include "audio/backend.hpp"
#include "audio/engine.hpp"
#include "audio/samples.hpp"
#include "audio/stream_access.hpp"
#include "core/host_failure.hpp"

#include <new>

namespace stxlib::audio {

// ---- names ----

u32 sample_bytes_t::operator()(const SampleFormat format) const noexcept {
    switch (format) {
    case SampleFormat::s16:
        return 2;
    case SampleFormat::s24_packed:
        return 3;
    case SampleFormat::s24_in_32:
    case SampleFormat::s32:
    case SampleFormat::f32:
        return 4;
    }
    return 0;
}

TextView sample_format_name_t::operator()(const SampleFormat format) const noexcept {
    switch (format) {
    case SampleFormat::s16:
        return "s16";
    case SampleFormat::s24_packed:
        return "s24_packed";
    case SampleFormat::s24_in_32:
        return "s24_in_32";
    case SampleFormat::s32:
        return "s32";
    case SampleFormat::f32:
        return "f32";
    }
    return "unknown";
}

TextView backend_name_t::operator()(const Backend backend) const noexcept {
    switch (backend) {
    case Backend::automatic:
        return "automatic";
    case Backend::null:
        return "null";
    case Backend::pulse:
        return "pulse";
    case Backend::alsa:
        return "alsa";
    case Backend::wasapi:
        return "wasapi";
    case Backend::core_audio:
        return "core_audio";
    case Backend::web_audio:
        return "web_audio";
    case Backend::oss:
        return "oss";
    case Backend::haiku:
        return "haiku";
    }
    return "unknown";
}

TextView stream_state_name_t::operator()(const StreamState state) const noexcept {
    switch (state) {
    case StreamState::stopped:
        return "stopped";
    case StreamState::running:
        return "running";
    case StreamState::draining:
        return "draining";
    case StreamState::lost:
        return "lost";
    case StreamState::failed:
        return "failed";
    }
    return "unknown";
}

// Which backends each host builds (CMakeLists.txt adds their sources by
// the same conditions).
bool backend_built_t::operator()(const Backend backend) const noexcept {
    switch (backend) {
    case Backend::automatic:
    case Backend::null:
        return true;
    case Backend::pulse:
#if defined(__linux__)
        return true;
#else
        return false;
#endif
    case Backend::alsa:
        // Built where the toolchain has the kernel's <sound/asound.h> (CMakeLists.txt).
#if defined(__linux__) && defined(STXLIB_AUDIO_ALSA)
        return true;
#else
        return false;
#endif
    case Backend::wasapi:
#if defined(_WIN32)
        return true;
#else
        return false;
#endif
    case Backend::core_audio:
#if defined(__APPLE__)
        return true;
#else
        return false;
#endif
    case Backend::web_audio:
#if defined(__EMSCRIPTEN__)
        return true;
#else
        return false;
#endif
    case Backend::oss:
#if defined(__FreeBSD__)
        return true;
#else
        return false;
#endif
    case Backend::haiku:
#if defined(__HAIKU__)
        return true;
#else
        return false;
#endif
    }
    return false;
}

// ---- device text and lists ----

DeviceText DeviceText::of(const TextView text) noexcept {
    DeviceText result{};
    usize count = text.count();
    if (count > device_text_capacity) {
        count = device_text_capacity;
        // Back off to the start of the sequence the cut fell in: a
        // continuation byte is 10xxxxxx.
        while (count > 0 && (static_cast<u8>(text.data()[count]) & 0xC0U) == 0x80U) --count;
    }
    if (count != 0) __builtin_memcpy(MutableView<char>(result.bytes_).data(), text.data(), count);
    result.count_ = static_cast<u16>(count);
    return result;
}

TextView DeviceText::view() const& noexcept {
    // The bytes came from a TextView, cut at a sequence boundary.
    const TextView result = stxlib::detail::TextViewAccess::adopt_validated_prefix(bytes_, count_);
    return result;
}

bool DeviceText::equals(const TextView text) const noexcept {
    const TextView mine = view();
    return mine == text;
}

const DeviceInfo& DeviceList::operator[](const usize index) const& noexcept {
    STXLIB_REQUIRE(index < count_, "DeviceList: index out of range");
    return devices_[index];
}

void DeviceList::append(const DeviceInfo& device) noexcept {
    if (count_ == maximum_devices) {
        truncated_ = true;
        return;
    }
    devices_[count_] = device;
    ++count_;
}

void DeviceList::clear() noexcept {
    count_ = 0;
    truncated_ = false;
}

} // namespace stxlib::audio

namespace stxlib::audio::detail {

usize host_backends(Backend* const order, const usize capacity) noexcept {
    usize count = 0;
    const Backend candidates[] = {Backend::pulse, Backend::alsa, Backend::wasapi, Backend::core_audio,
                                  Backend::web_audio, Backend::oss, Backend::haiku};
    for (const Backend candidate : candidates) {
        if (count < capacity && backend_built(candidate)) {
            order[count] = candidate;
            ++count;
        }
    }
    return count;
}

OperationResult<Unique<DeviceBackend>> make_backend(const Backend kind) noexcept {
    switch (kind) {
    case Backend::null:
        return make_null_backend();
#if defined(__linux__)
    case Backend::pulse:
        return make_pulse_backend();
#endif
#if defined(__linux__) && defined(STXLIB_AUDIO_ALSA)
    case Backend::alsa:
        return make_alsa_backend();
#endif
#if defined(_WIN32)
    case Backend::wasapi:
        return make_wasapi_backend();
#endif
#if defined(__APPLE__)
    case Backend::core_audio:
        return make_core_audio_backend();
#endif
#if defined(__EMSCRIPTEN__)
    case Backend::web_audio:
        return make_web_audio_backend();
#endif
#if defined(__FreeBSD__)
    case Backend::oss:
        return make_oss_backend();
#endif
#if defined(__HAIKU__)
    case Backend::haiku:
        return make_haiku_backend();
#endif
    default:
        break;
    }
    return OperationResult<Unique<DeviceBackend>>::failure(
        host_failure::record(ErrorKind::unsupported, "stxlib.audio.backend", HostCode::none));
}

OperationStatus list_backend_devices(const Backend kind, DeviceList& devices) noexcept {
    switch (kind) {
    case Backend::null:
        return list_null_devices(devices);
#if defined(__linux__)
    case Backend::pulse:
        return list_pulse_devices(devices);
#endif
#if defined(__linux__) && defined(STXLIB_AUDIO_ALSA)
    case Backend::alsa:
        return list_alsa_devices(devices);
#endif
#if defined(_WIN32)
    case Backend::wasapi:
        return list_wasapi_devices(devices);
#endif
#if defined(__APPLE__)
    case Backend::core_audio:
        return list_core_audio_devices(devices);
#endif
#if defined(__EMSCRIPTEN__)
    case Backend::web_audio:
        return list_web_audio_devices(devices);
#endif
#if defined(__FreeBSD__)
    case Backend::oss:
        return list_oss_devices(devices);
#endif
#if defined(__HAIKU__)
    case Backend::haiku:
        return list_haiku_devices(devices);
#endif
    default:
        break;
    }
    return host_failure::failed(ErrorKind::unsupported, "stxlib.audio.list_devices", HostCode::none);
}

} // namespace stxlib::audio::detail

namespace stxlib::audio {

OperationStatus list_devices_t::operator()(const Backend backend, DeviceList& devices) const noexcept {
    devices.clear();
    if (backend != Backend::automatic) return detail::list_backend_devices(backend, devices);
    Backend order[8]{};
    const usize count = detail::host_backends(MutableView<Backend>(order).data(), 8);
    OperationStatus last = host_failure::failed(ErrorKind::not_found, "stxlib.audio.list_devices", HostCode::none);
    for (usize index = 0; index < count; ++index) {
        devices.clear();
        last = detail::list_backend_devices(order[index], devices);
        if (last.succeeded()) return last;
    }
    devices.clear();
    return last;
}

// ---- Stream ----

struct Stream::State final {
    detail::Engine engine{};
    Unique<detail::DeviceBackend> backend{};
};

namespace {

Stream::State* make_state() noexcept {
    void* const block = memory::allocate(sizeof(Stream::State), alignof(Stream::State));
    if (block == nullptr) return nullptr;
    Stream::State* const result = ::new (block) Stream::State();
    return result;
}

void release_state(Stream::State* const state) noexcept {
    (*state).~State();
    memory::release(state);
}

// Opens `kind` for the engine; the backend is kept on success.
OperationStatus open_backend(Stream::State& state, const Backend kind) noexcept {
    OperationResult<Unique<detail::DeviceBackend>> made = detail::make_backend(kind);
    if (made.failed()) return made.status();
    Unique<detail::DeviceBackend> backend =
        static_cast<OperationResult<Unique<detail::DeviceBackend>>&&>(made).take_value();
    const OperationStatus opened = (*backend).open(state.engine);
    if (opened.failed()) {
        (*backend).close();
        return opened;
    }
    state.backend = static_cast<Unique<detail::DeviceBackend>&&>(backend);
    return OperationStatus::success();
}

// The longest a stop waits for a drain: the buffering, the device's
// latency, and a second for the host.
Duration drain_limit(const detail::Engine& engine) noexcept {
    const StreamFacts facts = engine.facts();
    const Duration result =
        engine.buffering().plus(facts.output_latency).plus(Duration::seconds(1));
    return result;
}

OperationStatus refused_state() noexcept {
    return host_failure::failed(ErrorKind::invalid_argument, "stxlib.audio.stream", HostCode::invalid_state);
}

OperationStatus disposed() noexcept {
    return host_failure::failed(ErrorKind::disposed, "stxlib.audio.stream", HostCode::closed_handle);
}

} // namespace

OperationResult<Stream> Stream::open(const StreamConfig& config, const StreamCallbacks& callbacks) noexcept {
    if (!backend_built(config.backend)) {
        return OperationResult<Stream>::failure(
            host_failure::record(ErrorKind::unsupported, "stxlib.audio.stream.open", HostCode::none));
    }
    const OperationResult<Stream> result =
        detail::StreamAccess::open_with(config, callbacks, Unique<detail::DeviceBackend>());
    return result;
}

} // namespace stxlib::audio

namespace stxlib::audio::detail {

OperationResult<Stream> StreamAccess::open_with(const StreamConfig& config, const StreamCallbacks& callbacks,
                                                Unique<DeviceBackend> backend) noexcept {
    Stream::State* const state = make_state();
    if (state == nullptr) {
        return OperationResult<Stream>::failure(ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.audio.stream.open"));
    }
    const OperationStatus configured = (*state).engine.configure(config, callbacks);
    if (configured.failed()) {
        release_state(state);
        return OperationResult<Stream>::failure(*configured.error());
    }
    OperationStatus opened = OperationStatus::success();
    if (!backend.empty()) {
        // The caller's backend (tests and tools).
        opened = (*backend).open((*state).engine);
        if (opened.failed()) {
            (*backend).close();
        } else {
            (*state).backend = static_cast<Unique<DeviceBackend>&&>(backend);
        }
    } else if (config.backend != Backend::automatic) {
        opened = open_backend(*state, config.backend);
    } else {
        Backend order[8]{};
        const usize count = detail::host_backends(MutableView<Backend>(order).data(), 8);
        opened = host_failure::failed(ErrorKind::not_found, "stxlib.audio.stream.open", HostCode::none);
        for (usize index = 0; index < count; ++index) {
            opened = open_backend(*state, order[index]);
            if (opened.succeeded()) break;
        }
    }
    if (opened.failed()) {
        release_state(state);
        return OperationResult<Stream>::failure(*opened.error());
    }
    Stream result(state);
    return OperationResult<Stream>::success(static_cast<Stream&&>(result));
}

DeviceBackend* StreamAccess::backend_of(Stream& stream) noexcept {
    if (stream.state_ == nullptr || (*stream.state_).backend.empty()) return nullptr;
    DeviceBackend* const result = &*(*stream.state_).backend;
    return result;
}

} // namespace stxlib::audio::detail

namespace stxlib::audio {

Stream::~Stream() { close(); }

Stream& Stream::operator=(Stream&& other) noexcept {
    if (this != &other) {
        close();
        state_ = other.state_;
        other.state_ = nullptr;
    }
    return *this;
}

void Stream::close() noexcept {
    if (state_ == nullptr) return;
    static_cast<void>(abort());
    if (!(*state_).backend.empty()) (*(*state_).backend).close();
    release_state(state_);
    state_ = nullptr;
}

OperationStatus Stream::start() noexcept {
    if (state_ == nullptr) return disposed();
    detail::Engine& engine = (*state_).engine;
    const detail::Transition taken = engine.apply(detail::MachineInput::start, Direction::playback);
    if (taken.action == detail::MachineAction::refuse) return refused_state();
    if (taken.action != detail::MachineAction::start_device) return OperationStatus::success();
    const OperationStatus started = (*(*state_).backend).start();
    if (started.failed()) {
        engine.record_failure(*started.error());
        static_cast<void>(engine.apply(detail::MachineInput::backend_failure, Direction::playback));
    }
    return started;
}

OperationStatus Stream::stop() noexcept {
    if (state_ == nullptr) return disposed();
    detail::Engine& engine = (*state_).engine;
    const StreamState before = engine.state();
    if (detail::terminal(before)) return refused_state();
    const detail::Transition taken = engine.apply(detail::MachineInput::stop, Direction::playback);
    if (taken.action == detail::MachineAction::drain_device || engine.state() == StreamState::draining) {
        if (!engine.wants_output()) static_cast<void>(engine.apply(detail::MachineInput::drained, Direction::playback));
        // Wait for render to play the queue out (it feeds drained).
        const IntervalTime deadline = IntervalTime::now().after(drain_limit(engine));
        for (;;) {
            const u32 seen = engine.state_word().load(MemoryOrder::acquire);
            if (seen != static_cast<u32>(StreamState::draining)) break;
            if (engine.state_word().wait_until(seen, deadline) == WaitResult::timed_out) {
                // The device stopped calling render: drop the queue.
                static_cast<void>(engine.apply(detail::MachineInput::abort, Direction::playback));
                break;
            }
        }
    }
    (*(*state_).backend).stop();
    return OperationStatus::success();
}

OperationStatus Stream::abort() noexcept {
    if (state_ == nullptr) return disposed();
    detail::Engine& engine = (*state_).engine;
    static_cast<void>(engine.apply(detail::MachineInput::abort, Direction::playback));
    if (!(*state_).backend.empty()) (*(*state_).backend).stop();
    return OperationStatus::success();
}

StreamState Stream::state() const noexcept {
    if (state_ == nullptr) return StreamState::stopped;
    return (*state_).engine.state();
}

StreamFacts Stream::facts() const noexcept {
    if (state_ == nullptr) return StreamFacts{};
    return (*state_).engine.facts();
}

StreamCounters Stream::counters() const noexcept {
    if (state_ == nullptr) return StreamCounters{};
    return (*state_).engine.counters();
}

const ErrorRecord* Stream::failure() const& noexcept {
    if (state_ == nullptr || (*state_).engine.state() != StreamState::failed) return nullptr;
    return (*state_).engine.failure();
}

// ---- BlockingStream ----

// The program side of layer (b): the stream's callback moves frames
// between the device and two rings; write and read wait on the rings'
// words.
struct BlockingStream::State final {
    Stream stream{};
    detail::FloatRing output{};
    detail::FloatRing input{};
    u32 output_channels{0};
    u32 input_channels{0};
    u32 rate{48000};
    u32 block_frames{0};
    // The audio thread's counts (StreamCounters' blocking fields).
    u64 output_short{0};
    u64 input_dropped{0};
};

namespace {

void count_up(u64& counter, const u64 amount) noexcept {
    static_cast<void>(__atomic_fetch_add(&counter, amount, __ATOMIC_RELAXED));
}

u64 count_of(const u64& counter) noexcept {
    const u64 result = __atomic_load_n(&counter, __ATOMIC_RELAXED);
    return result;
}

BlockAnswer blocking_process(void* const context, const Block& block, const View<float> input,
                             const MutableView<float> output) noexcept {
    BlockingStream::State& state = *static_cast<BlockingStream::State*>(context);
    if (output.count() != 0) {
        const usize got = state.output.read(output.data(), output.count());
        // A short ring leaves the rest zeroed (the engine zeroes `output`).
        if (got < output.count()) count_up(state.output_short, 1);
        state.output.notify_all();
    }
    if (input.count() != 0) {
        const usize put = state.input.write(input.data(), input.count());
        if (put < input.count()) count_up(state.input_dropped, input.count() - put);
        state.input.notify_all();
    }
    static_cast<void>(block);
    return BlockAnswer::carry_on;
}

// The floats write() may hold queued: the output inventory's level at the
// program rate, at least one block, at most the ring.
usize output_limit(const BlockingStream::State& state) noexcept {
    const StreamFacts facts = state.stream.facts();
    u64 frames = static_cast<u64>(state.block_frames != 0 ? state.block_frames : 256U);
    if (facts.output_rate != 0) {
        const u64 level = static_cast<u64>(facts.output_inventory_frames) * state.rate / facts.output_rate;
        if (level > frames) frames = level;
    }
    const usize floats = static_cast<usize>(frames) * state.output_channels;
    const usize capacity = state.output.capacity();
    return floats < capacity ? floats : capacity;
}

// Floats that can be queued now under the limit.
usize output_room(const BlockingStream::State& state) noexcept {
    const usize limit = output_limit(state);
    const usize queued = state.output.readable();
    const usize under = queued < limit ? limit - queued : 0;
    const usize writable = state.output.writable();
    const usize room = under < writable ? under : writable;
    return room - room % state.output_channels;
}

// Wakes waiters when the stream leaves running (a loss or a failure).
void blocking_changed(void* const context, const StreamNotice& notice) noexcept {
    BlockingStream::State& state = *static_cast<BlockingStream::State*>(context);
    static_cast<void>(notice);
    state.output.notify_all();
    state.input.notify_all();
}

BlockingStream::State* make_blocking_state() noexcept {
    void* const block = memory::allocate(sizeof(BlockingStream::State), alignof(BlockingStream::State));
    if (block == nullptr) return nullptr;
    BlockingStream::State* const result = ::new (block) BlockingStream::State();
    return result;
}

void release_blocking_state(BlockingStream::State* const state) noexcept {
    (*state).~State();
    memory::release(state);
}

usize ring_floats(const StreamConfig& config, const u32 channels) noexcept {
    const i64 milliseconds = config.buffering.count_milliseconds();
    const u64 frames = static_cast<u64>(milliseconds > 0 ? milliseconds : 1) * config.rate / 1000U;
    const usize result = static_cast<usize>(frames) * channels;
    return result;
}

bool stream_ended(const StreamState state) noexcept { return detail::terminal(state); }

OperationResult<usize> ended_failure() noexcept {
    return OperationResult<usize>::failure(
        host_failure::record(ErrorKind::io_failure, "stxlib.audio.blocking", HostCode::stream_closed));
}

} // namespace

OperationResult<BlockingStream> BlockingStream::open(const StreamConfig& config) noexcept {
    if (!backend_built(config.backend)) {
        return OperationResult<BlockingStream>::failure(
            host_failure::record(ErrorKind::unsupported, "stxlib.audio.stream.open", HostCode::none));
    }
    const OperationResult<BlockingStream> result =
        detail::StreamAccess::open_blocking_with(config, Unique<detail::DeviceBackend>());
    return result;
}

} // namespace stxlib::audio

namespace stxlib::audio::detail {

OperationResult<BlockingStream> StreamAccess::open_blocking_with(const StreamConfig& config,
                                                                 Unique<DeviceBackend> backend) noexcept {
    using State = BlockingStream::State;
    State* const state = make_blocking_state();
    if (state == nullptr) {
        return OperationResult<BlockingStream>::failure(
            ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.audio.blocking.open"));
    }
    (*state).output_channels = config.output_channels;
    (*state).input_channels = config.input_channels;
    (*state).rate = config.rate;
    (*state).block_frames = config.block_frames;
    if (config.output_channels != 0 && config.output_channels <= maximum_channels) {
        const OperationStatus made = (*state).output.allocate(ring_floats(config, config.output_channels));
        if (made.failed()) {
            release_blocking_state(state);
            return OperationResult<BlockingStream>::failure(*made.error());
        }
    }
    if (config.input_channels != 0 && config.input_channels <= maximum_channels) {
        const OperationStatus made = (*state).input.allocate(ring_floats(config, config.input_channels));
        if (made.failed()) {
            release_blocking_state(state);
            return OperationResult<BlockingStream>::failure(*made.error());
        }
    }
    const StreamCallbacks callbacks{.context = state, .process = &blocking_process, .changed = &blocking_changed};
    OperationResult<Stream> opened = open_with(config, callbacks, static_cast<Unique<DeviceBackend>&&>(backend));
    if (opened.failed()) {
        const OperationStatus status = opened.status();
        const ErrorRecord record = *status.error();
        release_blocking_state(state);
        return OperationResult<BlockingStream>::failure(record);
    }
    (*state).stream = static_cast<OperationResult<Stream>&&>(opened).take_value();
    BlockingStream result(state);
    return OperationResult<BlockingStream>::success(static_cast<BlockingStream&&>(result));
}

DeviceBackend* StreamAccess::backend_of(BlockingStream& stream) noexcept {
    if (stream.state_ == nullptr) return nullptr;
    DeviceBackend* const result = backend_of((*stream.state_).stream);
    return result;
}

} // namespace stxlib::audio::detail

namespace stxlib::audio {

BlockingStream::~BlockingStream() { close(); }

BlockingStream& BlockingStream::operator=(BlockingStream&& other) noexcept {
    if (this != &other) {
        close();
        state_ = other.state_;
        other.state_ = nullptr;
    }
    return *this;
}

void BlockingStream::close() noexcept {
    if (state_ == nullptr) return;
    // The stream goes first: no callback touches the rings after it.
    (*state_).stream = Stream();
    release_blocking_state(state_);
    state_ = nullptr;
}

OperationStatus BlockingStream::start() noexcept {
    if (state_ == nullptr) return disposed();
    return (*state_).stream.start();
}

OperationStatus BlockingStream::stop() noexcept {
    if (state_ == nullptr) return disposed();
    return (*state_).stream.stop();
}

OperationResult<usize> BlockingStream::write(const View<float> frames, const Duration timeout) noexcept {
    if (state_ == nullptr) {
        const OperationStatus status = disposed();
        return OperationResult<usize>::failure(*status.error());
    }
    State& state = *state_;
    if (state.output_channels == 0) {
        return OperationResult<usize>::failure(
            host_failure::record(ErrorKind::invalid_argument, "stxlib.audio.blocking.write", HostCode::invalid_state));
    }
    const usize total = frames.count() - frames.count() % state.output_channels;
    const IntervalTime deadline = IntervalTime::now().after(timeout);
    usize done = 0;
    while (done < total) {
        if (stream_ended(state.stream.state())) {
            if (done != 0) break;
            return ended_failure();
        }
        // Whole frames, up to the inventory's level ahead of the device.
        const usize fit = output_room(state);
        const usize wanted = total - done;
        const usize taken = state.output.write(frames.data() + done, wanted < fit ? wanted : fit);
        done += taken;
        if (done == total) break;
        const u32 seen = state.output.head_word().load(MemoryOrder::acquire);
        if (output_room(state) >= state.output_channels) continue;
        if (state.output.head_word().wait_until(seen, deadline) == WaitResult::timed_out) break;
    }
    return OperationResult<usize>::success(done / state.output_channels);
}

OperationResult<usize> BlockingStream::read(const MutableView<float> frames, const Duration timeout) noexcept {
    if (state_ == nullptr) {
        const OperationStatus status = disposed();
        return OperationResult<usize>::failure(*status.error());
    }
    State& state = *state_;
    if (state.input_channels == 0) {
        return OperationResult<usize>::failure(
            host_failure::record(ErrorKind::invalid_argument, "stxlib.audio.blocking.read", HostCode::invalid_state));
    }
    const usize total = frames.count() - frames.count() % state.input_channels;
    const IntervalTime deadline = IntervalTime::now().after(timeout);
    usize done = 0;
    while (done < total) {
        if (stream_ended(state.stream.state()) && state.input.readable() == 0) {
            if (done != 0) break;
            return ended_failure();
        }
        const usize ready = state.input.readable();
        const usize whole = ready - ready % state.input_channels;
        const usize wanted = total - done;
        const usize taken = state.input.read(frames.data() + done, wanted < whole ? wanted : whole);
        done += taken;
        if (done == total) break;
        const u32 seen = state.input.tail_word().load(MemoryOrder::acquire);
        if (state.input.readable() >= state.input_channels) continue;
        if (state.input.tail_word().wait_until(seen, deadline) == WaitResult::timed_out) break;
    }
    return OperationResult<usize>::success(done / state.input_channels);
}

usize BlockingStream::writable_frames() const noexcept {
    if (state_ == nullptr || (*state_).output_channels == 0) return 0;
    if (stream_ended((*state_).stream.state())) return 0;
    return output_room(*state_) / (*state_).output_channels;
}

usize BlockingStream::readable_frames() const noexcept {
    if (state_ == nullptr || (*state_).input_channels == 0) return 0;
    return (*state_).input.readable() / (*state_).input_channels;
}

StreamState BlockingStream::state() const noexcept {
    if (state_ == nullptr) return StreamState::stopped;
    return (*state_).stream.state();
}

StreamFacts BlockingStream::facts() const noexcept {
    if (state_ == nullptr) return StreamFacts{};
    return (*state_).stream.facts();
}

StreamCounters BlockingStream::counters() const noexcept {
    if (state_ == nullptr) return StreamCounters{};
    StreamCounters result = (*state_).stream.counters();
    result.blocking_output_short = count_of((*state_).output_short);
    result.blocking_input_dropped = count_of((*state_).input_dropped);
    return result;
}

} // namespace stxlib::audio
