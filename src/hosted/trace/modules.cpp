// The one trace of a program and the modules it covers (modules.hpp).

#include "hosted/trace/modules.hpp"

#include "hosted/thread_exit_backend.hpp"
#include "hosted/trace/engine.hpp"
#include "state/state.hpp"
#include "state/stx_minmallocpp/os.hpp"

#include <atomic>

namespace stxlib::trace {

namespace {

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

} // namespace

Trace& program_trace() noexcept {
    return trace;
}

void*& thread_place() noexcept {
    return state::current_flags().trace_place;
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

bool begin_trace(const u32 call_limit) noexcept {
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
    trace.threads = static_cast<ThreadTrace*>(memory);
    trace.call_limit = call_limit == 0 ? muted_calls - 1 : call_limit;
    tracing = true;
    for (ModuleEntry* entry = first_module; entry != nullptr; entry = (*entry).next) set_word(*(*entry).word);
    return true;
}

void begin_trace_frame() noexcept {
    static_cast<void>(__atomic_fetch_add(&trace.frame, static_cast<u32>(1), __ATOMIC_RELAXED));
}

u64 trace_events_recorded() noexcept {
    u64 result = 0;
    if (trace.threads == nullptr) return result;
    for (usize index = 0; index < thread_capacity; ++index) {
        result += __atomic_load_n(&trace.threads[index].written, __ATOMIC_RELAXED);
    }
    return result;
}

} // namespace stxlib::trace
