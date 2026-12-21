// The CoreAudio backend: the HAL output unit (AUHAL) on the device, one
// unit per direction, shared mode. macOS 15 SDK.
//
// Host facts (the SDK's CoreAudio/AudioHardware.h, AudioHardwareBase.h,
// AudioToolbox/AudioUnit headers and Apple's TN2091 as published;
// miniaudio 0.11 (MIT-0) used the same calls, which is the derivation
// PROVENANCE.md records):
//   - devices are AudioObjectIDs listed by kAudioHardwarePropertyDevices;
//     a device's stable identity is kAudioDevicePropertyDeviceUID (a
//     CFString), its name kAudioObjectPropertyName, its channel count per
//     direction the sum over kAudioDevicePropertyStreamConfiguration's
//     buffers, its rate kAudioDevicePropertyNominalSampleRate;
//   - an AUHAL unit (kAudioUnitSubType_HALOutput) plays its input scope of
//     element 0 to the device and records the device into its output scope
//     of element 1 (input enabled with kAudioOutputUnitProperty_EnableIO);
//     the unit converts between the stream format we set and the device's
//     format, so a device that changes rate under us still plays;
//   - the render and input callbacks run on the HAL's real-time I/O
//     thread, which the host owns (there is no other way to the device in
//     shared mode). The program is not called there: the backend's own
//     STXlib Thread (the pump) renders into a ring up to the output
//     inventory's level and the render callback only copies from it (a
//     short ring plays silence and is an underflow); the input callback
//     hands its frames to the engine's input ring, and in a capture-only
//     stream the pump calls the program (Engine::deliver_input). The
//     device period is about 10 ms (kAudioDevicePropertyBufferFrameSize,
//     within its range); the ring is the inventory's ceiling;
//   - property listeners: the default device changing
//     (kAudioHardwarePropertyDefaultOutputDevice and ...InputDevice), a
//     device going away (kAudioDevicePropertyDeviceIsAlive becoming 0), and
//     the daemon restarting (kAudioHardwarePropertyServiceRestarted). A
//     listener (the function form, AudioObjectAddPropertyListener) runs on
//     a HAL notification thread.
//
// Who touches a unit (security audit 2026-12-20, R-007). A listener reads
// nothing of the backend: it posts one task (dispatch_async_f) to the
// process's listener queue, one serial queue made once, with the
// backend's address as an opaque value and one task function per event.
// On that queue the task records the event as a bit of `events_`, but
// only if the address is in the queue's set of live backends, which only
// tasks on the queue read and write (watch() adds and removes the backend
// with dispatch_sync_f). So a listener that was already running when
// close() removed it, and posts late, finds the backend gone and drops
// its event; none writes into a freed backend. The pump, while it runs,
// takes the bits and acts on them (a reroute stops, rebinds and restarts
// a unit); while it does not run (before start, after stop) the owner's
// start() takes them before it starts anything. start() starts the units
// before the pump, and stop() joins the pump before it stops the units,
// so a unit's state has one thread at a time by construction. The
// dispatch_sync_f waits only for tasks of a few instructions each.

#include "audio/backend.hpp"
#include "audio/samples.hpp"

#include "stxlib/atomic_word.hpp"
#include "stxlib/text.hpp"
#include "stxlib/threads.hpp"

#include "core/host_failure.hpp"
#include "state/state.hpp"

#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>

