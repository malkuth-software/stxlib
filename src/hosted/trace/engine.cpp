// The engine of function tracing (engine.hpp). Compiled with
// -mgeneral-regs-only and without tracing.

#include "hosted/trace/engine.hpp"
#include "hosted/trace/wait.hpp"

namespace stxlib::trace {

namespace {

constexpr u64 unrecorded = static_cast<u64>(1) << 63;
constexpr u32 kind_shift = 56;

// The place is reserved before it is written: a signal handler that traces
// between the two takes the next place. The event's stamp is cleared
// before its fields and set to place + 1 after them (released), so a reader
// on another thread takes it only whole and only for this place
// (modules.cpp, read_thread).
void write_event(ThreadTrace& thread, const u64 ticks, const u64 subject, const EventKind kind) noexcept {
    const u64 place = thread.written;
    __atomic_store_n(&thread.written, place + 1, __ATOMIC_RELAXED);
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    Event& event = thread.events[place % event_capacity];
    __atomic_store_n(&event.stamp, static_cast<u64>(0), __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&event.ticks, ticks, __ATOMIC_RELAXED);
    __atomic_store_n(&event.subject_and_kind, subject | (static_cast<u64>(kind) << kind_shift), __ATOMIC_RELAXED);
    __atomic_store_n(&event.stamp, place + 1, __ATOMIC_RELEASE);
}

[[nodiscard]] ThreadTrace* claim() noexcept {
    Trace& trace = program_trace();
    if (trace.threads == nullptr) return nullptr;
    for (usize index = 0; index < thread_capacity; ++index) {
        ThreadTrace& candidate = trace.threads[index];
        u32 free = 0;
        if (__atomic_compare_exchange_n(&candidate.claimed, &free, static_cast<u32>(1), false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            candidate.thread = thread_number();
            thread_place() = &candidate;
            return &candidate;
        }
    }
    static_cast<void>(__atomic_fetch_add(&trace.threads_refused, static_cast<u64>(1), __ATOMIC_RELAXED));
    return nullptr;
}

[[nodiscard]] ThreadTrace* current() noexcept {
    ThreadTrace* const known = static_cast<ThreadTrace*>(thread_place());
    if (known != nullptr) return known;
    ThreadTrace* const claimed = claim();
    return claimed;
}

// Whether this call of `subject` is recorded; mutes it at the limit.
[[nodiscard]] bool counted(ThreadTrace& thread, const u64 subject, const u64 ticks) noexcept {
    const Trace& trace = program_trace();
    const u32 frame = __atomic_load_n(&trace.frame, __ATOMIC_RELAXED);
    const u64 mixed = (subject >> 2) * 0x9E3779B97F4A7C15ULL;
    const usize first = static_cast<usize>(mixed >> 50);
    for (usize probe = 0; probe < count_probes; ++probe) {
        CallCount& count = thread.counts[(first + probe) % count_capacity];
        if (count.subject == 0) {
            __atomic_store_n(&count.subject, subject, __ATOMIC_RELAXED);
            count.frame = frame;
            count.calls = 1;
            count.total = 1;
            return true;
        }
        if (count.subject != subject) continue;
        __atomic_store_n(&count.total, count.total + 1, __ATOMIC_RELAXED);
        if (count.calls == muted_calls) return false;
        if (count.frame != frame) {
            count.frame = frame;
            count.calls = 0;
        }
        ++count.calls;
        if (count.calls <= trace.call_limit) return true;
        count.calls = muted_calls;
        write_event(thread, ticks, subject, EventKind::muted);
        return false;
    }
    ++thread.uncounted;
    return true;
}

void close_innermost(ThreadTrace& thread, const u64 ticks, const EventKind kind) noexcept {
    --thread.open_count;
    thread.deep = 0;
    const u64 subject = thread.open[thread.open_count].subject;
    if ((subject & unrecorded) == 0) write_event(thread, ticks, subject, kind);
}

// A function whose stack is below `stack` has ended without returning.
void close_below(ThreadTrace& thread, const uptr stack, const u64 ticks) noexcept {
    while (thread.open_count != 0 && thread.open[thread.open_count - 1].stack < stack) {
        close_innermost(thread, ticks, EventKind::abandoned);
    }
}

void note_wait(const EventKind kind) noexcept {
    if (__atomic_load_n(&program_trace().threads, __ATOMIC_ACQUIRE) == nullptr) return;
    const u64 ticks = ticks_now();
    ThreadTrace* const place = current();
    if (place == nullptr) return;
    const u64 innermost = place->open_count == 0 ? 0 : place->open[place->open_count - 1].subject;
    write_event(*place, ticks, innermost & ~unrecorded, kind);
}

} // namespace

void note_wait_begins() noexcept {
    note_wait(EventKind::waiting);
}

void note_wait_ends() noexcept {
    note_wait(EventKind::resumed);
}

} // namespace stxlib::trace

extern "C" {

void stxlib_trace_entered(const stxlib::u64 body, const stxlib::uptr stack) noexcept {
    using namespace stxlib;
    using namespace stxlib::trace;
    const u64 ticks = ticks_now();
    ThreadTrace* const place = current();
    if (place == nullptr) return;
    ThreadTrace& thread = *place;
    // A function open at this very depth left by a jump: a tail call the
    // pass could not mark, or an exception caught by its caller.
    close_below(thread, stack + 1, ticks);
    if (thread.open_count == open_capacity) {
        ++thread.too_deep;
        ++thread.deep;
        return;
    }
    const bool recorded = counted(thread, body, ticks);
    thread.open[thread.open_count] = OpenFunction{stack, recorded ? body : (body | unrecorded)};
    ++thread.open_count;
    if (recorded) write_event(thread, ticks, body, EventKind::entered);
}

// Left with the stack it was entered with.
void stxlib_trace_left(const stxlib::uptr stack) noexcept {
    using namespace stxlib;
    using namespace stxlib::trace;
    const u64 ticks = ticks_now();
    ThreadTrace* const place = static_cast<ThreadTrace*>(thread_place());
    if (place == nullptr) return;
    ThreadTrace& thread = *place;
    close_below(thread, stack, ticks);
    if (thread.open_count != 0 && thread.open[thread.open_count - 1].stack == stack) {
        close_innermost(thread, ticks, EventKind::returned);
    }
}

// Left with its frame still in place: it is the innermost function whose
// entry was at or above `stack`.
void stxlib_trace_left_frame(const stxlib::uptr stack) noexcept {
    using namespace stxlib;
    using namespace stxlib::trace;
    const u64 ticks = ticks_now();
    ThreadTrace* const place = static_cast<ThreadTrace*>(thread_place());
    if (place == nullptr) return;
    ThreadTrace& thread = *place;
    close_below(thread, stack, ticks);
    if (thread.deep != 0) {
        --thread.deep;
        return;
    }
    if (thread.open_count != 0) close_innermost(thread, ticks, EventKind::returned);
}

} // extern "C"
