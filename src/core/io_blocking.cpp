// The blocking edge (include/stxlib/io.hpp, BlockingEdge;
// docs/dev/io_layer.md, section 15): two threads that turn an inherited
// synchronous handle pair into two loop streams.
//
// Each direction is a pair from Loop::open_pair: the caller's near end and
// the edge's far end.
//   - Input: the reader claims one lane on the far end, reads into it with
//     blocking::read and publishes what came; a refused claim waits for
//     the far end's writable event. At the input's end it closes the far
//     end flushing, so the near end sees the peer end after every byte.
//   - Output: the far end receives with bytes framing and granted
//     delivery. Its message event queues the grant in a ring and the
//     writer writes it wholly, then retires it; a full ring answers
//     Take::would_block (pushback, section 5.2) and the writer resumes the
//     stream as it frees room. When the far end ends (the caller closed
//     the near end and every grant is retired), the writer closes the
//     output handle so its reader sees the end.
//
// Lifetime: the state block is shared by stop() and the far ends' ended
// events, counted in refs; the last of them frees it, so stop() never
// waits for the loop to deliver anything. The block keeps the loop's state,
// never a Loop handle (core/io/loop_calls.hpp): the far ends' events may
// come after stop(), until the loop's thread is joined, and by then the
// handle a LoopThread lent may have moved into its Stopping. The state
// stays in place until the loop is destroyed, after its last event.

#include "stxlib/io.hpp"

#include "stxlib/capabilities.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/threads.hpp"

#include "core/host_failure.hpp"
#include "core/io/loop_calls.hpp"
#include "hosted/io_blocking.hpp"

#include <new>