namespace stxlib::audio::detail {

static_assert(kAudioHardwareNotRunningError == core_audio_code::not_running);
static_assert(kAudioHardwareBadDeviceError == core_audio_code::bad_device);
static_assert(kAudioHardwareBadObjectError == core_audio_code::bad_object);
static_assert(kAudioHardwareIllegalOperationError == core_audio_code::illegal_operation);
static_assert(kAudioComponentErr_InstanceInvalidated == core_audio_code::instance_invalidated);

namespace {

constexpr UInt32 output_element = 0;
constexpr UInt32 input_element = 1;
constexpr usize maximum_listed = 128;
constexpr usize pump_thread_stack = 262144;

// What a listener records (CoreAudioBackend::events_).
constexpr u32 event_default_output = 1U << 0U;
constexpr u32 event_default_input = 1U << 1U;
constexpr u32 event_service_restarted = 1U << 2U;
constexpr u32 event_alive_changed = 1U << 3U;

// The listener queue and its set of live backends (the header) live in
// stxlib_state (ProcessState::audio_listener_queue and audio_listening):
// one queue and one set for the process, however many modules link
// STXlib. The set is read and written only by tasks on the queue. A
// backend that finds no free entry does not listen (it still plays; it
// does not follow device changes).
struct ListenerHub final {
    dispatch_queue_t queue{nullptr};
    void** live{nullptr};
};

// The queue is made on first use and published once, never released: a
// late listener's task always finds it. Of two first uses at once, the
// one that loses the publication releases its own queue.
ListenerHub listener_hub() noexcept {
    state::ProcessState& process = state::current_process();
    ListenerHub hub{};
    hub.live = process.audio_listening;
    void* published = process.audio_listener_queue.load(std::memory_order_acquire);
    if (published == nullptr) {
        const dispatch_queue_t made = dispatch_queue_create("stxlib.audio.core_audio.listener", DISPATCH_QUEUE_SERIAL);
        if (made == nullptr) return hub;
        void* expected = nullptr;
        if (process.audio_listener_queue.compare_exchange_strong(expected, static_cast<void*>(made),
                                                                 std::memory_order_acq_rel)) {
            published = static_cast<void*>(made);
        } else {
            dispatch_release(made);
            published = expected;
        }
    }
    hub.queue = static_cast<dispatch_queue_t>(published);
    return hub;
}

bool hub_live(const void* const backend) noexcept {
    const ListenerHub hub = listener_hub();
    for (usize index = 0; index < state::audio_listener_capacity; ++index) {
        if (hub.live[index] == backend) return true;
    }
    return false;
}

// On the queue (dispatch_sync_f): the backend joins or leaves the set.
struct HubChange final {
    void* backend{nullptr};
    bool join{false};
    bool done{false};
};

void change_hub(void* const context) noexcept {
    HubChange& change = *static_cast<HubChange*>(context);
    const ListenerHub hub = listener_hub();
    for (usize index = 0; index < state::audio_listener_capacity; ++index) {
        void*& entry = hub.live[index];
        if (change.join && entry == nullptr) {
            entry = change.backend;
            change.done = true;
            return;
        }
        if (!change.join && entry == change.backend) {
            entry = nullptr;
            change.done = true;
            return;
        }
    }
}

AudioObjectPropertyAddress address_of(const AudioObjectPropertySelector selector,
                                      const AudioObjectPropertyScope scope) noexcept {
    AudioObjectPropertyAddress result{};
    result.mSelector = selector;
    result.mScope = scope;
    result.mElement = kAudioObjectPropertyElementMain;
    return result;
}

bool device_alive(const AudioObjectID device) noexcept {
    if (device == kAudioObjectUnknown) return true;
    UInt32 alive = 1;
    UInt32 size = sizeof(alive);
    const AudioObjectPropertyAddress address =
        address_of(kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal);
    const bool result = AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &alive) == noErr && alive != 0;
    return result;
}

AudioObjectPropertyScope scope_of(const Direction direction) noexcept {
    return direction == Direction::playback ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
}

AudioObjectID default_device(const Direction direction) noexcept {
    const AudioObjectPropertyAddress address =
        address_of(direction == Direction::playback ? kAudioHardwarePropertyDefaultOutputDevice
                                                    : kAudioHardwarePropertyDefaultInputDevice,
                   kAudioObjectPropertyScopeGlobal);
    AudioObjectID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    const OSStatus status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size, &device);
    if (status != noErr) return kAudioObjectUnknown;
    return device;
}

// A CFString's UTF-8, cut to DeviceText's capacity.
DeviceText text_of(const CFStringRef string) noexcept {
    if (string == nullptr) return DeviceText();
    char bytes[device_text_capacity + 1]{};
    if (!CFStringGetCString(string, bytes, sizeof(bytes), kCFStringEncodingUTF8)) {
        // Longer than the capacity: take the prefix that converts.
        CFIndex used = 0;
        const CFIndex length = CFStringGetLength(string);
        static_cast<void>(CFStringGetBytes(string, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false,
                                           reinterpret_cast<UInt8*>(bytes), device_text_capacity, &used));
        bytes[used] = '\0';
    }
    const OperationResult<TextView> checked = validate_utf8(bytes, __builtin_strlen(bytes));
    if (checked.failed()) return DeviceText();
    return DeviceText::of(*checked.value());
}

DeviceText device_string(const AudioObjectID device, const AudioObjectPropertySelector selector) noexcept {
    const AudioObjectPropertyAddress address = address_of(selector, kAudioObjectPropertyScopeGlobal);
    CFStringRef string = nullptr;
    UInt32 size = sizeof(string);
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &string) != noErr) return DeviceText();
    const DeviceText result = text_of(string);
    if (string != nullptr) CFRelease(string);
    return result;
}

// The device's channels in one direction: the sum of its streams'.
u32 device_channels(const AudioObjectID device, const Direction direction) noexcept {
    const AudioObjectPropertyAddress address = address_of(kAudioDevicePropertyStreamConfiguration, scope_of(direction));
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &size) != noErr || size == 0) return 0;
    // A list of at most 64 buffers in fixed storage.
    alignas(AudioBufferList) Byte storage[sizeof(AudioBufferList) + 64 * sizeof(AudioBuffer)]{};
    if (size > sizeof(storage)) size = sizeof(storage);
    AudioBufferList& list = *reinterpret_cast<AudioBufferList*>(storage);
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &list) != noErr) return 0;
    u32 total = 0;
    const UInt32 buffers = list.mNumberBuffers < 64 ? list.mNumberBuffers : 64;
    for (UInt32 index = 0; index < buffers; ++index) total += list.mBuffers[index].mNumberChannels;
    return total;
}

