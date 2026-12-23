// The stream engine (engine.hpp).

#include "audio/engine.hpp"

#include "stxlib/detail/early_exit.hpp"

#include "core/host_failure.hpp"

namespace stxlib::audio::detail {

namespace {

constexpr u32 notice_state = 1U << 0U;
constexpr u32 notice_lost = 1U << 1U;
constexpr u32 notice_changed = 1U << 2U;
constexpr u32 notice_server = 1U << 3U;

constexpr u32 flag_output_underflow = 1U << 0U;
constexpr u32 flag_input_overflow = 1U << 1U;

// The block a variable-block stream asks for when the device does not say.
constexpr u32 default_variable_block = 256;

// Drift control: at most 1000 ppm away from nominal, at most 10 ppm per
// period, gain 1e-3 per unit of relative fill error.
constexpr double drift_limit = 1.0e-3;
constexpr double drift_slew = 1.0e-5;
constexpr double drift_gain = 1.0e-3;

// The message names the field that failed.
ErrorRecord invalid_record(const TextView field) noexcept {
    const ErrorRecord record =
        ErrorRecord::make(ErrorKind::invalid_argument, "stxlib.audio.stream.open", ErrorDetail{.message = field});
    return record;
}

OperationStatus invalid(const TextView field) noexcept { return OperationStatus::failure(invalid_record(field)); }

bool allocate_floats(const usize count, Buffer<float>& result) noexcept {
    OperationResult<Buffer<float>> made = Buffer<float>::allocate_zeroed(count);
    if (made.failed()) return false;
    result = static_cast<OperationResult<Buffer<float>>&&>(made).take_value();
    return true;
}

OperationStatus exhausted() noexcept {
    const ErrorRecord record = ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.audio.stream.open");
    return OperationStatus::failure(record);
}

bool format_known(const SampleFormat format) noexcept { return sample_bytes(format) != 0; }

double clamp_magnitude(const double value, const double limit) noexcept {
    if (value > limit) return limit;
    if (value < -limit) return -limit;
    return value;
}

u64 frames_for(const Duration duration, const u32 rate) noexcept {
    const i64 nanoseconds = duration.count_nanoseconds();
    if (nanoseconds <= 0) return 0;
    const u64 result = static_cast<u64>(nanoseconds) / 1000U * rate / 1000000U;
    return result;
}

// A resampler's delay in thousandths of an input frame, for a word another
// thread reads.
u32 latency_thousandths_of(const Resampler& resampler) noexcept {
    const double thousandths = resampler.latency_in() * 1000.0 + 0.5;
    if (!(thousandths > 0.0)) return 0;
    if (thousandths >= 4294967295.0) return u32_max;
    const u32 result = static_cast<u32>(thousandths);
    return result;
}

Duration duration_of(const double frames, const u32 rate) noexcept {
    if (rate == 0 || !(frames > 0.0)) return Duration();
    const double nanoseconds = frames * 1.0e9 / static_cast<double>(rate);
    const Duration result = Duration::nanoseconds(static_cast<i64>(nanoseconds));
    return result;
}

} // namespace

OperationStatus Engine::configure(const StreamConfig& config, const StreamCallbacks& callbacks) noexcept {
    if (config.rate < minimum_rate || config.rate > maximum_rate) return invalid("rate");
    if (config.output_channels > maximum_channels) return invalid("output_channels");
    if (config.input_channels > maximum_channels) return invalid("input_channels");
    if (config.output_channels == 0 && config.input_channels == 0) return invalid("channels");
    if (config.block_frames > maximum_block_frames) return invalid("block_frames");
    const i64 buffering_ms = config.buffering.count_milliseconds();
    if (buffering_ms < minimum_buffering_milliseconds || buffering_ms > maximum_buffering_milliseconds) {
        return invalid("buffering");
    }
    rate_ = config.rate;
    output_channels_ = config.output_channels;
    input_channels_ = config.input_channels;
    block_frames_ = config.block_frames;
    buffering_ = config.buffering;
    output_device_ = DeviceText::of(config.output_device);
    input_device_ = DeviceText::of(config.input_device);
    application_name_ = DeviceText::of(config.application_name);
    callbacks_ = callbacks;
    state_.store(static_cast<u32>(StreamState::stopped), MemoryOrder::release);
    return OperationStatus::success();
}

bool Engine::follows_default(const Direction direction) const noexcept {
    if (direction == Direction::playback) return output_device_.empty();
    return input_device_.empty();
}

void Engine::set_backend(const Backend backend) noexcept { backend_ = backend; }

OperationResult<AdmittedFormat> Engine::admit(const DeviceFormat& device) const noexcept {
    if (!format_known(device.format) || device.channels == 0 || device.channels > maximum_channels ||
        device.rate == 0 || rate_ == 0) {
        return OperationResult<AdmittedFormat>::failure(invalid_record("device format"));
    }
    const u64 device_rate = device.rate;
    const u64 stream_rate = rate_;
    if (device_rate * maximum_device_ratio < stream_rate || device_rate > stream_rate * maximum_device_ratio) {
        return OperationResult<AdmittedFormat>::failure(invalid_record("device rate"));
    }
    // Program frames per device frame, rounded up, times two for the drift
    // clamp; the output FIFO's call bound (8192 frames) may come on top.
    const u64 per_frame = 2U * ((stream_rate + device_rate - 1U) / device_rate);
    constexpr u64 fifo_frames = 8192U;
    u64 chunk = (static_cast<u64>(capture_scratch_frames) - fifo_frames) / per_frame;
    if (chunk > maximum_device_frames) chunk = maximum_device_frames;
    const AdmittedFormat admitted(device, static_cast<u32>(chunk));
    return OperationResult<AdmittedFormat>::success(admitted);
}

OperationStatus Engine::prepare_output(const AdmittedFormat& admitted) noexcept {
    const DeviceFormat& device = admitted.format();
    OutputPath& path = output_;
    path.ready = false;
    path.device = device;
    if (path.device.period_frames == 0 || path.device.period_frames > maximum_device_frames) {
        path.device.period_frames = maximum_device_frames;
    }
    path.resample = device.rate != rate_;
    if (path.resample) {
        const ResamplerConfig config{.channels = device.channels,
                                     .input_rate = static_cast<double>(rate_),
                                     .output_rate = static_cast<double>(device.rate)};
        const ResamplerRefusal refusal = Resampler::create(config, path.resampler);
        if (refusal == ResamplerRefusal::out_of_memory) return exhausted();
        if (refusal != ResamplerRefusal::none) return invalid("output rate pair");
    }
    if (!allocate_floats(static_cast<usize>(maximum_block_frames) * output_channels_, path.program) ||
        !allocate_floats(static_cast<usize>(maximum_block_frames) * maximum_channels, path.staging) ||
        !allocate_floats(static_cast<usize>(maximum_device_frames) * maximum_channels, path.device_floats)) {
        return exhausted();
    }
    path.staged = 0;
    path.staged_at = 0;
    // The inventory: from two periods up to the buffering at the device
    // rate, or the device's queue if that is smaller.
    u64 ceiling = frames_for(buffering_, device.rate);
    if (path.device.queue_frames != 0 && ceiling > path.device.queue_frames) ceiling = path.device.queue_frames;
    path.inventory.configure(path.device.period_frames, static_cast<u32>(ceiling), device.rate);
    path.ready = true;
    return OperationStatus::success();
}

u32 Engine::output_wanted(const u32 queued) const noexcept {
    if (!output_.ready) return 0;
    const u32 level = output_.inventory.level();
    if (queued >= level) return 0;
    return level - queued;
}

OperationStatus Engine::prepare_input(const AdmittedFormat& admitted) noexcept {
    const DeviceFormat& device = admitted.format();
    InputPath& path = input_;
    path.ready = false;
    path.device = device;
    path.chunk_frames = admitted.capture_chunk_frames();
    if (path.device.period_frames == 0 || path.device.period_frames > maximum_device_frames) {
        path.device.period_frames = maximum_device_frames;
    }
    // In duplex the input always runs through the resampler, so its ratio
    // can absorb the drift between the two clocks.
    path.resample = device.rate != rate_ || wants_output();
    if (path.resample) {
        const ResamplerConfig config{.channels = device.channels,
                                     .input_rate = static_cast<double>(device.rate),
                                     .output_rate = static_cast<double>(rate_)};
        const ResamplerRefusal refusal = Resampler::create(config, path.resampler);
        if (refusal == ResamplerRefusal::out_of_memory) return exhausted();
        if (refusal != ResamplerRefusal::none) return invalid("input rate pair");
        path.latency_thousandths.store(latency_thousandths_of(path.resampler), MemoryOrder::release);
    }
    path.correction = 0.0;
    // One frame capacity for the converted and the mapped frames
    // (capture_scratch_frames), each of up to maximum_channels floats.
    if (!allocate_floats(static_cast<usize>(maximum_device_frames) * maximum_channels, path.device_floats) ||
        !allocate_floats(capture_scratch_frames * maximum_channels, path.converted) ||
        !allocate_floats(capture_scratch_frames * maximum_channels, path.mapped) ||
        !allocate_floats(static_cast<usize>(maximum_block_frames) * maximum_channels, path.program)) {
        return exhausted();
    }
    // The inventory: the stream's buffering at the program rate, at least
    // two blocks.
    u64 frames = frames_for(buffering_, rate_);
    const u64 two_blocks = 2U * static_cast<u64>(block_frames_ != 0 ? block_frames_ : default_variable_block);
    if (frames < two_blocks) frames = two_blocks;
    const OperationStatus ring = path.ring.allocate(static_cast<usize>(frames) * input_channels_);
    if (ring.failed()) return ring;
    // Duplex: the input inventory in program frames, from two device
    // periods (at the program rate) to half the ring (room for the drift
    // control to overshoot).
    const u64 period = (static_cast<u64>(path.device.period_frames) * rate_ + device.rate - 1U) / device.rate;
    const u64 half = path.ring.capacity() / input_channels_ / 2U;
    path.inventory.configure(static_cast<u32>(period), static_cast<u32>(half), rate_);
    path.prime.store(0, MemoryOrder::relaxed);
    // The ring starts at the level, in silence, so the first blocks find
    // their input.
    if (wants_output()) prime_ring();
    path.ready = true;
    return OperationStatus::success();
}

// Tops the input ring up with silence to the inventory's level (the
// producer's side of the ring: prepare, or the capture thread).
void Engine::prime_ring() noexcept {
    InputPath& path = input_;
    const usize target = static_cast<usize>(path.inventory.level()) * input_channels_;
    const usize fill = path.ring.readable();
    if (fill < target) static_cast<void>(path.ring.write_silence(target - fill));
}

// ---- the machine ----

Transition Engine::apply(const MachineInput input, const Direction direction) noexcept {
    const bool follows = follows_default(direction);
    u32 current = state_.load(MemoryOrder::acquire);
    Transition taken{};
    for (;;) {
        taken = step(static_cast<StreamState>(current), input, follows);
        if (static_cast<u32>(taken.next) == current) break;
        if (state_.compare_exchange(current, static_cast<u32>(taken.next))) {
            raise_notice(notice_state);
            break;
        }
    }
    if (taken.action == MachineAction::drain_device) drain_armed_.store(1U, MemoryOrder::release);
    if (taken.action == MachineAction::report_lost) {
        count(counters_.device_losses, 1);
        lost_direction_.store(static_cast<u32>(direction), MemoryOrder::release);
        raise_notice(input == MachineInput::server_lost ? notice_server : notice_lost);
    } else if (taken.action == MachineAction::report_changed) {
        count(counters_.device_changes, 1);
        raise_notice(notice_changed);
    }
    if (taken.next != StreamState::running && taken.next != StreamState::draining) state_.notify_all();
    return taken;
}

void Engine::rerouted(const Direction direction) noexcept {
    count(counters_.device_changes, 1);
    lost_direction_.store(static_cast<u32>(direction), MemoryOrder::release);
    raise_notice(notice_changed);
}

void Engine::record_failure(const ErrorRecord& record) noexcept {
    u32 expected = 0;
    if (!failed_.compare_exchange(expected, 1U)) return;
    failure_record_ = record;
    failed_.store(2U, MemoryOrder::release);
}

const ErrorRecord* Engine::failure() const noexcept {
    if (failed_.load(MemoryOrder::acquire) != 2U) return nullptr;
    return &failure_record_;
}

StreamState Engine::state() const noexcept {
    const StreamState result = static_cast<StreamState>(state_.load(MemoryOrder::acquire));
    return result;
}

void Engine::raise_notice(const u32 bit) noexcept { static_cast<void>(notices_.fetch_or(bit)); }

void Engine::deliver_notices() noexcept {
    const u32 pending = notices_.exchange(0);
    if (pending == 0 || callbacks_.changed == nullptr) return;
    StreamNotice notice{};
    notice.state = state();
    notice.direction = static_cast<Direction>(lost_direction_.load(MemoryOrder::acquire));
    if ((pending & notice_lost) != 0) {
        notice.kind = NoticeKind::device_lost;
        callbacks_.changed(callbacks_.context, notice);
    }
    if ((pending & notice_server) != 0) {
        notice.kind = NoticeKind::server_lost;
        callbacks_.changed(callbacks_.context, notice);
    }
    if ((pending & notice_changed) != 0) {
        notice.kind = NoticeKind::device_changed;
        callbacks_.changed(callbacks_.context, notice);
    }
    if ((pending & notice_state) != 0) {
        notice.kind = NoticeKind::state_changed;
        callbacks_.changed(callbacks_.context, notice);
    }
}

void Engine::count(u64& counter, const u64 amount) noexcept {
    static_cast<void>(__atomic_fetch_add(&counter, amount, __ATOMIC_RELAXED));
}

u64 Engine::read_count(const u64& counter) const noexcept {
    const u64 result = __atomic_load_n(&counter, __ATOMIC_RELAXED);
    return result;
}

StreamCounters Engine::counters() const noexcept {
    StreamCounters result{};
    result.blocks = read_count(counters_.blocks);
    result.frames = read_count(counters_.frames);
    result.output_underflows = read_count(counters_.output_underflows);
    result.input_overflows = read_count(counters_.input_overflows);
    result.input_underflows = read_count(counters_.input_underflows);
    result.device_losses = read_count(counters_.device_losses);
    result.device_changes = read_count(counters_.device_changes);
    result.output_inventory_raises = output_.inventory.raises();
    result.output_inventory_lowers = output_.inventory.lowers();
    result.input_inventory_raises = input_.inventory.raises();
    result.input_inventory_lowers = input_.inventory.lowers();
    return result;
}

StreamFacts Engine::facts() const noexcept {
    StreamFacts result{};
    result.backend = backend_;
    if (output_.ready) {
        result.output_rate = output_.device.rate;
        result.output_format = output_.device.format;
        result.output_channels = output_.device.channels;
        result.output_period_frames = output_.device.period_frames;
        result.output_inventory_frames = output_.inventory.level();
        result.output_inventory_ceiling = output_.inventory.ceiling();
        const double resampler_frames = output_.resample ? output_.resampler.latency_in() : 0.0;
        const double inventory_frames = static_cast<double>(result.output_inventory_frames);
        result.output_latency = output_.device.latency.plus(duration_of(resampler_frames, rate_))
                                    .plus(duration_of(inventory_frames, output_.device.rate));
    }
    if (input_.ready) {
        result.input_rate = input_.device.rate;
        result.input_format = input_.device.format;
        result.input_channels = input_.device.channels;
        result.input_period_frames = input_.device.period_frames;
        const double resampler_frames =
            input_.resample ? static_cast<double>(input_.latency_thousandths.load(MemoryOrder::acquire)) / 1000.0 : 0.0;
        // Duplex: the inventory the drift control holds; capture-only: the
        // block the ring gathers before the program is called.
        double ring_frames = static_cast<double>(block_frames_ != 0 ? block_frames_ : default_variable_block);
        if (wants_output()) {
            result.input_inventory_frames = input_.inventory.level();
            result.input_inventory_ceiling = input_.inventory.ceiling();
            ring_frames = static_cast<double>(result.input_inventory_frames);
        }
        result.input_latency = input_.device.latency.plus(duration_of(resampler_frames, input_.device.rate))
                                   .plus(duration_of(ring_frames, rate_));
    }
    return result;
}

// The queue a drain plays out, in device frames: what is staged, the
// resampler's delay, the device's latency and the inventory it holds.
void Engine::arm_drain() noexcept {
    const OutputPath& path = output_;
    const double device_rate = static_cast<double>(path.device.rate);
    const double program_to_device = device_rate / static_cast<double>(rate_);
    const double staged = static_cast<double>(path.staged - path.staged_at) * program_to_device;
    const double resampler_frames = path.resample ? path.resampler.latency_in() * program_to_device : 0.0;
    const double latency_frames = static_cast<double>(path.device.latency.count_nanoseconds()) * device_rate / 1.0e9;
    // The device's queue holds the inventory's level ahead of what render
    // writes now.
    const double queued = static_cast<double>(path.inventory.level());
    drain_left_ = static_cast<i64>(staged + resampler_frames + latency_frames + queued) + 1;
}

void Engine::note_output_underflow() noexcept {
    count(counters_.output_underflows, 1);
    static_cast<void>(block_flags_.fetch_or(flag_output_underflow));
    output_.inventory.underflow();
}

void Engine::note_input_overflow() noexcept {
    count(counters_.input_overflows, 1);
    static_cast<void>(block_flags_.fetch_or(flag_input_overflow));
}

// ---- output ----

u32 Engine::program_block_for(const u32 device_frames) const noexcept {
    if (block_frames_ != 0) return block_frames_;
    u64 frames = device_frames;
    if (output_.resample) {
        // Enough program frames for `device_frames` at the device rate,
        // rounded up.
        frames = (static_cast<u64>(device_frames) * rate_ + output_.device.rate - 1U) / output_.device.rate;
    }
    if (frames == 0) frames = default_variable_block;
    if (frames > maximum_block_frames) frames = maximum_block_frames;
    return static_cast<u32>(frames);
}

void Engine::run_program(const u32 frames, const DeviceTiming& timing, const bool with_output) noexcept {
    const u32 flags = block_flags_.exchange(0);
    Block block{};
    block.frames = frames;
    block.position = position_;
    block.now = timing.now;
    block.output_time = timing.now.after(timing.delay);
    block.input_time = timing.now;
    block.output_underflow = (flags & flag_output_underflow) != 0;
    block.input_overflow = (flags & flag_input_overflow) != 0;
    // Input: from the inventory; a short ring pads with silence.
    View<float> input_view{};
    if (wants_input() && input_.ready) {
        float* const in = input_.program.mutable_view().data();
        const usize wanted = static_cast<usize>(frames) * input_channels_;
        const usize got = input_.ring.read(in, wanted);
        if (got < wanted) {
            for (usize index = got; index < wanted; ++index) in[index] = 0.0F;
            block.input_underflow = true;
            count(counters_.input_underflows, 1);
            if (with_output) {
                // Duplex: keep more input in hand, and have the capture
                // side refill the ring to the new level.
                input_.inventory.underflow();
                input_.prime.store(1U, MemoryOrder::release);
            }
        } else if (with_output) {
            input_.inventory.elapsed(frames);
        }
        const double ring_frames =
            static_cast<double>(input_.ring.readable()) / static_cast<double>(input_channels_);
        block.input_time = IntervalTime::from_nanoseconds(
            timing.now.count_nanoseconds() - input_.device.latency.count_nanoseconds() -
            duration_of(ring_frames + static_cast<double>(frames), rate_).count_nanoseconds());
        input_view = View<float>(in, wanted);
    }
    MutableView<float> output_view{};
    if (with_output) {
        float* const out = output_.program.mutable_view().data();
        const usize samples = static_cast<usize>(frames) * output_channels_;
        for (usize index = 0; index < samples; ++index) out[index] = 0.0F;
        output_view = MutableView<float>(out, samples);
    }
    // Counted before the program's process runs: a process that hands the
    // block on and wakes a reader (BlockingStream's rings publish with a
    // release store) makes the count visible to that reader, which reads it
    // after its acquire of the ring.
    count(counters_.blocks, 1);
    count(counters_.frames, frames);
    BlockAnswer answer = BlockAnswer::carry_on;
    if (callbacks_.process != nullptr) {
        STXLIB_EARLY_EXIT_WHOLE("the engine's block state is complete before the program's callback runs");
        answer = callbacks_.process(callbacks_.context, block, input_view, output_view);
    }
    position_ += frames;
    if (answer == BlockAnswer::drain) {
        const Transition taken = apply(MachineInput::program_drain, Direction::playback);
        // Nothing is queued in a capture-only stream: drained at once.
        if (taken.action == MachineAction::drain_device && !with_output) {
            static_cast<void>(apply(MachineInput::drained, Direction::playback));
        }
    } else if (answer == BlockAnswer::abort) {
        static_cast<void>(apply(MachineInput::program_abort, Direction::playback));
        if (with_output) {
            float* const out = output_.program.mutable_view().data();
            const usize samples = static_cast<usize>(frames) * output_channels_;
            for (usize index = 0; index < samples; ++index) out[index] = 0.0F;
        }
    }
}

// One program block into staging, at the program rate and the device's
// channel count. While draining the block is silence (the queue's tail).
bool Engine::stage_block(const u32 wanted_device_frames, const DeviceTiming& timing) noexcept {
    OutputPath& path = output_;
    const u32 frames = program_block_for(wanted_device_frames);
    float* const staging = path.staging.mutable_view().data();
    const StreamState current = state();
    if (current == StreamState::running) {
        run_program(frames, timing, true);
        map_channels(path.program.view().data(), output_channels_, staging, path.device.channels, frames);
    } else {
        const usize samples = static_cast<usize>(frames) * path.device.channels;
        for (usize index = 0; index < samples; ++index) staging[index] = 0.0F;
    }
    path.staged = frames;
    path.staged_at = 0;
    return true;
}

void Engine::render_floats(float* const out, const u32 frames, const DeviceTiming& timing) noexcept {
    OutputPath& path = output_;
    const u32 channels = path.device.channels;
    const StreamState current = state();
    if (current != StreamState::running && current != StreamState::draining) {
        const usize samples = static_cast<usize>(frames) * channels;
        for (usize index = 0; index < samples; ++index) out[index] = 0.0F;
        return;
    }
    u32 produced = 0;
    while (produced < frames) {
        if (path.staged_at == path.staged) {
            if (!stage_block(frames - produced, timing)) break;
        }
        const float* const staged = path.staging.view().data() + static_cast<usize>(path.staged_at) * channels;
        const u32 staged_left = path.staged - path.staged_at;
        if (path.resample) {
            usize used = 0;
            const usize wrote = path.resampler.process(staged, staged_left, out + static_cast<usize>(produced) * channels,
                                                       frames - produced, used);
            path.staged_at += static_cast<u32>(used);
            produced += static_cast<u32>(wrote);
            // The resampler makes progress whenever it has input and room
            // (resampler.hpp); no progress is a defect, answered with
            // silence for the rest of the call.
            if (wrote == 0 && used == 0) break;
        } else {
            const u32 taken = staged_left < frames - produced ? staged_left : frames - produced;
            __builtin_memcpy(out + static_cast<usize>(produced) * channels, staged,
                             static_cast<usize>(taken) * channels * sizeof(float));
            path.staged_at += taken;
            produced += taken;
        }
    }
    if (produced < frames) {
        const usize from = static_cast<usize>(produced) * channels;
        const usize samples = static_cast<usize>(frames) * channels;
        for (usize index = from; index < samples; ++index) out[index] = 0.0F;
    }
    if (state() == StreamState::draining) {
        if (drain_armed_.exchange(0) != 0) arm_drain();
        drain_left_ -= frames;
        if (drain_left_ <= 0) {
            drain_left_ = 0;
            static_cast<void>(apply(MachineInput::drained, Direction::playback));
        }
    }
}

void Engine::render(Byte* const bytes, const u32 frames, const DeviceTiming& timing) noexcept {
    if (!output_.ready) return;
    const u32 channels = output_.device.channels;
    const u32 bytes_per_frame = sample_bytes(output_.device.format) * channels;
    float* const floats = output_.device_floats.mutable_view().data();
    u32 done = 0;
    while (done < frames) {
        const u32 left = frames - done;
        const u32 chunk = left < maximum_device_frames ? left : maximum_device_frames;
        render_floats(floats, chunk, timing);
        encode_samples(output_.device.format, floats, static_cast<usize>(chunk) * channels,
                       bytes + static_cast<usize>(done) * bytes_per_frame);
        done += chunk;
    }
    // Frames rendered stand for frames played: in a steady stream the device
    // takes what is written, so the calm count runs at the device's pace.
    output_.inventory.elapsed(frames);
}

// ---- input ----

void Engine::track_drift() noexcept {
    InputPath& path = input_;
    if (!path.resample || !wants_output()) return;
    const usize target_floats = static_cast<usize>(path.inventory.level()) * input_channels_;
    if (target_floats == 0) return;
    const double fill = static_cast<double>(path.ring.readable());
    const double target = static_cast<double>(target_floats);
    // Too full: input arrives faster than output takes it, so read more
    // input per output frame (a larger ratio), and the reverse.
    const double wanted = clamp_magnitude(drift_gain * (fill - target) / target, drift_limit);
    const double change = clamp_magnitude(wanted - path.correction, drift_slew);
    path.correction += change;
    const double nominal = path.resampler.nominal_ratio();
    static_cast<void>(path.resampler.set_ratio(nominal * (1.0 + path.correction)));
    path.latency_thousandths.store(latency_thousandths_of(path.resampler), MemoryOrder::release);
}

void Engine::capture_floats(const float* const in, const u32 frames, const DeviceTiming& timing) noexcept {
    InputPath& path = input_;
    const u32 device_channels = path.device.channels;
    const float* converted = in;
    usize converted_frames = frames;
    if (path.resample) {
        float* const out = path.converted.mutable_view().data();
        // The frame capacity both scratch buffers share, whatever the
        // device's and the program's channel counts.
        const usize capacity = capture_scratch_frames;
        usize done = 0;
        usize wrote = 0;
        while (done < frames && wrote < capacity) {
            usize used = 0;
            const usize made = path.resampler.process(in + done * device_channels, frames - done,
                                                      out + wrote * device_channels, capacity - wrote, used);
            done += used;
            wrote += made;
            if (made == 0 && used == 0) break;
        }
        converted = out;
        converted_frames = wrote;
    }
    float* const mapped = path.mapped.mutable_view().data();
    map_channels(converted, device_channels, mapped, input_channels_, converted_frames);
    const usize samples = converted_frames * input_channels_;
    if (path.prime.exchange(0, MemoryOrder::acquire) != 0) prime_ring();
    const usize written = path.ring.write(mapped, samples);
    if (written < samples) note_input_overflow();
    track_drift();
    // A capture-only stream calls the program here, one block at a time.
    if (!wants_output() && capture_calls_program_) deliver_input(timing);
}

void Engine::deliver_input(const DeviceTiming& timing) noexcept {
    InputPath& path = input_;
    if (!path.ready || wants_output()) return;
    const usize block = static_cast<usize>(block_frames_ != 0 ? block_frames_ : default_variable_block);
    while (state() == StreamState::running && path.ring.readable() >= block * input_channels_) {
        run_program(static_cast<u32>(block), timing, false);
    }
}

void Engine::capture(const Byte* const bytes, const u32 frames, const DeviceTiming& timing) noexcept {
    if (!input_.ready) return;
    const StreamState current = state();
    if (current != StreamState::running && current != StreamState::draining) return;
    const u32 channels = input_.device.channels;
    const u32 bytes_per_frame = sample_bytes(input_.device.format) * channels;
    float* const floats = input_.device_floats.mutable_view().data();
    u32 done = 0;
    while (done < frames) {
        const u32 left = frames - done;
        const u32 chunk = left < input_.chunk_frames ? left : input_.chunk_frames;
        decode_samples(input_.device.format, bytes + static_cast<usize>(done) * bytes_per_frame,
                       static_cast<usize>(chunk) * channels, floats);
        capture_floats(floats, chunk, timing);
        done += chunk;
    }
}

} // namespace stxlib::audio::detail
