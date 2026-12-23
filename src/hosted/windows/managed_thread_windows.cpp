// ManagedThread on Windows, x64 and arm64 (hosted/managed_thread_backend.hpp).
//
// The range is one reservation without access (VirtualAlloc MEM_RESERVE,
// PAGE_NOACCESS), aligned by reserving the span plus the alignment, letting
// it go and reserving again at the aligned address. When another thread
// takes the address between the two calls, the larger reservation is made
// once more and kept whole, the range being the aligned run inside it
// (stx_minmallocpp's reserve, minmallocpp_os_windows.cpp, does the same):
// a refusal is the host's lack of room, never other threads' reservations.
// The range is never released (it lives as long as the process), so its
// slack needs no release path. Commit is MEM_COMMIT, decommit MEM_DECOMMIT
// (Microsoft's VirtualAlloc and VirtualFree pages).
//
// A run is a thread started with _beginthreadex, as stxlib::Thread's
// (threads_windows.cpp: the C runtime's per-thread state). A preempt never
// redirects the thread (managed_slot.hpp, "Safe points only": a thread
// suspended anywhere, a host wait included, may hold a host lock): it is
// SuspendThread, GetThreadContext (which waits until the suspension has
// taken effect, Raymond Chen, "The Old New Thing", 2015-09-03 "SuspendThread
// is asynchronous"), the sample (core: take_preempt), ResumeThread, and
// then, when the run was inside a system call's SafeRegion,
// CancelSynchronousIo (the call returns, and the region's exit takes the
// root). The cancel waits for the call to end, which a suspended thread
// never does, so it comes after the resume. A ResumeThread that
// fails is counted (resume_failures) and retried before anything else at
// the next attempt, so a run is never left suspended silently. The root
// runs above the content's frames (enter_root) and ends the thread with
// _endthreadex, which frees the stack.
//
// Crashes: a vectored exception handler (AddVectoredExceptionHandler, first
// in the chain) takes the hardware exceptions of a run (access violation,
// stack overflow, illegal or privileged instruction, in-page error, the
// integer and floating-point traps), with the exception code as the crash
// code. A fault is no safe point: the run is abandoned (core:
// abandon_crash) and the thread parks for the process's life on its own
// stack, below the fault: under Control Flow Guard the system ends the
// process when a handler resumes a thread with a stack pointer outside that
// thread's stack (FAST_FAIL_INVALID_SET_OF_CONTEXT). Every other exception,
// a C++ throw included, and every exception of a thread that is not a run,
// passes on (EXCEPTION_CONTINUE_SEARCH).
//
// The supervisor's calls (SuspendThread, Get/SetThreadContext,
// ResumeThread, GetThreadTimes, WaitForSingleObject with zero timeout) take
// no lock a run can hold: the supervisor allocates nothing while a run is
// suspended. An owner in ManagedThread::await_end waits on the thread's
// handle (await_gone) under the slot's freeing hold, which keeps every
// other reaper, and so CloseHandle, away from it.

#include "hosted/managed_thread_backend.hpp"

#include "core/managed_runtime.hpp"
#include "core/managed_slot.hpp"
#include "state/state.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#include <process.h>

