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
    const i64 nanoseconds = static_cast<i64>(setup.period_frames) * 1000000000LL / static_cast<i64>(setup.rate);
    result.latency = Duration::nanoseconds(nanoseconds);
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
    const u32 bytes = sample_bytes(setup_.format);
    if (engine.wants_output()) {
        const u32 channels = setup_.output_channels < engine.output_channels() ? setup_.output_channels
                                                                               : engine.output_channels();
        const DeviceFormat format = null_format(setup_, channels == 0 ? 1U : channels);
        const OperationStatus prepared = engine.prepare_output(format);
        if (prepared.failed()) return prepared;
        if (!allocate_bytes(static_cast<usize>(format.period_frames) * format.channels * bytes, output_bytes_)) {
            return host_failure::failed(ErrorKind::out_of_memory, "stxlib.audio.null.open", HostCode::none);
        }
    }
    if (engine.wants_input()) {
        const u32 channels = setup_.input_channels < engine.input_channels() ? setup_.input_channels
                                                                             : engine.input_channels();
        const DeviceFormat format = null_format(setup_, channels == 0 ? 1U : channels);
        const OperationStatus prepared = engine.prepare_input(format);
        if (prepared.failed()) return prepared;
        if (!allocate_bytes(static_cast<usize>(format.period_frames) * format.channels * bytes, input_bytes_)) {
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

void NullBackend::stop() noexcept {
    delivering_.store(0U, MemoryOrder::release);
    if (!thread_running_) return;
    thread_.request_stop();
    // stxc-wait: join stop then join: request_stop() just above; the delivery loop reads it after each sleep of one period at most
    static_cast<void>(thread_.join());
    thread_running_ = false;
}

void NullBackend::close() noexcept {
    stop();
    output_bytes_ = Buffer<Byte>();
    input_bytes_ = Buffer<Byte>();
}

void NullBackend::raise(const NullEvent event) noexcept { event_.store(static_cast<u32>(event), MemoryOrder::release); }

void NullBackend::set_default_available(const bool available) noexcept {
    available_.store(available ? 1U : 0U, MemoryOrder::release);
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
            engine.capture(input_bytes_.view().data(), setup_.period_frames, timing);
        }
        if (engine.wants_output() && !output_bytes_.empty()) {
            engine.render(output_bytes_.mutable_view().data(), setup_.period_frames, timing);
        }
    }
    engine.deliver_notices();
    static_cast<void>(periods_.fetch_add(1U));
    periods_.notify_all();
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
