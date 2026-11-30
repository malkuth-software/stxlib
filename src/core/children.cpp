// The host-independent parts of child processes (include/stxlib/children.hpp):
// request validation, moving a Child, and the captured-output helpers both
// family modules use, and read_output, whose pipe an io::BlockingEdge reads. Ported from stx_auxlib's src/hosted/children_common.cpp
// at b6e330a.

#include "stxlib/children.hpp"

#include "core/host_failure.hpp"
#include "hosted/children_common.hpp"
#include "stxlib/channels.hpp"
#include "stxlib/io.hpp"
#include "stxlib/pipes.hpp"
#include "stxlib/threads.hpp"

namespace stxlib {

namespace children_detail {

namespace {

bool holds_nul(const PathText text) noexcept {
    for (usize index = 0; index < text.count(); ++index) {
        if (text.data()[index] == '\0') return true;
    }
    return false;
}

} // namespace

OperationStatus check_request(const ChildRequest& request) noexcept {
    const Operation operation = "stxlib.children.start";
    if (request.program.empty()) {
        return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::empty_request);
    }
    if (holds_nul(request.program)) {
        return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_value);
    }
    for (usize index = 0; index < request.arguments.count(); ++index) {
        if (holds_nul(request.arguments[index])) {
            return host_failure::failed(ErrorKind::invalid_argument, operation, HostCode::invalid_value);
        }
    }
    return OperationStatus::success();
}

ErrorRecord invalid_state(const Operation operation) noexcept {
    const ErrorRecord result = host_failure::record(ErrorKind::invalid_argument, operation, HostCode::invalid_state);
    return result;
}

bool keep_output(const Byte* const bytes, const usize count, const usize limit, Growable<Byte>& output,
                 bool& over_limit) noexcept {
    // output.count() counts only kept bytes, so it never exceeds `limit`.
    if (over_limit || count > limit - output.count()) {
        over_limit = true;
        return true;
    }
    const bool result = output.append(bytes, count);
    return result;
}

OperationResult<Buffer<Byte>> finish_output(Growable<Byte>& output, const bool over_limit,
                                            const Operation operation) noexcept {
    if (over_limit) {
        return OperationResult<Buffer<Byte>>::failure(
            host_failure::record(ErrorKind::limit_exceeded, operation, HostCode::too_long));
    }
    // Handed over, not copied (audit A, X5).
    return OperationResult<Buffer<Byte>>::success(output.take_as_buffer());
}

} // namespace children_detail

namespace {

// read_output's state: the edge's input stream delivers into `output` on
// the loop's thread; the caller waits for the stream's end.
struct OutputRead final {
    Mutex mutex{};
    ConditionVariable changed{};
    Growable<Byte> output{};
    usize limit{0};
    bool over_limit{false};
    bool exhausted{false};
    bool ended{false};
    bool failed{false};
};

io::Take output_message(void* const context, const io::Message& message) noexcept {
    OutputRead& read = *static_cast<OutputRead*>(context);
    ScopedLock lock(read.mutex);
    if (!read.exhausted &&
        !children_detail::keep_output(message.bytes.data(), message.bytes.count(), read.limit, read.output,
                                      read.over_limit)) {
        read.exhausted = true;
    }
    return io::Take::taken;
}

void output_ended(void* const context, const io::StreamId stream, const io::StreamEnd& end) noexcept {
    static_cast<void>(stream);
    OutputRead& read = *static_cast<OutputRead*>(context);
    {
        ScopedLock lock(read.mutex);
        read.ended = true;
        read.failed = end.reason() == io::StreamEnd::Reason::failed;
    }
    read.changed.notify_all();
}

// read_output's wait: the stream's end, or its caller's context's end.
struct OutputWait final {
    const OutputRead* read;
    const Context* context;
};

bool output_done(const void* const state) noexcept {
    const OutputWait& wait = *static_cast<const OutputWait*>(state);
    const bool result = (*wait.read).ended || (*wait.context).done();
    return result;
}

// The context's wake (ContextWaiter): notifies under the read's mutex, so a
// waiter between its look and its sleep cannot miss it.
void wake_output_read(void* const target) noexcept {
    OutputRead& read = *static_cast<OutputRead*>(target);
    {
        const ScopedLock lock(read.mutex);
    }
    read.changed.notify_all();
}

} // namespace


Child::~Child() { release(); }

Child::Child(Child&& other) noexcept : process_(other.process_), output_(other.output_), phase_(other.phase_) {
    other.process_ = none;
    other.output_ = none;
    other.phase_ = Phase::empty;
}