u32 device_rate(const AudioObjectID device) noexcept {
    const AudioObjectPropertyAddress address =
        address_of(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 rate = 0.0;
    UInt32 size = sizeof(rate);
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &rate) != noErr) return 0;
    if (!(rate > 0.0) || rate > 1.0e6) return 0;
    return static_cast<u32>(rate + 0.5);
}

// The device whose UID is `id`, or unknown.
AudioObjectID device_of(const DeviceText& id) noexcept {
    const TextView text = id.view();
    const CFStringRef uid = CFStringCreateWithBytes(nullptr, reinterpret_cast<const UInt8*>(text.data()),
                                                    static_cast<CFIndex>(text.count()), kCFStringEncodingUTF8, false);
    if (uid == nullptr) return kAudioObjectUnknown;
    const AudioObjectPropertyAddress address =
        address_of(kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal);
    AudioObjectID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    const OSStatus status =
        AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, sizeof(uid), &uid, &size, &device);
    CFRelease(uid);
    if (status != noErr) return kAudioObjectUnknown;
    return device;
}

// The device's latency in frames: its own, its safety offset and its
// buffer, as the HAL reports them.
u32 device_latency_frames(const AudioObjectID device, const Direction direction) noexcept {
    u32 total = 0;
    const AudioObjectPropertySelector selectors[3] = {kAudioDevicePropertyLatency, kAudioDevicePropertySafetyOffset,
                                                      kAudioDevicePropertyBufferFrameSize};
    for (const AudioObjectPropertySelector selector : selectors) {
        const AudioObjectPropertyAddress address = address_of(selector, scope_of(direction));
        UInt32 value = 0;
        UInt32 size = sizeof(value);
        if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &value) == noErr) total += value;
    }
    return total;
}

OperationStatus status_failure(const OSStatus status, const Operation operation) noexcept {
    const Classification classification = classify_core_audio_status(status);
    if (classification.kind == Classified::input && classification.input == MachineInput::device_lost) {
        return host_failure::failed(ErrorKind::not_found, operation, HostCode::none);
    }
    // The record carries the OSStatus in its own family (error.hpp).
    const ForeignCode code = ForeignCode::of(ForeignFamily::core_audio_osstatus, static_cast<i64>(status));
    const ErrorRecord record = host_failure::record(ErrorKind::foreign_failure, operation, HostCode::none, code);
    return OperationStatus::failure(record);
}

// One direction's unit and what it renders into.
struct Unit final {
    AudioUnit unit{nullptr};
    AudioObjectID device{kAudioObjectUnknown};
    Direction direction{Direction::playback};
    DeviceFormat format{};
    Buffer<Byte> bytes{}; // capture: the unit renders the input here
    bool running{false};
};

} // namespace

class CoreAudioBackend final : public DeviceBackend {
public:
    // The listener queue's task, for a live backend only (the header).
    void note_event(u32 bit) noexcept { static_cast<void>(events_.fetch_or(bit, MemoryOrder::release)); }
    CoreAudioBackend() noexcept = default;
    ~CoreAudioBackend() override;

    [[nodiscard]] Backend kind() const noexcept override { return Backend::core_audio; }
    [[nodiscard]] OperationStatus open(Engine& engine) noexcept override;
    [[nodiscard]] OperationStatus start() noexcept override;
    [[nodiscard]] OperationStatus stop() noexcept override;
    void close() noexcept override;

private:
    static OSStatus render(void* context, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* stamp, UInt32 bus,
                           UInt32 frames, AudioBufferList* data) noexcept;
    static OSStatus input(void* context, AudioUnitRenderActionFlags* flags, const AudioTimeStamp* stamp, UInt32 bus,
                          UInt32 frames, AudioBufferList* data) noexcept;
    void handle_events() noexcept;

    static void pump(const StopSignal& stop, void* context) noexcept;
    void fill_ring() noexcept;

    [[nodiscard]] OperationStatus open_unit(Unit& unit, Direction direction) noexcept;
    [[nodiscard]] OSStatus bind(Unit& unit, AudioObjectID device) noexcept;
    void close_unit(Unit& unit) noexcept;
    void watch(bool on) noexcept;
    void signal(CoreAudioSignal signal, Direction direction) noexcept;
    void act(const Transition& taken, Direction direction) noexcept;

    Engine* engine_{nullptr};
    Unit output_{};
    Unit input_{};
    bool watching_{false};
    // Set by the listener queue's tasks, taken by handle_events.
    AtomicWord events_{0};
    // The output inventory: the pump writes, the render callback reads.
    FloatRing ring_{};
    Buffer<Byte> pump_bytes_{}; // one period of f32 frames
    // Set by the render callback when it found the ring short after the
    // first fill; the pump reports it (the inventory has one writer).
    AtomicWord short_{0};
    AtomicWord primed_{0};
    bool dry_{false}; // HAL thread only
    Thread pump_thread_{};
    bool pump_running_{false}; // owner's thread only
};