namespace stxlib::io {

namespace {

constexpr u32 ring_entries = 32;

struct Queued final {
    Grant grant{};
    View<Byte> bytes{};
};

} // namespace

// The edge's phase (state-machine audit H5): forward only, under the
// mutex. draining: the reader ends, the writer writes what it holds.
// stopping: both end at once, the writer retiring what it holds.
enum class EdgePhase : u8 { running, draining, stopping };

struct BlockingEdge::State final {
    // The loop's state, for the threads' and the events' calls; set at
    // start, before any of them can run.
    LoopState* loop{nullptr};
    StreamId near_in{};
    StreamId far_in{};
    StreamId near_out{};
    StreamId far_out{};
    blocking::Call in_call{};
    blocking::Call out_call{};
    Thread reader{};
    Thread writer{};
    Mutex mutex{};
    ConditionVariable changed{};
    // Under mutex.
    EdgePhase phase{EdgePhase::running};
    bool in_writable{false};
    bool far_out_ended{false};
    bool writer_done{false}; // arrivals are retired at once
    bool held{false};        // a message was refused for a full ring
    Queued ring[ring_entries]{};
    u32 ring_head{0};
    u32 ring_count{0};
    // stop() and each far end's ended event; atomic.
    u32 refs{0};
};

namespace {

using State = BlockingEdge::State;

// Moves the phase forward to `wanted` (never back) and wakes the threads.
// Under the mutex.
void advance(State& state, const EdgePhase wanted) noexcept {
    if (static_cast<u8>(wanted) > static_cast<u8>(state.phase)) state.phase = wanted;
    state.changed.notify_all();
}

void release(State* const state) noexcept {
    if (__atomic_sub_fetch(&(*state).refs, 1u, __ATOMIC_ACQ_REL) != 0) return;
    (*state).~State();
    memory::release(state);
}

// ---- The far ends' events (the loop's thread) ----

void in_writable(void* const context, const StreamId stream) noexcept {
    static_cast<void>(stream);
    State& state = *static_cast<State*>(context);
    ScopedLock lock(state.mutex);
    state.in_writable = true;
    state.changed.notify_all();
}

void in_ended(void* const context, const StreamId stream, const StreamEnd& end) noexcept {
    static_cast<void>(stream);
    static_cast<void>(end);
    State* const state = static_cast<State*>(context);
    {
        ScopedLock lock((*state).mutex);
        // The reader's next claim is refused; this wakes a reader waiting
        // for lanes.
        (*state).in_writable = true;
        (*state).changed.notify_all();
    }
    release(state);
}

Take out_message(void* const context, const Message& message) noexcept {
    State& state = *static_cast<State*>(context);
    bool retire_now = false;
    {
        ScopedLock lock(state.mutex);
        if (state.writer_done) {
            retire_now = true;
        } else if (state.ring_count == ring_entries) {
            state.held = true;
            return Take::would_block;
        } else {
            const u32 index = (state.ring_head + state.ring_count) % ring_entries;
            state.ring[index] = Queued{message.grant, message.bytes};
            state.ring_count += 1;
            state.changed.notify_all();
        }
    }
    if (retire_now) LoopCalls::retire(*state.loop, message.grant);
    return Take::taken;
}

void out_ended(void* const context, const StreamId stream, const StreamEnd& end) noexcept {
    static_cast<void>(stream);
    static_cast<void>(end);
    State* const state = static_cast<State*>(context);
    {
        ScopedLock lock((*state).mutex);
        (*state).far_out_ended = true;
        (*state).changed.notify_all();
    }
    release(state);
}

// ---- The threads ----

bool in_ready(const void* const context) noexcept {
    const State& state = *static_cast<const State*>(context);
    return state.phase != EdgePhase::running || state.in_writable;
}

void reader_entry(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    State& state = *static_cast<State*>(context);
    if (blocking::bind_thread(state.in_call).failed()) {
        static_cast<void>(LoopCalls::close(*state.loop, state.far_in, CloseMode::flush));
        return;
    }
    for (;;) {
        {
            ScopedLock lock(state.mutex);
            if (state.phase != EdgePhase::running) return;
            state.in_writable = false;
        }
        LaneClaim claim = LoopCalls::claim(*state.loop, state.far_in, 1);
        if (claim.result() == SendResult::would_block) {
            // Ended by the far end's writable or ended event, or by stop.
            ScopedLock lock(state.mutex);
            state.changed.wait(lock, &in_ready, &state);
            continue;
        }
        // Closed or stale: nobody will read what comes.
        if (!claim.claimed()) return;
        const blocking::Step step = blocking::read(state.in_call, claim.segment(0));
        if (step.kind == blocking::Step::Kind::bytes) {
            static_cast<void>(claim.publish(step.count));
            continue;
        }
        static_cast<void>(claim.publish(0));
        // The end or a failure: the near end gets every byte, then the end.
        if (step.kind != blocking::Step::Kind::cancelled) {
            static_cast<void>(LoopCalls::close(*state.loop, state.far_in, CloseMode::flush));
        }
        return;
    }
}

bool out_ready(const void* const context) noexcept {
    const State& state = *static_cast<const State*>(context);
    return state.phase == EdgePhase::stopping || state.far_out_ended || state.ring_count != 0;
}

// Writes all of bytes; false once the handle is broken or cancelled.
[[nodiscard]] bool write_all(State& state, const View<Byte> bytes) noexcept {
    usize done = 0;
    while (done < bytes.count()) {
        const blocking::Step step =
            blocking::write(state.out_call, View<Byte>(bytes.data() + done, bytes.count() - done));
        if (step.kind != blocking::Step::Kind::bytes) return false;
        done += step.count;
    }
    return true;
}

void writer_entry(const StopSignal& stop, void* const context) noexcept {
    static_cast<void>(stop);
    State& state = *static_cast<State*>(context);
    bool broken = blocking::bind_thread(state.out_call).failed();
    bool far_closed = false;
    bool ended_cleanly = false;
    for (;;) {
        Queued item;
        {
            ScopedLock lock(state.mutex);
            state.changed.wait(lock, &out_ready, &state);
            if (state.phase == EdgePhase::stopping) break;
            if (state.ring_count == 0) {
                // far_out_ended: everything sent was written and retired.
                ended_cleanly = !broken;
                break;
            }
            item = state.ring[state.ring_head];
        }
        if (!broken && !write_all(state, item.bytes)) broken = true;
        bool resume = false;
        {
            ScopedLock lock(state.mutex);
            state.ring_head = (state.ring_head + 1) % ring_entries;
            state.ring_count -= 1;
            resume = state.held;
            state.held = false;
        }
        LoopCalls::retire(*state.loop, item.grant);
        if (resume) LoopCalls::resume(*state.loop, state.far_out);
        if (broken && !far_closed) {
            // Nobody reads the output any more: the near end's sends fail
            // from here, and what is queued is retired unwritten.
            far_closed = true;
            static_cast<void>(LoopCalls::close(*state.loop, state.far_out, CloseMode::discard));
        }
    }
    // Whatever is still queued is retired unwritten, and later arrivals at
    // once.
    Queued left[ring_entries];
    u32 count = 0;
    bool resume = false;
    {
        ScopedLock lock(state.mutex);
        state.writer_done = true;
        while (state.ring_count != 0) {
            left[count] = state.ring[state.ring_head];
            count += 1;
            state.ring_head = (state.ring_head + 1) % ring_entries;
            state.ring_count -= 1;
        }
        resume = state.held;
        state.held = false;
    }
    for (u32 index = 0; index < count; ++index) LoopCalls::retire(*state.loop, left[index].grant);
    if (resume) LoopCalls::resume(*state.loop, state.far_out);
    // The output's reader sees the end once everything was written.
    if (ended_cleanly) blocking::close_handle(state.out_call);
}

StreamOptions with_directions(const StreamOptions& options, const Directions directions) noexcept {
    StreamOptions result = options;
    result.directions = directions;
    return result;
}

// Makes the calls, the pairs and the threads, in that order; a failure
// leaves what was made for stop().
[[nodiscard]] OperationStatus build(Loop& loop, State& state, const i64 input, const StreamOptions& input_options,
                                    const StreamEvents& input_events, const i64 output,
                                    const StreamOptions& output_options, const StreamEvents& output_events) noexcept {
    if (input != -1) {
        const OperationStatus opened = blocking::open(state.in_call, input);
        if (opened.failed()) return opened;
    }
    if (output != -1) {
        const OperationStatus opened = blocking::open(state.out_call, output);
        if (opened.failed()) return opened;
    }
    if (input != -1) {
        StreamOptions far;
        far.framing = Framing::bytes;
        far.directions = Directions::send_only;
        const StreamEvents far_events{&state, nullptr, &in_writable, &in_ended, nullptr, nullptr};
        // Counted first: the ended event may come as soon as the pair exists.
        __atomic_add_fetch(&state.refs, 1u, __ATOMIC_ACQ_REL);
        OperationResult<StreamPair> made =
            loop.open_pair(with_directions(input_options, Directions::receive_only), input_events, far, far_events);
        if (made.failed()) {
            __atomic_sub_fetch(&state.refs, 1u, __ATOMIC_ACQ_REL);
            return OperationStatus::failure(*made.error());
        }
        state.near_in = (*made.value()).first;
        state.far_in = (*made.value()).second;
    }
    if (output != -1) {
        StreamOptions far;
        far.framing = Framing::bytes;
        far.delivery = Delivery::granted;
        far.directions = Directions::receive_only;
        const StreamEvents far_events{&state, &out_message, nullptr, &out_ended, nullptr, nullptr};
        __atomic_add_fetch(&state.refs, 1u, __ATOMIC_ACQ_REL);
        OperationResult<StreamPair> made =
            loop.open_pair(with_directions(output_options, Directions::send_only), output_events, far, far_events);
        if (made.failed()) {
            __atomic_sub_fetch(&state.refs, 1u, __ATOMIC_ACQ_REL);
            return OperationStatus::failure(*made.error());
        }
        state.near_out = (*made.value()).first;
        state.far_out = (*made.value()).second;
    }
    if (input != -1) {
        OperationResult<Thread> started = Thread::start(&reader_entry, &state);
        if (started.failed()) return OperationStatus::failure(*started.error());
        state.reader = static_cast<OperationResult<Thread>&&>(started).take_value();
    }
    if (output != -1) {
        OperationResult<Thread> started = Thread::start(&writer_entry, &state);
        if (started.failed()) return OperationStatus::failure(*started.error());
        state.writer = static_cast<OperationResult<Thread>&&>(started).take_value();
    }
    return OperationStatus::success();
}

} // namespace

OperationResult<BlockingEdge> BlockingEdge::start(Loop& loop, const i64 input, const StreamOptions& input_options,
                                                  const StreamEvents& input_events, const i64 output,
                                                  const StreamOptions& output_options,
                                                  const StreamEvents& output_events) noexcept {
    const Operation operation = "stxlib.io.blocking_edge";
    blocking::Call in{};
    in.handle = input;
    blocking::Call out{};
    out.handle = output;
    if (input == -1 && output == -1) {
        return OperationResult<BlockingEdge>::failure(
            host_failure::record(ErrorKind::invalid_argument, operation, HostCode::empty_request));
    }
    void* const block = memory::allocate(sizeof(State), alignof(State));
    if (block == nullptr) {
        blocking::close_handle(in);
        blocking::close_handle(out);
        return OperationResult<BlockingEdge>::failure(
            host_failure::record(ErrorKind::out_of_memory, operation, HostCode::none));
    }
    State* const state = ::new (block) State();
    (*state).loop = &LoopCalls::state_of(loop);
    (*state).in_call = in;
    (*state).out_call = out;
    (*state).refs = 1;
    BlockingEdge edge(state);
    const OperationStatus built =
        build(loop, *state, input, input_options, input_events, output, output_options, output_events);
    if (built.failed()) {
        // The caller's ends go too (their ended events still come); stop()
        // closes the rest and the handles.
        if ((*state).near_in.present()) static_cast<void>(loop.close((*state).near_in, CloseMode::discard));
        if ((*state).near_out.present()) static_cast<void>(loop.close((*state).near_out, CloseMode::discard));
        edge.stop();
        return OperationResult<BlockingEdge>::failure(*built.error());
    }
    return OperationResult<BlockingEdge>::success(static_cast<BlockingEdge&&>(edge));
}

BlockingEdge::~BlockingEdge() { stop(); }

StreamId BlockingEdge::input() const noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "BlockingEdge::input on a stopped edge");
    return (*state_).near_in;
}

