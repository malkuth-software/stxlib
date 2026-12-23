// The one trace of a program and the modules it covers (modules.hpp).

#include "hosted/trace/modules.hpp"

#include "hosted/thread_exit_backend.hpp"
#include "hosted/trace/engine.hpp"
#include "state/state.hpp"
#include "state/stx_minmallocpp/os.hpp"
#include "stxlib/thread_safety.hpp"

#include <atomic>

namespace stxlib::trace {

namespace {

static_assert(thread_capacity == trace_thread_capacity && event_capacity == trace_event_capacity);

constinit Trace trace{};
// Taken around list edits and the switch only, which call nothing. From the
// process's end on a take is refused: a thread the host has stopped may hold
// it (src/state/state.cpp, "Process end"). The list and the switch are
// guarded by it, which Clang's thread-safety analysis checks.
class STXLIB_CAPABILITY("trace modules") ModulesLock final {
public:
    constexpr ModulesLock() noexcept = default;
    ~ModulesLock() = default;
    ModulesLock(const ModulesLock&) = delete;
    ModulesLock& operator=(const ModulesLock&) = delete;
    ModulesLock(ModulesLock&&) = delete;
    ModulesLock& operator=(ModulesLock&&) = delete;

    // Whether it was taken; false once the process is ending.
    STXLIB_TRY_LOCK_FUNCTION [[nodiscard]] bool take() noexcept {
        while (taken_.exchange(true, std::memory_order_acquire)) {
            if (thread_exit_backend::process_ending()) return false;
        }
        return true;
    }
    STXLIB_UNLOCK_FUNCTION void give_back() noexcept { taken_.store(false, std::memory_order_release); }

private:
    std::atomic<bool> taken_{false};
};

constinit ModulesLock modules_lock{};
constinit ModuleEntry* first_module STXLIB_GUARDED_BY(modules_lock) = nullptr;
constinit bool tracing STXLIB_GUARDED_BY(modules_lock) = false;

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
        if (value >= state::last_issued_identity) return 0;
    } while (!last.compare_exchange_weak(value, value + 1, std::memory_order_relaxed));
    identity = value + 1;
    return identity;
}

void join_modules(ModuleEntry& entry) noexcept {
    if (!modules_lock.take()) return;
    entry.next = first_module;
    first_module = &entry;
    if (tracing) set_word(*entry.word);
    modules_lock.give_back();
}

void leave_modules(ModuleEntry& entry) noexcept {
    if (!modules_lock.take()) return;
    ModuleEntry** link = &first_module;
    while (*link != nullptr && *link != &entry) link = &(**link).next;
    if (*link == &entry) *link = entry.next;
    modules_lock.give_back();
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
    if (!modules_lock.take()) {
        stx_minmallocpp::os::release(memory, bytes);
        return false;
    }
    if (tracing) {
        modules_lock.give_back();
        stx_minmallocpp::os::release(memory, bytes);
        return false;
    }
    trace.begin_ticks = ticks_now();
    trace.begin_nanoseconds = now_nanoseconds;
    trace.call_limit = call_limit == 0 ? muted_calls - 1 : call_limit;
    __atomic_store_n(&trace.threads, static_cast<ThreadTrace*>(memory), __ATOMIC_RELEASE);
    tracing = true;
    for (ModuleEntry* entry = first_module; entry != nullptr; entry = (*entry).next) set_word(*(*entry).word);
    modules_lock.give_back();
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
    const u64 end = __atomic_load_n(&source.written, __ATOMIC_ACQUIRE);
    result.recorded = end;
    const u64 kept = end < event_capacity ? end : static_cast<u64>(event_capacity);
    const u64 wanted = kept < room.count() ? kept : static_cast<u64>(room.count());
    const u64 first = end - wanted;
    // The room's extent bounds `wanted`; stxlib_state has no checked index.
    // An event counts when its stamp, read before and after its fields, is
    // its place plus one (engine.hpp, Event): those its thread wrote over
    // since are skipped at the start, and the reading stops at the first
    // not yet written (reserved, or a signal handler's place before it).
    TraceEvent* const events = room.data();
    u64 skipped = 0;
    usize given = 0;
    for (u64 index = 0; index < wanted; ++index) {
        const u64 place = first + index;
        const Event& event = source.events[place % event_capacity];
        const u64 stamp = __atomic_load_n(&event.stamp, __ATOMIC_ACQUIRE);
        const u64 ticks = __atomic_load_n(&event.ticks, __ATOMIC_RELAXED);
        const u64 word = __atomic_load_n(&event.subject_and_kind, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const bool whole = stamp == place + 1 && __atomic_load_n(&event.stamp, __ATOMIC_RELAXED) == stamp;
        if (!whole && given == 0) {
            skipped = skipped + 1;
            continue;
        }
        if (!whole) break;
        TraceEvent& taken = events[given];
        taken.ticks = ticks;
        taken.function = static_cast<uptr>(word & ((static_cast<u64>(1) << 56) - 1));
        taken.kind = static_cast<TraceEventKind>(word >> 56);
        given = given + 1;
    }
    result.first = first + skipped;
    result.given = given;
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