CoreAudioBackend::~CoreAudioBackend() { close(); }

// The HAL's real-time thread: copies from the ring, no engine call, no
// lock, no allocation, no system call.
OSStatus CoreAudioBackend::render(void* const context, AudioUnitRenderActionFlags* const flags,
                                  const AudioTimeStamp* const stamp, const UInt32 bus, const UInt32 frames,
                                  AudioBufferList* const data) noexcept {
    CoreAudioBackend& backend = *static_cast<CoreAudioBackend*>(context);
    static_cast<void>(flags);
    static_cast<void>(stamp);
    static_cast<void>(bus);
    AudioBufferList& list = *data;
    if (list.mNumberBuffers == 0) return noErr;
    AudioBuffer& buffer = list.mBuffers[0];
    const u32 channels = backend.output_.format.channels;
    const u32 frame_bytes = 4U * channels;
    const u32 room = frame_bytes == 0 ? 0 : buffer.mDataByteSize / frame_bytes;
    const u32 count = frames < room ? frames : room;
    float* const out = static_cast<float*>(buffer.mData);
    const usize wanted = static_cast<usize>(count) * channels;
    const usize got = backend.ring_.read(out, wanted);
    if (got < wanted) {
        for (usize index = got; index < wanted; ++index) out[index] = 0.0F;
        // One underflow per dry spell, once the ring has been filled.
        if (backend.primed_.load(MemoryOrder::acquire) != 0 && !backend.dry_) {
            backend.short_.store(1U, MemoryOrder::release);
        }
        backend.dry_ = true;
    } else {
        backend.dry_ = false;
    }
    return noErr;
}

// Tops the ring up to the output inventory's level, a period at a time.
void CoreAudioBackend::fill_ring() noexcept {
    Engine& engine = *engine_;
    const u32 channels = output_.format.channels;
    const u32 period = output_.format.period_frames;
    for (;;) {
        const u32 queued = static_cast<u32>(ring_.readable() / channels);
        u32 frames = engine.output_wanted(queued);
        if (frames > period) frames = period;
        const u32 room = static_cast<u32>(ring_.writable() / channels);
        if (frames > room) frames = room;
        if (frames == 0) return;
        DeviceTiming timing{};
        timing.now = IntervalTime::now();
        timing.delay = output_.format.latency.plus(Duration::nanoseconds(
            static_cast<i64>(queued) * 1000000000LL / static_cast<i64>(output_.format.rate)));
        Byte* const bytes = pump_bytes_.mutable_view().data();
        engine.render(bytes, frames, timing);
        static_cast<void>(ring_.write(reinterpret_cast<const float*>(bytes), static_cast<usize>(frames) * channels));
        primed_.store(1U, MemoryOrder::release);
    }
}

// The pump: the stream's audio thread. Paced by half a period; it reports
// underflows, keeps the ring at the level, and calls a capture-only
// program.
void CoreAudioBackend::pump(const StopSignal& stop, void* const context) noexcept {
    CoreAudioBackend& backend = *static_cast<CoreAudioBackend*>(context);
    Engine& engine = *backend.engine_;
    const DeviceFormat& paced = backend.output_.unit != nullptr ? backend.output_.format : backend.input_.format;
    const i64 period_ns =
        static_cast<i64>(paced.period_frames) * 1000000000LL / static_cast<i64>(paced.rate == 0 ? 1 : paced.rate);
    raise_audio_thread_priority(Duration::nanoseconds(period_ns));
    while (!stop.requested()) {
        backend.handle_events();
        if (backend.output_.unit != nullptr) {
            if (backend.short_.exchange(0, MemoryOrder::acquire) != 0) engine.note_output_underflow();
            backend.fill_ring();
        }
        if (backend.input_.unit != nullptr && !engine.wants_output()) {
            DeviceTiming timing{};
            timing.now = IntervalTime::now();
            engine.deliver_input(timing);
        }
        engine.deliver_notices();
        sleep_for(Duration::nanoseconds(period_ns / 2 > 0 ? period_ns / 2 : 1000000));
    }
}

OSStatus CoreAudioBackend::input(void* const context, AudioUnitRenderActionFlags* const flags,
                                 const AudioTimeStamp* const stamp, const UInt32 bus, const UInt32 frames,
                                 AudioBufferList* const data) noexcept {
    CoreAudioBackend& backend = *static_cast<CoreAudioBackend*>(context);
    static_cast<void>(data);
    Unit& unit = backend.input_;
    const u32 frame_bytes = sample_bytes(unit.format.format) * unit.format.channels;
    const u32 capacity = frame_bytes == 0 ? 0 : static_cast<u32>(unit.bytes.count() / frame_bytes);
    const u32 count = frames < capacity ? frames : capacity;
    AudioBufferList list{};
    list.mNumberBuffers = 1;
    list.mBuffers[0].mNumberChannels = unit.format.channels;
    list.mBuffers[0].mDataByteSize = count * frame_bytes;
    list.mBuffers[0].mData = unit.bytes.mutable_view().data();
    const OSStatus status = AudioUnitRender(unit.unit, flags, stamp, bus, count, &list);
    if (status != noErr) return status;
    DeviceTiming timing{};
    timing.now = IntervalTime::now();
    timing.delay = unit.format.latency;
    // Into the engine's input ring only (set_capture_calls_program(false)):
    // the pump calls the program.
    (*backend.engine_).capture(unit.bytes.view().data(), count, timing);
    return noErr;
}

