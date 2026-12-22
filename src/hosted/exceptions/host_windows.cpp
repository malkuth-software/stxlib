// The exception runtime's host on Windows (runtime.hpp).
//
// The thread's record is in three TLS slots, allocated once per runtime on
// first use, as ../windows/msvc_runtime/runtime_state.cpp does for the older
// runtime and for its reason: a thread_local needs the startup objects' TLS
// directory, and an exception must work before and without them. The slots
// hold values, not a block, so a thread's end releases nothing.
//
// Storage is the C library's malloc of the image this runtime is linked
// into, which is STXlib's allocator (../windows/libc).

#include "hosted/exceptions/runtime.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(_MSC_VER)

#include "hosted/windows/msvc_runtime/runtime_state.hpp"

#include "stxlib/detail/early_exit.hpp"

namespace stxlib::exceptions {

namespace {

constexpr DWORD no_slot = TLS_OUT_OF_INDEXES;

struct Slots final {
    std::atomic<DWORD> handled;
    std::atomic<DWORD> landing;
    std::atomic<DWORD> counts; // uncaught, and stopping 32 bits higher
};

constinit Slots slots{no_slot, no_slot, no_slot};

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

} // namespace

ThreadExceptions thread_exceptions() noexcept {
    // TlsGetValue clears the thread's last error, which a throw must not.
    const DWORD error = GetLastError();
    ThreadExceptions result{};
    result.handled = static_cast<Flight*>(TlsGetValue(slot_of(slots.handled)));
    result.landing = static_cast<Flight*>(TlsGetValue(slot_of(slots.landing)));
    const u64 counts = reinterpret_cast<uptr>(TlsGetValue(slot_of(slots.counts)));
    result.uncaught = static_cast<u32>(counts & u32_max);
    result.stopping = static_cast<u32>(counts >> 32);
    SetLastError(error);
    return result;
}

void set_thread_exceptions(const ThreadExceptions& thread) noexcept {
    const u64 counts = static_cast<u64>(thread.stopping) << 32 | thread.uncaught;
    TlsSetValue(slot_of(slots.handled), thread.handled);
    TlsSetValue(slot_of(slots.landing), thread.landing);
    TlsSetValue(slot_of(slots.counts), reinterpret_cast<void*>(static_cast<uptr>(counts)));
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
    // stxc-wait: host-unbounded the last report of a program that is stopping; no io layer is safe to use there
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), text, static_cast<DWORD>(count), &written, nullptr);
}

void run_terminate_handler() noexcept {
    // Each image has its own C library, and std::set_terminate keeps the
    // handler there: a shared runtime asks the program's, not its own.
    void (*const of_program)() = program_terminate();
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

#endif