StreamId BlockingEdge::output() const noexcept {
    STXLIB_REQUIRE(state_ != nullptr, "BlockingEdge::output on a stopped edge");
    return (*state_).near_out;
}

void BlockingEdge::finish() noexcept {
    drain();
    stop();
}

void BlockingEdge::drain() noexcept {
    State* const held = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    if (held == nullptr) return;
    State& state = *held;
    {
        ScopedLock lock(state.mutex);
        advance(state, EdgePhase::draining);
    }
    blocking::cancel(state.in_call);
    // stxc-wait: join stop then join: the draining phase and the cancel end the reader's waits
    static_cast<void>(state.reader.join());
    // stxc-wait: drain the writer ends when everything it holds is written or the output breaks; interrupt() or stop() ends it
    static_cast<void>(state.writer.join());
}

void BlockingEdge::interrupt() noexcept {
    // Counted before the load: a stop() that took the state after this
    // waits for the count, and one before it left null here.
    __atomic_add_fetch(&interrupters_, 1u, __ATOMIC_ACQ_REL);
    State* const held = __atomic_load_n(&state_, __ATOMIC_ACQUIRE);
    if (held != nullptr) {
        State& state = *held;
        {
            ScopedLock lock(state.mutex);
            advance(state, EdgePhase::stopping);
        }
        // Sticky, and safe beside the threads' own calls; stop() closes
        // the calls only after this call has left.
        blocking::cancel(state.in_call);
        blocking::cancel(state.out_call);
    }
    __atomic_sub_fetch(&interrupters_, 1u, __ATOMIC_RELEASE);
}