// The listener queue's tasks: one per event; the context is the
// backend's address, used only once the set says it is live.
template <u32 Bit>
void note_task(void* const backend) noexcept {
    if (hub_live(backend)) (*static_cast<CoreAudioBackend*>(backend)).note_event(Bit);
}

// The HAL notification thread: posts the task, touches nothing else.
template <u32 Bit>
OSStatus on_property(const AudioObjectID object, const UInt32 count, const AudioObjectPropertyAddress* const addresses,
                     void* const backend) noexcept {
    static_cast<void>(object);
    static_cast<void>(count);
    static_cast<void>(addresses);
    dispatch_async_f(listener_hub().queue, backend, &note_task<Bit>);
    return noErr;
}

// The pump, or the owner while the pump does not run: acts on what the
// listener recorded.
void CoreAudioBackend::handle_events() noexcept {
    const u32 bits = events_.exchange(0, MemoryOrder::acquire);
    if (bits == 0) return;
    if ((bits & event_default_output) != 0) signal(CoreAudioSignal::default_changed, Direction::playback);
    if ((bits & event_default_input) != 0) signal(CoreAudioSignal::default_changed, Direction::capture);
    if ((bits & event_service_restarted) != 0) signal(CoreAudioSignal::service_restarted, Direction::playback);
    if ((bits & event_alive_changed) != 0) {
        if (output_.unit != nullptr && !device_alive(output_.device)) {
            signal(CoreAudioSignal::device_not_alive, Direction::playback);
        }
        if (input_.unit != nullptr && !device_alive(input_.device)) {
            signal(CoreAudioSignal::device_not_alive, Direction::capture);
        }
    }
}

void CoreAudioBackend::signal(const CoreAudioSignal signal, const Direction direction) noexcept {
    if (engine_ == nullptr) return;
    Engine& engine = *engine_;
    // A default change for a direction we do not use, or for a named
    // device, means nothing (the machine ignores the latter).
    if (direction == Direction::playback && !engine.wants_output() && signal != CoreAudioSignal::service_restarted) return;
    if (direction == Direction::capture && !engine.wants_input()) return;
    const Classification classification = classify_core_audio_signal(signal);
    if (classification.kind != Classified::input) return;
    act(engine.apply(classification.input, direction), direction);
}