Child& Child::operator=(Child&& other) noexcept {
    if (this == &other) return *this;
    release();
    process_ = other.process_;
    output_ = other.output_;
    phase_ = other.phase_;
    other.process_ = none;
    other.output_ = none;
    other.phase_ = Phase::empty;
    return *this;
}

OperationResult<Buffer<Byte>> Child::read_output(const usize limit) noexcept {
    // A context that never ends: the read lasts until the pipe's end.
    const Context never;
    OperationResult<Buffer<Byte>> result = read_output(limit, never);
    return result;
}

OperationResult<Buffer<Byte>> Child::read_output(const usize limit, const Context& context) noexcept {
    const Operation operation = "stxlib.children.read_output";
    if (output_ == none) return OperationResult<Buffer<Byte>>::failure(children_detail::invalid_state(operation));
    const i64 pipe = output_;
    output_ = none; // let go before handing it on (AGENTS.md, rule 1)
    // Declared before the loop, so it outlives the loop's last event.
    OutputRead read;
    read.limit = limit;
    io::LoopLimits limits;
    limits.streams = 2; // the edge's input pair
    limits.listeners = 0;
    // The edge's reader reads into one lane at a time: 4 KiB, as the
    // direct read did.
    limits.lanes = 2;
    limits.lane_bytes = 4096;
    OperationResult<io::LoopThread> started = io::LoopThread::start(limits, io::UiWake{});
    if (started.failed()) {
        // The pipe is closed here: a PipeReader owns and closes it.
        static_cast<void>(PipeReader::adopt(pipe));
        return OperationResult<Buffer<Byte>>::failure(*started.error());
    }
    io::LoopThread thread = static_cast<OperationResult<io::LoopThread>&&>(started).take_value();
    io::StreamOptions options;
    options.framing = io::Framing::bytes;
    options.delivery = io::Delivery::in_place;
    io::StreamEvents events;
    events.context = &read;
    events.message = &output_message;
    events.ended = &output_ended;
    // The edge owns the pipe from here, and closes it on failure.
    OperationResult<io::BlockingEdge> edge_made =
        io::BlockingEdge::start(thread.loop(), pipe, options, events, -1, io::StreamOptions(), io::StreamEvents());
    if (edge_made.failed()) {
        io::Stopping stopping = thread.stop();
        // stxc-wait: join stop then join: the loop's stop bit, set just above
        static_cast<void>(stopping.join());
        return OperationResult<Buffer<Byte>>::failure(*edge_made.error());
    }
    io::BlockingEdge edge = static_cast<OperationResult<io::BlockingEdge>&&>(edge_made).take_value();
    bool cancelled = false;
    {
        // Registered before the look: a cancel after it wakes the wait. The
        // context's deadline, if it has one, is the wait's timeout.
        const ContextWaiter waiter(&context, ContextWake{&read, &wake_output_read});
        const OutputWait wait{&read, &context};
        const IntervalTime deadline = context.deadline();
        ScopedLock lock(read.mutex);
        if (deadline.count_nanoseconds() == i64_max) {
            // stxc-wait: peer the pipe's end, or the caller's context's wake, ends it
            read.changed.wait(lock, &output_done, &wait);
        } else {
            // stxc-wait: peer bounded by the caller's context deadline; the pipe's end or its wake ends it sooner
            static_cast<void>(read.changed.wait_until(lock, &output_done, &wait, deadline));
        }
        cancelled = !read.ended;
    }
    // Stop, then join: the edge's reader first (it closes the pipe), then
    // the loop, whose shutdown delivers the stream's last events.
    edge.stop();
    io::Stopping stopping = thread.stop();
    // stxc-wait: join stop then join: the loop's stop bit, set just above
    static_cast<void>(stopping.join());
    if (cancelled) {
        return OperationResult<Buffer<Byte>>::failure(
            host_failure::record(ErrorKind::interrupted, operation, HostCode::none));
    }
    if (read.failed) {
        return OperationResult<Buffer<Byte>>::failure(
            host_failure::record(ErrorKind::io_failure, operation, HostCode::none));
    }
    if (read.exhausted) {
        return OperationResult<Buffer<Byte>>::failure(
            host_failure::record(ErrorKind::out_of_memory, operation, HostCode::none));
    }
    OperationResult<Buffer<Byte>> result = children_detail::finish_output(read.output, read.over_limit, operation);
    return result;
}

} // namespace stxlib