void BlockingEdge::stop() noexcept {
    State* const state = __atomic_exchange_n(&state_, static_cast<State*>(nullptr), __ATOMIC_ACQ_REL);
    if (state == nullptr) return;
    {
        ScopedLock lock((*state).mutex);
        advance(*state, EdgePhase::stopping);
    }
    // Stop, then join: each thread's wait is ended by the cancel.
    blocking::cancel((*state).in_call);
    blocking::cancel((*state).out_call);
    // An interrupt() that loaded the state before the exchange is done with
    // it before anything is joined, closed or freed. Its section is one
    // lock and two cancels, so a yield loop; one that loaded null has no
    // state to notify through.
    // stxc-wait: interrupt() calls under way on this edge; each ends after one lock and two cancels
    while (__atomic_load_n(&interrupters_, __ATOMIC_ACQUIRE) != 0u) yield_thread();
    // stxc-wait: join stop then join: stopping and the cancel end the reader's waits
    static_cast<void>((*state).reader.join());
    // stxc-wait: join stop then join: stopping and the cancel end the writer's waits
    static_cast<void>((*state).writer.join());
    if ((*state).far_in.present()) {
        static_cast<void>(LoopCalls::close(*(*state).loop, (*state).far_in, CloseMode::discard));
    }
    if ((*state).far_out.present()) {
        static_cast<void>(LoopCalls::close(*(*state).loop, (*state).far_out, CloseMode::discard));
    }
    blocking::close_handle((*state).in_call);
    blocking::close_handle((*state).out_call);
    blocking::close((*state).in_call);
    blocking::close((*state).out_call);
    release(state);
}

} // namespace stxlib::io