void CoreAudioBackend::act(const Transition& taken, const Direction direction) noexcept {
    Engine& engine = *engine_;
    Unit& unit = direction == Direction::playback ? output_ : input_;
    switch (taken.action) {
    case MachineAction::reroute: {
        const AudioObjectID device = default_device(direction);
        const bool was_running = unit.running;
        if (was_running) static_cast<void>(AudioOutputUnitStop(unit.unit));
        // The stream format stays: the unit converts to the new device.
        if (device == kAudioObjectUnknown || bind(unit, device) != noErr) {
            unit.running = false;
            act(engine.apply(MachineInput::reroute_failed, direction), direction);
            return;
        }
        if (was_running) static_cast<void>(AudioOutputUnitStart(unit.unit));
        engine.rerouted(direction);
        return;
    }
    case MachineAction::report_lost:
    case MachineAction::report_failure:
        // The callbacks keep running into silence (the engine no longer
        // calls the program); the owner's stop or close ends them.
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

OSStatus CoreAudioBackend::bind(Unit& unit, const AudioObjectID device) noexcept {
    // The old device's liveness listener goes, the new one's comes.
    const AudioObjectPropertyAddress alive = address_of(kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal);
    if (watching_ && unit.device != kAudioObjectUnknown) {
        static_cast<void>(
            AudioObjectRemovePropertyListener(unit.device, &alive, &on_property<event_alive_changed>, this));
    }
    const OSStatus status = AudioUnitSetProperty(unit.unit, kAudioOutputUnitProperty_CurrentDevice,
                                                 kAudioUnitScope_Global, 0, &device, sizeof(device));
    if (status != noErr) return status;
    unit.device = device;
    if (watching_) {
        static_cast<void>(AudioObjectAddPropertyListener(device, &alive, &on_property<event_alive_changed>, this));
    }
    return noErr;
}

OperationStatus CoreAudioBackend::open_unit(Unit& unit, const Direction direction) noexcept {
    Engine& engine = *engine_;
    unit.direction = direction;
    const DeviceText& named = direction == Direction::playback ? engine.output_device() : engine.input_device();
    const AudioObjectID device = named.empty() ? default_device(direction) : device_of(named);
    if (device == kAudioObjectUnknown) {
        return host_failure::failed(ErrorKind::not_found, "stxlib.audio.core_audio.open", HostCode::none);
    }
    AudioComponentDescription description{};
    description.componentType = kAudioUnitType_Output;
    description.componentSubType = kAudioUnitSubType_HALOutput;
    description.componentManufacturer = kAudioUnitManufacturer_Apple;
    const AudioComponent component = AudioComponentFindNext(nullptr, &description);
    if (component == nullptr) {
        return host_failure::failed(ErrorKind::unsupported, "stxlib.audio.core_audio.open", HostCode::none);
    }
    OSStatus status = AudioComponentInstanceNew(component, &unit.unit);
    if (status != noErr) return status_failure(status, "stxlib.audio.core_audio.open");
    // An input unit records on element 1 and plays nothing on element 0.
    if (direction == Direction::capture) {
        const UInt32 on = 1;
        const UInt32 off = 0;
        status = AudioUnitSetProperty(unit.unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input,
                                      input_element, &on, sizeof(on));
        if (status == noErr) {
            status = AudioUnitSetProperty(unit.unit, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output,
                                          output_element, &off, sizeof(off));
        }
        if (status != noErr) return status_failure(status, "stxlib.audio.core_audio.open");
    }
    status = bind(unit, device);
    if (status != noErr) return status_failure(status, "stxlib.audio.core_audio.open");
    // Our side: interleaved float at the device's nominal rate (our
    // resampler meets the program's rate), the program's channels.
    u32 rate = device_rate(device);
    if (rate < minimum_rate || rate > maximum_rate) rate = engine.rate();
    const u32 channels = direction == Direction::playback ? engine.output_channels() : engine.input_channels();
    AudioStreamBasicDescription format{};
    format.mSampleRate = static_cast<Float64>(rate);
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    format.mBitsPerChannel = 32;
    format.mChannelsPerFrame = channels;
    format.mFramesPerPacket = 1;
    format.mBytesPerFrame = 4U * channels;
    format.mBytesPerPacket = format.mBytesPerFrame;
    const AudioUnitScope scope = direction == Direction::playback ? kAudioUnitScope_Input : kAudioUnitScope_Output;
    const AudioUnitElement element = direction == Direction::playback ? output_element : input_element;
    status = AudioUnitSetProperty(unit.unit, kAudioUnitProperty_StreamFormat, scope, element, &format, sizeof(format));
    if (status != noErr) return status_failure(status, "stxlib.audio.core_audio.open");
    // The device's buffer: about 10 ms (the inventory's step), within its
    // range.
    UInt32 period = static_cast<UInt32>(rate / 100U);
    AudioValueRange range{};
    UInt32 range_size = sizeof(range);
    const AudioObjectPropertyAddress range_address =
        address_of(kAudioDevicePropertyBufferFrameSizeRange, scope_of(direction));
    if (AudioObjectGetPropertyData(device, &range_address, 0, nullptr, &range_size, &range) == noErr) {
        if (period < static_cast<UInt32>(range.mMinimum)) period = static_cast<UInt32>(range.mMinimum);
        if (period > static_cast<UInt32>(range.mMaximum)) period = static_cast<UInt32>(range.mMaximum);
    }
    static_cast<void>(AudioUnitSetProperty(unit.unit, kAudioDevicePropertyBufferFrameSize, kAudioUnitScope_Global, 0,
                                           &period, sizeof(period)));
    UInt32 slice = maximum_device_frames;
    static_cast<void>(AudioUnitSetProperty(unit.unit, kAudioUnitProperty_MaximumFramesPerSlice,
                                           kAudioUnitScope_Global, 0, &slice, sizeof(slice)));
    AURenderCallbackStruct callback{};
    callback.inputProcRefCon = this;
    if (direction == Direction::playback) {
        callback.inputProc = &CoreAudioBackend::render;
        status = AudioUnitSetProperty(unit.unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input,
                                      output_element, &callback, sizeof(callback));
    } else {
        callback.inputProc = &CoreAudioBackend::input;
        status = AudioUnitSetProperty(unit.unit, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0,
                                      &callback, sizeof(callback));
    }
    if (status != noErr) return status_failure(status, "stxlib.audio.core_audio.open");
    status = AudioUnitInitialize(unit.unit);
    if (status != noErr) return status_failure(status, "stxlib.audio.core_audio.open");
    unit.format.rate = rate;
    unit.format.channels = channels;
    unit.format.format = SampleFormat::f32;
    unit.format.period_frames = period > maximum_device_frames ? maximum_device_frames : period;
    const u32 latency_frames = device_latency_frames(device, direction);
    unit.format.latency = Duration::nanoseconds(static_cast<i64>(latency_frames) * 1000000000LL / rate);
    if (direction == Direction::capture) {
        OperationResult<Buffer<Byte>> made =
            Buffer<Byte>::allocate_zeroed(static_cast<usize>(maximum_device_frames) * 4U * channels);
        if (made.failed()) return made.status();
        unit.bytes = static_cast<OperationResult<Buffer<Byte>>&&>(made).take_value();
    }
    return OperationStatus::success();
}

void CoreAudioBackend::close_unit(Unit& unit) noexcept {
    if (unit.unit == nullptr) return;
    if (unit.running) static_cast<void>(AudioOutputUnitStop(unit.unit));
    unit.running = false;
    static_cast<void>(AudioUnitUninitialize(unit.unit));
    static_cast<void>(AudioComponentInstanceDispose(unit.unit));
    unit.unit = nullptr;
    unit.device = kAudioObjectUnknown;
}

void CoreAudioBackend::watch(const bool on) noexcept {
    if (on == watching_) return;
    const ListenerHub hub = listener_hub();
    if (hub.queue == nullptr) return;
    const AudioObjectPropertyAddress output_default =
        address_of(kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal);
    const AudioObjectPropertyAddress input_default =
        address_of(kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal);
    const AudioObjectPropertyAddress restarted =
        address_of(kAudioHardwarePropertyServiceRestarted, kAudioObjectPropertyScopeGlobal);
    const AudioObjectPropertyAddress alive = address_of(kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal);
    const AudioObjectID devices[2] = {output_.device, input_.device};
    const AudioObjectID system = kAudioObjectSystemObject;
    if (on) {
        HubChange change{.backend = this, .join = true};
        // stxc-wait: drain the listener queue's tasks are a few instructions each; this one joins the set
        dispatch_sync_f(hub.queue, &change, &change_hub);
        if (!change.done) return;
        static_cast<void>(
            AudioObjectAddPropertyListener(system, &output_default, &on_property<event_default_output>, this));
        static_cast<void>(
            AudioObjectAddPropertyListener(system, &input_default, &on_property<event_default_input>, this));
        static_cast<void>(
            AudioObjectAddPropertyListener(system, &restarted, &on_property<event_service_restarted>, this));
        for (const AudioObjectID device : devices) {
            if (device == kAudioObjectUnknown) continue;
            static_cast<void>(AudioObjectAddPropertyListener(device, &alive, &on_property<event_alive_changed>, this));
        }
        watching_ = true;
        return;
    }
    static_cast<void>(
        AudioObjectRemovePropertyListener(system, &output_default, &on_property<event_default_output>, this));
    static_cast<void>(
        AudioObjectRemovePropertyListener(system, &input_default, &on_property<event_default_input>, this));
    static_cast<void>(
        AudioObjectRemovePropertyListener(system, &restarted, &on_property<event_service_restarted>, this));
    for (const AudioObjectID device : devices) {
        if (device == kAudioObjectUnknown) continue;
        static_cast<void>(AudioObjectRemovePropertyListener(device, &alive, &on_property<event_alive_changed>, this));
    }
    // Out of the set: a task posted late finds the backend gone.
    HubChange change{.backend = this, .join = false};
    // stxc-wait: drain the listener queue's tasks are a few instructions each; this one leaves the set
    dispatch_sync_f(hub.queue, &change, &change_hub);
    watching_ = false;
}

OperationStatus CoreAudioBackend::open(Engine& engine) noexcept {
    engine_ = &engine;
    engine.set_backend(Backend::core_audio);
    engine.set_capture_calls_program(false);
    if (engine.wants_output()) {
        const OperationStatus opened = open_unit(output_, Direction::playback);
        if (opened.failed()) {
            close();
            return opened;
        }
        // The ring is the inventory's ceiling: the buffering at the device
        // rate.
        const u64 ceiling =
            static_cast<u64>(engine.buffering().count_milliseconds()) * output_.format.rate / 1000U;
        const OperationStatus ring = ring_.allocate(static_cast<usize>(ceiling) * output_.format.channels);
        OperationResult<Buffer<Byte>> bytes = Buffer<Byte>::allocate_zeroed(
            static_cast<usize>(output_.format.period_frames) * 4U * output_.format.channels);
        if (ring.failed() || bytes.failed()) {
            close();
            return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.core_audio.open", HostCode::none);
        }
        pump_bytes_ = static_cast<OperationResult<Buffer<Byte>>&&>(bytes).take_value();
        output_.format.queue_frames = static_cast<u32>(ring_.capacity() / output_.format.channels);
        const OperationResult<AdmittedFormat> admitted = engine.admit(output_.format);
        const OperationStatus prepared =
            admitted.failed() ? admitted.status() : engine.prepare_output(*admitted.value());
        if (prepared.failed()) {
            close();
            return prepared;
        }
    }
    if (engine.wants_input()) {
        const OperationStatus opened = open_unit(input_, Direction::capture);
        if (opened.failed()) {
            close();
            return opened;
        }
        const OperationResult<AdmittedFormat> admitted = engine.admit(input_.format);
        const OperationStatus prepared =
            admitted.failed() ? admitted.status() : engine.prepare_input(*admitted.value());
        if (prepared.failed()) {
            close();
            return prepared;
        }
    }
    watch(true);
    return OperationStatus::success();
}

OperationStatus CoreAudioBackend::start() noexcept {
    if (engine_ == nullptr) {
        return host_failure::failed(ErrorKind::disposed, "stxlib.audio.core_audio.start", HostCode::none);
    }
    if (pump_running_) return OperationStatus::success();
    // The pump does not run: this thread alone touches the units. What the
    // listener recorded meanwhile first, then the ring to the level before
    // the device asks, then the units, then the pump, which owns the units
    // from here to stop().
    handle_events();
    if (output_.unit != nullptr) fill_ring();
    Unit* const units[2] = {&input_, &output_};
    for (Unit* const held : units) {
        Unit& unit = *held;
        if (unit.unit == nullptr || unit.running) continue;
        const OSStatus status = AudioOutputUnitStart(unit.unit);
        if (status != noErr) {
            static_cast<void>(stop());
            return status_failure(status, "stxlib.audio.core_audio.start");
        }
        unit.running = true;
    }
    OperationResult<Thread> started = Thread::start(&CoreAudioBackend::pump, this, pump_thread_stack);
    if (started.failed()) {
        static_cast<void>(stop());
        return started.status();
    }
    pump_thread_ = static_cast<OperationResult<Thread>&&>(started).take_value();
    pump_running_ = true;
    return OperationStatus::success();
}

// The pump first, so no reroute runs on a unit while it stops (the
// header); the device meanwhile plays what the ring holds, then silence.
// AudioOutputUnitStop returns once the I/O thread is out of the callback;
// then the ring is emptied for the next start.
OperationStatus CoreAudioBackend::stop() noexcept {
    if (pump_running_) {
        pump_thread_.request_stop();
        // stxc-wait: join stop then join: request_stop() just above; the pump reads it after each sleep of half a period
        static_cast<void>(pump_thread_.join());
        pump_running_ = false;
    }
    Unit* const units[2] = {&output_, &input_};
    for (Unit* const held : units) {
        Unit& unit = *held;
        if (unit.unit == nullptr || !unit.running) continue;
        static_cast<void>(AudioOutputUnitStop(unit.unit));
        unit.running = false;
    }
    // Both threads are out: the owner may act as the ring's consumer.
    static_cast<void>(ring_.discard(ring_.readable()));
    primed_.store(0, MemoryOrder::release);
    short_.store(0, MemoryOrder::release);
    dry_ = false;
    return OperationStatus::success();
}

void CoreAudioBackend::close() noexcept {
    static_cast<void>(stop());
    watch(false);
    close_unit(output_);
    close_unit(input_);
    input_.bytes = Buffer<Byte>();
    pump_bytes_ = Buffer<Byte>();
    engine_ = nullptr;
}

OperationResult<Unique<DeviceBackend>> make_core_audio_backend() noexcept {
    OperationResult<Unique<CoreAudioBackend>> made = Unique<CoreAudioBackend>::make();
    if (made.failed()) {
        const OperationStatus status = made.status();
        return OperationResult<Unique<DeviceBackend>>::failure(*status.error());
    }
    Unique<DeviceBackend> result = static_cast<OperationResult<Unique<CoreAudioBackend>>&&>(made).take_value();
    return OperationResult<Unique<DeviceBackend>>::success(static_cast<Unique<DeviceBackend>&&>(result));
}

OperationStatus list_core_audio_devices(DeviceList& devices) noexcept {
    const AudioObjectPropertyAddress address = address_of(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    AudioObjectID listed[maximum_listed]{};
    UInt32 size = sizeof(listed);
    const OSStatus status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size, listed);
    if (status != noErr) return status_failure(status, "stxlib.audio.core_audio.list");
    const usize count = size / sizeof(AudioObjectID);
    const AudioObjectID defaults[2] = {default_device(Direction::playback), default_device(Direction::capture)};
    for (usize index = 0; index < count; ++index) {
        const AudioObjectID device = listed[index];
        for (int side = 0; side < 2; ++side) {
            const Direction direction = side == 0 ? Direction::playback : Direction::capture;
            const u32 channels = device_channels(device, direction);
            if (channels == 0) continue;
            DeviceInfo entry{};
            entry.id = device_string(device, kAudioDevicePropertyDeviceUID);
            entry.name = device_string(device, kAudioObjectPropertyName);
            entry.backend = Backend::core_audio;
            entry.direction = direction;
            entry.is_default = device == defaults[side];
            entry.channels = channels < maximum_channels ? channels : maximum_channels;
            entry.rate = device_rate(device);
            if (!entry.id.empty()) devices.append(entry);
        }
    }
    return OperationStatus::success();
}

} // namespace stxlib::audio::detail
