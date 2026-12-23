// The exception runtime's host on Windows (runtime.hpp).
//
// The thread's record is in three TLS slots, allocated once per runtime on
// first use, as ../windows/msvc_runtime/runtime_state.cpp does for the older
// runtime and for its reason: a thread_local needs the startup objects' TLS
// directory, and an exception must work before and without them. The slots
// hold values, not a block, so a thread's end releases nothing.
//
// Storage is the C library's malloc of the image this copy is linked into,
// which is STXlib's allocator (../windows/libc). In a program of ours only
// the program's copy is asked for either (ProcessRuntime).

#include "hosted/exceptions/runtime.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(_MSC_VER)

#include "hosted/windows/msvc_runtime/runtime_state.hpp"

#include "stxlib/detail/early_exit.hpp"

namespace stxlib::exceptions {

namespace {

constexpr DWORD no_slot = TLS_OUT_OF_INDEXES;

constinit std::atomic<DWORD> handled_slot{no_slot};
constinit std::atomic<DWORD> landing_slot{no_slot};
constinit std::atomic<DWORD> counts_slot{no_slot}; // uncaught, and stopping 32 bits higher

DWORD slot_of(std::atomic<DWORD>& kept) noexcept {
    const DWORD current = kept.load(std::memory_order_acquire);
    if (current != no_slot) return current;
    const DWORD fresh = TlsAlloc();
    if (fresh == no_slot) msvc_runtime::fail_fast();
    DWORD expected = no_slot;
    if (kept.compare_exchange_strong(expected, fresh, std::memory_order_acq_rel)) return fresh;
    TlsFree(fresh);
    return expected;
}

ThreadExceptions own_thread() noexcept {
    // TlsGetValue clears the thread's last error, which a throw must not.
    const DWORD error = GetLastError();
    ThreadExceptions result{};
    result.handled = static_cast<Flight*>(TlsGetValue(slot_of(handled_slot)));
    result.landing = static_cast<Flight*>(TlsGetValue(slot_of(landing_slot)));
    const u64 counts = reinterpret_cast<uptr>(TlsGetValue(slot_of(counts_slot)));
    result.uncaught = static_cast<u32>(counts & u32_max);
    result.stopping = static_cast<u32>(counts >> 32);
    SetLastError(error);
    return result;
}

void set_own_thread(const ThreadExceptions& thread) noexcept {
    const u64 counts = static_cast<u64>(thread.stopping) << 32 | thread.uncaught;
    TlsSetValue(slot_of(handled_slot), thread.handled);
    TlsSetValue(slot_of(landing_slot), thread.landing);
    TlsSetValue(slot_of(counts_slot), reinterpret_cast<void*>(static_cast<uptr>(counts)));
}

constinit const ProcessRuntime own_runtime{&own_thread, &set_own_thread, &take_own_block, &drop_own_block};

// The program's image never changes, so every thread finds the same answer.
constinit std::atomic<const ProcessRuntime*> chosen_runtime{nullptr};
static_assert(std::atomic<const ProcessRuntime*>::is_always_lock_free, "atomic of a pointer must be lock-free");

} // namespace

const ProcessRuntime& process_runtime() noexcept {
    const ProcessRuntime* const kept = chosen_runtime.load(std::memory_order_acquire);
    if (kept != nullptr) return *kept;
    const ProcessRuntime* const programs = find_program_runtime().runtime;
    const ProcessRuntime* const chosen = programs != nullptr ? programs : &own_runtime;
    chosen_runtime.store(chosen, std::memory_order_release);
    return *chosen;
}

bool in_program_of_ours() noexcept {
    const bool result = find_program_runtime().runtime != nullptr;
    return result;
}

ThreadExceptions thread_exceptions() noexcept {
    const ThreadExceptions result = process_runtime().thread();
    return result;
}

void set_thread_exceptions(const ThreadExceptions& thread) noexcept {
    process_runtime().set_thread(thread);
}

void* allocate_storage(const usize bytes) noexcept {
    void* const result = malloc(bytes);
    return result;
}

void release_storage(void* const block) noexcept {
    free(block);
}

void write_error(const char* const text, const usize count) noexcept {
    DWORD written = 0;
    // Only a time limit or a change to the descriptor could bound this write;
    // approved for new code on 2026-12-23, as the coordinator recorded.
    // stxc-wait: host-unbounded the last report of a program that is stopping; no io layer is safe to use there
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(count), &written, nullptr);
}

void run_terminate_handler() noexcept {
    // Each image has its own C library, and std::set_terminate keeps the
    // handler there: every copy of the runtime asks the program's first.
    void (*const of_program)() = find_program_runtime().terminate;
    if (of_program != nullptr) {
        STXLIB_EARLY_EXIT_WHOLE("the thread's record says the program is stopping");
        of_program();
    }
    msvc_runtime::terminate_now(); // the C library runs the handler, then aborts
}

void end_process() noexcept {
    msvc_runtime::fail_fast();
}

} // namespace stxlib::exceptions

extern "C" const void* stxlib_exception_runtime_identity() noexcept {
    return &stxlib::exceptions::own_runtime;
}

#endif
