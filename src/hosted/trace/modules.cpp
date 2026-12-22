// The one trace of a program and the modules it covers (modules.hpp).

#include "hosted/trace/modules.hpp"

#include "hosted/thread_exit_backend.hpp"
#include "hosted/trace/engine.hpp"
#include "state/state.hpp"
#include "state/stx_minmallocpp/os.hpp"

#include <atomic>

namespace stxlib::trace {

namespace {

static_assert(thread_capacity == trace_thread_capacity && event_capacity == trace_event_capacity);

// More than any processor holds back in its store buffer.
constexpr u64 writes_in_flight = 64;

constinit Trace trace{};
constinit std::atomic<bool> modules_lock{false};
constinit ModuleEntry* first_module = nullptr;
constinit bool tracing = false;

// Held around list edits and the switch only, which call nothing. From the
// process's end on it is refused: a thread the host has stopped may hold it
// (src/state/state.cpp, "Process end").
class ModulesLock final {
public:
    ModulesLock() noexcept {
        while (modules_lock.exchange(true, std::memory_order_acquire)) {
            if (thread_exit_backend::process_ending()) return;
        }
        held_ = true;
    }
    ~ModulesLock() {
        if (held_) modules_lock.store(false, std::memory_order_release);
    }
    ModulesLock(const ModulesLock&) = delete;
    ModulesLock& operator=(const ModulesLock&) = delete;
    [[nodiscard]] bool held() const noexcept { return held_; }

private:
    bool held_ = false;
};

void set_word(u32& word) noexcept {
    // Traced functions read it with a plain load.
    __atomic_store_n(&word, static_cast<u32>(1), __ATOMIC_RELEASE);
}

// Whether the trace's memory is there to read, from any thread.
[[nodiscard]] bool has_begun() noexcept {
    const bool result = __atomic_load_n(&trace.threads, __ATOMIC_ACQUIRE) != nullptr;
    return result;
}

} // namespace

Trace& program_trace() noexcept {
    return trace;
}

void*& thread_place() noexcept {
    return state::current_flags().trace_place;
}

u64 thread_number() noexcept {
    u64& identity = state::current_flags().thread_identity;
    if (identity != 0) return identity;
    // Issued as current_thread issues it (core/threads.cpp); past the last,
    // a trace says 0 where that call ends the process.
    std::atomic<u64>& last = state::current_process().last_thread_identity;
    u64 value = last.load(std::memory_order_relaxed);
    do {
        if (value == u64_max) return 0;
    } while (!last.compare_exchange_weak(value, value + 1, std::memory_order_relaxed));
    identity = value + 1;
    return identity;
}

void join_modules(ModuleEntry& entry) noexcept {
    const ModulesLock lock{};
    if (!lock.held()) return;
    entry.next = first_module;
    first_module = &entry;
    if (tracing) set_word(*entry.word);
}

void leave_modules(ModuleEntry& entry) noexcept {
    const ModulesLock lock{};
    if (!lock.held()) return;
    ModuleEntry** link = &first_module;
    while (*link != nullptr && *link != &entry) link = &(**link).next;
    if (*link == &entry) *link = entry.next;
}

bool start_trace(const u32 call_limit, const i64 now_nanoseconds) noexcept {
    // Zeroed by the host, and backed only where a thread writes.
    const usize page = stx_minmallocpp::os::page_bytes();
    const usize bytes = (sizeof(ThreadTrace) * thread_capacity + page - 1) / page * page;
    void* const memory = stx_minmallocpp::os::reserve(bytes, page);
    if (memory == nullptr) return false;
    if (!stx_minmallocpp::os::commit(memory, bytes)) {
        stx_minmallocpp::os::release(memory, bytes);
        return false;
    }
    const ModulesLock lock{};
    if (!lock.held() || tracing) {
        stx_minmallocpp::os::release(memory, bytes);
        return false;
    }
    trace.begin_ticks = ticks_now();
    trace.begin_nanoseconds = now_nanoseconds;
    trace.call_limit = call_limit == 0 ? muted_calls - 1 : call_limit;
    __atomic_store_n(&trace.threads, static_cast<ThreadTrace*>(memory), __ATOMIC_RELEASE);
    tracing = true;
    for (ModuleEntry* entry = first_module; entry != nullptr; entry = (*entry).next) set_word(*(*entry).word);
    return true;
}

void next_trace_frame() noexcept {
    static_cast<void>(__atomic_fetch_add(&trace.frame, static_cast<u32>(1), __ATOMIC_RELAXED));
}

u64 count_trace_events() noexcept {
    u64 result = 0;
    if (!has_begun()) return result;
    for (usize index = 0; index < thread_capacity; ++index) {
        result += __atomic_load_n(&trace.threads[index].written, __ATOMIC_RELAXED);
    }
    return result;
}

TraceThreadReading read_thread(const usize place, const MutableView<TraceEvent> room) noexcept {
    TraceThreadReading result{};
    if (!has_begun() || place >= thread_capacity) return result;
    const ThreadTrace& source = trace.threads[place];
    if (__atomic_load_n(&source.claimed, __ATOMIC_ACQUIRE) == 0) return result;
    result.thread = __atomic_load_n(&source.thread, __ATOMIC_RELAXED);
    result.too_deep = __atomic_load_n(&source.too_deep, __ATOMIC_RELAXED);
    const u64 before = __atomic_load_n(&source.written, __ATOMIC_ACQUIRE);
    result.recorded = before;
    // A place is counted before it is written, so the last may be half there.
    const bool own = &source == thread_place();
    const u64 end = own || before == 0 ? before : before - 1;
    const u64 kept = end < event_capacity ? end : static_cast<u64>(event_capacity);
    const u64 wanted = kept < room.count() ? kept : static_cast<u64>(room.count());
    const u64 first = end - wanted;
    // The room's extent bounds `wanted`; stxlib_state has no checked index.
    TraceEvent* const events = room.data();
    for (u64 index = 0; index < wanted; ++index) {
        const Event& event = source.events[(first + index) % event_capacity];
        const u64 word = __atomic_load_n(&event.subject_and_kind, __ATOMIC_RELAXED);
        TraceEvent& given = events[index];
        given.ticks = __atomic_load_n(&event.ticks, __ATOMIC_RELAXED);
        given.function = static_cast<uptr>(word & ((static_cast<u64>(1) << 56) - 1));
        given.kind = static_cast<TraceEventKind>(word >> 56);
    }
    // What its thread wrote over meanwhile is not given, nor what it may
    // have: a write can be seen a little before the count that precedes it.
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const u64 after = __atomic_load_n(&source.written, __ATOMIC_RELAXED) + (own ? 0 : writes_in_flight);
    const u64 intact = after <= event_capacity ? 0 : after - event_capacity;
    const u64 lost = intact <= first ? 0 : (intact - first < wanted ? intact - first : wanted);
    if (lost != 0) {
        for (u64 index = lost; index < wanted; ++index) {
            events[index - lost] = events[index];
        }
    }
    result.first = first + lost;
    result.given = static_cast<usize>(wanted - lost);
    return result;
}

usize read_counts(const usize place, const MutableView<TraceCount> room) noexcept {
    if (!has_begun() || place >= thread_capacity) return 0;
    const ThreadTrace& source = trace.threads[place];
    if (__atomic_load_n(&source.claimed, __ATOMIC_ACQUIRE) == 0) return 0;
    TraceCount* const counts = room.data();
    usize given = 0;
    for (usize index = 0; index < count_capacity && given < room.count(); ++index) {
        const CallCount& count = source.counts[index];
        const u64 subject = __atomic_load_n(&count.subject, __ATOMIC_RELAXED);
        if (subject == 0) continue;
        counts[given] = TraceCount{static_cast<uptr>(subject), __atomic_load_n(&count.total, __ATOMIC_RELAXED)};
        ++given;
    }
    return given;
}

TraceClock read_clock(const i64 now_nanoseconds) noexcept {
    TraceClock result{};
    if (!has_begun()) return result;
    result.begin_ticks = trace.begin_ticks;
    result.begin_nanoseconds = trace.begin_nanoseconds;
    result.now_ticks = ticks_now();
    result.now_nanoseconds = now_nanoseconds;
    return result;
}

} // namespace stxlib::trace
