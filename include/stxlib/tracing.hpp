#pragma once

// Function tracing, switched on by the program. Every unit built with
// -fstx-trace then records each traced function's entry and leaving with a
// time, per thread, keeping each thread's newest 65,536 events. While it is
// off a traced function costs one test at its entry and one where it
// leaves. tracing_marks.hpp says which functions are traced.

#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

namespace stxlib::trace {

// Calls of one function in one frame before it is muted for the rest of the
// run on that thread.
inline constexpr u32 default_call_limit = 400;

// Switches tracing on in every module of the program, those loaded later
// included. It stays on; functions already running are not recorded. False,
// with nothing changed, when its memory cannot be had, when it is already
// on, or when STXlib was built by a compiler that does not trace.
// call_limit 0: no function is muted.
struct begin_trace_t final {
    [[nodiscard]] bool operator()(u32 call_limit = default_call_limit) const noexcept;
};
inline constexpr begin_trace_t begin_trace{};

// Starts the next frame: each function's calls are counted from nought.
struct begin_trace_frame_t final {
    void operator()() const noexcept;
};
inline constexpr begin_trace_frame_t begin_trace_frame{};

// Threads a trace has room for; it refuses the later ones.
inline constexpr usize trace_thread_capacity = 64;
// Events it keeps for each: the newest.
inline constexpr usize trace_event_capacity = 65536;

enum class TraceEventKind : u8 {
    entered = 1,
    returned = 2,
    // Ended without returning: by an exception, longjmp or a tail call.
    abandoned = 3,
    // Called more often in one frame than the limit; its later calls on this
    // thread are not recorded.
    muted = 4,
    // The thread waited from the first to the second, inside `function`: the
    // innermost open, or 0 when the trace knows none.
    waiting = 5,
    resumed = 6,
};

struct TraceEvent final {
    // On the trace's clock (trace_clock).
    u64 ticks;
    // An address in the function, the same in each of its events: a little
    // past what taking the function's address gives. describe_address
    // (images.hpp) and a debugger name the function from it.
    uptr function;
    TraceEventKind kind;
};

struct TraceThreadReading final {
    // ThreadIdentity's value, or 0 when no thread has this place.
    u64 thread;
    // Events the thread has recorded, those given and those not.
    u64 recorded;
    // The place of the first event given among them.
    u64 first;
    // Events given: `room` from its start.
    usize given;
    // Functions entered deeper than the trace follows.
    u64 too_deep;
};

// Copies the newest events of one thread's place (below
// trace_thread_capacity) into `room`, oldest first: at most
// trace_event_capacity, each whole, from the oldest its thread has not
// written over to the newest it has finished writing. A reading of nothing
// for a place no thread has.
struct read_trace_thread_t final {
    [[nodiscard]] TraceThreadReading operator()(usize place, MutableView<TraceEvent> room) const noexcept;
};
inline constexpr read_trace_thread_t read_trace_thread{};

// How often one thread has called a function since the trace began: every
// call, those made while it is muted and those whose events are overwritten
// included.
struct TraceCount final {
    uptr function; // as TraceEvent::function
    u64 calls;
};
// Functions counted on each thread; the calls of later ones are not.
inline constexpr usize trace_count_capacity = 16384;
// Copies one thread's counts into `room`, in no order, and returns how many.
struct read_trace_counts_t final {
    [[nodiscard]] usize operator()(usize place, MutableView<TraceCount> room) const noexcept;
};
inline constexpr read_trace_counts_t read_trace_counts{};

// The clock of TraceEvent::ticks against IntervalTime: both read when the
// trace began and again now. An event's time is begin_nanoseconds plus
// (ticks - begin_ticks) * (now_nanoseconds - begin_nanoseconds) /
// (now_ticks - begin_ticks); the longer the trace has run, the closer.
// All 0 before the trace begins.
struct TraceClock final {
    u64 begin_ticks;
    i64 begin_nanoseconds;
    u64 now_ticks;
    i64 now_nanoseconds;
};
struct trace_clock_t final {
    [[nodiscard]] TraceClock operator()() const noexcept;
};
inline constexpr trace_clock_t trace_clock{};

// Events recorded so far on every thread, those since overwritten included.
struct trace_events_recorded_t final {
    [[nodiscard]] u64 operator()() const noexcept;
};
inline constexpr trace_events_recorded_t trace_events_recorded{};

} // namespace stxlib::trace
