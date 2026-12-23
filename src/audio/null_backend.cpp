// The null backend (null_backend.hpp).

#include "audio/null_backend.hpp"

#include "core/host_failure.hpp"

namespace stxlib::audio::detail {

namespace {

constexpr usize device_thread_stack = 262144;

DeviceFormat null_format(const NullDeviceSetup& setup, const u32 channels) noexcept {
    DeviceFormat result{};
    result.rate = setup.rate;
    result.channels = channels;
    result.format = setup.format;
    result.period_frames = setup.period_frames;
    result.queue_frames = setup.queue_frames;
    // No hardware: the queue (the inventory) is the whole latency.
    result.latency = Duration();
    return result;
}

// The null devices: the default ("") and "null".
bool null_device(const DeviceText& id) noexcept { return id.empty() || id.equals("null"); }

// The capture clock's millionths of a frame per period.
u64 millionths_per_period(const NullDeviceSetup& setup) noexcept {
    i64 skew = setup.input_skew_ppm;
    if (skew > 100000) skew = 100000;
    if (skew < -100000) skew = -100000;
    const u64 result = static_cast<u64>(setup.period_frames) * static_cast<u64>(1000000 + skew);
    return result;
}

bool allocate_bytes(const usize count, Buffer<Byte>& result) noexcept {
    OperationResult<Buffer<Byte>> made = Buffer<Byte>::allocate_zeroed(count);
    if (made.failed()) return false;
    result = static_cast<OperationResult<Buffer<Byte>>&&>(made).take_value();
    return true;
}

} // namespace

NullBackend::~NullBackend() { close(); }

OperationStatus NullBackend::open(Engine& engine) noexcept {
    engine_ = &engine;
    engine.set_backend(Backend::null);
    if (setup_.period_frames == 0 || setup_.period_frames > maximum_device_frames || setup_.rate == 0) {
        return host_failure::failed(ErrorKind::invalid_argument, "stxlib.audio.null.open", HostCode::invalid_value);
    }
    if ((engine.wants_output() && !null_device(engine.output_device())) ||
        (engine.wants_input() && !null_device(engine.input_device()))) {
        return host_failure::failed(ErrorKind::not_found, "stxlib.audio.null.open", HostCode::none);
    }
    queued_ = 0;
    primed_ = false;
    dry_ = false;
    input_millionths_ = 0;
    const u32 bytes = sample_bytes(setup_.format);
    if (engine.wants_output()) {
        const u32 channels = setup_.output_channels < engine.output_channels() ? setup_.output_channels
                                                                               : engine.output_channels();
        const DeviceFormat format = null_format(setup_, channels == 0 ? 1U : channels);
        const OperationResult<AdmittedFormat> admitted = engine.admit(format);
        const OperationStatus prepared = admitted.failed() ? admitted.status() : engine.prepare_output(*admitted.value());
        if (prepared.failed()) return prepared;
        if (!allocate_bytes(static_cast<usize>(format.period_frames) * format.channels * bytes, output_bytes_)) {
            return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.null.open", HostCode::none);
        }
    }
    if (engine.wants_input()) {
        const u32 channels = setup_.input_channels < engine.input_channels() ? setup_.input_channels
                                                                             : engine.input_channels();
        const DeviceFormat format = null_format(setup_, channels == 0 ? 1U : channels);
        const OperationResult<AdmittedFormat> admitted = engine.admit(format);
        const OperationStatus prepared = admitted.failed() ? admitted.status() : engine.prepare_input(*admitted.value());
        if (prepared.failed()) return prepared;
        // Room for a period of a capture clock up to 10% fast.
        if (!allocate_bytes(static_cast<usize>(format.period_frames) * 2U * format.channels * bytes, input_bytes_)) {
            return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.null.open", HostCode::none);
        }
    }
    available_.store(setup_.default_available ? 1U : 0U, MemoryOrder::release);
    return OperationStatus::success();
}

OperationStatus NullBackend::start() noexcept {
    if (engine_ == nullptr) {
        return host_failure::failed(ErrorKind::disposed, "stxlib.audio.null.start", HostCode::none);
    }
    delivering_.store(1U, MemoryOrder::release);
    if (thread_running_) return OperationStatus::success();
    next_ = IntervalTime::now();
    OperationResult<Thread> started = Thread::start(&NullBackend::run, this, device_thread_stack);
    if (started.failed()) {
        delivering_.store(0U, MemoryOrder::release);
        return started.status();
    }
    thread_ = static_cast<OperationResult<Thread>&&>(started).take_value();
    thread_running_ = true;
    return OperationStatus::success();
}

OperationStatus NullBackend::stop() noexcept {
    delivering_.store(0U, MemoryOrder::release);
    if (!thread_running_) return OperationStatus::success();
    thread_.request_stop();
    // stxc-wait: join stop then join: request_stop() just above; the delivery loop reads it after each sleep of one period at most
    static_cast<void>(thread_.join());
    thread_running_ = false;
    return OperationStatus::success();
}

void NullBackend::close() noexcept {
    static_cast<void>(stop());
    output_bytes_ = Buffer<Byte>();
    input_bytes_ = Buffer<Byte>();
}

void NullBackend::raise(const NullEvent event) noexcept { event_.store(static_cast<u32>(event), MemoryOrder::release); }

void NullBackend::set_default_available(const bool available) noexcept {
    available_.store(available ? 1U : 0U, MemoryOrder::release);
}

void NullBackend::stall(const u32 periods) noexcept {
    series_left_.store(0, MemoryOrder::release);
    stall_.store(periods, MemoryOrder::release);
}

void NullBackend::stall_series(const u32 periods, const u32 rounds, const u32 apart) noexcept {
    if (rounds == 0) return;
    series_periods_.store(periods, MemoryOrder::relaxed);
    series_apart_.store(apart > 0 ? apart : 1U, MemoryOrder::relaxed);
    series_left_.store(rounds - 1U, MemoryOrder::release);
    stall_.store(periods, MemoryOrder::release);
}

u64 NullBackend::periods() const noexcept { return periods_.load(MemoryOrder::acquire); }

u32 NullBackend::reroutes() const noexcept { return reroutes_.load(MemoryOrder::acquire); }

bool NullBackend::wait_periods(const u64 count, const Duration timeout) const noexcept {
    const IntervalTime deadline = IntervalTime::now().after(timeout);
    const u32 goal = static_cast<u32>(periods_.load(MemoryOrder::acquire) + count);
    // The count wraps at 2^32; the difference read as signed says whether
    // the goal is reached.
    for (;;) {
        const u32 seen = periods_.load(MemoryOrder::acquire);
        if (static_cast<i32>(seen - goal) >= 0) return true;
        if (periods_.wait_until(seen, deadline) == WaitResult::timed_out) {
            const u32 last = periods_.load(MemoryOrder::acquire);
            return static_cast<i32>(last - goal) >= 0;
        }
    }
}

void NullBackend::run(const StopSignal& stop, void* const context) noexcept {
    NullBackend& backend = *static_cast<NullBackend*>(context);
    const i64 period_ns = static_cast<i64>(backend.setup_.period_frames) * 1000000000LL /
                          static_cast<i64>(backend.setup_.rate);
    while (!stop.requested()) {
        if (backend.setup_.paced) {
            backend.next_ = backend.next_.after(Duration::nanoseconds(period_ns));
            sleep_until(backend.next_);
        }
        backend.period();
    }
}

// What the machine asks of a backend, done as a real one would.
void NullBackend::act(const Transition& taken, const Direction direction) noexcept {
    Engine& engine = *engine_;
    switch (taken.action) {
    case MachineAction::reroute:
        if (available_.load(MemoryOrder::acquire) != 0) {
            static_cast<void>(reroutes_.fetch_add(1U));
            engine.rerouted(direction);
        } else {
            const Transition failed = engine.apply(MachineInput::reroute_failed, direction);
            act(failed, direction);
        }
        return;
    case MachineAction::report_lost:
    case MachineAction::report_failure:
        delivering_.store(0U, MemoryOrder::release);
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

void NullBackend::handle(const NullEvent event) noexcept {
    Engine& engine = *engine_;
    const Direction direction = engine.wants_output() ? Direction::playback : Direction::capture;
    switch (event) {
    case NullEvent::none:
        return;
    case NullEvent::device_lost:
        act(engine.apply(MachineInput::device_lost, direction), direction);
        return;
    case NullEvent::default_changed:
        act(engine.apply(MachineInput::default_changed, direction), direction);
        return;
    case NullEvent::server_lost:
        act(engine.apply(MachineInput::server_lost, direction), direction);
        return;
    case NullEvent::failure:
        engine.record_failure(
            host_failure::record(ErrorKind::io_failure, "stxlib.audio.null.period", HostCode::none));
        act(engine.apply(MachineInput::backend_failure, direction), direction);
        return;
    case NullEvent::moved:
        act(engine.apply(MachineInput::device_moved, direction), direction);
        return;
    }
}

void NullBackend::period() noexcept {
    Engine& engine = *engine_;
    const NullEvent event = static_cast<NullEvent>(event_.exchange(0));
    handle(event);
    if (delivering_.load(MemoryOrder::acquire) != 0) {
        DeviceTiming timing{};
        timing.now = IntervalTime::now();
        // Input first, so a duplex block sees this period's input.
        if (engine.wants_input() && !input_bytes_.empty()) {
            const u32 frames = input_frames_now();
            if (frames != 0) engine.capture(input_bytes_.view().data(), frames, timing);
        }
        if (engine.wants_output() && !output_bytes_.empty()) play_period(timing);
    }
    engine.deliver_notices();
    static_cast<void>(periods_.fetch_add(1U));
    periods_.notify_all();
}

// The frames the capture clock delivered this period.
u32 NullBackend::input_frames_now() noexcept {
    input_millionths_ += millionths_per_period(setup_);
    const u64 frames = input_millionths_ / 1000000U;
    input_millionths_ -= frames * 1000000U;
    return static_cast<u32>(frames);
}

// One period of the device: it plays a period from the queue, then the
// backend tops the queue up to the inventory's level.
void NullBackend::play_period(const DeviceTiming& timing) noexcept {
    Engine& engine = *engine_;
    const u32 period = setup_.period_frames;
    if (primed_) {
        if (queued_ < period) {
            // Dry: the device plays silence; one underflow per dry spell.
            if (!dry_) engine.note_output_underflow();
            dry_ = true;
            queued_ = 0;
        } else {
            queued_ -= period;
        }
    }
    const u32 stalled = stall_.load(MemoryOrder::acquire);
    if (stalled != 0) {
        static_cast<void>(stall_.fetch_sub(1U, MemoryOrder::acquire_release));
        // A series' stall ends: the gap to its next one starts.
        if (stalled == 1U && series_left_.load(MemoryOrder::acquire) != 0) {
            apart_left_ = series_apart_.load(MemoryOrder::relaxed);
        }
    } else {
        u32 wanted = engine.output_wanted(queued_);
        while (wanted != 0) {
            const u32 chunk = wanted < period ? wanted : period;
            engine.render(output_bytes_.mutable_view().data(), chunk, timing);
            queued_ += chunk;
            wanted -= chunk;
            primed_ = true;
        }
        if (queued_ >= period) dry_ = false;
        if (apart_left_ != 0) {
            --apart_left_;
            if (apart_left_ == 0 && series_left_.load(MemoryOrder::acquire) != 0) {
                static_cast<void>(series_left_.fetch_sub(1U, MemoryOrder::acquire_release));
                stall_.store(series_periods_.load(MemoryOrder::relaxed), MemoryOrder::release);
            }
        }
    }
    queued_word_.store(queued_, MemoryOrder::release);
}

OperationResult<Unique<DeviceBackend>> make_null_backend() noexcept {
    const NullDeviceSetup setup{};
    OperationResult<Unique<NullBackend>> made = Unique<NullBackend>::make(setup);
    if (made.failed()) {
        const OperationStatus status = made.status();
        return OperationResult<Unique<DeviceBackend>>::failure(*status.error());
    }
    Unique<DeviceBackend> result = static_cast<OperationResult<Unique<NullBackend>>&&>(made).take_value();
    return OperationResult<Unique<DeviceBackend>>::success(static_cast<Unique<DeviceBackend>&&>(result));
}

OperationStatus list_null_devices(DeviceList& devices) noexcept {
    DeviceInfo output{};
    output.id = DeviceText::of("null");
    output.name = DeviceText::of("Null output");
    output.backend = Backend::null;
    output.direction = Direction::playback;
    output.is_default = true;
    output.channels = maximum_channels;
    output.rate = 48000;
    devices.append(output);
    DeviceInfo input = output;
    input.name = DeviceText::of("Null input");
    input.direction = Direction::capture;
    devices.append(input);
    return OperationStatus::success();
}

} // namespace stxlib::audio::detail