namespace stxlib::managed_backend {

namespace {

struct Words final {
    HANDLE thread;
    HANDLE wake;
};

static_assert(sizeof(Words) <= sizeof(managed::Slot::backend), "the Windows words fit the slot's backend words");

Words& words_of(managed::Slot& slot) noexcept {
    Words& result = *reinterpret_cast<Words*>(slot.backend);
    return result;
}

ForeignCode last_error() noexcept {
    const ForeignCode result = ForeignCode::of(ForeignFamily::windows_last_error, static_cast<i64>(GetLastError()));
    return result;
}

// Where a crash sends the thread (an abandoned run's, or one after the
// reclaim, managed_slot.hpp, tombstone): it stops there.
[[noreturn]] void park_trampoline(void* const unused) noexcept {
    static_cast<void>(unused);
    for (;;) Sleep(INFINITE);
}

struct Registers final {
    uptr pc;
    uptr sp;
    uptr frame;
};

Registers registers_of(const CONTEXT& context) noexcept {
    Registers result{0, 0, 0};
#if defined(_M_X64) || defined(__x86_64__)
    result.pc = static_cast<uptr>(context.Rip);
    result.sp = static_cast<uptr>(context.Rsp);
    result.frame = static_cast<uptr>(context.Rbp);
#elif defined(_M_ARM64) || defined(__aarch64__)
    result.pc = static_cast<uptr>(context.Pc);
    result.sp = static_cast<uptr>(context.Sp);
    result.frame = static_cast<uptr>(context.Fp);
#endif
    return result;
}

// The context set to run `target(argument)` on the stack whose top is
// `top`, as if just called: x64 leaves rsp at 8 modulo 16 with the 32
// bytes of home space above the return slot (the x64 calling convention);
// arm64 keeps sp at 16 and clears the link register.
void aim(CONTEXT& context, const uptr target, const uptr argument, const uptr top) noexcept {
#if defined(_M_X64) || defined(__x86_64__)
    context.Rip = static_cast<DWORD64>(target);
    context.Rsp = static_cast<DWORD64>(top - 40);
    context.Rbp = 0;
    context.Rcx = static_cast<DWORD64>(argument);
#elif defined(_M_ARM64) || defined(__aarch64__)
    context.Pc = static_cast<DWORD64>(target);
    context.Sp = static_cast<DWORD64>(top);
    context.Fp = 0;
    context.Lr = 0;
    context.X0 = static_cast<DWORD64>(argument);
#endif
}

// The EXCEPTION_ codes are signed NTSTATUS values; a record holds the same
// bits as a DWORD.
bool is_crash(const NTSTATUS code) noexcept {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_IN_PAGE_ERROR:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_OVERFLOW:
    case EXCEPTION_FLT_UNDERFLOW:
    case EXCEPTION_FLT_STACK_CHECK:
    case EXCEPTION_FLT_INEXACT_RESULT:
    case EXCEPTION_FLT_DENORMAL_OPERAND:
        return true;
    default:
        return false;
    }
}

LONG CALLBACK on_exception(EXCEPTION_POINTERS* const pointers) {
    const EXCEPTION_RECORD& record = *(*pointers).ExceptionRecord;
    const NTSTATUS code = static_cast<NTSTATUS>(record.ExceptionCode);
    if (!is_crash(code)) return EXCEPTION_CONTINUE_SEARCH;
    void* const held = state::current_flags().managed;
    if (held == nullptr) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT& context = *(*pointers).ContextRecord;
    // Where the thread parks: at this handler's own depth. That is below the
    // faulting frame, whose memory other threads may still read, and it is
    // committed stack, after a stack overflow too.
    const unsigned char here = 0;
    const uptr parking = reinterpret_cast<uptr>(&here) & ~static_cast<uptr>(15);
    if (held == managed::tombstone()) {
        aim(context, reinterpret_cast<uptr>(&park_trampoline), 0, parking);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    managed::Slot& slot = *static_cast<managed::Slot*>(held);
    const Registers at = registers_of(context);
    uptr address = reinterpret_cast<uptr>(record.ExceptionAddress);
    if ((code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_IN_PAGE_ERROR) &&
        record.NumberParameters >= 2) {
        address = static_cast<uptr>(record.ExceptionInformation[1]);
    }
    if (!managed::abandon_crash(slot, static_cast<i64>(record.ExceptionCode), address, at.pc, at.sp)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    aim(context, reinterpret_cast<uptr>(&park_trampoline), 0, parking);
    return EXCEPTION_CONTINUE_EXECUTION;
}

unsigned __stdcall thread_proc(void* const argument) {
    managed::Slot& slot = *static_cast<managed::Slot*>(argument);
    run_slot(slot);
    return 0;
}

} // namespace

void* reserve(const u64 bytes, const u64 alignment, ForeignCode& failure) noexcept {
    const SIZE_T span = static_cast<SIZE_T>(bytes + alignment);
    const uptr mask = ~(static_cast<uptr>(alignment) - 1);
    void* const probe = VirtualAlloc(nullptr, span, MEM_RESERVE, PAGE_NOACCESS);
    if (probe == nullptr) {
        failure = last_error();
        return nullptr;
    }
    const uptr aligned = (reinterpret_cast<uptr>(probe) + static_cast<uptr>(alignment) - 1) & mask;
    static_cast<void>(VirtualFree(probe, 0, MEM_RELEASE));
    void* const exact = VirtualAlloc(reinterpret_cast<void*>(aligned), static_cast<SIZE_T>(bytes), MEM_RESERVE, PAGE_NOACCESS);
    if (exact != nullptr) return exact;
    // Another thread took the address: the larger reservation, kept.
    void* const kept = VirtualAlloc(nullptr, span, MEM_RESERVE, PAGE_NOACCESS);
    if (kept == nullptr) {
        failure = last_error();
        return nullptr;
    }
    void* const result = reinterpret_cast<void*>((reinterpret_cast<uptr>(kept) + static_cast<uptr>(alignment) - 1) & mask);
    return result;
}

bool commit(void* const address, const u64 bytes) noexcept {
    const bool result = VirtualAlloc(address, static_cast<SIZE_T>(bytes), MEM_COMMIT, PAGE_READWRITE) != nullptr;
    return result;
}

void decommit(void* const address, const u64 bytes) noexcept {
    static_cast<void>(VirtualFree(address, static_cast<SIZE_T>(bytes), MEM_DECOMMIT));
}

u64 page_bytes() noexcept {
    SYSTEM_INFO information{};
    GetSystemInfo(&information);
    const u64 result = static_cast<u64>(information.dwPageSize);
    return result;
}

// Windows needs no exit mark: every reaper waits on the thread's handle
// (reap and await_gone), the supervisor and a start without blocking.
bool make_exit_mark(ForeignCode& failure) noexcept {
    static_cast<void>(failure);
    return true;
}

bool install_handlers(ForeignCode& failure) noexcept {
    if (AddVectoredExceptionHandler(1, &on_exception) == nullptr) {
        failure = last_error();
        return false;
    }
    return true;
}

bool start(managed::Slot& slot, const usize stack_bytes, ForeignCode& failure) noexcept {
    const uintptr_t started = _beginthreadex(nullptr, static_cast<unsigned>(stack_bytes), &thread_proc, &slot,
                                             STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (started == 0) {
        failure = last_error();
        return false;
    }
    words_of(slot).thread = reinterpret_cast<HANDLE>(started);
    return true;
}

namespace {

// One ResumeThread; false (counted) when the host refused it: the slot is
// then marked stuck, and the next attempt resumes before anything else.
bool resume(managed::Slot& slot, const HANDLE thread) noexcept {
    if (ResumeThread(thread) != static_cast<DWORD>(-1)) {
        slot.suspended_stuck.store(0, std::memory_order_release);
        return true;
    }
    slot.resume_failures.fetch_add(1, std::memory_order_relaxed);
    slot.suspended_stuck.store(1, std::memory_order_release);
    return false;
}

} // namespace

PreemptStep preempt(managed::Slot& slot) noexcept {
    const HANDLE thread = words_of(slot).thread;
    if (slot.suspended_stuck.load(std::memory_order_acquire) != 0) {
        const PreemptStep retried = resume(slot, thread) ? PreemptStep::sent : PreemptStep::refused;
        return retried;
    }
    if (SuspendThread(thread) == static_cast<DWORD>(-1)) return PreemptStep::refused;
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    bool cancel = false;
    if (GetThreadContext(thread, &context) != 0) {
        const Registers at = registers_of(context);
        cancel = managed::take_preempt(slot, at.pc, at.sp, at.frame);
    }
    if (!resume(slot, thread)) return PreemptStep::refused;
    // Inside a system call's region: the call is asked to end now (as
    // io_blocking_windows.cpp's cancel does); its return takes the root. The
    // thread runs again by now: once it is in its root, a call there is the
    // cleanup's and is left alone (a root entered after this check waits for
    // the signalling count this runs inside before it cleans up). A cancel
    // that finds no call is sent again at the next attempt.
    if (cancel && slot.root_entered.load(std::memory_order_seq_cst) == 0) {
        static_cast<void>(CancelSynchronousIo(thread));
    }
    return PreemptStep::sent;
}

Duration cpu_time(managed::Slot& slot) noexcept {
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (GetThreadTimes(words_of(slot).thread, &created, &exited, &kernel, &user) == 0) return Duration{};
    const u64 kernel_units = (static_cast<u64>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
    const u64 user_units = (static_cast<u64>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
    // FILETIME counts 100-nanosecond units.
    return Duration::nanoseconds(static_cast<i64>((kernel_units + user_units) * 100));
}

bool reap(managed::Slot& slot) noexcept {
    Words& words = words_of(slot);
    if (words.thread == nullptr) return true;
    if (WaitForSingleObject(words.thread, 0) != WAIT_OBJECT_0) return false;
    static_cast<void>(CloseHandle(words.thread));
    words.thread = nullptr;
    return true;
}

// The handle is signalled once the thread has ended for good: its
// thread_local destructors and the DLLs' thread detach are behind it. Only
// reap closes it, under the same hold as this wait.
bool await_gone(managed::Slot& slot, const bool timed, const Duration interval) noexcept {
    const HANDLE thread = words_of(slot).thread;
    if (thread == nullptr) return true;
    DWORD milliseconds = INFINITE;
    if (timed) {
        const i64 rounded = (interval.count_nanoseconds() + 999999) / 1000000;
        milliseconds = rounded < 1 ? 1 : static_cast<DWORD>(rounded);
    }
    const bool result = WaitForSingleObject(thread, milliseconds) == WAIT_OBJECT_0;
    return result;
}

// From a safe point: the root runs here, deeper on the run's own stack,
// above the content's frames, which are never returned to; the thread then
// ends.
void enter_root(managed::Slot& slot) noexcept {
    managed::root(slot);
    end_thread();
}

void end_thread() noexcept {
    _endthreadex(0);
    for (;;) Sleep(INFINITE);
}

void leaving(managed::Slot& slot) noexcept { static_cast<void>(slot); }

void close_ledger_entry(const u8 kind, const u64 value, const u64 extent) noexcept {
    static_cast<void>(extent);
    switch (static_cast<managed::LedgerKind>(kind)) {
    case managed::LedgerKind::descriptor:
        static_cast<void>(CloseHandle(reinterpret_cast<HANDLE>(static_cast<uptr>(value))));
        return;
    case managed::LedgerKind::socket:
        static_cast<void>(::closesocket(static_cast<SOCKET>(value)));
        return;
    case managed::LedgerKind::mapping:
        static_cast<void>(VirtualFree(reinterpret_cast<void*>(static_cast<uptr>(value)), 0, MEM_RELEASE));
        return;
    case managed::LedgerKind::child: {
        const HANDLE process = reinterpret_cast<HANDLE>(static_cast<uptr>(value));
        static_cast<void>(TerminateProcess(process, 1));
        static_cast<void>(CloseHandle(process));
        return;
    }
    }
}

bool make_condemn_wake(managed::Slot& slot) noexcept {
    const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) return false;
    words_of(slot).wake = event;
    slot.wake.store(static_cast<i64>(reinterpret_cast<uptr>(event)), std::memory_order_release);
    return true;
}

// Called only while the wake is open (the core's signal_wake), so the
// handle is never one already closed or reused.
void signal_condemn_wake(managed::Slot& slot) noexcept {
    static_cast<void>(SetEvent(words_of(slot).wake));
}

// Called once, after the core marked the wake closed and no signal is in
// progress (release_wake).
void release_condemn_wake(managed::Slot& slot) noexcept {
    static_cast<void>(CloseHandle(words_of(slot).wake));
}

void sleep_for(const Duration interval) noexcept {
    const i64 millis = interval.count_nanoseconds() / 1000000;
    Sleep(static_cast<DWORD>(millis > 0 ? millis : 1));
}

} // namespace stxlib::managed_backend
